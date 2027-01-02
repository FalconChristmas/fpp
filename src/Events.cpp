/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2024 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include "fpp-pch.h"

#include "fpp-json.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <semaphore>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef PLATFORM_OSX
#include <sys/mount.h>
#include <sys/param.h>
#else
#include <mntent.h>
#endif

#include "CurlManager.h"
#include "OutputMonitor.h"
#include "Player.h"
#include "Timers.h"
#include "Warnings.h"
#include "common.h"
#include "fppversion.h"
#include "log.h"
#include "settings.h"
#include "commands/Commands.h"

#include "Events.h"

using namespace std::chrono;
using namespace std::chrono_literals;

static std::list<EventHandler*> EVENT_HANDLERS;
// Callbacks run on the event handler's thread (libmosquitto's for MQTT) while
// the main loop and API threads add and remove them -- plugins re-register on
// every config reload, and unload removes theirs before their code goes away.
// So the map is locked, a call runs from a slot the caller holds a reference
// to (never from the map), and RemoveCallback waits for calls in flight.
struct EventCallbackSlot {
    std::function<void(const std::string& topic, const std::string& payload)> fn;
    int inFlight = 0; // guarded by EVENT_CALLBACKS_LOCK
};
static std::mutex EVENT_CALLBACKS_LOCK;
static std::condition_variable EVENT_CALLBACKS_IDLE;
static std::map<std::string, std::shared_ptr<EventCallbackSlot>> EVENT_CALLBACKS;
static thread_local int tl_invokingCallback = 0;

static std::vector<std::string> EventCallbackTopics() {
    std::lock_guard<std::mutex> lock(EVENT_CALLBACKS_LOCK);
    std::vector<std::string> topics;
    for (auto& c : EVENT_CALLBACKS) {
        topics.push_back(c.first);
    }
    return topics;
}
// Intentionally leaked: if this were a plain file-static, __cxa_finalize would
// run ~thread() on ANY exit() call (early startup failures like a bridge-port
// bind error call exit(1) long before the orderly _exit(0) at the end of
// main()), and destroying a still-joinable std::thread calls std::terminate.
// Leaking the object means the destructor never runs; the orderly shutdown
// path still stops and joins the thread explicitly.
static std::thread& EVENT_PUBLISH_THREAD = *new std::thread();
static std::binary_semaphore EVENT_PUBLISH_THREAD_STOP{ 0 };
static std::vector<std::unique_ptr<EventNotifier>> eventNotifiers;

class PublishPlaylistStatus : public EventNotifier {
public:
    PublishPlaylistStatus(int freq) :
        EventNotifier(freq) {}
    ~PublishPlaylistStatus() {}

    void notify() {
        Json::Value json = Player::INSTANCE.GetMqttStatusJSON();
        std::stringstream buffer;
        buffer << json << std::endl;
        LogDebug(VB_CONTROL, "Notify PublishPlaylist\n");
        Events::Publish("playlist_details", buffer.str());
    }
};

extern void GetCurrentFPPDStatus(Json::Value& result);

// Where local storage is mounted.  Only block devices, plus "/" whatever it is
// (an overlay in Docker): that leaves out tmpfs, proc and the like, and network
// shares, where asking for the free space can block for as long as the server
// is away.
static std::vector<std::string> ReadStorageMounts() {
    std::vector<std::string> mounts;
#ifdef PLATFORM_OSX
    struct statfs* fs = nullptr;
    int count = getmntinfo_r_np(&fs, MNT_NOWAIT);
    for (int x = 0; x < count; x++) {
        // MNT_DONTBROWSE is macOS's own volumes, which share the space of "/"
        if ((fs[x].f_flags & MNT_LOCAL) && !(fs[x].f_flags & MNT_DONTBROWSE)) {
            mounts.push_back(fs[x].f_mntonname);
        }
    }
    free(fs);
#else
    FILE* f = setmntent("/proc/self/mounts", "re");
    if (!f) {
        return mounts;
    }
    struct mntent ent;
    char buf[4096];
    while (getmntent_r(f, &ent, buf, sizeof(buf))) {
        std::string device = ent.mnt_fsname;
        std::string dir = ent.mnt_dir;
        bool isBlockDevice = startsWith(device, "/dev/") && strcmp(ent.mnt_type, "squashfs");
        // Docker binds single files, such as /etc/hosts, from the host's disk
        struct stat st;
        if ((dir == "/" || isBlockDevice) && stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
            mounts.push_back(dir);
        }
    }
    endmntent(f);
#endif
    return mounts;
}

