/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */

#include "fpp-pch.h"

#include "fpp-json.h"

#ifndef PLATFORM_OSX
#include <linux/sockios.h>
#include <sys/ioctl.h>
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <curl/curl.h>
#include <cstring> // memcmp, memcpy (needed directly for NOPCH builds)
#include <cmath> // ceil -- pacing-budget warning rate (needed directly for NOPCH builds)
#include <algorithm> // find_if -- one pending work item per destination (needed directly for NOPCH builds)
#include <filesystem>
#include <set>
#include <sstream>

#include "../CurlManager.h"
#include "../Sequence.h"
#include "../Warnings.h"
#include "../common.h"
#include "../log.h"
#include "../settings.h"

#include "UDPOutput.h"
#include "ChannelOutputSetup.h"
#include "ping.h"

#include "NetworkMonitor.h"

#include "ArtNet.h"
#include "DDP.h"
#include "E131.h"
#include "KiNet.h"
#include "Twinkly.h"
#include "../e131bridge.h"

#include "Plugin.h"

constexpr int UDP_PING_TIMEOUT = 250;

class UDPPlugin : public FPPPlugins::Plugin, public FPPPlugins::ChannelOutputPlugin {
public:
    UDPPlugin() :
        FPPPlugins::Plugin("UDP") {
    }
    virtual ChannelOutput* createChannelOutput(unsigned int startChannel, unsigned int channelCount) override {
        return new UDPOutput(startChannel, channelCount);
    }
};

extern "C" {
FPPPlugins::Plugin* createPlugin() {
    return new UDPPlugin();
}
}

static inline std::string createWarning(const std::string& host, const std::string& type, const std::string& description) {
    return "Cannot Ping " + type + " Channel Data Target " + host + " " + description;
}

struct UDPOutput::PingHost {
    std::string address;
    std::vector<UDPOutputData*> outputs;
    std::string warning;
    // the ping thread and the HEAD probe's callback (main loop) both update it
    std::mutex lock;
    int failCount = 0;
    bool answered = false;
    bool valid = true;
    bool headPending = false;
};

// Interface names that reach shells (interfaceHasFQ's tc popen below) and
// sysfs paths must be plausible kernel names: IFNAMSIZ-1 chars, no '/' and no
// leading '.'/'-'. The configured value is operator-editable JSON. Deliberately
// platform-independent (used on all targets); manual char checks avoid any new
// header dependency.
static bool isValidInterfaceName(const std::string& n) {
    if (n.empty() || n.size() > 15) {
        return false;
    }
    auto ok = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    };
    if (!ok(n[0]) || n[0] == '.' || n[0] == '-') {
        return false;
    }
    for (char c : n) {
        if (!ok(c)) {
            return false;
        }
    }
    return true;
}

#ifndef PLATFORM_OSX
// SO_MAX_PACING_RATE only works if the interface's root qdisc is fq.
// Some kernels expose the qdisc name in sysfs; fall back to asking tc.
static bool queryInterfaceHasFQ(const std::string& iface) {
    if (!isValidInterfaceName(iface)) {
        return false;
    }
    std::string qdisc = GetFileContents("/sys/class/net/" + iface + "/qdisc");
    if (!qdisc.empty()) {
        TrimWhiteSpace(qdisc);
        return qdisc == "fq";
    }
    // some kernels don't expose the qdisc name in sysfs; ask tc
    std::string cmd = TcPath() + " qdisc show dev " + iface + " 2>/dev/null";
    FILE* pipe = popen(cmd.c_str(), "r");
    if (pipe) {
        char buf[256];
        while (fgets(buf, sizeof(buf), pipe)) {
            if (strstr(buf, " root ") && strncmp(buf, "qdisc fq ", 9) == 0) {
                qdisc = "fq";
            }
        }
        pclose(pipe);
    }
    return qdisc == "fq";
}
// The answer per interface, because the sysfs file does not exist on the
// kernels FPP ships (6.x), so every query forks tc - and findOrCreateSocket()
// asks once per destination, on the output thread, at startup, on every
// reload and after every address loss.  fppinit sets the qdisc at boot, so
// it does not change under a running output; UDPOutput::Init() clears the
// cache and warms it from the main thread.
static std::mutex fqCacheLock;
static std::map<std::string, bool> fqCache;
static void clearFQCache() {
    std::lock_guard<std::mutex> lk(fqCacheLock);
    fqCache.clear();
}
static bool interfaceHasFQ(const std::string& iface) {
    {
        std::lock_guard<std::mutex> lk(fqCacheLock);
        auto it = fqCache.find(iface);
        if (it != fqCache.end()) {
            return it->second;
        }
    }
    // not under the lock: tc can take a while, and a duplicate query by
    // another thread is harmless
    bool fq = queryInterfaceHasFQ(iface);
    std::lock_guard<std::mutex> lk(fqCacheLock);
    fqCache[iface] = fq;
    return fq;
}
// Unicast sockets follow the routing table, not the configured output
// interface, and the interface scan at startup can race the network coming
// up.  fppinit installs fq on every ethernet interface at boot, so consider
// pacing available if any of them has it.  Whether a specific destination's
// socket is actually paced is decided per destination by looking up the
// egress interface of its route (see findOrCreateSocket).
static bool anyEthernetHasFQ(const std::string& primary) {
    if (!primary.empty() && interfaceHasFQ(primary)) {
        return true;
    }
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net/")) {
        std::string dev = entry.path().filename();
        if (IsShowEthernetInterface(dev) && dev != primary && interfaceHasFQ(dev)) {
            return true;
        }
    }
    return false;
}
static void forgetFQ(const std::string& iface) {
    std::lock_guard<std::mutex> lk(fqCacheLock);
    fqCache.erase(iface);
}
// Send buffer for paced sockets: the kernel silently caps SO_SNDBUF at
// wmem_max (set by fppinit at boot), so ask for exactly what it will grant.
static int pacedSndBufSize() {
    static int size = []() {
        int v = atoi(GetFileContents("/proc/sys/net/core/wmem_max").c_str());
        return v > 0 ? v : 393216;
    }();
    return size;
}
// Which interface will packets to this destination actually leave through?
// A connect() on a UDP socket does the route lookup without sending anything.
// (The address->interface tail is intentionally not FindInterfaceForIP(): that
// helper returns a static buffer and round-trips through strings; comparing
// s_addr directly is thread-safe and exact.)
static std::string egressInterfaceFor(in_addr_t dest) {
    int s = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return "";
    }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(53);
    sa.sin_addr.s_addr = dest;
    std::string ret;
    if (connect(s, (struct sockaddr*)&sa, sizeof(sa)) == 0) {
        struct sockaddr_in local;
        socklen_t len = sizeof(local);
        if (getsockname(s, (struct sockaddr*)&local, &len) == 0) {
            struct ifaddrs *interfaces, *tmp;
            if (getifaddrs(&interfaces) == 0) {
                for (tmp = interfaces; tmp; tmp = tmp->ifa_next) {
                    if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET &&
                        ((struct sockaddr_in*)tmp->ifa_addr)->sin_addr.s_addr == local.sin_addr.s_addr) {
                        ret = tmp->ifa_name;
                        break;
                    }
                }
                freeifaddrs(interfaces);
            }
        }
    }
    close(s);
    return ret;
}
#endif

// Sites that log a failed send.  A destination that is persistently behind
// fails every frame, and logging each one wrote 1.4 million lines (360MB of
// fppd.log) on one player, so each site logs a destination at most once per
// SEND_ERR_LOG_INTERVAL_MS.  CheckPacingBudget() reports the totals.
enum SendErrLogSite { SEND_ERR_BUDGET,
                      SEND_ERR_EAGAIN,
                      SEND_ERR_FRAME,
                      SEND_ERR_SITES };
static constexpr long long SEND_ERR_LOG_INTERVAL_MS = 10000;

class SendSocketInfo {
public:
    SendSocketInfo() {
        errCount = 0;
        curSocket = -1;
    }
    ~SendSocketInfo();

    // Never holds -1: a socket that couldn't be opened (out of descriptors)
    // is left out, so the list stays empty and findOrCreateSocket() tries
    // again on the next frame.  A -1 kept here made the list look complete,
    // and every later send failed on it with EBADF until the config reloaded.
    std::vector<int> sockets;
    // read/written by workers and the frame thread without a common lock;
    // atomic so the errCount >= 3 re-ping trigger can't act on a torn value.
    // A counter only, so relaxed throughout.
    std::atomic_int errCount;
    // Runs on every successful send, per destination per frame: skip the
    // store (two barriers on an AM335x) when there is nothing to clear.
    void clearErrors() {
        if (errCount.load(std::memory_order_relaxed) != 0)
            errCount.store(0, std::memory_order_relaxed);
    }
    int curSocket;
    bool preventClose = false;
    // kernel (fq) pacing is active on these sockets; drain waits are the
    // qdisc's job and EAGAIN means "wait", not "get another socket".
    // pacedChecked latches once the destination's route has resolved; until
    // then (e.g. interface still waiting on DHCP at startup) the pacing
    // decision is re-attempted periodically (pacedCheckCountdown frames).
    bool paced = false;
    bool pacedChecked = false;
    // an ordinary socket stands in for one on the ArtNet port, which could
    // not be opened (UDPOutput::createSocketFor); frame thread only
    bool artnetFallback = false;
    int pacedCheckCountdown = 0;
    // Serializes all use/mutation of sockets/curSocket (errCount is atomic
    // and accessed outside the lock).  A worker that outlives its frame
    // (stuck send) can still be inside SendMessages when the next frame's
    // worker gets the same destination, and SendMessages rotates curSocket
    // and grows the sockets vector on EAGAIN.
    std::mutex sendLock;

    // Pacing-budget accounting, read and reset by CheckPacingBudget().
    // pacedRate is the rate (bytes/sec) the kernel clocks this destination at,
    // 0 while it isn't paced.  framesBehind counts frames that were folded
    // into a still-queued item or left out because the destination was still
    // busy (late), or whose send came up short.  Counted per destination per
    // frame, so the increments are relaxed: statistics, nothing published
    // through them.
    std::atomic_uint pacedRate{ 0 };
    std::atomic<uint64_t> bytesQueued{ 0 };
    std::atomic_uint framesQueued{ 0 };
    std::atomic_uint framesBehind{ 0 };
    // the size of the last frame queued for this destination, which a frame
    // it misses would have been; frame thread only, under socketMutex
    uint64_t lastFrameBytes = 0;
    // only the stats thread touches these, and only one runs at a time.
    // budgetWarning is the pacing-budget banner raised for this destination;
    // it comes down with this record (see ~SendSocketInfo).
    std::chrono::steady_clock::time_point budgetCheckTime = std::chrono::steady_clock::now();
    std::string budgetWarning;

    std::atomic<long long> lastSendErrLog[SEND_ERR_SITES] = {};
};

static bool ShouldLogSendError(SendSocketInfo* si, SendErrLogSite site) {
    long long now = GetMonotonicTimeMS(); // the wall clock stepping back silenced it
    long long last = si->lastSendErrLog[site].load();
    return (last == 0 || now - last >= SEND_ERR_LOG_INTERVAL_MS) && si->lastSendErrLog[site].compare_exchange_strong(last, now);
}

static uint64_t MessageBytes(const std::vector<struct mmsghdr>& msgs) {
    uint64_t bytes = 0;
    for (auto& m : msgs) {
        for (size_t v = 0; v < m.msg_hdr.msg_iovlen; v++)
            bytes += m.msg_hdr.msg_iov[v].iov_len;
    }
    return bytes;
}

// A destination that needs more than its pacing rate can't be fixed from here:
// the kernel clocks its packets out at that rate, so each frame finishes late
// or is cut off at the send budget, and the lights on that controller stutter.
// Nothing else tells the user.  The packets wait in our own socket, not in a
// queue that drops them, so the local-drop check never sees them.
static constexpr int PACING_BUDGET_WARNING_ID = 68;
// Re-raised on every check (every 1500 frames, 40-75 s at typical rates) and
// removed by the first clean one, so this only matters once output stops: the
// banner then ages out instead of outliving the show.
static constexpr int PACING_BUDGET_WARNING_TIMEOUT_S = 300;

static void RaisePacingBudgetWarning(SendSocketInfo* si, const std::string& msg) {
    if (!si->budgetWarning.empty() && si->budgetWarning != msg)
        WarningHolder::RemoveWarning(PACING_BUDGET_WARNING_ID, si->budgetWarning);
    si->budgetWarning = msg;
    WarningHolder::AddWarningTimeout(PACING_BUDGET_WARNING_TIMEOUT_S, PACING_BUDGET_WARNING_ID, msg,
                                     { { "fixUrl", "channeloutputs.php#tab-e131" }, { "fixText", "Channel Outputs" } });
}

static void ClearPacingBudgetWarning(SendSocketInfo* si) {
    if (!si->budgetWarning.empty()) {
        WarningHolder::RemoveWarning(PACING_BUDGET_WARNING_ID, si->budgetWarning);
        si->budgetWarning.clear();
    }
}

// A destination's record is dropped whenever its sockets are: by Close()
// when the outputs reload, and by an address change.  Its banner goes with
// it; a destination still over budget raises it again from its new record.
// Clearing it from ~UDPOutput instead found the map already emptied by
// Close(), and the banner stayed for its whole timeout.  The last reference
// can be a worker's or the stats thread's, so this is the one place that
// sees every record go.
SendSocketInfo::~SendSocketInfo() {
    ClearPacingBudgetWarning(this);
    if (!preventClose) {
        for (int x : sockets) {
            close(x);
        }
    }
}

// A unicast destination as the frame thread saw it; the address is formatted
// there because HexToIP() is a UDPOutput member.
struct PacingBudgetDest {
    unsigned int key;
    std::string ip;
    std::shared_ptr<SendSocketInfo> info;
};
static void CheckPacingBudget(const std::vector<PacingBudgetDest>& dests,
                              const std::list<UDPOutputData*>& outputs);

UDPOutputMessages::UDPOutputMessages() {
}
UDPOutputMessages::~UDPOutputMessages() {
    sendSockets.clear();
}
int UDPOutputMessages::GetSocket(unsigned int key) {
    std::shared_ptr<SendSocketInfo>& info = sendSockets[key];
    if (info) {
        std::lock_guard<std::mutex> lg(info->sendLock);
        if (!info->sockets.empty()) {
            return info->sockets[0];
        }
    }
    return -1;
}
void UDPOutputMessages::ForceSocket(unsigned int key, int socket, bool preventClose) {
    if (socket < 0) {
        // left for findOrCreateSocket() to make on a later frame
        return;
    }
    std::shared_ptr<SendSocketInfo>& info = sendSockets[key];
    if (!info) {
        info = std::make_shared<SendSocketInfo>();
    }
    std::lock_guard<std::mutex> lg(info->sendLock);
    if (!info->preventClose) {
        for (int x = 0; x < info->sockets.size(); x++) {
            close(info->sockets[x]);
        }
    }
    info->preventClose = preventClose;
    info->sockets.clear();
    info->sockets.push_back(socket);
}
std::vector<struct mmsghdr>& UDPOutputMessages::GetMessages(unsigned int key) {
    if (recordKeys && std::find(recordKeys->begin(), recordKeys->end(), key) == recordKeys->end()) {
        recordKeys->push_back(key);
    }
    return messages[key];
}
void UDPOutputMessages::clearMessages() {
    for (auto& m : messages) {
        m.second.clear();
    }
}
void UDPOutputMessages::clearSockets() {
    // sockets are shared_ptrs; any worker thread still mid-send keeps its
    // SendSocketInfo alive until it finishes
    sendSockets.clear();
}

// Keys whose packets go to multicast groups.  Their sockets need
// IP_MULTICAST_IF, or the packets leave by the default route instead of the
// output interface.  E1.31 sync is always sent to 239.255.<universe>.
static bool isMulticastKey(unsigned int key) {
    return key == MULTICAST_MESSAGES_KEY || key == LATE_MULTICAST_MESSAGES_KEY || key == E131_SYNC_KEY;
}

static constexpr int LOCAL_DROP_WARNING_ID = 69;
static const std::string LOCAL_DROP_WARNING = "The network interface is dropping outgoing packets before they reach the wire. The link may be down, saturated, or misconfigured. See logs for details.";

UDPOutput* UDPOutput::INSTANCE = nullptr;
std::mutex UDPOutput::externalLock;
std::map<const void*, std::function<UDPOutputData*()>> UDPOutput::externalFactories;

UDPOutputData::UDPOutputData(const Json::Value& config) :
    valid(true),
    type(0),
    monitor(true),
    skippedFrames(0),
    lastData(nullptr) {
    if (config.isMember("description")) {
        description = config["description"].asString();
    }
    startChannel = config["startChannel"].asInt();
    channelCount = config["channelCount"].asInt();
    if (config.isMember("active")) {
        active = config["active"].asInt();
    } else {
        active = 1;
    }
    if (config.isMember("type")) {
        type = config["type"].asInt();
    }
    if (config.isMember("address")) {
        ipAddress = config["address"].asString();
    }
    if (config.isMember("monitor")) {
        monitor = config["monitor"].asInt() ? true : false;
    }
    if (config.isMember("deDuplicate")) {
        deDuplicate = config["deDuplicate"].asInt() ? true : false;
    }
    // per-destination pacing override; absent (or -1) keeps the global rate
    if (config.isMember("pacingRate")) {
        pacingRateMbps = config["pacingRate"].asInt();
    }
}
UDPOutputData::~UDPOutputData() {
    if (lastData) {
        free(lastData);
    }
}

static const std::string UNKNOWN_TYPE = "UDP";
const std::string& UDPOutputData::GetOutputTypeString() const {
    return UNKNOWN_TYPE;
}

in_addr_t UDPOutputData::toInetAddr(const std::string& ipAddress, bool& valid) {
    valid = true;
    bool isAlpha = false;
    for (int x = 0; x < ipAddress.length(); x++) {
        isAlpha |= isalpha(ipAddress[x]);
    }

    if (isAlpha) {
        // ResolveHostToIPv4() is thread-safe; gethostbyname() returns a shared
        // static hostent and can be corrupted by concurrent resolves on other
        // threads.  It also caches the answer, so a destination configured by a
        // name that no longer resolves costs its multi-second timeout once at
        // startup rather than once per caller.
        uint32_t addr = 0;
        if (!ResolveHostToIPv4(ipAddress, addr)) {
            LogErr(VB_CHANNELOUT,
                   "Error looking up hostname: %s\n",
                   ipAddress.c_str());
            valid = false;
            return 0;
        }
        return addr;
    }
    // Not inet_addr(): for text it can't read (blank, 192.168.1.256) it returns
    // INADDR_NONE, which is also 255.255.255.255, and every frame was broadcast.
    struct in_addr addr;
    if (!inet_aton(ipAddress.c_str(), &addr)) {
        valid = false;
        return 0;
    }
    return addr.s_addr;
}

in_addr_t UDPOutputData::resolveAddress() {
    in_addr_t addr = toInetAddr(ipAddress, valid);
    if (!valid) {
        // Taken down by the next load of the config file it is fixed in.
        std::string warning;
        if (std::any_of(ipAddress.begin(), ipAddress.end(), [](unsigned char c) { return isalpha(c); })) {
            warning = "Could not resolve host name " + ipAddress;
        } else {
            warning = GetOutputTypeString() + " output " + (description.empty() ? "" : description + " ") +
                      "(start channel " + std::to_string(startChannel) + ") has " +
                      (ipAddress.empty() ? "no IP address" : "an IP address that is not valid: " + ipAddress);
        }
        AddOutputConfigWarning(14, warning + " - disabling output");
        active = false;
    }
    return addr;
}

void UDPOutputData::SaveFrame(unsigned char* channelData, int len) {
    if (deDuplicate && len >= 0) {
        savedFrameSent = false;
        if (lastData == nullptr || len > lastDataSize) {
            // Frame length is constant for a given output object today; this
            // path is defensive, for a subclass or future caller that passes a
            // longer frame.  Grow rather than overrun the old allocation.  On
            // failure nothing was saved, so invalidate the saved length too:
            // NeedToOutputFrame() must treat every range as changed instead of
            // matching it against the stale copy.  Keep the old buffer and its
            // capacity for the next attempt.
            // Zero-length frames still allocate one byte so they record a
            // saved frame, as the old calloc(1, 0) did.
            int alloc = len > 0 ? len : 1;
            unsigned char* grown = (unsigned char*)realloc(lastData, alloc);
            if (grown == nullptr) {
                lastDataLen = 0;
                return;
            }
            lastData = grown;
            lastDataSize = alloc;
        }
        /*
        printf("Saving: %d   %2X%2X%2X %2X%2X%2X %2X%2X%2X %2X%2X%2X\n", len,
               channelData[0], channelData[1], channelData[2], channelData[3], channelData[4], channelData[5],
               channelData[6], channelData[7], channelData[8], channelData[9], channelData[10], channelData[11]);
         */
        if (len > 0) {
            memcpy(lastData, channelData, len);
        }
        lastDataLen = len;
    }
}

bool UDPOutputData::NeedToOutputFrame(unsigned char* channelData, int startChannel, int savedIdx, int count) {
    // A frame can be prepared, and saved, without being sent: the data changed
    // first, as a stop's blanking does.  The controller doesn't show that one,
    // so nothing may be left out for matching it.
    if (deDuplicate && savedFrameSent && skippedFrames < 10) {
        // Not saved yet, or (defensively) the caller wants a range the saved
        // frame does not cover.  Report it as changed so it is sent and
        // SaveFrame() can grow the buffer; never compare against bytes outside
        // the allocation.
        if (lastData == nullptr || savedIdx < 0 || count < 0 ||
            savedIdx > lastDataLen || count > lastDataLen - savedIdx) {
            return true;
        }
        return memcmp(channelData + startChannel + savedIdx, lastData + savedIdx, count) != 0;
    }
    return true;
}

UDPOutput::UDPOutput(unsigned int startChannel, unsigned int channelCount) :
    networkCallbackId(-1),
    doneWorkCount(0),
    workGeneration(0),
    runWorkThreads(true),
    useThreadedOutput(true),
    blockingOutput(false) {
    INSTANCE = this;
}
// An external output is created while either config file loads, its own or the
// universes', so its warnings are neither's: a fix in its own file has to take
// down one raised by a load of the other.
static std::string externalWarningSource(const void* owner) {
    return "external output " + std::to_string((uintptr_t)owner);
}

UDPOutput::~UDPOutput() {
    StopPinging();
    {
        // under workMutex: a worker between its runWorkThreads check and its
        // wait() would otherwise miss this notify and sleep forever, and the
        // join below would then wait for it with outputThreadLock held
        std::lock_guard<std::mutex> lk(workMutex);
        runWorkThreads = false;
    }
    workSignal.notify_all();

    {
        std::lock_guard<std::mutex> lk(externalLock);
        INSTANCE = nullptr;
        for (auto& [owner, create] : externalFactories) {
            // the replacement creates them again, and raises what still holds
            RemoveOutputConfigWarnings(externalWarningSource(owner));
        }
    }
    NetworkMonitor::INSTANCE.removeCallback(networkCallbackId);
    // Joined, not counted out: a thread still has code of this library to
    // return through after the last thing it can do to say it is done, and at
    // shutdown the library is dlclose()d a few milliseconds from here.  Each
    // finishes at most one more send (or its check) first.
    for (auto& t : workThreads) {
        t.join();
    }
    if (statCheckThread.joinable()) {
        statCheckThread.join();
    }
    // Requests in flight capture this (the HEAD probe) or an output deleted
    // below (Twinkly, which cancels its own).  Cancel ours rather than
    // draining every request in the process, which waited out unrelated
    // ones - up to the 10s curl timeout each - with outputThreadLock held.
    // The destructor runs on the main loop, where cancelling is allowed.
    CurlManager::INSTANCE.cancelRequests(curlOwner);
    for (auto a : outputs) {
        delete a;
    }
}