// The list above, read again only when something is mounted or unmounted: a
// path nothing is mounted on any more would report its parent's space.  For
// the publish thread only.
static const std::vector<std::string>& GetStorageMounts() {
    static std::vector<std::string> mounts;
#ifdef PLATFORM_OSX
    mounts = ReadStorageMounts();
#else
    // The kernel flags POLLERR | POLLPRI on this file after a mount change
    static int fd = -1;
    bool changed = false;
    if (fd < 0) {
        fd = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
        changed = true;
    } else {
        struct pollfd pfd = { fd, POLLPRI, 0 };
        changed = poll(&pfd, 1, 0) > 0;
    }
    if (changed) {
        mounts = ReadStorageMounts();
    }
#endif
    return mounts;
}

// Size and free space, in bytes, by mountpoint.  Free is what a non-root user
// can use, as in api/system/info.
static Json::Value GetDiskSpace() {
    Json::Value disk(Json::objectValue);
    for (auto& dir : GetStorageMounts()) {
        struct statvfs fs;
        if (statvfs(dir.c_str(), &fs) == 0) {
            disk[dir]["Free"] = (Json::UInt64)fs.f_bavail * fs.f_frsize;
            disk[dir]["Total"] = (Json::UInt64)fs.f_blocks * fs.f_frsize;
        }
    }
    return disk;
}

class PublishFPPDStatus : public EventNotifier {
public:
    PublishFPPDStatus(int freq) :
        EventNotifier(freq) {}
    ~PublishFPPDStatus() {}

    void notify() {
        Json::Value json;
        GetCurrentFPPDStatus(json);
        // Added here rather than in GetCurrentFPPDStatus(), which also feeds
        // the status API and the web UI's WebSocket.
        json["disk"] = GetDiskSpace();

        std::stringstream buffer;
        buffer << json << std::endl;
        LogDebug(VB_CONTROL, "Notify FPPDStatus\n");
        Events::Publish("fppd_status", buffer.str());
    }
};

class PublishPortStatus : public EventNotifier {
public:
    PublishPortStatus(int freq) :
        EventNotifier(freq) {}
    ~PublishPortStatus() {}

    void notify() {
        Json::Value json = Json::arrayValue;
        OutputMonitor::INSTANCE.GetCurrentPortStatusJson(json);
        std::stringstream buffer;
        buffer << json << std::endl;
        LogDebug(VB_CONTROL, "Notify FPPDStatus\n");
        Events::Publish("port_status", buffer.str());
    }
};

class EventWarningListener : public WarningListener {
public:
    EventWarningListener() {}
    virtual ~EventWarningListener() {}

    virtual void handleWarnings(const std::list<FPPWarning>& warnings) {
        if (Events::HasEventHandlers()) {
            Json::Value rc = Json::Value(Json::arrayValue);
            for (auto& w : warnings) {
                rc.append(w.toJsonValue());
            }
            std::string msg = SaveJsonToString(rc);
            LogDebug(VB_CONTROL, "Sending warning message: %s\n", msg.c_str());
            Events::Publish("warnings", msg);
        }
    }
};
static std::unique_ptr<EventWarningListener> EVENT_WARNING_LISTENER;

// The hardware fppd runs on, for the "system_info" topic.  The board names come
// from www/config.php by way of the local web API, so there is one table of
// them.  Fetched once, since nothing in it changes while fppd runs, and kept
// for MosquittoClient to publish again whenever it reconnects.
static std::mutex SYSTEM_INFO_LOCK;
static std::string SYSTEM_INFO;
static constexpr int SYSTEM_INFO_ATTEMPTS = 24;
static constexpr int SYSTEM_INFO_RETRY_MS = 5000;

std::string Events::GetSystemInfo() {
    std::lock_guard<std::mutex> lock(SYSTEM_INFO_LOCK);
    return SYSTEM_INFO;
}

static void CopyStrings(const Json::Value& from, Json::Value& to, std::initializer_list<const char*> keys) {
    for (auto key : keys) {
        const Json::Value& v = from[key];
        if ((v.isString() || v.isNumeric()) && !v.asString().empty()) {
            to[key] = v.asString();
        }
    }
}