// Each output sends straight out of the sequence buffer from the range its
// startChannel/channelCount (times universeCount) describe.  A startChannel
// of 0 made that range start at -1, and a large universeCount overflowed the
// int it is computed in, wrapping it to the "nothing to send" form the range
// check lets through; both then read outside the buffer every frame.  Worked
// out in 64 bits from the config, before the output allocates per universe.
static bool UniverseRangeFits(const Json::Value& s, int type) {
    int64_t start = s["startChannel"].asInt64();
    int64_t count = s["channelCount"].asInt64();
    int64_t universes = 1;
    if (type <= 3 || type == 6 || type == 7 || type == 9) {
        // E1.31, ArtNet and KiNet repeat channelCount per universe/port
        if (s.isMember("universeCount")) {
            universes = std::max<int64_t>(1, s["universeCount"].asInt64());
        }
    }
    bool active = !s.isMember("active") || s["active"].asInt();
    if (!active) {
        return true;
    }
    if (start >= 1 && count >= 0 && universes <= 64000 &&
        start - 1 + count * universes <= (int64_t)FPPD_MAX_CHANNELS) {
        return true;
    }
    std::string desc = s.isMember("description") ? s["description"].asString() : std::string();
    std::string warning = "Network output " + (desc.empty() ? s["address"].asString() : desc) +
                          " needs channels outside 1-" + std::to_string(FPPD_MAX_CHANNELS) +
                          " (start " + std::to_string(start) + ", " + std::to_string(count) +
                          " channels x " + std::to_string(universes) + "). Output disabled.";
    AddOutputConfigWarning(26, warning);
    LogErr(VB_CHANNELOUT, "%s\n", warning.c_str());
    return false;
}

// Puts fq on a show port that has an address and lacks it, when pacing is
// wanted.  Forks tc, so not on the frame path: Init() and the network
// callback only.
void UDPOutput::InstallFQIfMissing(const std::string& dev) {
#ifndef PLATFORM_OSX
    if (!pacingWanted || !IsShowEthernetInterface(dev) || !InterfaceHasRoutableIPv4(dev)) {
        return;
    }
    // asked fresh: the cached answer may predate the address
    forgetFQ(dev);
    if (!interfaceHasFQ(dev)) {
        InstallShowTrafficQdisc(dev);
        // whatever the install reported: fppd reaps its children itself
        // (SA_NOCLDWAIT), so system() returns -1 even when tc succeeded.
        // Forget the "no fq" just cached so the outputs ask again.
        forgetFQ(dev);
    }
#endif
}

// Turns kernel pacing on once some show port has fq.  Init() calls it, and so
// does the network callback when a port gets an address: a player that
// started before any port had one (DHCP still waiting) would otherwise run
// unpaced until fppd restarted.  The rates are set before the flag, which
// the frame thread reads without socketMutex.
bool UDPOutput::EnablePacing() {
#ifndef PLATFORM_OSX
    if (pacingEnabled) {
        return true;
    }
    if (!pacingWanted || !anyEthernetHasFQ(outInterface)) {
        return false;
    }
    // 0 when the global rate is Disabled: destinations without an
    // override then stay unpaced while overridden ones still get capped
    pacingRate = pacingMbpsConfig > 0 ? (unsigned int)(pacingMbpsConfig * 1000000ULL / 8) : 0;
    // slowest positive rate in play, for the pre-sync drain-sleep math
    unsigned int drain = pacingRate;
    for (const auto& e : perDestPacingRate) {
        if (e.second != ~0U && (drain == 0 || e.second < drain)) {
            drain = e.second;
        }
    }
    pacingDrainRate = drain;
    pacingEnabled = true;
    if (pacingMbpsConfig > 0) {
        LogInfo(VB_CHANNELOUT, "UDP output pacing enabled at %d Mbps per destination (%d per-destination override(s))\n",
                pacingMbpsConfig, (int)perDestPacingRate.size());
    } else {
        LogInfo(VB_CHANNELOUT, "UDP output pacing enabled for %d per-destination override(s), global rate disabled\n",
                (int)perDestPacingRate.size());
    }
    return true;
#else
    return false;
#endif
}

int UDPOutput::Init(Json::Value config) {
    // a reload may have dropped the ArtNet output that last wanted the socket
    ResetArtNetSocketFailure();
    enabled = config["enabled"].asInt();
    hasArtNet = false;
    bool artNetSync = config.isMember("artNetSync") && config["artNetSync"].asInt() != 0;
    bool artNetPerDest = ArtNetSendSocketsSupported();
    artnetPortKeys.clear();
    for (int i = 0; i < config["universes"].size(); i++) {
        Json::Value s = config["universes"][i];
        int type = s["type"].asInt();
        if (!UniverseRangeFits(s, type)) {
            continue;
        }
        switch (type) {
        case 0:
        case 1:
            // E1.31 types
            outputs.push_back(new E131OutputData(s));
            break;
        case 2:
        case 3:
        case 9:
            // ArtNet types
            {
                ArtNetOutputData* an = new ArtNetOutputData(s);
                an->sendSync = artNetSync;
                an->perDestSocket = artNetPerDest;
                if (artNetPerDest && type == 3 && an->valid && an->active) {
                    artnetPortKeys.insert(an->anAddress.sin_addr.s_addr);
                }
                outputs.push_back(an);
            }
            hasArtNet = true;
            break;
        case 4:
        case 5:
            // DDP types
            outputs.push_back(new DDPOutputData(s));
            break;
        case 6:
        case 7:
            // KiNet types
            outputs.push_back(new KiNetOutputData(s));
            break;
        case 8:
            // Twinkly types
            outputs.push_back(new TwinklyOutputData(s));
            break;
        default:
            LogErr(VB_CHANNELOUT, "Unknown IP output type %d\n", type);
            break;
        }

        needsBroadcast |= (type == 0 || type == 2);
    }
    if (config.isMember("threaded")) {
        int style = config["threaded"].asInt();
        useThreadedOutput = style == 1 || style == 3;
        blockingOutput = style == 0 || style == 1;
    }
    if (config.isMember("interface")) {
        std::string configured = config["interface"].asString();
        if (configured.empty() || isValidInterfaceName(configured)) {
            outInterface = configured;
        } else {
            // Garbage never produced working output (address/sysfs lookups fail
            // on it) and reached a shell below -- fall through to auto-detect.
            LogErr(VB_CHANNELOUT, "UDPOutput: ignoring invalid interface '%s'\n", configured.c_str());
        }
    }

    std::set<std::string> myIps;
    // get all the addresses
    struct ifaddrs *interfaces, *tmp;
    getifaddrs(&interfaces);
    tmp = interfaces;
    // loop through all the interfaces and get the addresses
    char address[16];
    memset(address, 0, sizeof(address));
    std::string firstInterface = "";
    while (tmp) {
        if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET) {
            GetInterfaceAddress(tmp->ifa_name, address, NULL, NULL);
            myIps.emplace(address);
            if ((outInterface == "") && (strcmp(tmp->ifa_name, "lo"))) {
                if (firstInterface == "") {
                    firstInterface = tmp->ifa_name;
                }
                if (tmp->ifa_name[0] == 'e') {
                    outInterface = tmp->ifa_name;
                }
            }
        }
        tmp = tmp->ifa_next;
    }
    freeifaddrs(interfaces);
    if (outInterface == "") {
        outInterface = firstInterface;
    }
    if (outInterface == "") {
        outInterface = "eth0";
    }

    // Build the per-destination pacing overrides keyed by controller IP.  The
    // send socket is shared per destination IP, so when multiple outputs target
    // the same controller with different overrides we keep the most conservative
    // (lowest) cap; an explicit "unpaced" (0 Mbps) is stored as ~0U so any real
    // rate on the same IP wins over it.
    for (auto o : outputs) {
        if (o->pacingRateMbps < 0 || o->ipAddress.empty()) {
            continue;
        }
        bool valid = false;
        in_addr_t addr = UDPOutputData::toInetAddr(o->ipAddress, valid);
        if (!valid) {
            continue;
        }
        unsigned int rate = o->pacingRateMbps == 0 ? ~0U : (unsigned int)(o->pacingRateMbps * 1000000ULL / 8);
        auto it = perDestPacingRate.find(addr);
        if (it == perDestPacingRate.end() || rate < it->second) {
            perDestPacingRate[addr] = rate;
        }
    }

#ifndef PLATFORM_OSX
    // Kernel-level packet pacing.  Bursting a full frame at line rate overruns
    // switch buffers on the 1G->100M speed mismatch to most pixel controllers
    // and the drops are silent.  With the fq qdisc installed (fppinit does this
    // at boot), SO_MAX_PACING_RATE lets the kernel clock each destination's
    // packets out at a rate the far end can actually absorb.
    // pacing rate lives in the outputs config (hot-reloadable with the rest
    // of it); fall back to the old global setting for configs saved before
    // the UI moved, then to the 90Mbps default
    int pacingMbps = config.isMember("pacingRate") ? config["pacingRate"].asInt() : getSettingInt("UDPPacingRate", 90);
    // per-output overrides can request pacing even when the global rate is
    // Disabled (e.g. only a single ESP32 needs a cap); install fq and arm the
    // machinery if either the global rate or any override wants it
    bool anyPerDestPacing = false;
    for (const auto& e : perDestPacingRate) {
        if (e.second != ~0U) {
            anyPerDestPacing = true;
            break;
        }
    }
    pacingMbpsConfig = pacingMbps;
    pacingWanted = pacingMbps > 0 || anyPerDestPacing;
    // a reload re-reads the qdiscs, and warms the cache here on the main
    // thread rather than in the first frame
    clearFQCache();
    if (pacingWanted) {
        // fppinit only installs fq at boot, and only on interfaces that had an
        // address by then - on a DHCP player, usually none: the lease comes
        // seconds later.  So install it here where it is missing, and again
        // when a port gets its address later (the network callback below).
        // Every interface is checked on its own: one that already has fq (a
        // second, management port) says nothing about the one the
        // controllers are on, which would otherwise send unpaced with no sign
        // of it beyond a log line.  Only interfaces with an IPv4 address can
        // carry the routed UDP we pace - an address-less interface dedicated
        // to a raw layer-2 output (ColorLight) keeps its default qdisc.
        for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net/")) {
            InstallFQIfMissing(entry.path().filename());
        }
        if (!EnablePacing()) {
            LogInfo(VB_CHANNELOUT, "UDP output pacing requested but %s does not have the fq qdisc, using buffer drain pacing until a show port has it\n",
                    outInterface.c_str());
        }
    } else {
        LogInfo(VB_CHANNELOUT, "UDP output pacing disabled, using buffer drain pacing\n");
    }
#endif

    bool disableFakeBridges = getSettingInt("DisableFakeNetworkBridges");

    for (auto o : outputs) {
        if (o->IsPingable() && o->active) {
            if (!disableFakeBridges) {
                std::string host = o->ipAddress;
                if (myIps.find(host) != myIps.end()) {
                    // trying to send UDP data to myself, that's bad.  Disable
                    std::string msg = "UDP Output set to send data to myself.  Disabling ";
                    msg += host.c_str();
                    LogWarn(VB_CHANNELOUT, msg);
                    AddOutputConfigWarning(6, msg);
                    o->active = false;
                }
            }
        }
    }

    std::function<void(NetworkMonitor::NetEventType, int, const std::string&)> f = [this](NetworkMonitor::NetEventType i, int up, const std::string& s) {
        std::string interface = outInterface;
        if (i == NetworkMonitor::NetEventType::NEW_ADDR && up && pacingWanted) {
            // a port that got its address after fppd started (a DHCP lease
            // later than fppd, a cable plugged in) never had fq put on it
            InstallFQIfMissing(s);
            if (!pacingEnabled) {
                EnablePacing();
            }
        }
        if ((i == NetworkMonitor::NetEventType::NEW_ADDR && up) || i == NetworkMonitor::NetEventType::DEL_ADDR) {
            // any address change can move routes; re-evaluate the pacing
            // decision for every unicast destination.  This covers both
            // directions: a destination that couldn't be paced yet (route
            // resolved via wifi while ethernet waited on DHCP) and a paced
            // destination whose route failed over to a non-fq interface,
            // which must be un-paced or it sends unpaced line-rate bursts
            // with the large buffer and no drain waits.  Stagger the
            // re-checks across frames so one network event doesn't trigger
            // a route-lookup storm in a single frame.
            std::unique_lock<std::mutex> lk(socketMutex);
            int stagger = 0;
            for (auto& si : messages.sendSockets) {
                if (si.second) {
                    // try_lock: blocking here (while holding socketMutex) on a
                    // straggler worker would transitively stall the frame thread
                    std::unique_lock<std::mutex> lg(si.second->sendLock, std::try_to_lock);
                    if (lg.owns_lock()) {
                        si.second->pacedChecked = false;
                        si.second->pacedCheckCountdown = stagger++ % 16;
                    }
                }
            }
        }
        if (s == interface && i == NetworkMonitor::NetEventType::NEW_ADDR && up) {
            if (!interfaceUp) {
                LogInfo(VB_CHANNELOUT, "UDP Interface %s now up\n", s.c_str());
                PingControllers(false);
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                // the frame thread kept creating sockets while the address was
                // missing, bound to (and multicasting out of) loopback or the
                // old address; drop them so they are rebuilt on the new one
                interfaceUp = InitNetwork(true);
                if (interfaceUp && hasArtNet) {
                    CreateArtNetSocket(localAddress.sin_addr.s_addr, true);
                }
            }
        } else if (s == interface && i == NetworkMonitor::NetEventType::DEL_ADDR) {
            // The interface can still have an address: a DHCP lease that
            // replaces a fallback address arrives before the old one goes, and
            // its NEW_ADDR was ignored because the interface was up.  Re-read
            // the address, as NEW_ADDR does, or the sockets are rebuilt bound
            // to (and multicasting out of) the address just deleted.
            interfaceUp = InitNetwork(true);
            if (interfaceUp) {
                LogInfo(VB_CHANNELOUT, "UDP Interface %s address changed\n", s.c_str());
                if (hasArtNet) {
                    CreateArtNetSocket(localAddress.sin_addr.s_addr, true);
                }
            } else {
                LogInfo(VB_CHANNELOUT, "UDP Interface %s now down\n", s.c_str());
            }
            PingControllers(false);
        }
    };
    networkCallbackId = NetworkMonitor::INSTANCE.registerCallback(f);

    // An interface with no address yet (DHCP still waiting, cable out) is
    // down: the NEW_ADDR event for it then rebuilds the sockets on the real
    // address instead of being ignored.
    interfaceUp = InitNetwork();
    {
        std::lock_guard<std::mutex> l(pingHostsLock);
        for (auto o : outputs) {
            addPingTarget(o);
        }
        failedCount = (int)pingHosts.size();
    }
    // need to do three pings to detect down hosts
    PingControllers(false);
    int sleepCount = 0;
    while (failedCount > 0 && sleepCount < (UDP_PING_TIMEOUT + 10)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ++sleepCount;
    }
    PingControllers(true);
    sleepCount = 0;
    while (failedCount > 0 && sleepCount < (UDP_PING_TIMEOUT * 2)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CurlManager::INSTANCE.processCurls();
        ++sleepCount;
    }
    PingControllers(true);
    sleepCount = 0;
    while (failedCount > 0 && sleepCount < (UDP_PING_TIMEOUT * 2)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CurlManager::INSTANCE.processCurls();
        ++sleepCount;
    }
    if (hasArtNet && interfaceUp) {
        // we have artnet packets so we'll need to get the special artnet socket created,
        // but we want to make sure it's on the given interface.  Without an
        // address yet this waits for NEW_ADDR; binding it now would pin the
        // shared ArtNet socket to loopback for good, and if ArtNet sends
        // first it creates its own socket on INADDR_ANY.
        CreateArtNetSocket(localAddress.sin_addr.s_addr, true);
    }
    {
        // From here an attached output's controller is pinged as it attaches;
        // left in the list above, the ones attached below were never pinged.
        std::lock_guard<std::mutex> l(pingHostsLock);
        pingsStarted = true;
    }
    {
        // outputs registered by other plugins before this instance existed,
        // or kept across a co-universes reload that replaced the previous one
        std::lock_guard<std::mutex> lk(externalLock);
        for (auto& [owner, create] : externalFactories) {
            attachExternalOutput(owner, createExternalOutput(owner, create));
        }
    }
    return ChannelOutput::Init(config);
}
int UDPOutput::Close() {
    NetworkMonitor::INSTANCE.removeCallback(networkCallbackId);
    messages.clearMessages();
    messages.clearSockets();
    StopPinging();
    if (dropWarningActive) {
        // the replacement instance starts with dropWarningActive false and
        // would never remove this one
        WarningHolder::RemoveWarning(LOCAL_DROP_WARNING_ID, LOCAL_DROP_WARNING);
        dropWarningActive = false;
    }
    if (!interfaceWarning.empty()) {
        // the replacement raises its own if the interface still has no address
        WarningHolder::RemoveWarning(22, interfaceWarning);
        interfaceWarning.clear();
    }
    return ChannelOutput::Close();
}

// The shared Art-Net socket carries broadcast Art-Net and, where a socket per
// controller can't be had (macOS, a kernel without reuseport steering - see
// CreateArtNetSendSocket), unicast from the ArtNet port for every such
// controller, which the outputs queue one controller after another.  Sent in that order, the first controller had its frame a
// whole send's time (tens of ms for a large show) before the last one, so a
// display spread over several controllers tore; the last ones were also the
// ones a frame that overran its send budget cut off; and each controller got
// its universes as one line-rate burst.  Taking one packet from each
// destination in turn spreads all of that evenly: every controller's frame
// finishes at about the same time and arrives at a fraction of the line rate.
// A destination's own packets keep their order.  Called under socketMutex.
static void InterleaveByDestination(std::vector<struct mmsghdr>& msgs) {
    if (msgs.size() < 2) {
        return;
    }
    static std::vector<std::pair<in_addr_t, std::vector<uint32_t>>> groups;
    static std::vector<struct mmsghdr> scratch;
    size_t used = 0;
    for (uint32_t i = 0; i < msgs.size(); i++) {
        in_addr_t dest = msgs[i].msg_hdr.msg_name ? ((struct sockaddr_in*)msgs[i].msg_hdr.msg_name)->sin_addr.s_addr : 0;
        size_t g = 0;
        // a handful of controllers, and runs of one controller's universes:
        // check the last group first, then scan
        if (used && groups[used - 1].first == dest) {
            g = used - 1;
        } else {
            while (g < used && groups[g].first != dest) {
                g++;
            }
            if (g == used) {
                if (used == groups.size()) {
                    groups.emplace_back();
                }
                groups[used].first = dest;
                groups[used].second.clear();
                used++;
            }
        }
        groups[g].second.push_back(i);
    }
    if (used < 2) {
        return;
    }
    scratch.clear();
    scratch.reserve(msgs.size());
    for (size_t round = 0; scratch.size() < msgs.size(); round++) {
        for (size_t g = 0; g < used; g++) {
            if (round < groups[g].second.size()) {
                scratch.push_back(msgs[groups[g].second[round]]);
            }
        }
    }
    msgs.swap(scratch);
}

void UDPOutput::PrepData(unsigned char* channelData) {
    if (enabled) {
        std::unique_lock<std::mutex> lk(socketMutex);
        messages.clearMessages();
        // A destination that couldn't keep up still has a work item from an
        // earlier frame, queued or being sent, whose iovecs point at its
        // outputs' packet buffers (headers, sequence numbers, the dedup copy).
        // Preparing those outputs again rewrote the buffers while a worker
        // read them, so packets went out half one frame, half the next. Leave
        // them as they are this frame: the destination is behind anyway, and
        // its pending item still goes out.
        std::set<unsigned int> busy;
        if (useThreadedOutput) {
            std::lock_guard<std::mutex> wl(workMutex);
            for (auto& w : workQueue) {
                busy.insert(w.id);
            }
            busy.insert(sendingKeys.begin(), sendingKeys.end());
        }
        skippedOutputs.clear();
        for (auto a : outputs) {
            if (a->valid.load(std::memory_order_relaxed) && a->active) {
                if (!busy.empty()) {
                    auto k = outputKeys.find(a);
                    if (k != outputKeys.end() &&
                        std::any_of(k->second.begin(), k->second.end(),
                                    [&busy](unsigned int key) { return busy.count(key) != 0; })) {
                        skippedOutputs.insert(a);
                        continue;
                    }
                }
                if (outputRunning && !a->started) {
                    // StartingOutput() only starts the outputs that were
                    // reachable then; one whose controller answers later (a
                    // Twinkly powered on after the show started) is started
                    // here, or it would get frames without ever having
                    // authenticated
                    a->started = true;
                    a->StartingOutput();
                }
                std::vector<unsigned int>& keys = outputKeys[a];
                keys.clear();
                messages.recordKeys = &keys;
                a->PrepareData(channelData, messages);
                messages.recordKeys = nullptr;
            }
        }
        auto shared = messages.messages.find(ARTNET_MESSAGES_KEY);
        if (shared != messages.messages.end()) {
            InterleaveByDestination(shared->second);
        }
        // add any sync packets or whatever that are needed
        for (auto a : outputs) {
            if (a->valid.load(std::memory_order_relaxed) && a->active && !skippedOutputs.count(a)) {
                a->PostPrepareData(channelData, messages);
            }
        }
    }
}
void UDPOutput::GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) {
    if (enabled) {
        for (auto a : outputs) {
            if (a->active) {
                int mi, mx;
                a->GetRequiredChannelRange(mi, mx);
                // max is one past the last channel here and inclusive in
                // addRange(): handed on as it was, an output ending on the
                // last channel of the buffer failed the loader's range check
                // and took every UDP output down with it
                addRange(mi, mx - 1);
            }
        }
    }
}

void UDPOutput::addOutput(UDPOutputData* out) {
    // the output thread walks the list in PrepData under socketMutex
    std::lock_guard<std::mutex> lk(socketMutex);
    outputs.push_back(out);
}

void UDPOutput::StopPinging() {
    std::lock_guard<std::mutex> lk(pingHostsLock);
    if (pingsStopped) {
        return;
    }
    pingsStopped = true;
    for (auto& h : pingHosts) {
        PingManager::INSTANCE.removePeriodicPing(h.first);
        // the replacement output raises it again if the controller is still
        // down; one removed from the config would otherwise keep its
        // "unreachable" banner until fppd restarted
        std::unique_lock<std::mutex> l(h.second->lock);
        if (!h.second->valid) {
            WarningHolder::RemoveWarning(27, h.second->warning);
        }
    }
}

// An external output whose config can't be read (a GenericUDP output with a
// list for its port) throws from its constructor.  That failed this whole
// output, every E1.31/DDP universe with it, at each rebuild; skip just that one.
UDPOutputData* UDPOutput::createExternalOutput(const void* owner, const std::function<UDPOutputData*()>& create) {
    OutputConfigWarningScope warningScope(externalWarningSource(owner));
    try {
        return create();
    } catch (const std::exception& e) {
        std::string warning = std::string("Could not create a network output from its config (") + e.what() + "). Output disabled.";
        LogErr(VB_CHANNELOUT, "%s\n", warning.c_str());
        AddOutputConfigWarning(26, warning);
        return nullptr;
    }
}

void UDPOutput::attachExternalOutput(const void* owner, UDPOutputData* d) {
    if (d == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lk(socketMutex);
        outputs.push_back(d);
        externalOutputs[owner] = d;
    }
    // Under pingHostsLock to the end, as in PingControllers().
    std::lock_guard<std::mutex> lk(pingHostsLock);
    if (!pingsStarted || pingsStopped) {
        // Init() pings what is attached before it starts the pings
        return;
    }
    if (std::shared_ptr<PingHost> host = addPingTarget(d)) {
        ++failedCount;
        PingManager::INSTANCE.addPeriodicPing(host->address, UDP_PING_TIMEOUT, 15000, [this, host](int ms) {
            OnPingResult(host, ms);
        });
    }
}