// Asynchronous: the reply and the retries run on the main loop.
static void FetchSystemInfo(int attemptsLeft) {
    CurlManager::INSTANCE.addGet(getLocalWebURL("/api/system/info?simple=1"), [attemptsLeft](int rc, const std::string& resp) {
        Json::Value reply;
        if (rc != 200 || !LoadJsonFromString(resp, reply, JsonRoot::Object)) {
            // The web server may still be starting when fppd does at boot.
            if (attemptsLeft > 1) {
                Timers::INSTANCE.addTimer("PublishSystemInfo", GetTimeMS() + SYSTEM_INFO_RETRY_MS, [attemptsLeft]() {
                    FetchSystemInfo(attemptsLeft - 1);
                });
            } else {
                LogWarn(VB_CONTROL, "Not publishing system_info: could not read it from the web server (rc: %d)\n", rc);
            }
            return;
        }

        // Only these: the reply also has the UUID, host name and more.
        Json::Value info;
        CopyStrings(reply, info, { "Platform", "Variant", "SubPlatform", "OSVersion", "OSRelease" });
        struct utsname un;
        if (uname(&un) == 0) {
            info["Kernel"] = un.release;
        }
        if (reply["capeInfo"].isObject()) {
            CopyStrings(reply["capeInfo"], info["capeInfo"], { "id", "name", "version" });
        }

        std::string msg = SaveJsonToString(info);
        {
            std::lock_guard<std::mutex> lock(SYSTEM_INFO_LOCK);
            SYSTEM_INFO = msg;
        }
        Events::Publish("system_info", msg);
    });
}

EventHandler::EventHandler() {}
EventHandler::~EventHandler() {}

void Events::Ready() {
    if (!EVENT_WARNING_LISTENER) {
        EVENT_WARNING_LISTENER = std::make_unique<EventWarningListener>();
        WarningHolder::AddWarningListener(EVENT_WARNING_LISTENER.get());
    }

    Events::Publish(MQTT_READY_TOPIC_NAME, 1);
    Events::Publish("version", getFPPVersion());
    Events::Publish("branch", getFPPBranch());
    if (HasEventHandlers()) {
        FetchSystemInfo(SYSTEM_INFO_ATTEMPTS);
    }

    int playlistFrequency = getSettingInt("MQTTFrequency");
    int statusFrequency = getSettingInt("MQTTStatusFrequency");
    int portFrequency = getSettingInt("MQTTPortStatusFrequency");

    eventNotifiers.reserve((playlistFrequency > 0) + (statusFrequency > 0) + (portFrequency > 0));

    if (playlistFrequency > 0) {
        eventNotifiers.push_back(std::make_unique<PublishPlaylistStatus>(playlistFrequency));
    }

    if (statusFrequency > 0) {
        eventNotifiers.push_back(std::make_unique<PublishFPPDStatus>(statusFrequency));
    }

    if (portFrequency > 0) {
        eventNotifiers.push_back(std::make_unique<PublishPortStatus>(portFrequency));
    }

    if (!EVENT_PUBLISH_THREAD.joinable() && !eventNotifiers.empty()) {
        // create  background Publish Thread
        EVENT_PUBLISH_THREAD = std::thread(Events::RunPublishThread);
    }
}

void Events::AddEventHandler(EventHandler* handler) {
    for (auto& topic : EventCallbackTopics()) {
        handler->RegisterCallback(topic);
    }
    EVENT_HANDLERS.push_back(handler);
}
void Events::RemoveEventHandler(EventHandler* handler) {
    for (auto& topic : EventCallbackTopics()) {
        handler->RemoveCallback(topic);
    }
    EVENT_HANDLERS.remove(handler);
}

bool Events::HasEventHandlers() {
    return !EVENT_HANDLERS.empty();
}

bool Events::Publish(const std::string& topic, const std::string& data) {
    bool ret = true;
    for (auto handler : EVENT_HANDLERS) {
        ret &= handler->Publish(topic, data);
    }
    return ret;
}

bool Events::Publish(const std::string& topic, const int valueconst) {
    bool ret = true;
    for (auto handler : EVENT_HANDLERS) {
        ret &= handler->Publish(topic, valueconst);
    }
    return ret;
}