std::shared_ptr<UDPOutput::PingHost> UDPOutput::addPingTarget(UDPOutputData* o) {
    if (!o->IsPingable() || !o->Monitor() || !o->active) {
        return nullptr;
    }
    std::shared_ptr<PingHost>& host = pingHosts[o->ipAddress];
    bool created = !host;
    if (created) {
        host = std::make_shared<PingHost>();
        host->address = o->ipAddress;
        host->warning = createWarning(o->ipAddress, o->GetOutputTypeString(), o->description);
    }
    std::unique_lock<std::mutex> l(host->lock);
    host->outputs.push_back(o);
    if (!host->valid) {
        // one joining a controller already found down starts out of the frame too
        o->valid = false;
    }
    return created ? host : nullptr;
}

void UDPOutput::removePingTarget(UDPOutputData* o) {
    auto it = pingHosts.find(o->ipAddress);
    if (it == pingHosts.end()) {
        return;
    }
    std::shared_ptr<PingHost> host = it->second;
    {
        std::unique_lock<std::mutex> l(host->lock);
        auto& outs = host->outputs;
        outs.erase(std::remove(outs.begin(), outs.end(), o), outs.end());
        if (!outs.empty()) {
            return;
        }
    }
    // Nothing sends there any more.  Not under host->lock: this waits out a
    // running ping callback, which takes it.
    pingHosts.erase(it);
    if (!pingsStopped) {
        PingManager::INSTANCE.removePeriodicPing(host->address);
    }
    std::unique_lock<std::mutex> l(host->lock);
    if (!host->valid) {
        WarningHolder::RemoveWarning(27, host->warning);
    }
}

void UDPOutput::RegisterExternalOutput(const void* owner, std::function<UDPOutputData*()> create) {
    std::lock_guard<std::mutex> lk(externalLock);
    externalFactories[owner] = create;
    if (INSTANCE) {
        INSTANCE->attachExternalOutput(owner, createExternalOutput(owner, create));
    }
}

void UDPOutput::UnregisterExternalOutput(const void* owner) {
    std::lock_guard<std::mutex> lk(externalLock);
    externalFactories.erase(owner);
    RemoveOutputConfigWarnings(externalWarningSource(owner));
    if (INSTANCE) {
        std::lock_guard<std::mutex> slk(INSTANCE->socketMutex);
        auto it = INSTANCE->externalOutputs.find(owner);
        if (it != INSTANCE->externalOutputs.end()) {
            // Retired, not deleted: a queued or running send may still point
            // into its packet buffers.  It stays in outputs, inactive, so
            // PrepData skips it and the destructor frees it once the workers
            // have exited.
            it->second->active = false;
            {
                std::lock_guard<std::mutex> plk(INSTANCE->pingHostsLock);
                INSTANCE->removePingTarget(it->second);
            }
            INSTANCE->externalOutputs.erase(it);
        }
    }
}

static void flushBuffers(int socket, int msgs, int total) {
#ifndef PLATFORM_OSX
    int bytes_in_buffer = 0;
    if (ioctl(socket, SIOCOUTQ, &bytes_in_buffer) == 0) {
        // Check bytes_in_buffer, if its too high, wait for it to drain
        int cnt = 0;
        int start = bytes_in_buffer;
        while (bytes_in_buffer > 1024 && cnt < 50) {
            cnt++;
            std::this_thread::sleep_for(std::chrono::microseconds(1));
            ioctl(socket, SIOCOUTQ, &bytes_in_buffer);
        }
        // if (cnt > 0) {
        //     printf("Flush: Socket %d had to wait %d  (%d->%d)      (%d/%d)...\n", socket, cnt, start, bytes_in_buffer, msgs, total);
        // }
    }
#endif
}

constexpr int MSGS_PER_SENDMMSG = 8;
// kernel-paced sockets take the whole frame in one call (kernel caps a single
// sendmmsg at UIO_MAXIOV=1024 anyway)
constexpr int PACED_MSGS_PER_SENDMMSG = 1024;
int UDPOutput::SendMessages(unsigned int socketKey, SendSocketInfo* socketInfo, std::vector<struct mmsghdr>& sendmsgs) {
    errno = 0;
    struct mmsghdr* msgs = &sendmsgs[0];
    int msgCount = sendmsgs.size();
    if (msgCount == 0) {
        return 0;
    }

    int newSockKey = socketKey;
    // Serialize against a straggler worker from a previous frame still sending
    // to this destination; SendMessages mutates curSocket/sockets.  Blocking
    // (rather than try_lock) is intentional and safe for the frame thread:
    // workers exclusively own the early-message keys, and the frame thread
    // only calls SendMessages for late/sync keys (threaded mode) or when no
    // workers exist at all (non-threaded mode), so it can never block on a
    // straggler here.
    std::lock_guard<std::mutex> sendGuard(socketInfo->sendLock);
    if (socketInfo->sockets.empty()) {
        return 0;
    }
    if (socketInfo->curSocket < 0 || socketInfo->curSocket >= socketInfo->sockets.size()) {
        socketInfo->curSocket = 0;
    }
    int sendSocket = socketInfo->sockets[socketInfo->curSocket];
    errno = 0;
    // uint64_t st = GetTimeMicros();

    // when the kernel is pacing this socket (fq + SO_MAX_PACING_RATE) the
    // socket buffer is sized for the whole frame; hand everything over at once
    // and skip the drain waits, the qdisc clocks packets out at the target rate
    const bool paced = socketInfo->paced;
    const int maxBatch = paced ? PACED_MSGS_PER_SENDMMSG : MSGS_PER_SENDMMSG;

    int outputCount = 0;
    if (blockingOutput && !paced) {
        // Blocking mode only applies to unpaced sockets.  For paced sockets
        // the kernel throttling that blocking mode approximates is done
        // properly by the fq qdisc, and the per-packet 1ms SO_SNDTIMEO would
        // abort a frame that legitimately sits in the paced buffer; they
        // always use the batched path below.
        int errorCount = 0;
        for (int x = 0; x < msgCount; x++) {
            flushBuffers(sendSocket, x, msgCount);
            ssize_t s = sendmsg(sendSocket, &msgs[x].msg_hdr, 0);
            if (s != -1) {
                errorCount = 0;
                ++outputCount;
            } else if (errorCount) {
                return outputCount;
            } else {
                // didn't send, we'll yield once and re-send
                --x;
                ++errorCount;
                std::this_thread::yield();
            }
        }
    } else {
        int oc = sendmmsg(sendSocket, msgs, std::min(msgCount, maxBatch), MSG_DONTWAIT);
        if (oc > 0) {
            outputCount += oc;
        }
        if (outputCount != msgCount) {
#ifndef PLATFORM_OSX
            if (!paced) {
                flushBuffers(sendSocket, outputCount, msgCount);
            }
#else
            // On OSX we have no good way to check the socket buffer, so just
            // sleep a bit to allow the stack to flush
            std::this_thread::sleep_for(std::chrono::microseconds(100));
#endif
            int outMsgCnt = msgCount - outputCount;
            oc = sendmmsg(sendSocket, &msgs[outputCount], std::min(outMsgCnt, maxBatch), MSG_DONTWAIT);
            while (oc > 0) {
                outputCount += oc;
#ifndef PLATFORM_OSX
                if (!paced) {
                    flushBuffers(sendSocket, outputCount, msgCount);
                }
#else
                std::this_thread::sleep_for(std::chrono::microseconds(100));
#endif
                outMsgCnt = msgCount - outputCount;
                oc = sendmmsg(sendSocket, &msgs[outputCount], std::min(outMsgCnt, maxBatch), MSG_DONTWAIT);
            }
        }
    }
    // uint64_t ed = GetTimeMicros();
    // uint64_t tm = ed - st;
    // printf("MSG: %d/%d    %d     \n", outputCount, msgCount, (int)tm);

    int errCount = 0;
    auto retryStart = std::chrono::steady_clock::now();
    while (outputCount != msgCount) {
        // Absolute wall-clock bound in addition to the consecutive-failure
        // count: a destination that needs more data than the pacing rate
        // allows keeps making slow progress (resetting errCount), and without
        // this cap the worker would hold sendLock across whole frames as a
        // permanent straggler.
        if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - retryStart).count() > 100) {
            if (ShouldLogSendError(socketInfo, SEND_ERR_BUDGET))
                LogErr(VB_CHANNELOUT, "sendmmsg() send to %s exceeded time budget, dropping remainder of frame (output count: %d/%d)\n",
                       HexToIP(socketKey).c_str(), outputCount, msgCount);
            return outputCount;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (paced) {
                // the qdisc is intentionally holding packets; wait for the
                // buffer to drain at the pacing rate rather than spreading the
                // overflow across additional sockets, which would multiply the
                // per-controller rate cap and defeat the pacing
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            } else if (socketInfo->preventClose) {
                // a shared socket pinned with ForceSocket (the ArtNet socket,
                // bound to port 6454 with SO_BROADCAST): an extra socket made
                // here would have neither, so broadcast ArtNet and ArtNet sync
                // would fail on it for good, and it would never be closed.
                // Wait for room on the one socket instead.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else if (socketKey != BROADCAST_MESSAGES_KEY) {
                ++socketInfo->curSocket;
                if (socketInfo->curSocket == socketInfo->sockets.size()) {
                    // the extra socket must keep the multicast setup or the
                    // packets will egress the default route instead of the
                    // show network
                    int s = socketInfo->sockets.size() < 5 ? createSocketFor(socketKey) : -1;
                    if (s != -1) {
                        socketInfo->sockets.push_back(s);
                    } else {
                        socketInfo->curSocket = 0;
                    }
                }
                sendSocket = socketInfo->sockets[socketInfo->curSocket];
            } else {
                return outputCount;
            }
        }
        ++errCount;
        if (errCount >= 10) {
            if (ShouldLogSendError(socketInfo, SEND_ERR_EAGAIN))
                LogErr(VB_CHANNELOUT, "sendmmsg() failed for UDP output (IP: %s   Socket: %d   output count: %d/%d) with error: %d   %s\n",
                       HexToIP(socketKey).c_str(), sendSocket,
                       outputCount, msgCount,
                       errno,
                       FPPstrerror(errno));
            return outputCount;
        }
        errno = 0;
        int oc = sendmmsg(sendSocket, &msgs[outputCount], msgCount - outputCount, MSG_DONTWAIT);
        while (oc > 0) {
            // making progress: only consecutive attempts that get nothing
            // out count towards giving up.  A frame bigger than the socket
            // buffer fills it many times over - the steady state for a paced
            // socket, and for an unpaced one whenever the link is slower than
            // the burst - and counting each refill as a failure dropped the
            // tail of every frame: the same universes, frame after frame.
            // The 100ms budget above still bounds how long a worker spends on
            // one destination; a destination that can't keep up then loses
            // whole frames (it is skipped while busy) rather than always the
            // same end of each.
            errCount = 0;
            outputCount += oc;
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            oc = sendmmsg(sendSocket, &msgs[outputCount], msgCount - outputCount, MSG_DONTWAIT);
        }
    }
    return outputCount;
}

static void DoWorkThread(UDPOutput* output) {
    SetThreadName("FPP-UDPWork");
    // Keep the send threads from being delayed by other load (video decode,
    // php, etc.).  A delayed frame bunches with the next one and doubles the
    // burst hitting the switch.  Priority sits below the output thread (10)
    // so the frame loop always preempts stragglers; worker count can grow to
    // the destination fan-out and these all park on workSignal when idle.
    SetThreadRealtimePriority(5);
    output->BackgroundOutputWork();
}

void UDPOutput::BackgroundOutputWork() {
    std::chrono::high_resolution_clock clock;
    while (runWorkThreads) {
        std::unique_lock<std::mutex> lock(workMutex);
        workSignal.wait(lock, [this]() { return !runWorkThreads || !workQueue.empty(); });
        if (!workQueue.empty()) {
            WorkItem i = std::move(workQueue.front());
            workQueue.pop_front();
            sendingKeys.insert(i.id);
            lock.unlock();

            auto t1 = clock.now();
            int outputCount = SendMessages(i.id, i.socketInfo.get(), i.msgs);
            auto t2 = clock.now();

            long diff = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
            if (outputCount != i.msgs.size())
                i.socketInfo->framesBehind.fetch_add(1, std::memory_order_relaxed);
            if ((outputCount != i.msgs.size()) || (diff > 100)) {
                i.socketInfo->errCount++;

                // failed to send all messages or it took more than 100ms to send them
                if (ShouldLogSendError(i.socketInfo.get(), SEND_ERR_FRAME))
                    LogErr(VB_CHANNELOUT, "%s() failed for UDP output (IP: %s   output count: %d/%d   time: %u ms    errCount: %d) with error: %d   %s\n",
                           blockingOutput ? "sendmsg" : "sendmmsg", HexToIP(i.id).c_str(),
                           outputCount, i.msgs.size(), diff, i.socketInfo->errCount.load(),
                           errno,
                           FPPstrerror(errno));
            } else {
                i.socketInfo->clearErrors();
            }

            // only count work for the current frame; if SendData timed out and
            // moved on, this completion must not skew the next frame's count.
            // The check and increment must be one unit under workMutex or a
            // generation bump between them counts old work toward the new frame.
            {
                std::unique_lock<std::mutex> countLock(workMutex);
                sendingKeys.erase(sendingKeys.find(i.id));
                if (i.generation == workGeneration) {
                    doneWorkCount++;
                }
            }
        }
    }
}