void Events::AddCallback(const std::string& topic, std::function<void(const std::string& topic, const std::string& payload)>& callback) {
    auto slot = std::make_shared<EventCallbackSlot>();
    slot->fn = callback;
    {
        std::lock_guard<std::mutex> lock(EVENT_CALLBACKS_LOCK);
        EVENT_CALLBACKS[topic] = slot;
    }
    for (auto handler : EVENT_HANDLERS) {
        handler->RegisterCallback(topic);
    }
}
void Events::RemoveCallback(const std::string& topic) {
    for (auto handler : EVENT_HANDLERS) {
        handler->RemoveCallback(topic);
    }
    std::unique_lock<std::mutex> lock(EVENT_CALLBACKS_LOCK);
    auto it = EVENT_CALLBACKS.find(topic);
    if (it == EVENT_CALLBACKS.end()) {
        return;
    }
    std::shared_ptr<EventCallbackSlot> slot = it->second;
    EVENT_CALLBACKS.erase(it);
    // Wait for a call already running on the handler's thread to finish, so
    // the caller can then free what the callback uses (or unload its
    // plugin).  Not from inside a callback: that would wait on itself.  Not
    // forever either: a callback stuck waiting on the remover's thread would
    // otherwise deadlock both.
    if (tl_invokingCallback == 0 &&
        !EVENT_CALLBACKS_IDLE.wait_for(lock, std::chrono::seconds(5), [&slot]() { return slot->inFlight == 0; })) {
        LogWarn(VB_CONTROL, "Event callback for \"%s\" still running 5s after its removal\n", topic.c_str());
    }
}
void Events::InvokeCallback(const std::string& topic, const std::string& topic_in, const std::string& payload) {
    std::shared_ptr<EventCallbackSlot> slot;
    {
        // find(), not operator[]: an unknown topic would otherwise insert an
        // empty entry.
        std::lock_guard<std::mutex> lock(EVENT_CALLBACKS_LOCK);
        auto it = EVENT_CALLBACKS.find(topic);
        if (it == EVENT_CALLBACKS.end() || !it->second->fn) {
            return;
        }
        slot = it->second;
        slot->inFlight++;
    }
    // Callbacks run on the event handler's own thread (libmosquitto's for
    // MQTT), where nothing above us catches - an exception escaping here is
    // std::terminate. The payload is whatever a broker client sent.
    tl_invokingCallback++;
    try {
        slot->fn(topic_in, payload);
    } catch (const std::exception& e) {
        LogErr(VB_CONTROL, "Event callback for \"%s\" threw: %s\n", topic_in.c_str(), e.what());
    } catch (...) {
        LogErr(VB_CONTROL, "Event callback for \"%s\" threw an unknown exception\n", topic_in.c_str());
    }
    tl_invokingCallback--;
    {
        std::lock_guard<std::mutex> lock(EVENT_CALLBACKS_LOCK);
        slot->inFlight--;
    }
    EVENT_CALLBACKS_IDLE.notify_all();
}

void Events::PrepareForShutdown() {
    if (EVENT_PUBLISH_THREAD.joinable()) {
        EVENT_PUBLISH_THREAD_STOP.release();
        EVENT_PUBLISH_THREAD.join();
    }
    if (EVENT_WARNING_LISTENER) {
        WarningHolder::RemoveWarningListener(EVENT_WARNING_LISTENER.get());
        EVENT_WARNING_LISTENER.reset();
    }

    Publish(MQTT_READY_TOPIC_NAME, 0);
    for (auto handler : EVENT_HANDLERS) {
        handler->PrepareForShutdown();
    }
}

void Events::RunPublishThread() {
    SetThreadName("FPP-Events");
    std::this_thread::sleep_for(3s); // Give everything time to start up

    LogInfo(VB_CONTROL, "Starting Publish Thread\n");
    if (eventNotifiers.empty()) {
        // kill thread
        LogInfo(VB_CONTROL, "Stopping Publish Thread as frequency is zero.\n");
        return;
    }

    // Loop forever. We are running both publishes in one thread
    // just to minimize the number of threads
    system_clock::duration sleepDuration(0);
    // Thread will exit when the semaphore can be acquired
    while (!EVENT_PUBLISH_THREAD_STOP.try_acquire_for(sleepDuration)) {
        auto now = system_clock::now();

        for (auto& pNotifier : eventNotifiers) {
            // next_time is wall-clock seconds (EventNotifier is plugin ABI, so
            // its clock can't change).  A due time more than one period away
            // can only mean the clock stepped back: publishing would otherwise
            // stop for the size of the step.  Publish now and re-anchor.
            if (system_clock::from_time_t(pNotifier->next_time) > now + seconds(pNotifier->frequency)) {
                pNotifier->next_time = system_clock::to_time_t(now);
            }
            if (system_clock::from_time_t(pNotifier->next_time) <= now) {
                pNotifier->notify();
                pNotifier->next_time = system_clock::to_time_t(now + seconds(pNotifier->frequency));
            }
        }

        // Until the next one is due, but never longer than the shortest
        // period, so that a clock that stepped back is noticed.  Not from the
        // `now` above: publishing takes time too.
        auto done = system_clock::now();
        system_clock::duration untilDue = system_clock::duration::max();
        system_clock::duration shortest = system_clock::duration::max();
        for (auto& pNotifier : eventNotifiers) {
            untilDue = std::min(untilDue, system_clock::from_time_t(pNotifier->next_time) - done);
            shortest = std::min(shortest, system_clock::duration(seconds(pNotifier->frequency)));
        }
        // A device that needs longer to publish than the shortest period is
        // always late: pause as long as the publishing took then.
        sleepDuration = std::clamp(std::max(untilDue, done - now), system_clock::duration::zero(), shortest);
    }
}