int UDPOutput::SendData(unsigned char* channelData) {
    std::unique_lock<std::mutex> lk(socketMutex);
    if (!enabled || messages.messages.empty()) {
        return 0;
    }
    std::set<unsigned int> skippedKeys;
    for (auto a : outputs) {
        // A skipped output prepared nothing, so it has nothing to commit.
        if (!skippedOutputs.count(a)) {
            a->savedFrameSent = true;
            a->FrameSent();
        } else {
            auto k = outputKeys.find(a);
            if (k != outputKeys.end()) {
                skippedKeys.insert(k->second.begin(), k->second.end());
            }
        }
    }
    // A destination PrepData() left alone because it was still busy misses
    // this frame.  It has no messages, so the loop below counts nothing for
    // it: count the frame as late here, or a controller that keeps up with
    // only every other frame (each send slower than a frame, but inside the
    // send budget, so never short) never raises the pacing-budget banner.
    for (unsigned int key : skippedKeys) {
        auto m = messages.messages.find(key);
        auto si = messages.sendSockets.find(key);
        if ((m == messages.messages.end() || m->second.empty()) && si != messages.sendSockets.end() && si->second) {
            si->second->bytesQueued.fetch_add(si->second->lastFrameBytes, std::memory_order_relaxed);
            si->second->framesQueued.fetch_add(1, std::memory_order_relaxed);
            si->second->framesBehind.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (++statCheckCounter >= 1500) {
        // roughly once a minute at typical frame rates; run off-thread so the
        // tc fork in the qdisc check can't hiccup the frame
        statCheckCounter = 0;
        if (!statCheckRunning.exchange(true)) {
            // the socket map is only safe to walk under socketMutex, held here
            std::vector<PacingBudgetDest> dests;
            for (auto& si : messages.sendSockets) {
                if (si.second && si.first > ARTNET_MESSAGES_KEY && si.first < LATE_MESSAGES_START)
                    dests.push_back({ si.first, HexToIP(si.first), si.second });
            }
            // the previous check is done (statCheckRunning was false), so this
            // only reaps its thread
            if (statCheckThread.joinable()) {
                statCheckThread.join();
            }
            // a copy: the list itself can grow under socketMutex while the
            // stats thread runs; the entries live as long as this instance
            statCheckThread = std::thread([this, dests = std::move(dests), outs = outputs]() {
#ifndef PLATFORM_OSX
                // A new thread inherits its creator's scheduling policy: here the
                // output thread's SCHED_FIFO, which the tc children would inherit in
                // turn.  This is only a diagnostic, so run it at normal priority.
                struct sched_param param = {};
                pthread_setschedparam(pthread_self(), SCHED_OTHER, &param);
#endif
                SetThreadName("FPP-UDPStats");
                try {
                    CheckLocalDrops();
                    CheckPacingBudget(dests, outs);
                } catch (...) {
                    // an escaped exception on a thread would call
                    // std::terminate and take down the show over a diagnostic
                }
                statCheckRunning = false;
            });
        }
    }
    std::chrono::high_resolution_clock clock;
    if (useThreadedOutput) {
        unsigned int generation;
        {
            // start a new generation so late completions of the previous
            // frame's work don't count toward this frame.
            std::unique_lock<std::mutex> lock(workMutex);
            generation = ++workGeneration;
            doneWorkCount = 0;
        }
        int total = 0;
        auto t1 = clock.now();
        for (auto& msgs : messages.messages) {
            if (!msgs.second.empty() && msgs.first < LATE_MESSAGES_START) {
                std::shared_ptr<SendSocketInfo> socketInfo = findOrCreateSocket(msgs.first);
                std::unique_lock<std::mutex> lock(workMutex);
                // A destination that still has an unstarted item from an
                // earlier frame is behind: SendMessages() serializes on its
                // sendLock, so another item would only queue up behind it, and
                // every queued item gets a worker thread below.  A destination
                // that can't keep up (more data than its pacing rate allows)
                // grew one item and one blocked thread per frame until thread
                // creation failed and std::terminate took fppd down.  Fold this
                // frame into the pending item instead.  Nothing is lost: the
                // iovecs point at the live packet buffers, so the pending item
                // sends this frame's data when it runs, and the union keeps any
                // message the dedup logic left out of this frame but not that one.
                auto pending = std::find_if(workQueue.begin(), workQueue.end(),
                                            [&](const WorkItem& w) { return w.id == msgs.first; });
                socketInfo->lastFrameBytes = MessageBytes(msgs.second);
                socketInfo->bytesQueued.fetch_add(socketInfo->lastFrameBytes, std::memory_order_relaxed);
                socketInfo->framesQueued.fetch_add(1, std::memory_order_relaxed);
                if (pending != workQueue.end()) {
                    socketInfo->framesBehind.fetch_add(1, std::memory_order_relaxed);
                    std::set<std::pair<const void*, const void*>> have;
                    for (auto& m : pending->msgs)
                        have.emplace(m.msg_hdr.msg_iov, m.msg_hdr.msg_name);
                    for (auto& m : msgs.second) {
                        if (!have.count({ m.msg_hdr.msg_iov, m.msg_hdr.msg_name }))
                            pending->msgs.push_back(m);
                    }
                    pending->generation = generation;
                } else {
                    workQueue.emplace_back(msgs.first, socketInfo, msgs.second, generation);
                }
                lock.unlock();
                workSignal.notify_one();
                ++total;
            }
        }
        std::unique_lock<std::mutex> lock(workMutex);
        while (workThreads.size() < workQueue.size()) {
            workThreads.emplace_back(DoWorkThread, this);
        }
        if (workQueue.size()) {
            workSignal.notify_all();
        }
        lock.unlock();
        auto t2 = clock.now();
        while (doneWorkCount != total && std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count() < 50) {
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            t2 = clock.now();
        }
        if (doneWorkCount == total) {
#ifndef PLATFORM_OSX
            // now make sure the buffers are drained for the early packets so that they are
            // fully received before we send the late packets (sync or broadcast).
            // Only worth the wait if there actually are late packets this frame.
            bool haveLate = false;
            for (auto& msgs : messages.messages) {
                if (!msgs.second.empty() && msgs.first >= LATE_MESSAGES_START) {
                    haveLate = true;
                    break;
                }
            }
            if (haveLate) {
                // Collect every early-message socket that may still have data
                // queued, then wait on them together: the drains overlap in
                // wall-clock, so the bound is one drain, not one per destination.
                std::vector<int> drainFds;
                bool anyPaced = false;
                for (auto& msgs : messages.messages) {
                    if (!msgs.second.empty() && msgs.first < LATE_MESSAGES_START) {
                        std::shared_ptr<SendSocketInfo> socketInfo = findOrCreateSocket(msgs.first);
                        // try_lock: a straggler worker still sending here means
                        // sync ordering is already lost for this destination;
                        // don't stall the frame thread waiting for it
                        std::unique_lock<std::mutex> lg(socketInfo->sendLock, std::try_to_lock);
                        if (lg.owns_lock() && !socketInfo->sockets.empty()) {
                            drainFds.push_back(socketInfo->sockets[socketInfo->curSocket]);
                            anyPaced |= socketInfo->paced;
                        }
                    }
                }
                // Paced packets sit in the fq qdisc for several ms; sleep
                // proportionally to the deepest queue instead of busy-polling.
                // The bound must cover a full send buffer draining at the
                // pacing rate (~34ms for 384KB at 90Mbps) or the sync packet
                // can beat the tail of the data it synchronizes.
                int totalBudget = anyPaced ? 35000 : 5000;
                int waited = 0;
                while (waited < totalBudget) {
                    int maxBytes = 0;
                    for (int fd : drainFds) {
                        int b = 0;
                        if (ioctl(fd, SIOCOUTQ, &b) == 0 && b > maxBytes) {
                            maxBytes = b;
                        }
                    }
                    if (maxBytes <= 1024) {
                        break;
                    }
                    int us = 100;
                    if (anyPaced && pacingDrainRate > 0) {
                        us = std::clamp((int)(((uint64_t)maxBytes * 8000000ULL) / pacingDrainRate), 100, 2000);
                    }
                    us = std::min(us, totalBudget - waited);
                    std::this_thread::sleep_for(std::chrono::microseconds(us));
                    waited += us;
                }
            }
#endif
            // now output the LATE/Broadcast packets (likely sync packets)
            for (auto& msgs : messages.messages) {
                if (!msgs.second.empty()) {
                    std::shared_ptr<SendSocketInfo> socketInfo = findOrCreateSocket(msgs.first);
                    if (msgs.first >= LATE_MESSAGES_START) {
                        t1 = clock.now();
                        int outputCount = SendMessages(msgs.first, socketInfo.get(), msgs.second);
                        t2 = clock.now();
                        long diff = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
                        if ((outputCount != msgs.second.size()) || (diff > 100)) {
                            socketInfo->errCount++;

                            // failed to send all messages or it took more than 100ms to send them
                            if (ShouldLogSendError(socketInfo.get(), SEND_ERR_FRAME))
                                LogErr(VB_CHANNELOUT, "sendmmsg() failed for UDP output (IP: %s   output count: %d/%d   time: %u ms    errCount: %d) with error: %d   %s\n",
                                       HexToIP(msgs.first).c_str(),
                                       outputCount, msgs.second.size(), diff, socketInfo->errCount.load(),
                                       errno,
                                       FPPstrerror(errno));
                        } else {
                            socketInfo->clearErrors();
                        }
                    }
                    if (socketInfo->errCount.load(std::memory_order_relaxed) >= 3) {
                        // we'll ping the controllers and rebuild the valid message list, this could take time
                        PingControllers(false);
                        socketInfo->clearErrors();
                    }
                }
            }
        }
        return 1;
    }
    for (auto& msgs : messages.messages) {
        if (!msgs.second.empty()) {
            std::shared_ptr<SendSocketInfo> socketInfo = findOrCreateSocket(msgs.first);
            auto t1 = clock.now();
            int outputCount = SendMessages(msgs.first, socketInfo.get(), msgs.second);
            auto t2 = clock.now();
            long diff = std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count();
            socketInfo->bytesQueued.fetch_add(MessageBytes(msgs.second), std::memory_order_relaxed);
            socketInfo->framesQueued.fetch_add(1, std::memory_order_relaxed);
            if (outputCount != msgs.second.size())
                socketInfo->framesBehind.fetch_add(1, std::memory_order_relaxed);
            if ((outputCount != msgs.second.size()) || (diff > 100)) {
                socketInfo->errCount++;

                // failed to send all messages or it took more than 100ms to send them
                if (ShouldLogSendError(socketInfo.get(), SEND_ERR_FRAME))
                    LogErr(VB_CHANNELOUT, "sendmmsg() failed for UDP output (IP: %s   output count: %d/%d   time: %u ms    errCount: %d) with error: %d   %s\n",
                           HexToIP(msgs.first).c_str(),
                           outputCount, msgs.second.size(), diff, socketInfo->errCount.load(),
                           errno,
                           FPPstrerror(errno));

                if (socketInfo->errCount.load(std::memory_order_relaxed) >= 3) {
                    // we'll ping the controllers and rebuild the valid message list, this could take time
                    PingControllers(false);
                    socketInfo->clearErrors();
                }
            } else {
                socketInfo->clearErrors();
            }
        }
    }
    return 1;
}

// Not 57: that id belongs to the plugin-reinstall warning (Plugins.cpp), and
// sharing it gave this banner that warning's title and help.

#ifndef PLATFORM_OSX
// Total packets dropped by the qdiscs on the ethernet interfaces.  This is
// the only place fq enqueue drops (e.g. flow_limit) are visible: they return
// NET_XMIT_CN, which UDP reports to the sender as success, so neither
// SndbufErrors nor tx_dropped ever increments for them.
static uint64_t qdiscDroppedCount() {
    uint64_t total = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/sys/class/net/")) {
        std::string dev = entry.path().filename();
        if (!IsShowEthernetInterface(dev)) {
            continue;
        }
        std::string cmd = TcPath() + " -s qdisc show dev " + dev + " 2>/dev/null";
        FILE* pipe = popen(cmd.c_str(), "r");
        if (pipe) {
            char buf[512];
            while (fgets(buf, sizeof(buf), pipe)) {
                const char* d = strstr(buf, "(dropped ");
                if (d) {
                    total += strtoull(d + 9, nullptr, 10);
                }
            }
            pclose(pipe);
        }
    }
    return total;
}
#endif

// Called with the unicast destinations from the frame thread's snapshot, on
// the stats thread.  Raises the over-budget banner for a paced destination that
// fell behind on more than 1% of its frames since the last check, and clears it
// on the first check that doesn't.
static void CheckPacingBudget(const std::vector<PacingBudgetDest>& dests,
                              const std::list<UDPOutputData*>& outputs) {
    auto now = std::chrono::steady_clock::now();
    for (auto& [key, ip, si] : dests) {
        double secs = std::chrono::duration<double>(now - si->budgetCheckTime).count();
        si->budgetCheckTime = now;
        uint64_t bytes = si->bytesQueued.exchange(0);
        unsigned int frames = si->framesQueued.exchange(0);
        unsigned int behind = si->framesBehind.exchange(0);
        unsigned int rate = si->pacedRate;
        // a handful of late frames is a hiccup, not something to change config for
        if (rate == 0 || frames == 0 || secs <= 0 || behind < 10 || behind * 100ULL < frames) {
            ClearPacingBudgetWarning(si.get());
            continue;
        }
        // Rounded up to 10 Mbps so the text, which is what identifies the
        // banner, stays the same from one check to the next.
        unsigned int needMbps = (unsigned int)std::ceil(bytes * 8 / secs / 1000000.0 / 10.0) * 10;
        unsigned int pacedMbps = (unsigned int)(rate * 8ULL / 1000000ULL);
        std::string name = ip;
        for (auto o : outputs) {
            bool valid = false;
            if (!o->description.empty() && UDPOutputData::toInetAddr(o->ipAddress, valid) == (in_addr_t)key && valid) {
                name += " (" + o->description + ")";
                break;
            }
        }
        LogWarn(VB_CHANNELOUT, "UDP output to %s: %u of %u frames late or incomplete in the last %.0f s; sending ~%u Mbps, paced at %u Mbps\n",
                name.c_str(), behind, frames, secs, needMbps, pacedMbps);
        std::string need = needMbps > pacedMbps ? "needs about " + std::to_string(needMbps) + " Mbps but is paced at "
                                                : "is sending close to its pacing rate of ";
        RaisePacingBudgetWarning(si.get(), "Controller " + name + " " + need + std::to_string(pacedMbps) +
                                               " Mbps, so its frames arrive late or incomplete and its lights will stutter.");
    }
}

void UDPOutput::CheckLocalDrops() {
#ifndef PLATFORM_OSX
    // The protocols have no acks, so the only drops we can actually see are the
    // local ones.  Surface them so users can tell "player is dropping" apart
    // from "switch/controller is dropping".
    uint64_t sndbufErrors = 0;
    std::istringstream snmp(GetFileContents("/proc/net/snmp"));
    std::string line;
    std::vector<std::string> headers;
    while (std::getline(snmp, line)) {
        if (line.rfind("Udp:", 0) == 0) {
            std::istringstream ss(line);
            std::vector<std::string> tokens;
            std::string token;
            while (ss >> token) {
                tokens.push_back(token);
            }
            if (headers.empty()) {
                headers = tokens;
            } else {
                for (size_t x = 1; x < headers.size() && x < tokens.size(); x++) {
                    if (headers[x] == "SndbufErrors") {
                        // strtoull rather than stoull: one that can't be read counts
                        // as 0 instead of throwing out of the check
                        sndbufErrors = strtoull(tokens[x].c_str(), nullptr, 10);
                    }
                }
                break;
            }
        }
    }
    uint64_t txDropped = strtoull(GetFileContents("/sys/class/net/" + outInterface + "/statistics/tx_dropped").c_str(), nullptr, 10);
    uint64_t qdiscDropped = qdiscDroppedCount();

    // counters can go backwards if the interface bounces or a driver reloads;
    // rebase silently rather than computing a huge unsigned delta
    if (statBaselineValid && sndbufErrors >= lastSndbufErrors && txDropped >= lastTxDropped && qdiscDropped >= lastQdiscDropped) {
        uint64_t sbDelta = sndbufErrors - lastSndbufErrors;
        uint64_t txDelta = txDropped - lastTxDropped;
        uint64_t qdDelta = qdiscDropped - lastQdiscDropped;
        if (sbDelta) {
            // host-wide counter (covers every UDP socket of every process),
            // so log it as a diagnostic breadcrumb but don't raise a warning
            LogWarn(VB_CHANNELOUT, "System-wide UDP send buffer errors since last check: %llu (may include non-FPP traffic)\n",
                    (unsigned long long)sbDelta);
        }
        if (txDelta || qdDelta) {
            LogWarn(VB_CHANNELOUT, "Local packet drops since last check: %llu on interface %s, %llu in ethernet qdiscs\n",
                    (unsigned long long)txDelta, outInterface.c_str(), (unsigned long long)qdDelta);
            if (!dropWarningActive) {
                WarningHolder::AddWarning(LOCAL_DROP_WARNING_ID, LOCAL_DROP_WARNING);
                dropWarningActive = true;
            }
        } else if (dropWarningActive) {
            WarningHolder::RemoveWarning(LOCAL_DROP_WARNING_ID, LOCAL_DROP_WARNING);
            dropWarningActive = false;
        }
    }
    lastSndbufErrors = sndbufErrors;
    lastTxDropped = txDropped;
    lastQdiscDropped = qdiscDropped;
    statBaselineValid = true;
#endif
}

void UDPOutput::PingControllers(bool failedOnly) {
    LogExcess(VB_CHANNELOUT, "Pinging controllers to see what is online\n");
    // Held across the pings: a host removed meanwhile (its output deleted)
    // would be pinged again after removePingTarget() stopped it, and that
    // ping's callback would outlive this output.
    std::lock_guard<std::mutex> lk(pingHostsLock);
    if (pingsStopped) {
        return;
    }
    for (auto& h : pingHosts) {
        std::shared_ptr<PingHost> host = h.second;
        if (failedOnly) {
            std::unique_lock<std::mutex> l(host->lock);
            if (host->answered && host->failCount == 0) {
                continue;
            }
        }
        PingManager::INSTANCE.addPeriodicPing(host->address, UDP_PING_TIMEOUT, 15000, [this, host](int ms) {
            OnPingResult(host, ms);
        });
    }
}

// caller holds host.lock
void UDPOutput::SetHostValid(PingHost& host, bool valid) {
    host.valid = valid;
    for (auto o : host.outputs) {
        o->valid = valid;
    }
    if (valid) {
        WarningHolder::RemoveWarning(27, host.warning);
        LogWarn(VB_CHANNELOUT, "Could ping host %s, re-adding to outputs\n", host.address.c_str());
    } else {
        WarningHolder::AddWarning(27, host.warning);
        LogWarn(VB_CHANNELOUT, "Could not ping host %s, removing from output\n", host.address.c_str());
    }
}

void UDPOutput::OnPingResult(const std::shared_ptr<PingHost>& host, int ms) {
    std::unique_lock<std::mutex> l(host->lock);
    if (ms > 0) {
        host->failCount = 0;
        if (!host->answered) {
            host->answered = true;
            --failedCount;
        }
        if (!host->valid) {
            SetHostValid(*host, true);
        }
        return;
    }
    LogDebug(VB_CHANNELOUT, "Could not ping host %s   Fail count: %d   Currently Valid: %d\n", host->address.c_str(), host->failCount, host->valid);
    host->failCount++;
    if (host->failCount == 1) {
        // ignore a single ping failure, could be transient
    } else if (host->failCount == 2) {
        // if two pings fail, we'll try a HEAD request via HTTP.  One at a
        // time: a probe can take the whole curl timeout, and the pings keep
        // failing meanwhile.
        if (host->headPending) {
            return;
        }
        host->headPending = true;
        l.unlock();
        std::shared_ptr<PingHost> h = host;
        CurlManager::INSTANCE.add("http://" + h->address + "/", "HEAD", "", {}, [this, h](int rc, const std::string& resp) {
            std::unique_lock<std::mutex> l(h->lock);
            h->headPending = false;
            if (rc) {
                h->failCount = 0;
                if (!h->answered) {
                    h->answered = true;
                    --failedCount;
                }
                if (!h->valid) {
                    SetHostValid(*h, true);
                }
            }
        },
                                  curlOwner);
    } else if (host->failCount >= 3) {
        // three pings and a HEAD request failed, mark invalid
        if (host->valid) {
            SetHostValid(*host, false);
        }
        if (host->failCount > 5) {
            // make sure we wrap around so another HEAD request later may pick it up
            host->failCount = 0;
        }
    }
}
void UDPOutput::DumpConfig() {
    ChannelOutput::DumpConfig();
    LogDebug(VB_CHANNELOUT, "    Interface        : %s\n", outInterface.c_str());
    LogDebug(VB_CHANNELOUT, "    Threaded         : %d\n", useThreadedOutput);
    LogDebug(VB_CHANNELOUT, "    Blocking         : %d\n", blockingOutput);
    LogDebug(VB_CHANNELOUT, "    Needs Broadcast  : %d\n", needsBroadcast);
    for (auto u : outputs) {
        u->DumpConfig();
    }
}

std::shared_ptr<SendSocketInfo> UDPOutput::findOrCreateSocket(unsigned int socketKey, int sc) {
    auto it = messages.sendSockets.find(socketKey);
    std::shared_ptr<SendSocketInfo> info;
    if (it == messages.sendSockets.end()) {
        info = std::make_shared<SendSocketInfo>();
        messages.sendSockets[socketKey] = info;
    } else {
        info = it->second;
    }

    // try_lock: if a straggler worker from a previous frame is still sending
    // to this destination, its sockets already exist and the pacing check can
    // wait a frame - nothing here is worth stalling the frame thread on
    std::unique_lock<std::mutex> lg(info->sendLock, std::try_to_lock);
    if (!lg.owns_lock()) {
        return info;
    }
    if (info->artnetFallback && ArtNetSocketOpen()) {
        // the ArtNet port is open now: move to a socket on it, once one can
        // actually be had (createSocketFor without a fallback)
        int s = createSocketFor(socketKey);
        if (s >= 0) {
            for (int x : info->sockets) {
                close(x);
            }
            info->sockets.assign(1, s);
            info->curSocket = 0;
            info->artnetFallback = false;
            // a fresh socket: pace it from scratch
            info->pacedChecked = false;
            info->paced = false;
            info->pacedRate = 0;
        }
    }
    if (info->sockets.empty()) {
        for (int x = info->sockets.size(); x < sc; x++) {
            int s = createSocketFor(socketKey, &info->artnetFallback);
            if (s == -1) {
                break;
            }
            info->sockets.push_back(s);
        }
    }
#if !defined(PLATFORM_OSX) && defined(SO_MAX_PACING_RATE)
    // Pacing is only applied to unicast destination sockets: the key IS
    // the destination IP, so the rate cap is truly per controller, and we
    // can check that the route's egress interface actually has fq (wifi
    // and other non-fq routes keep the legacy drain-based pacing).  The
    // shared multicast socket is left unpaced - it carries the aggregate
    // of all multicast controllers so a per-controller rate would be wrong.
    // Not while the socket couldn't be opened: the decision latches, and the
    // socket made later would never get the rate and buffer it applies.
    if (pacingEnabled && !info->pacedChecked && !info->sockets.empty() &&
        socketKey > ARTNET_MESSAGES_KEY && socketKey < LATE_MESSAGES_START) {
        if (info->pacedCheckCountdown > 0) {
            --info->pacedCheckCountdown;
        } else {
            std::string iface = egressInterfaceFor((in_addr_t)socketKey);
            if (!iface.empty()) {
                // only latch the decision once the route has resolved; during
                // startup the route may not exist yet (interface waiting on
                // DHCP) and we want to try again later or on an address change
                info->pacedChecked = true;
                // per-destination rate override (e.g. a slower cap for an
                // ESP32-class controller, or a faster one for a gigabit FPP
                // instance) falls back to the global pacingRate.  ~0U in the
                // map means the controller was explicitly set to unpaced.
                unsigned int destRate = pacingRate;
                auto rit = perDestPacingRate.find((in_addr_t)socketKey);
                if (rit != perDestPacingRate.end()) {
                    destRate = rit->second;
                }
                // pace only if this destination actually has a rate cap (a
                // global/override rate that isn't 0 or explicitly-unpaced) AND
                // the route egresses an fq interface
                bool shouldPace = destRate != 0 && destRate != ~0U && interfaceHasFQ(iface);
                if (shouldPace != info->paced) {
                    LogInfo(VB_CHANNELOUT, "UDP output to %s via %s is %s\n",
                            HexToIP(socketKey).c_str(), iface.c_str(),
                            shouldPace ? "paced" : "not paced (no fq qdisc on egress)");
                    info->paced = shouldPace;
                    info->pacedRate = shouldPace ? destRate : 0;
                    // ~0 = unlimited; used when un-pacing after the route
                    // moved to a non-fq interface (e.g. eth -> wifi failover)
                    unsigned int rate = shouldPace ? destRate : ~0U;
                    // paced sockets need the buffer to hold a full frame for
                    // the qdisc to clock out; unpaced revert to the small
                    // buffer the drain-based pacing depends on
                    int bufSize = shouldPace ? pacedSndBufSize() : ((blockingOutput ? 4096 : (MSGS_PER_SENDMMSG * 1511)) - 1);
                    for (int s : info->sockets) {
                        setsockopt(s, SOL_SOCKET, SO_MAX_PACING_RATE, &rate, sizeof(rate));
                        setsockopt(s, SOL_SOCKET, SO_SNDBUF, &bufSize, sizeof(bufSize));
                    }
                }
            } else {
                // no route: don't re-run the lookup syscalls on the hot path
                // every frame, retry after a few seconds worth of frames
                info->pacedCheckCountdown = 150;
            }
        }
    }
#endif
    if (info->curSocket == -1) {
        info->curSocket = 0;
    }
    return info;
}

int UDPOutput::createSocket(int port, bool broadCast, bool multiCast) {
    int sendSocket = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sendSocket < 0) {
        int err = errno;
        // Out of file descriptors, typically.  This used to exit(1) and take
        // the show down; the destination is left without a socket, its sends
        // fail and are counted, and the next frame tries again, so output
        // comes back once descriptors free up (as e131bridge does since
        // 42183b6d4).  That is a try per destination per frame, so the log
        // line is limited to one every few seconds.
        static std::atomic<long long> lastLog{ 0 };
        long long now = GetMonotonicTimeMS();
        long long last = lastLog.load();
        if ((last == 0 || now - last >= SEND_ERR_LOG_INTERVAL_MS) && lastLog.compare_exchange_strong(last, now)) {
            LogErr(VB_CHANNELOUT, "Error opening datagram socket: %s\n", FPPstrerror(err));
        }
        return -1;
    }
    return setupSendSocket(sendSocket, port, broadCast, multiCast);
}

// The socket for a destination key: on the ArtNet port for a controller sent
// Art-Net from it (type 3), so its source port is right and it can still be
// paced on its own; an ordinary one otherwise.
// While the ArtNet port can't be had, the Art-Net from it is off (ArtNet.cpp),
// but anything else sent to the same controller - Art-Net from its own port,
// E1.31 - shares the destination key and must keep going: with `fallback`,
// such a key gets an ordinary socket then, and *fallback says so, so it can
// be swapped for one on the port once the port is open.
int UDPOutput::createSocketFor(unsigned int key, bool* fallback) {
    if (artnetPortKeys.count(key)) {
        int s = CreateArtNetSendSocket();
        if (s >= 0) {
            return setupSendSocket(s, 0, false, false);
        }
        if (!fallback) {
            return -1;
        }
        *fallback = true;
    }
    return createSocket(0, key == BROADCAST_MESSAGES_KEY, isMulticastKey(key));
}

int UDPOutput::setupSendSocket(int sendSocket, int port, bool broadCast, bool multiCast) {
    errno = 0;
    // Disable loopback so I do not receive my own datagrams.
    char loopch = 0;
    if (setsockopt(sendSocket, IPPROTO_IP, IP_MULTICAST_LOOP, (char*)&loopch, sizeof(loopch)) < 0) {
        LogErr(VB_CHANNELOUT, "Error setting IP_MULTICAST_LOOP error\n");
        close(sendSocket);
        return -1;
    }
    // Mark show traffic as Expedited Forwarding (DSCP EF).  Managed switches
    // prioritize it out of the box and on wifi it maps to the WMM voice queue.
    int tos = 0xB8;
    setsockopt(sendSocket, IPPROTO_IP, IP_TOS, &tos, sizeof(tos));
#ifndef PLATFORM_OSX
    // ahead of fppd's own HTTP/MQTT/curl traffic in the local qdisc
    int prio = 6;
    setsockopt(sendSocket, SOL_SOCKET, SO_PRIORITY, &prio, sizeof(prio));
#endif
    // make sure the send buffer is actually set to a reasonable size for non-blocking mode
    // (paced sockets get a larger buffer in findOrCreateSocket)
    int bufSize = (blockingOutput ? 4096 : (MSGS_PER_SENDMMSG * 1511)) - 1;
    setsockopt(sendSocket, SOL_SOCKET, SO_SNDBUF, &bufSize, sizeof(bufSize));
    // these sockets are for sending only, don't need a large receive buffer so
    // free some memory by setting to just a single page
    bufSize = 4096;
    setsockopt(sendSocket, SOL_SOCKET, SO_RCVBUF, &bufSize, sizeof(bufSize));

    if (blockingOutput) {
        struct timeval timeout;
        timeout.tv_sec = 0;
        timeout.tv_usec = 1000; // 1ms timeout
        setsockopt(sendSocket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    }

    if (broadCast) {
        int broadcast = 1;
        if (setsockopt(sendSocket, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) < 0) {
            LogErr(VB_CHANNELOUT, "Error setting SO_BROADCAST: %s\n", FPPstrerror(errno));
            close(sendSocket);
            return -1;
        }
    } else if (multiCast) {
#ifndef PLATFORM_OSX
        static struct sockaddr_in address;
        memcpy(&address, &localAddress, sizeof(localAddress));
        address.sin_port = ntohs(port);

        if (setsockopt(sendSocket, IPPROTO_IP, IP_MULTICAST_IF, (char*)&address, sizeof(address)) < 0) {
            LogErr(VB_CHANNELOUT, "Error setting IP_MULTICAST_IF error\n");
        }
#else
        // macOS takes the interface's address as a bare in_addr.  Without it
        // multicast (E1.31 data and sync) leaves by the default route -- on a
        // laptop, Wi-Fi rather than the Ethernet port the show is on.
        struct in_addr ifAddr = localAddress.sin_addr;
        if (setsockopt(sendSocket, IPPROTO_IP, IP_MULTICAST_IF, &ifAddr, sizeof(ifAddr)) < 0) {
            LogErr(VB_CHANNELOUT, "Error setting IP_MULTICAST_IF: %s\n", FPPstrerror(errno));
        }
#endif
    }
    if (broadCast || multiCast) {
        static struct sockaddr_in address;
        memcpy(&address, &localAddress, sizeof(localAddress));
        address.sin_port = ntohs(port);
        if (bind(sendSocket, (struct sockaddr*)&address, sizeof(struct sockaddr_in)) == -1) {
            LogErr(VB_CHANNELOUT, "Error in bind:errno=%d, %s\n", errno, FPPstrerror(errno));
        }
#ifndef PLATFORM_OSX
        if (connect(sendSocket, (struct sockaddr*)&address, sizeof(address)) < 0) {
            LogErr(VB_CHANNELOUT, "Error connecting IP_MULTICAST_LOOP socket\n");
        }
#endif
    }
    return sendSocket;
}

bool UDPOutput::InitNetwork(bool rebuildSockets) {
    // Returns true when the output interface has a usable address.
    char E131LocalAddress[16];
    int rv = GetInterfaceAddress(outInterface.c_str(), E131LocalAddress, NULL, NULL);
    LogDebug(VB_CHANNELOUT, "UDPLocalAddress = %s\n", E131LocalAddress);
    // GetInterfaceAddress() reports 127.0.0.1 for an interface without an
    // address; the entire 127.* subnet is localhost
    bool haveAddress = rv == 0 && strncmp(E131LocalAddress, "127.", 4) != 0;

    // createSocket() binds broadcast/multicast sockets to this address and
    // sends multicast out of it, and it runs on the frame thread under
    // socketMutex, so the address changes under that lock too.  It is
    // refreshed every time: resetting it to loopback and then returning early
    // because sockets already existed is what left multicast going out of lo
    // after an address change.  After an address change the sockets are
    // dropped in the same critical section, so a frame can't rebuild them on
    // the old address between the two.
    std::unique_lock<std::mutex> lk(socketMutex);
    memset(&localAddress, 0, sizeof(struct sockaddr_in));
    localAddress.sin_family = AF_INET;
    localAddress.sin_addr.s_addr = inet_addr(E131LocalAddress);
    if (rebuildSockets) {
        messages.clearSockets();
    }
    if (rv == 0 && !interfaceWarning.empty()) {
        // An interface that had no address yet (DHCP still waiting, cable
        // out) is usable once NEW_ADDR brings one; the banner was otherwise
        // only retracted at the next config load.
        WarningHolder::RemoveWarning(22, interfaceWarning);
        interfaceWarning.clear();
    }

    if (!messages.sendSockets.empty()) {
        return haveAddress;
    }
    if (needsBroadcast) {
        if (rv) {
            LogErr(VB_CHANNELOUT, "Invalid interface %s\n", outInterface.c_str());
            interfaceWarning = "Invalid interface for UDP broadcast/multicast: " + outInterface;
            AddOutputConfigWarning(22, interfaceWarning);
            return false;
        }
        if (!haveAddress) {
            return false;
        }
        int broadcastSocket = createSocket(0, true);
        messages.ForceSocket(BROADCAST_MESSAGES_KEY, broadcastSocket);
    }
    return haveAddress;
}

void UDPOutput::StartingOutput() {
    outputRunning = true;
    for (auto a : outputs) {
        if (a->valid && a->active && !a->started) {
            a->started = true;
            a->StartingOutput();
        }
    }
}
void UDPOutput::StoppingOutput() {
    // Every output that was started is stopped, whether or not it is still
    // valid: one whose ping failed mid-show would otherwise keep whatever
    // StartingOutput() set up (Twinkly's token timer) past its own deletion.
    outputRunning = false;
    for (auto a : outputs) {
        if (a->started) {
            a->started = false;
            a->StoppingOutput();
        }
    }
}

std::string UDPOutput::HexToIP(unsigned int hex) {
    // Extract each byte in LSB order
    uint8_t octet1 = hex & 0xFF; // Least significant byte
    uint8_t octet2 = (hex >> 8) & 0xFF;
    uint8_t octet3 = (hex >> 16) & 0xFF;
    uint8_t octet4 = (hex >> 24) & 0xFF; // Most significant byte

    return std::to_string(octet1) + "." +
           std::to_string(octet2) + "." +
           std::to_string(octet3) + "." +
           std::to_string(octet4);
}
