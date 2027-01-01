/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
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

#include "EPollManager.h"
#include "Warnings.h" // WarningHolder -- needed directly for NOPCH builds

#include <arpa/inet.h>
#include <curl/curl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <ctype.h>
#include <deque>
#include <errno.h>
#include <functional>
#include <ifaddrs.h>
#include <list>
#include <map>
#include <math.h>
#include <memory>
#include <string_view>
#include <mutex>
#include <netdb.h>
#include <set>
#include <stdio.h>
#include <string.h>
#include <string>
#include <strings.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

#include "CurlManager.h"
#include "FileMonitor.h"
#include "NetworkController.h"
#include "NetworkMonitor.h"
#include "Player.h"
#include "Plugins.h"
#include "Sequence.h"
#include "command.h"
#include "common.h"
#include "fppversion.h"
#include "log.h"
#include "settings.h"
#include "channeloutput/ChannelOutputSetup.h"
#include "channeloutput/channeloutputthread.h"
#include "e131bridge.h"
#include "commands/Commands.h"
#include "mediaoutput/MediaOutputBase.h"
#include "mediaoutput/mediaoutput.h"

#include "MultiSync.h"
#include "Timers.h"

// Quiescence for the MultiSync settings listeners.  The settings code copies
// the listeners out and calls them with no lock held, so unregistering one
// does not wait for a call already in progress (or about to start from a
// copy).  Each call counts itself in here and gives up once ShutdownSync() has
// set the flag; ShutdownSync() waits for the count to drain before it closes
// the sockets ReloadSyncDestinations() works on.  Defined ahead of INSTANCE so
// they outlive it during static destruction.
static std::mutex s_listenerQuiesceLock;
static std::condition_variable s_listenerQuiesceCV;
static int s_listenersInFlight = 0;
static bool s_listenersShutdown = false;

// The configured remotes whose name could not be looked up when the
// destinations were last loaded: they were left out, and
// RetryUnresolvedRemotes() tries them again.  Guarded by m_unicastUpdateLock.
static std::set<std::string> s_unresolvedRemotes;

// Those lookups, which block for seconds, run on a thread of their own.
struct RemoteLookups {
    std::mutex lock;
    bool running = false;
    std::map<std::string, uint32_t> found; // name -> address
};
static std::shared_ptr<RemoteLookups> s_remoteLookups = std::make_shared<RemoteLookups>();
static constexpr long long REMOTE_LOOKUP_INTERVAL_MS = 10000;

// A command for hosts whose address has to be looked up first.
struct CommandLookup {
    std::map<std::string, std::string> hosts; // what to look up -> name in the packet
    std::set<std::string> addresses;          // those that have had the command
    std::string cmd;
    std::vector<std::string> args;
};
// Those lookups block for seconds too, and commands run on the main loop: each
// name is looked up on a thread of its own, so that a slow one holds up no
// other.  The commands given for it in the meantime wait for that one lookup,
// and are then sent in the order they were given.  Defined ahead of INSTANCE,
// like the above.
struct CommandLookups {
    std::mutex lock; // also held for the sending, which `stopped` ends
    std::map<std::string, std::vector<std::shared_ptr<CommandLookup>>> waiting; // by name, while it is looked up
    bool stopped = false;
    std::set<std::string> failed; // logged when a name's lookup starts to fail, not for every command
};
static std::shared_ptr<CommandLookups> s_commandLookups = std::make_shared<CommandLookups>();

// Serializes OpenControlSockets(): it is reached lazily from several threads
// (the main loop, command and API threads), which could each see no socket
// and open one, leaking all but the last.
static std::mutex s_controlSockOpenLock;

// Addresses with an HTTP re-ping queued or running.  PeriodicPing() re-queues
// every stale non-MultiSync remote on each pass, and those probes mostly sit
// out a connect timeout against boxes that are down, so without this the
// queue grows faster than it drains.  Guarded by m_httpProbeLock.
static std::set<std::string> s_httpPingPending;

// The most HTTP re-pings that may wait in the queue.  Every path that queues
// one is fed from the network, and the Twinkly discovery replies by anyone
// on the LAN, so the queue needs a bound of its own; real remotes and lights
// come to far fewer.
#define HTTP_PING_MAX_QUEUED 512

// caller holds m_httpProbeLock
static void QueueHTTPPing(std::deque<std::string>& queue, const std::string& address) {
    if (queue.size() >= HTTP_PING_MAX_QUEUED) {
        LogDebug(VB_SYNC, "Not probing %s over HTTP: %d probes already queued\n", address.c_str(), (int)queue.size());
        return;
    }
    if (s_httpPingPending.insert(address).second) {
        queue.push_back(address);
    }
}

// The calls into MultiSyncPlugins that are running, one entry per call, guarded
// by MultiSync's m_pluginsLock. removeMultiSyncPlugin() waits for a plugin's to
// end. File-static, so MultiSync's layout is unchanged for plugins, and
// ahead of INSTANCE, so that they outlive it.
struct PluginCall {
    MultiSyncPlugin* plugin;
    std::thread::id thread;
};
static std::vector<PluginCall> s_pluginCalls;
static std::condition_variable s_pluginCallDone;

// Calls f for each plugin, without the lock held. The list is copied, so just
// before each call the plugin is looked up again: one removed since the copy
// was taken may be freed.
template<class F>
void MultiSync::ForEachPlugin(F&& f) {
    std::unique_lock<std::mutex> lock(m_pluginsLock);
    const std::vector<MultiSyncPlugin*> snapshot = m_plugins;
    for (auto* a : snapshot) {
        if (std::find(m_plugins.begin(), m_plugins.end(), a) == m_plugins.end()) {
            continue;
        }
        s_pluginCalls.push_back({ a, std::this_thread::get_id() });
        lock.unlock();
        // Takes the lock back and ends the call, if f throws too.
        struct Done {
            std::unique_lock<std::mutex>& lock;
            MultiSyncPlugin* plugin;
            ~Done() {
                lock.lock();
                auto it = std::find_if(s_pluginCalls.begin(), s_pluginCalls.end(), [this](const PluginCall& c) {
                    return c.plugin == plugin && c.thread == std::this_thread::get_id();
                });
                s_pluginCalls.erase(it);
                s_pluginCallDone.notify_all();
            }
        } done{ lock, a };
        f(a);
    }
}

MultiSync MultiSync::INSTANCE;
MultiSync* multiSync = &MultiSync::INSTANCE;

static const char* MULTISYNC_MULTICAST_ADDRESS = "239.70.80.80"; // 239.F.P.P

// Ping packet extraData lengths (see docs/ControlProtocol.txt).  Each version
// only appends to the one before, and receivers parse by length, never by the
// version byte: every FPP release and xLights treat an unknown version as v3.
static constexpr int PING_V3_LEN = 294;
static constexpr int PING_UUID_MAX = 64; // plus its NUL
static constexpr int PING_V4_LEN = PING_V3_LEN + PING_UUID_MAX + 1;
static constexpr int PING_V5_LEN = PING_V4_LEN + 2; // + web UI port

// The web UI port of every system that serves it somewhere other than 80 -- a
// desktop install, typically.  Kept here rather than in MultiSyncSystem, whose
// layout plugins can see (the inline GetRemoteSystems()), so adding it changed
// no plugin ABI; it moves into the system's own record when that layout can
// next change.
//
// Only a ping writes an entry, because a ping is a device describing itself.
// One without the field (v4 and older) comes from an FPP that predates it, and
// those always serve on 80, so it clears the entry.  HTTP detection and mDNS
// never touch it.  Entries go when the last system at their address does.
//
// s_httpPortsLock is a leaf: nothing is called while it is held, so it may be
// taken with m_systemsLock held (never the other way round).
static std::mutex s_httpPortsLock;
static std::map<std::string, int> s_httpPorts;
// This player's own web UI port (getHTTPPort()), kept current by a listener.
static std::atomic<int> s_localHTTPPort{ 80 };

static int LookupHTTPPort(const std::string& address) {
    std::unique_lock<std::mutex> lock(s_httpPortsLock);
    auto it = s_httpPorts.find(address);
    return it == s_httpPorts.end() ? 80 : it->second;
}

// True when it changed what is recorded.
static bool RecordHTTPPort(const std::string& address, int port) {
    std::unique_lock<std::mutex> lock(s_httpPortsLock);
    auto it = s_httpPorts.find(address);
    if (port == 80) {
        if (it == s_httpPorts.end()) {
            return false;
        }
        s_httpPorts.erase(it);
        return true;
    }
    if (it != s_httpPorts.end() && it->second == port) {
        return false;
    }
    s_httpPorts[address] = port;
    return true;
}
static uint32_t MULTISYNC_MULTICAST_ADD = inet_addr(MULTISYNC_MULTICAST_ADDRESS);

NetInterfaceInfo::NetInterfaceInfo() :
    address(0),
    broadcastAddress(0),
    multicastSocket(-1) {
}
NetInterfaceInfo::~NetInterfaceInfo() {
    if (multicastSocket != -1) {
        LogDebug(VB_SYNC, "Closing multicast socket for %s\n", interfaceName.c_str());
        close(multicastSocket);
    }
}

static bool GetIPForHost(std::string& target) {
    // ResolveHostToIPv4() is reentrant (gethostbyname()/inet_ntoa() return
    // pointers into static, per-process buffers, and MultiSync resolves from
    // several threads concurrently -- DiscoverIPViaHTTP runs from a curl
    // completion while the main-loop ProcessControlPacket path resolves too).
    // It also caches, which matters here: this is called once per configured
    // output address from three separate points during startup, and a name that
    // does not resolve costs seconds every time.  We still rewrite target as a
    // dotted-quad, because callers depend on that form (split(target, '.') and
    // inet_addr(target)).
    std::string ip = ResolveHostToIPv4(target);
    if (ip.empty()) {
        return false;
    }
    target = ip;
    return true;
}

// 169.254/16: what an interface holds when DHCP hasn't answered (yet).
static bool IsIPv4LinkLocal(const std::string& address) {
    return startsWith(address, "169.254.");
}

// Whether `address` is on the network of one of this host's interfaces.
static bool IsOnLocalNetwork(const std::string& address) {
    struct in_addr a;
    struct ifaddrs* interfaces = nullptr;
    if (inet_pton(AF_INET, address.c_str(), &a) != 1 || getifaddrs(&interfaces) != 0) {
        return false;
    }
    bool found = false;
    for (struct ifaddrs* i = interfaces; i && !found; i = i->ifa_next) {
        if (i->ifa_addr && i->ifa_netmask && i->ifa_addr->sa_family == AF_INET &&
            (i->ifa_flags & IFF_UP) && (i->ifa_flags & IFF_RUNNING)) {
            uint32_t mine = ((struct sockaddr_in*)i->ifa_addr)->sin_addr.s_addr;
            uint32_t mask = ((struct sockaddr_in*)i->ifa_netmask)->sin_addr.s_addr;
            found = mask != 0 && ((a.s_addr ^ mine) & mask) == 0;
        }
    }
    freeifaddrs(interfaces);
    return found;
}

// The one address to reach a system at that is listed under several, each with
// the time it was last seen there.  One it has lost (a new DHCP lease, a cable
// pulled) stays listed for up to two hours, so only those announced last count:
// a system announces all it has at once.  Of these, prefer one on a network
// this host is on too: the others may not be reachable from here.
static std::string AddressToReach(const std::vector<std::pair<unsigned long, std::string>>& seen) {
    static constexpr unsigned long SAME_ANNOUNCEMENT_S = 10;
    if (seen.size() == 1) {
        return seen[0].second;
    }
    unsigned long newest = 0;
    for (auto& s : seen) {
        newest = std::max(newest, s.first);
    }
    std::string best;
    std::tuple<bool, bool, unsigned long> bestRank;
    for (auto& [when, address] : seen) {
        if (when + SAME_ANNOUNCEMENT_S < newest) {
            continue;
        }
        std::tuple<bool, bool, unsigned long> rank(IsOnLocalNetwork(address), !IsIPv4LinkLocal(address), when);
        // Of equals the last one listed, which was learned last
        if (best.empty() || rank >= bestRank) {
            best = address;
            bestRank = rank;
        }
    }
    return best;
}

// Adds the hosts in a comma-separated remote list setting (MultiSyncRemotes,
// MultiSyncExtraRemotes) to `remotes`.  Quotes are stripped from each end of an
// entry on its own, not only as a pair: the web UI used to PUT
// MultiSyncRemotes as a JSON string, which stores the whole list quoted
// ("a,b,c", so the first entry has only an opening quote and the last only a
// closing one) and an empty list as a bare pair of quotes, while an entry
// typed with its own quotes has both.  Left in, a quote fails inet_addr(), and
// a lone "" becomes a host name that costs a full DNS timeout (~4s, on the
// settings-reload thread) on every reload.
static void AddRemotesFromSetting(const char* setting, std::set<std::string>& remotes) {
    for (auto& token : split(getSetting(setting), ',')) {
        TrimWhiteSpace(token);
        while (!token.empty() && (token.front() == '"' || token.back() == '"')) {
            if (token.front() == '"') {
                token.erase(0, 1);
            }
            if (!token.empty() && token.back() == '"') {
                token.pop_back();
            }
            TrimWhiteSpace(token);
        }
        if (token != "") {
            remotes.insert(token);
        }
    }
}

// Parses MultiSyncUnicastSubnets: comma-separated A.B.C.D/N subnets or bare
// A.B.C.D addresses (a /32).  Each entry is returned as (network, mask) in
// network byte order.  An entry that doesn't parse is logged and skipped.
static std::vector<std::pair<uint32_t, uint32_t>> ParseUnicastSubnetFilter() {
    std::vector<std::pair<uint32_t, uint32_t>> filters;
    for (auto& token : split(getSetting("MultiSyncUnicastSubnets"), ',')) {
        TrimWhiteSpace(token);
        if (token.empty()) {
            continue;
        }
        std::string ip = token;
        int bits = 32;
        size_t slash = token.find('/');
        if (slash != std::string::npos) {
            ip = token.substr(0, slash);
            std::string b = token.substr(slash + 1);
            TrimWhiteSpace(ip);
            TrimWhiteSpace(b);
            char* end = nullptr;
            long v = b.empty() ? -1 : strtol(b.c_str(), &end, 10);
            if (v < 0 || v > 32 || (end && *end)) {
                LogWarn(VB_SYNC, "Ignoring invalid MultiSync unicast subnet '%s'\n", token.c_str());
                continue;
            }
            bits = (int)v;
        }
        struct in_addr a;
        if (inet_pton(AF_INET, ip.c_str(), &a) != 1) {
            LogWarn(VB_SYNC, "Ignoring invalid MultiSync unicast subnet '%s'\n", token.c_str());
            continue;
        }
        uint32_t mask = bits == 0 ? 0 : htonl(0xFFFFFFFFu << (32 - bits));
        filters.emplace_back(a.s_addr & mask, mask);
    }
    return filters;
}

// Whether `sys` is the device reporting (hostname, fppMode, type, uuid) from
// some other address.  A ping packet carries no UUID, so a ping alone can only
// be matched on what it does carry; when both sides do know a UUID of the same
// kind (real or MAC-derived) that decides it instead, which keeps two
// controllers left on the same default hostname apart.
static bool IsSameDevice(const MultiSyncSystem& sys, const std::string& hostname,
                         FPPMode fppMode, MultiSyncSystemType type, const std::string& uuid) {
    // update() stores MASTER_MODE as PLAYER_MODE
    if (fppMode == MASTER_MODE) {
        fppMode = PLAYER_MODE;
    }
    if (hostname.empty() || sys.hostname != hostname || sys.fppMode != fppMode) {
        return false;
    }
    auto known = [](const std::string& u) { return !u.empty() && u != "Unknown"; };
    if (known(uuid) && known(sys.uuid) &&
        startsWith(uuid, MAC_UUID_PREFIX) == startsWith(sys.uuid, MAC_UUID_PREFIX)) {
        return uuid == sys.uuid;
    }
    return sys.type == type;
}

void MultiSyncSystem::update(MultiSyncSystemType type,
                             unsigned int majorVersion, unsigned int minorVersion,
                             FPPMode fppMode,
                             const std::string& address,
                             const std::string& hostname,
                             const std::string& version,
                             const std::string& model,
                             const std::string& ranges,
                             const std::string& uuid,
                             const bool multiSync,
                             const bool sendingMultiSync) {
    // UUID precedence.  A device that reports its own UUID always wins; the
    // MAC-derived identity below is only ever a stand-in for one, so it must
    // never overwrite a real UUID, and a real UUID arriving later must replace
    // it.
    if (uuid != "Unknown" && uuid != "") {
        if (!startsWith(uuid, MAC_UUID_PREFIX) || this->uuid.empty() ||
            startsWith(this->uuid, MAC_UUID_PREFIX)) {
            this->uuid = uuid;
        }
    }

    // Nothing reported a UUID for this device.  That is the normal case for
    // every controller that isn't full FPP: the ping packet carries no UUID
    // field at all, so ProcessPingPacket() has none to pass on, and
    // NetworkController only fills one in for an FPP instance.  Without an
    // identity the UI has to key the row on the hostname, which collides as
    // soon as two controllers ship with the same default name and changes
    // under it whenever someone renames one.
    //
    // The MAC is the stable identity such a device does have, and the kernel
    // already knows it for anything on a directly attached subnet.  Only look
    // it up while we still have nothing -- once an identity of either kind is
    // recorded this stops running, so it costs one small read per device
    // rather than one per ping.
    if (this->uuid.empty()) {
        // The parameter, not this->address: on a system being created that
        // member is still empty here, and is only assigned further down.
        std::string mac = GetMacForAddress(address);
        if (!mac.empty()) {
            this->uuid = MAC_UUID_PREFIX + mac;
        }
    }

    // If this record is from info learned via the MultiSync protocol,
    // don't allow it to be overwritten by data discovered elsewhere
    // except for uuid.
    if (this->multiSync && !multiSync)
        return;

    this->fppMode = fppMode;
    this->sendingMultiSync = sendingMultiSync;
    if (fppMode == MASTER_MODE) {
        this->fppMode = PLAYER_MODE;
        this->sendingMultiSync = true;
    }

    this->type = type;
    this->majorVersion = majorVersion;
    this->minorVersion = minorVersion;
    this->address = address;
    this->hostname = hostname;
    this->version = version;
    this->model = model;
    if (!ranges.empty() && (ranges != "0-0" || this->ranges.empty())) {
        this->ranges = ranges;
    }

    if (!this->multiSync && multiSync) {
        this->multiSync = true;
    }

    std::vector<std::string> parts = split(address, '.');
    // ipa-ipd hold the legacy IPv4 octets used in the (IPv4-only) ping packet.
    // An IPv6 peer has no such octets, so skip the IPv4 hostname lookup that
    // would only fail and log an error; the octets stay zeroed below.
    if (parts.size() != 4 && address.find(':') == std::string::npos) {
        if (!GetIPForHost(this->address)) {
            LogErr(VB_SYNC, "Error looking up hostname: %s\n", address.c_str());
        } else {
            parts = split(this->address, '.');
        }
    }
    if (parts.size() >= 4) {
        this->ipa = atoi(parts[0].c_str());
        this->ipb = atoi(parts[1].c_str());
        this->ipc = atoi(parts[2].c_str());
        this->ipd = atoi(parts[3].c_str());
    } else {
        this->ipa = 0;
        this->ipb = 0;
        this->ipc = 0;
        this->ipd = 0;
    }

    // A system is a valid target for "Send MultiSync to ALL KNOWN remotes via
    // Unicast" only if it's a full FPP instance (type below the 0x80 boundary
    // that separates full-FPP systems from external controllers) running in
    // Remote mode.  This deliberately excludes WLED, ESPixelStick, Falcon and
    // Experience controllers, xSchedule, and any FPP instance acting as a
    // player/master.  We intentionally do NOT require that the system was
    // learned via the UDP MultiSync protocol so that FPP remotes discovered
    // via HTTP (e.g. on a network segment where multicast is blocked - the
    // very case this mode exists for) are still targeted.
    this->supportsUnicast = (this->type < kSysTypeFalconController) &&
                            (this->fppMode == REMOTE_MODE);
}

static void SetIfNotEmpty(Json::Value& v, const char* key, const std::string& s) {
    if (!s.empty()) {
        v[key] = s;
    }
}

Json::Value MultiSyncSystemInfo::toJSON() const {
    Json::Value v;
    SetIfNotEmpty(v, "Platform", platform);
    SetIfNotEmpty(v, "Variant", variant);
    SetIfNotEmpty(v, "SubPlatform", subPlatform);
    SetIfNotEmpty(v, "OSVersion", osVersion);
    SetIfNotEmpty(v, "OSRelease", osRelease);
    SetIfNotEmpty(v, "Kernel", kernel);
    SetIfNotEmpty(v, "HostDescription", hostDescription);
    SetIfNotEmpty(v, "backgroundColor", backgroundColor);
    SetIfNotEmpty(v, "Branch", branch);
    SetIfNotEmpty(v, "LocalGitVersion", localGitVersion);
    SetIfNotEmpty(v, "RemoteGitVersion", remoteGitVersion);
    SetIfNotEmpty(v, "UpgradeSource", upgradeSource);
    if (channelInputsEnabled >= 0) {
        v["channelInputsEnabled"] = channelInputsEnabled ? true : false;
    }
    if (channelOutputsEnabled >= 0) {
        v["channelOutputsEnabled"] = channelOutputsEnabled ? true : false;
    }
    if (!ips.empty()) {
        Json::Value a(Json::arrayValue);
        for (auto& ip : ips) {
            a.append(ip);
        }
        v["IPs"] = a;
    }
    return v;
}

Json::Value MultiSyncCapeInfo::toJSON() const {
    Json::Value v;
    v["present"] = present;
    if (!present) {
        return v;
    }
    SetIfNotEmpty(v, "id", id);
    SetIfNotEmpty(v, "name", name);
    SetIfNotEmpty(v, "description", description);
    SetIfNotEmpty(v, "version", version);
    SetIfNotEmpty(v, "designer", designer);
    // Only emitted when the cape opts out, so the common case adds no bytes.
    if (!sendStats) {
        v["sendStats"] = 0;
    }
    Json::Value vendor;
    SetIfNotEmpty(vendor, "name", vendorName);
    SetIfNotEmpty(vendor, "url", vendorURL);
    SetIfNotEmpty(vendor, "email", vendorEmail);
    SetIfNotEmpty(vendor, "image", vendorImage);
    if (!vendor.empty()) {
        v["vendor"] = vendor;
    }
    return v;
}

// A field of what a remote sent us (system info, cape info), read so that a
// value of the wrong type gives the default instead of throwing: the reply is
// parsed in a curl callback on the main loop, and {"Platform":{}} ended fppd.
static std::string ReplyString(const Json::Value& v, const char* key, const std::string& dflt = "") {
    const Json::Value f = v.get(key, Json::Value());
    return (f.isString() || f.isNumeric() || f.isBool()) ? f.asString() : dflt;
}
static bool ReplyBool(const Json::Value& v, const char* key, bool dflt) {
    const Json::Value f = v.get(key, Json::Value());
    return (f.isBool() || f.isNumeric()) ? f.asBool() : dflt;
}
static int ReplyInt(const Json::Value& v, const char* key, int dflt) {
    const Json::Value f = v.get(key, Json::Value());
    return f.isConvertibleTo(Json::intValue) && !f.isNull() ? f.asInt() : dflt;
}

MultiSyncCapeInfo MultiSyncCapeInfo::fromCapeJSON(const Json::Value& v) {
    MultiSyncCapeInfo cape;
    cape.valid = true;
    cape.present = true;
    cape.id = ReplyString(v, "id");
    cape.name = ReplyString(v, "name");
    cape.description = ReplyString(v, "description");
    cape.version = ReplyString(v, "version");
    cape.designer = ReplyString(v, "designer");
    // Absent (including on every unsigned cape) means no opt-out.
    cape.sendStats = ReplyInt(v, "sendStats", 1) != 0;
    if (JsonHas(v, "vendor") && v["vendor"].isObject()) {
        const Json::Value& vendor = v["vendor"];
        cape.vendorName = ReplyString(vendor, "name");
        cape.vendorURL = ReplyString(vendor, "url");
        cape.vendorEmail = ReplyString(vendor, "email");
        cape.vendorImage = ReplyString(vendor, "image");
    }
    return cape;
}

Json::Value MultiSyncSystem::toJSON(bool local, bool timestamps) {
    Json::Value system;

    system["type"] = MultiSync::GetTypeString(type, local);
    system["typeId"] = (int)type;
    if (timestamps) {
        system["lastSeen"] = (Json::UInt64)lastSeen;
        system["lastSeenStr"] = lastSeenStr;
    }
    system["majorVersion"] = majorVersion;
    system["minorVersion"] = minorVersion;
    system["uuid"] = uuid;
    system["fppMode"] = fppMode;
    system["multisync"] = sendingMultiSync;

    char* s = modeToString(fppMode);
    system["fppModeString"] = s;
    free(s);

    system["address"] = address;
    // The web UI's port, so a URL to this system is http://address:port/.
    system["port"] = local ? (int)s_localHTTPPort : LookupHTTPPort(address);
    system["hostname"] = hostname;
    system["version"] = version;
    system["model"] = model;
    system["channelRanges"] = ranges;

    system["local"] = local ? 1 : 0;

    system["multiSyncCapable"] = multiSync ? 1 : 0;

    if (local) {
        system["HostDescription"] = getSetting("HostDescription");
        system["channelInputsEnabled"] = InputsEnabled();
        system["channelOutputsEnabled"] = HasUniverseOutputs();
    }

    // Detail fetched over HTTP from FPP remotes (see CheckSystemInfoRefreshes).
    // Absent for the local systems -- a browser rendering the multisync page
    // already has all of this for the box serving the page -- and for anything
    // that isn't a full FPP instance.
    if (systemInfo.valid) {
        system["systemInfo"] = systemInfo.toJSON();
    }
    if (capeInfo.valid) {
        system["capeInfo"] = capeInfo.toJSON();
    }

    return system;
}

/*
 *
 */
MultiSync::MultiSync() :
    m_broadcastSock(-1),
    m_controlSock(-1),
    m_receiveSock(-1),
    m_lastMediaHalfSecond(0),
    m_remoteOffset(0.0),
    m_lastPingTime(0),
    m_lastCheckTime(0),
    m_lastFrame(0),
    m_sendMulticast(false),
    m_sendBroadcast(false) {
    memset(rcvBuffers, 0, sizeof(rcvBuffers));
    memset(rcvCmbuf, 0, sizeof(rcvCmbuf));
}

/*
 *
 */
MultiSync::~MultiSync() {
    ShutdownSync();
    for (auto& a : m_syncStats) {
        MultiSyncStats* stats = (MultiSyncStats*)a.second;
        delete stats;
    }
    m_syncStats.clear();
}

/*
 *
 */
int MultiSync::Init(void) {
    if (getFPPmode() == REMOTE_MODE) {
        m_multiSyncEnabled = false;
    } else {
        m_multiSyncEnabled = getSettingInt("MultiSyncEnabled", 0);
    }

    s_localHTTPPort = getHTTPPort();

    FillInInterfaces();
    FillLocalSystemInfo();

    // Keep the configured-output-range cache (used to backfill ranges for
    // non-FPP remotes in GetSystems()) in sync with co-universes.json. Watching
    // the file confines the file read + hostname resolution to actual config
    // changes instead of every GetSystems() call. TriggerFileChanged() does the
    // initial load now.
    std::string coUniversesFile = FPP_DIR_CONFIG("/co-universes.json");
    FileMonitor::INSTANCE.AddFile("MultiSync/co-universes.json", coUniversesFile,
                                  [this]() { ReloadConfiguredOutputRanges(); })
        .TriggerFileChanged("MultiSync/co-universes.json", coUniversesFile);

    if (!OpenReceiveSocket())
        return 0;

    if (!OpenBroadcastSocket())
        return 0;

    if (m_multiSyncEnabled) {
        if (!OpenControlSockets())
            return 0;
    }

    std::function<void(NetworkMonitor::NetEventType i, int up, const std::string&)> f = [this](NetworkMonitor::NetEventType i, int up, const std::string& name) {
        LogDebug(VB_SYNC, "MultiSync::NetworkChanged - Interface: %s   Up: %d   Msg: %d\n", name.c_str(), up, i);
        if (i == NetworkMonitor::NetEventType::DEL_ADDR && !up) {
            RemoveInterface(name);
            // The interface may still hold another address -- the DHCP lease
            // that replaced a 169.254 fallback, typically -- so pick it back up
            // rather than leave the interface out, and drop the deleted address
            // from what we announce.
            if (FillInInterfaces()) {
                setupMulticastReceive(true);
            }
            FillLocalSystemInfo();
        } else if (i == NetworkMonitor::NetEventType::NEW_ADDR && up) {
            bool changed = FillInInterfaces();
            setupMulticastReceive(true);
            // Always, not just when an interface appeared: a new address on an
            // interface we already had can retire its 169.254 fallback.
            changed |= FillLocalSystemInfo();
            if (changed) {
                Ping(0, false);
            }
        }
    };
    NetworkMonitor::INSTANCE.registerCallback(f);

    // The sync send methods and the unicast remote list are picked up live.
    // fppd already re-reads /media/settings whenever the web UI writes it
    // (FileMonitor in fppd.cpp), so all that was missing was rebuilding the
    // destination list these settings feed -- editing the remote list on the
    // MultiSync page no longer needs an fppd restart to take effect.  The
    // control socket itself is unaffected by any of them; if it isn't open yet
    // (MultiSync disabled, or nothing has needed it), OpenControlSockets()
    // reads the current settings when it does open.
    for (const char* s : { "MultiSyncRemotes", "MultiSyncExtraRemotes",
                           "MultiSyncBroadcast", "MultiSyncMulticast", "MultiSyncUnicast",
                           "MultiSyncUnicastSubnets" }) {
        registerSettingsListener("MultiSync", s, [this](const std::string& v) {
            {
                std::unique_lock<std::mutex> lock(s_listenerQuiesceLock);
                if (s_listenersShutdown) {
                    return;
                }
                ++s_listenersInFlight;
            }
            struct InFlight {
                ~InFlight() {
                    std::unique_lock<std::mutex> lock(s_listenerQuiesceLock);
                    if (--s_listenersInFlight == 0) {
                        s_listenerQuiesceCV.notify_all();
                    }
                }
            } inFlight;
            if (m_controlSock >= 0) {
                ReloadSyncDestinations();
            }
        });
    }

    // Whatever installs the web server writes HTTPPort, normally before fppd
    // starts.  A change while running is announced at once, so the other
    // players' links follow it without waiting for the next periodic ping.
    registerSettingsListener("MultiSync", "HTTPPort", [this](const std::string& v) {
        {
            std::unique_lock<std::mutex> lock(s_listenerQuiesceLock);
            if (s_listenersShutdown) {
                return;
            }
            ++s_listenersInFlight;
        }
        struct InFlight {
            ~InFlight() {
                std::unique_lock<std::mutex> lock(s_listenerQuiesceLock);
                if (--s_listenersInFlight == 0) {
                    s_listenerQuiesceCV.notify_all();
                }
            }
        } inFlight;
        SetLocalHTTPPort(getHTTPPort());
    });

    return 1;
}

// What a ping from `address` said about its web UI port.  Recorded only for an
// address that is listed: UpdateSystem() turns some pings away (loopback, the
// 169.254 address of a device already listed elsewhere), and an entry with no
// system would never be forgotten.
void MultiSync::NoteHTTPPort(const std::string& address, int port) {
    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    bool listed = std::any_of(m_remoteSystems.begin(), m_remoteSystems.end(),
                              [&address](const MultiSyncSystem& sys) { return sys.address == address; });
    if (listed && RecordHTTPPort(address, port)) {
        LogDebug(VB_SYNC, "%s serves its web UI on port %d\n", address.c_str(), port);
    }
}

void MultiSync::SetLocalHTTPPort(int port) {
    if (s_localHTTPPort.exchange(port) == port) {
        return;
    }
    LogInfo(VB_SYNC, "Web UI port is now %d\n", port);
    Ping();
}

// Caller holds m_systemsLock.
void MultiSync::ForgetHTTPPortIfUnused(const std::string& address) {
    for (auto& sys : m_remoteSystems) {
        if (sys.address == address) {
            return;
        }
    }
    std::unique_lock<std::mutex> lock(s_httpPortsLock);
    s_httpPorts.erase(address);
}

/*
 *
 */
void MultiSync::UpdateSystem(MultiSyncSystemType type,
                             unsigned int majorVersion, unsigned int minorVersion,
                             FPPMode fppMode,
                             const std::string& address,
                             const std::string& hostname,
                             const std::string& version,
                             const std::string& model,
                             const std::string& ranges,
                             const std::string& uuid,
                             const bool multiSync,
                             const bool sendingMultiSync) {
    LogDebug(VB_SYNC, "UpdateSystem(%d, %u, %u, %d, '%s', '%s', '%s', '%s', '%s', '%s', %s)\n",
             (int)type, majorVersion, minorVersion, (int)fppMode,
             address.c_str(), hostname.c_str(), version.c_str(), model.c_str(),
             ranges.c_str(), uuid.c_str(), multiSync ? "true" : "false");

    char timeStr[34];
    memset(timeStr, 0, sizeof(timeStr));
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(timeStr, sizeof(timeStr), "%4d-%.2d-%.2d %.2d:%.2d:%.2d",
             1900 + tm.tm_year, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);

    std::string ipForAddress = address;
    GetIPForHost(ipForAddress);

    // Loopback is this box finding itself, not a discoverable peer.  Avahi
    // resolves our own _fppd._udp advertisement to 127.0.0.1, so mDNS hands it
    // straight back to us; a channel output or an HTTP discovery subnet aimed
    // at localhost does the same.  The resulting entry is useless to every
    // consumer of the systems list -- no peer can reach it, and the multisync
    // page drops the row rather than render a link a browser cannot follow.
    // Reject it here, at the one place m_remoteSystems ever grows, so no
    // discovery path can reintroduce it.  Local interface addresses come from
    // FillInInterfaces(), which already skips "lo", so this never rejects one
    // of our own entries.
    if (IsLoopbackAddress(address) || IsLoopbackAddress(ipForAddress)) {
        LogDebug(VB_SYNC, "Ignoring loopback address %s in discovery\n", address.c_str());
        return;
    }

    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    bool found = false;
    bool unicastChanged = false;

    // A device that started before DHCP answered announced itself from a
    // 169.254 address, and keeps that entry here after it has a real one.  The
    // link-local address is only reachable from the same link, so once the
    // device reports from a routable address that is the address to list: move
    // the link-local entry over to it (or drop it, if the routable address
    // already has its own entry) rather than listing the device twice.
    if (ipForAddress.find(':') == std::string::npos) {
        MultiSyncSystem* existing = nullptr;
        for (auto& sys : m_remoteSystems) {
            if (address == sys.address || ipForAddress == sys.address) {
                existing = &sys;
                break;
            }
        }
        // A ping carries no UUID, but the entry already at this address may know one
        std::string knownUUID = uuid;
        if ((knownUUID.empty() || knownUUID == "Unknown") && existing) {
            knownUUID = existing->uuid;
        }

        if (IsIPv4LinkLocal(ipForAddress)) {
            // The other direction: a sender that still announces its old
            // 169.254 address alongside the new one (an older FPP) would
            // otherwise re-add the entry on every ping.  Only while the
            // routable entry is current, so a device that genuinely fell back
            // to link-local (lost its lease) is still picked up.
            for (auto& sys : m_remoteSystems) {
                if (!existing && sys.address.find(':') == std::string::npos &&
                    !IsIPv4LinkLocal(sys.address) && sys.lastSeen + 120 >= (unsigned long)t &&
                    IsSameDevice(sys, hostname, fppMode, type, knownUUID)) {
                    LogDebug(VB_SYNC, "Ignoring link-local %s for %s, also seen at %s\n",
                             address.c_str(), hostname.c_str(), sys.address.c_str());
                    return;
                }
            }
        } else {
            bool haveEntry = existing != nullptr;
            for (auto it = m_remoteSystems.begin(); it != m_remoteSystems.end();) {
                if (!IsIPv4LinkLocal(it->address) || !IsSameDevice(*it, hostname, fppMode, type, knownUUID)) {
                    ++it;
                    continue;
                }
                if (haveEntry) {
                    LogInfo(VB_SYNC, "Removing link-local %s for %s, now at %s\n",
                            it->address.c_str(), hostname.c_str(), ipForAddress.c_str());
                    unicastChanged |= it->supportsUnicast;
                    std::string gone = it->address;
                    it = m_remoteSystems.erase(it);
                    ForgetHTTPPortIfUnused(gone);
                    continue;
                }
                LogInfo(VB_SYNC, "Moving %s from link-local %s to %s\n",
                        hostname.c_str(), it->address.c_str(), ipForAddress.c_str());
                // Set here rather than left to update() below: update() leaves
                // a multisync-learned entry alone when the report isn't one.
                // The new address's own pings report its web UI port.
                std::string oldAddress = it->address;
                it->address = ipForAddress;
                ForgetHTTPPortIfUnused(oldAddress);
                std::vector<std::string> parts = split(ipForAddress, '.');
                if (parts.size() == 4) {
                    it->ipa = atoi(parts[0].c_str());
                    it->ipb = atoi(parts[1].c_str());
                    it->ipc = atoi(parts[2].c_str());
                    it->ipd = atoi(parts[3].c_str());
                }
                // Never fetched while link-local (CheckSystemInfoRefreshes skips it)
                it->infoNextFetch = 0;
                unicastChanged |= it->supportsUnicast;
                haveEntry = true;
                ++it;
            }
        }
    }

    for (auto& sys : m_remoteSystems) {
        if ((address == sys.address || ipForAddress == sys.address) &&
            ((hostname == sys.hostname) ||
             (address == sys.hostname) ||
             (hostname == sys.address))) {
            found = true;
            bool wasUnicast = sys.supportsUnicast;
            sys.update(type, majorVersion, minorVersion, fppMode, address, hostname, version, model, ranges, uuid, multiSync, sendingMultiSync);
            ApplyUUIDHint(sys);
            sys.lastSeenStr = timeStr;
            sys.lastSeen = t;
            unicastChanged |= (wasUnicast != sys.supportsUnicast);
        }
    }
    for (auto& sys : m_localSystems) {
        if ((address == sys.address) &&
            (hostname == sys.hostname)) {
            found = true;
            sys.update(type, majorVersion, minorVersion, fppMode, address, hostname, version, model, ranges, uuid, multiSync, sendingMultiSync);
            sys.lastSeen = t;
            sys.lastSeenStr = timeStr;
        }
    }
    if (!found) {
        // Every ping carrying a new address adds a system, and pings come
        // from anyone on the LAN; entries are otherwise only pruned after two
        // hours.  Past the cap, the system seen longest ago makes room.
        static constexpr size_t MAX_REMOTE_SYSTEMS = 2048;
        if (m_remoteSystems.size() >= MAX_REMOTE_SYSTEMS) {
            auto oldest = std::min_element(m_remoteSystems.begin(), m_remoteSystems.end(),
                                           [](const MultiSyncSystem& a, const MultiSyncSystem& b) { return a.lastSeen < b.lastSeen; });
            LogWarn(VB_SYNC, "More than %zu remote systems known; forgetting %s to make room\n",
                    MAX_REMOTE_SYSTEMS, oldest->address.c_str());
            unicastChanged |= oldest->supportsUnicast;
            std::string gone = oldest->address;
            m_remoteSystems.erase(oldest);
            ForgetHTTPPortIfUnused(gone);
        }
        MultiSyncSystem sys;
        sys.update(type, majorVersion, minorVersion, fppMode, address, hostname, version, model, ranges, uuid, multiSync, sendingMultiSync);
        ApplyUUIDHint(sys);
        sys.lastSeenStr = timeStr;
        sys.lastSeen = t;
        unicastChanged |= sys.supportsUnicast;
        m_remoteSystems.push_back(sys);
    }

    ReconcileDeviceIdentity(hostname, fppMode);

    // If a remote became (or stopped being) a unicast target, refresh the
    // cached "all known remotes" destination list.  The snapshot is taken here
    // while we still hold m_systemsLock, but the rebuild has to run after it is
    // released: UpdateUnicastDestinations() takes m_unicastUpdateLock, which is
    // never acquired while m_systemsLock is held.
    bool rebuildUnicast = m_sendUnicast && unicastChanged;
    std::vector<std::string> unicastAddrs;
    if (rebuildUnicast) {
        for (auto& sys : m_remoteSystems) {
            if (sys.supportsUnicast) {
                unicastAddrs.push_back(sys.address);
            }
        }
    }
    lock.unlock();
    if (rebuildUnicast) {
        UpdateUnicastDestinations(unicastAddrs);
    }
}

/*
 *
 */
MultiSyncSystemType MultiSync::ModelStringToType(std::string model) {
    if (startsWith(model, "Raspberry Pi Model A Rev") || (model == "Raspberry Pi Model A"))
        return kSysTypeFPPRaspberryPiA;
    if (startsWith(model, "Raspberry Pi Model B Rev") || (model == "Raspberry Pi Model B"))
        return kSysTypeFPPRaspberryPiB;
    if (startsWith(model, "Raspberry Pi Model A Plus") || (model == "Raspberry Pi Model A+"))
        return kSysTypeFPPRaspberryPiAPlus;
    if (startsWith(model, "Raspberry Pi Model B Plus") || (model == "Raspberry Pi Model B+"))
        return kSysTypeFPPRaspberryPiBPlus;
    if ((startsWith(model, "Raspberry Pi 2 Model B 1.1")) ||
        (startsWith(model, "Raspberry Pi 2 Model B 1.0")))
        return kSysTypeFPPRaspberryPi2B;
    if (startsWith(model, "Raspberry Pi 2 Model B"))
        return kSysTypeFPPRaspberryPi2BNew;
    if (startsWith(model, "Raspberry Pi 3 Model B Rev") || (model == "Raspberry Pi 3 Model B"))
        return kSysTypeFPPRaspberryPi3B;
    if (startsWith(model, "Raspberry Pi 3 Model B Plus") || (model == "Raspberry Pi 3 Model B+"))
        return kSysTypeFPPRaspberryPi3BPlus;
    if (startsWith(model, "Raspberry Pi Zero Rev"))
        return kSysTypeFPPRaspberryPiZero;
    if (startsWith(model, "Raspberry Pi Zero W"))
        return kSysTypeFPPRaspberryPiZeroW;
    if (startsWith(model, "Raspberry Pi Zero 2 W"))
        return kSysTypeFPPRaspberryPiZero2W;
    if (startsWith(model, "Raspberry Pi 3 Model A Plus") || (model == "Raspberry Pi 3 Model A+"))
        return kSysTypeFPPRaspberryPi3APlus;
    if (startsWith(model, "Raspberry Pi 4") || startsWith(model, "Raspberry Pi Compute Module 4"))
        return kSysTypeFPPRaspberryPi4;
    if (startsWith(model, "Raspberry Pi 5") || startsWith(model, "Raspberry Pi Compute Module 5"))
        return kSysTypeFPPRaspberryPi5;
    if (startsWith(model, "SanCloud BeagleBone Enhanced"))
        return kSysTypeFPPSanCloudBeagleBoneEnhanced;
    if (contains(model, "BeagleBone Black")) {
        if (contains(model, "Wireless")) {
            return kSysTypeFPPBeagleBoneBlackWireless;
        }
        return kSysTypeFPPBeagleBoneBlack;
    }
    if (contains(model, "BeagleBone Green")) {
        if (contains(model, "Wireless")) {
            return kSysTypeFPPBeagleBoneGreenWireless;
        }
        return kSysTypeFPPBeagleBoneGreen;
    }
    // This is fed both the device-tree model ("BeagleBoard.org PocketBeagle2")
    // and, for HTTP-discovered controllers, a remote's 'Variant' setting, which
    // spells the board with a space ("PocketBeagle 2", "PocketBeagle 2
    // Industrial").  Both spellings have to be caught here, and before the
    // PocketBeagle test below -- otherwise a PocketBeagle 2 falls through and
    // gets reported as a PocketBeagle 1.
    if (contains(model, "PocketBeagle2") || contains(model, "PocketBeagle 2") ||
        contains(model, "BeaglePlay")) {
        return kSysTypeFPPPocketBeagle2;
    }
    if (contains(model, "PocketBeagle")) {
        return kSysTypeFPPPocketBeagle;
    }
    if (model == "MacOS") {
        return kSysTypeMacOS;
    }
    if (model == "Armbian") {
        return kSysTypeFPPArmbian;
    }
    // FIXME, fill in the rest of the types

    return kSysTypeFPP;
}

/*
 *
 */
bool MultiSync::FillLocalSystemInfo(void) {
    MultiSyncSystem newSystem;

    std::string model = GetHardwareModel();
#ifdef PLATFORM_ARMBIAN
    MultiSyncSystemType type = ModelStringToType("Armbian");
#else
    MultiSyncSystemType type = ModelStringToType(model);
#endif

    std::string multiSyncInterface = getSetting("MultiSyncInterface");
    char addressBuf[128];
    std::list<std::string> addresses;

    std::string dockerAddress;
    if (FileExists("/etc/fpp/container")) {
        if (getenv("FPP_DOCKER_IP")) {
            dockerAddress = getenv("FPP_DOCKER_IP");
            addresses.push_back(dockerAddress);
        }

        std::string a = getSetting("MultiSyncExternalIPAddress");
        if (a != "" && a != dockerAddress) {
            addresses.push_back(a);
            dockerAddress = a;
        }
    }

    if (multiSyncInterface == "" && dockerAddress == "") {
        // get all the addresses
        struct ifaddrs *interfaces, *tmp;
        getifaddrs(&interfaces);
        tmp = interfaces;
        std::vector<std::pair<std::string, std::string>> ifAddrs; // interface, address
        std::set<std::string> routableIfs;
        while (tmp) {
            if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET) {
                if (strncmp("usb", tmp->ifa_name, 3) != 0) {
                    // skip the usb* interfaces as we won't support multisync on those
                    memset(addressBuf, 0, sizeof(addressBuf));

                    struct sockaddr_in* sa = (struct sockaddr_in*)(tmp->ifa_addr);
                    inet_ntop(AF_INET, &sa->sin_addr, addressBuf, INET_ADDRSTRLEN);
                    if (isSupportedForMultisync(addressBuf, tmp->ifa_name)) {
                        ifAddrs.emplace_back(tmp->ifa_name, addressBuf);
                        if (!IsIPv4LinkLocal(addressBuf)) {
                            routableIfs.insert(tmp->ifa_name);
                        }
                    }
                }
            } else if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET6) {
                // FIXME for ipv6 multisync
            }
            tmp = tmp->ifa_next;
        }
        freeifaddrs(interfaces);
        // A 169.254 address alongside a DHCP/static one on the same interface
        // is only the fallback from before the lease arrived.  Announcing it
        // too just lists this box twice on every peer, once at an address
        // nothing off this link can reach.
        for (auto& [intf, addr] : ifAddrs) {
            if (!IsIPv4LinkLocal(addr) || !routableIfs.contains(intf)) {
                addresses.push_back(addr);
            }
        }
    } else if (dockerAddress == "") {
        memset(addressBuf, 0, sizeof(addressBuf));
        GetInterfaceAddress(multiSyncInterface.c_str(), addressBuf, NULL, NULL);
        addresses.push_back(addressBuf);
    }

    if (m_hostname == "") {
        m_hostname = getSetting("HostName");
    }

    if (m_hostname == "") {
        m_hostname = "FPP";
    }

    newSystem.lastSeen = (unsigned long)time(NULL);
    newSystem.type = type;
    newSystem.majorVersion = atoi(getFPPMajorVersion());
    newSystem.minorVersion = atoi(getFPPMinorVersion());
    newSystem.hostname = m_hostname;
    newSystem.fppMode = getFPPmode();
    newSystem.sendingMultiSync = m_multiSyncEnabled;
    newSystem.version = getFPPVersion();
    newSystem.model = model;
    newSystem.ipa = 0;
    newSystem.ipb = 0;
    newSystem.ipc = 0;
    newSystem.ipd = 0;
    newSystem.uuid = getSetting("SystemUUID");

    LogDebug(VB_SYNC, "Host name: %s\n", newSystem.hostname.c_str());
    LogDebug(VB_SYNC, "Version: %s\n", newSystem.version.c_str());
    LogDebug(VB_SYNC, "Model: %s\n", newSystem.model.c_str());

    // The local system's cape.  Remotes are probed for theirs over HTTP (see
    // FetchCapeInfo); the local entry is never probed, so without this the
    // systems list showed a cape on every box except the one serving the page.
    // Same file the local /api/cape answers from; absent means no cape, which
    // is an answer (present=false), not "unknown".
    {
        Json::Value capeJson;
        std::string capeFile = FPP_DIR_MEDIA("/tmp/cape-info.json");
        if (FileExists(capeFile) && LoadJsonFromFile(capeFile, capeJson) && capeJson.isObject()) {
            newSystem.capeInfo = MultiSyncCapeInfo::fromCapeJSON(capeJson);
        } else {
            newSystem.capeInfo.valid = true;
            newSystem.capeInfo.present = false;
        }
    }

    bool changed = false;
    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);

    // Addresses this box no longer has.  Every ping goes out once per local
    // system, so an entry left here keeps announcing an address that is gone
    // -- typically the 169.254 one held until DHCP answered.
    for (auto it = m_localSystems.begin(); it != m_localSystems.end();) {
        if (std::find(addresses.begin(), addresses.end(), it->address) == addresses.end()) {
            LogDebug(VB_SYNC, "Removing Local System Address: %s\n", it->address.c_str());
            changed = true;
            it = m_localSystems.erase(it);
        } else {
            ++it;
        }
    }

    for (auto address : addresses) {
        if (address.empty()) {
            // A failed GetInterfaceAddress()/inet_ntop() leaves the buffer empty;
            // skip it rather than record a bogus local system.
            continue;
        }
        bool found = false;
        for (auto& sys : m_localSystems) {
            if (sys.address == address) {
                found = true;
                sys.capeInfo = newSystem.capeInfo;
            }
        }
        if (!found) {
            LogDebug(VB_SYNC, "Adding Local System Address: %s\n", address.c_str());
            changed = true;
            newSystem.address = address;
            std::vector<std::string> parts = split(newSystem.address, '.');
            if (parts.size() >= 4) {
                newSystem.ipa = atoi(parts[0].c_str());
                newSystem.ipb = atoi(parts[1].c_str());
                newSystem.ipc = atoi(parts[2].c_str());
                newSystem.ipd = atoi(parts[3].c_str());
            } else {
                newSystem.ipa = 0;
                newSystem.ipb = 0;
                newSystem.ipc = 0;
                newSystem.ipd = 0;
            }
            m_localSystems.push_back(newSystem);
        }
    }
    return changed;
}

/*
 *
 */
std::string MultiSync::GetHardwareModel(void) {
#ifdef PLATFORM_OSX
    return "MacOS";
#else
    std::string result;
    std::string filename;

    if (FileExists("/sys/firmware/devicetree/base/model"))
        filename = "/sys/firmware/devicetree/base/model";
    else if (FileExists("/sys/class/dmi/id/product_name"))
        filename = "/sys/class/dmi/id/product_name";

    if (filename != "") {
        char buf[128];
        FILE* fd = fopen(filename.c_str(), "r");
        if (fd) {
            if (fgets(buf, 127, fd))
                result = buf;
            else
                result = "Unknown Hardware Platform";
            fclose(fd);
        } else {
            result = "Unknown Hardware Platform";
        }
    } else {
        result = "Unknown Hardware Platform";
    }

    if (endsWith(result, "\n")) {
        replaceAll(result, "\n", "");
    }

    TrimWhiteSpace(result);

    return result;
#endif
}

/*
 *
 */
std::string MultiSync::GetTypeString(MultiSyncSystemType type, bool local) {
    if (local && type == kSysTypeFPP) {
        // unknown hardware, but we can figure out the OS version
        if (FileExists("/etc/os-release")) {
            std::string file = GetFileContents("/etc/os-release");
            std::vector<std::string> lines = split(file, '\n');
            std::map<std::string, std::string> values;
            for (auto& str : lines) {
                size_t pos = str.find("=");
                if (pos != std::string::npos) {
                    std::string key = str.substr(0, pos);
                    std::string val = str.substr(pos + 1);
                    if (val[0] == '"') {
                        val = val.substr(1, val.length() - 2);
                    }
                    TrimWhiteSpace(key);
                    TrimWhiteSpace(val);
                    values[key] = val;
                }
            }
            if (values["NAME"] != "") {
                return "FPP (" + values["NAME"] + ")";
            }
            if (values["PRETTY_NAME"] != "") {
                return "FPP (" + values["PRETTY_NAME"] + ")";
            }
        }
        return "FPP (unknown hardware)";
    }
    switch (type) {
    case kSysTypeUnknown:
        return "Unknown System Type";
    case kSysTypeFPP:
        return "FPP (unknown hardware)";
    case kSysTypeFPPRaspberryPiA:
        return "Raspberry Pi A";
    case kSysTypeFPPRaspberryPiB:
        return "Raspberry Pi B";
    case kSysTypeFPPRaspberryPiAPlus:
        return "Raspberry Pi A Plus";
    case kSysTypeFPPRaspberryPiBPlus:
        return "Raspberry Pi B+";
    case kSysTypeFPPRaspberryPi2B:
        return "Raspberry Pi 2 B";
    case kSysTypeFPPRaspberryPi2BNew:
        return "Raspberry Pi 2 B v1.2+";
    case kSysTypeFPPRaspberryPi3B:
        return "Raspberry Pi 3 B";
    case kSysTypeFPPRaspberryPi3BPlus:
        return "Raspberry Pi 3 B+";
    case kSysTypeFPPRaspberryPiZero:
        return "Raspberry Pi Zero";
    case kSysTypeFPPRaspberryPiZeroW:
        return "Raspberry Pi Zero W";
    case kSysTypeFPPRaspberryPiZero2W:
        return "Raspberry Pi Zero 2 W";
    case kSysTypeFPPRaspberryPi3APlus:
        return "Raspberry Pi 3 A+";
    case kSysTypeFPPRaspberryPi4:
        return "Raspberry Pi 4";
    case kSysTypeFPPRaspberryPi5:
        return "Raspberry Pi 5";
    case kSysTypeFalconController:
        return "Falcon Controller";
    case kSysTypeFalconF16v2:
        return "Falcon F16v2";
    case kSysTypeFalconF4v2_64Mb:
        return "Falcon F4v2_64Mb";
    case kSysTypeFalconF16v2R:
        return "Falcon F16v2R";
    case kSysTypeFalconF4v2:
        return "Falcon F4v2";
    case kSysTypeFalconF4v3:
        return "Falcon F4v3";
    case kSysTypeFalconF16v3:
        return "Falcon F16v3";
    case kSysTypeFalconF48:
        return "Falcon F48";
    case kSysTypeFalconF16v4:
        return "Falcon F16v4";
    case kSysTypeFalconF48v4:
        return "Falcon F48v4";
    case kSysTypeFalconF16v5:
        return "Falcon F16v5";
    case kSysTypeFalconF32v5:
        return "Falcon F32v5";
    case kSysTypeFalconF48v5:
        return "Falcon F48v5";
    case kSysTypeExperienceGP16:
        return "Genius Pixel 16";
    case kSysTypeExperienceGP8:
        return "Genius Pixel 8";
    case kSysTypeExperienceGLR:
        return "Genius Long Range";
    case kSysTypeExperienceG16Pro:
        return "Genius PRO 16";
    case kSysTypeExperienceG32Pro:
        return "Genius PRO 32";
    case kSysTypeExperienceAURORACORE16:
        return "LOR AURORA CORE 16";
    case kSysTypeExperienceVIVID8:
        return "YPS VIVID 8";
    case kSysTypeExperiencePIXELLINK4:
        return "Genius PIXEL LINK 4";
    case kSysTypeExperienceGenius:
        return "Genius Controller";
    case kSysTypeOtherSystem:
        return "Other Unknown System";
    case kSysTypeFPPBeagleBoneBlack:
        return "BeagleBone Black";
    case kSysTypeFPPBeagleBoneBlackWireless:
        return "BeagleBone Black Wireless";
    case kSysTypeFPPBeagleBoneGreen:
        return "BeagleBone Green";
    case kSysTypeFPPBeagleBoneGreenWireless:
        return "BeagleBone Green Wireless";
    case kSysTypeFPPPocketBeagle:
        return "PocketBeagle";
    case kSysTypeFPPPocketBeagle2:
        return "PocketBeagle2";
    case kSysTypeFPPSanCloudBeagleBoneEnhanced:
        return "SanCloud BeagleBone Enhanced";
    case kSysTypexSchedule:
        return "xSchedule";
    case kSysTypeESPixelStick:
        return "ESPixelStick-ESP8266";
    case kSysTypeESPixelStickESP32:
        return "ESPixelStick-ESP32";
    case kSysTypeBaldrick:
        return "Baldrick";
    case kSysTypeMacOS:
        return "MacOS";
    case kSysTypeFPPArmbian:
        return "Armbian";
    case kSysTypeSanDevices:
        return "SanDevices";
    case kSysTypeAlphaPix:
        return "AlphaPix";
    case kSysTypeHinksPix:
        return "HinksPix";
    case kSysTypeDIYLEDExpress:
        return "DIYLEDExpress";
    case kSysTypeWLED:
        return "WLED";
    case kSysTypeTwinkly:
        return "Twinkly";
    default:
        return "Unknown System Type";
    }
}

static std::string createRanges(std::vector<std::pair<uint32_t, uint32_t>> ranges, int limit) {
    bool first = true;
    std::string range("");
    char buf[64];
    memset(buf, 0, sizeof(buf));
    for (auto& a : ranges) {
        if (!first) {
            range += ",";
        }
        snprintf(buf, sizeof(buf), "%d-%d", a.first, (a.first + a.second - 1));
        range += buf;
        first = false;
    }
    while (range.size() > limit) {
        // range won't fit within the space in the Ping packet, we need to shrink the range
        //  we'll find the smallest gap and combine into a larger range
        int minGap = 9999999;
        int minIdx = -1;
        int last = ranges[0].first + ranges[0].second - 1;
        for (int x = 1; x < ranges.size(); x++) {
            int gap = ranges[x].first - last;
            if (gap < minGap) {
                minIdx = x;
                minGap = gap;
            }
            last = ranges[x].first + ranges[x].second - 1;
        }
        if (minIdx > 0) {
            int newLast = ranges[minIdx].first + ranges[minIdx].second;
            ranges[minIdx - 1].second = newLast - ranges[minIdx - 1].first;
            ranges.erase(ranges.begin() + minIdx);
        }
        range = createRanges(ranges, 999999);
    }
    return range;
}

// Build a map of configured-output controller address -> channel range string.
// Output-only controllers (WLED, Falcon, etc.) generally don't report their own
// channel ranges, but FPP knows them from its universe output configuration, so
// we backfill the ranges from our own config (issue #2667).  Each address is
// keyed both by the raw configured value and by its resolved IP so that we can
// match a system regardless of whether it was discovered/stored by hostname or
// by IP.
static std::map<std::string, std::string> GetConfiguredOutputRanges() {
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> byAddress;

    if (FileExists(FPP_DIR_CONFIG("/co-universes.json"))) {
        Json::Value outputs = LoadJsonFromFile(FPP_DIR_CONFIG("/co-universes.json"), JsonRoot::Object);
        const Json::Value& cos = outputs["channelOutputs"];
        for (Json::ArrayIndex i = 0; cos.isArray() && i < cos.size(); i++) {
            const Json::Value& co = cos[i];
            if (!co.isObject() || !co["universes"].isArray()) {
                continue;
            }
            for (const auto& u : co["universes"]) {
                // Read at startup: a universe with a field of the wrong type is
                // left out here (ChannelOutputSetup reports it), not thrown on.
                if (!u.isObject() || !u["address"].isString() ||
                    !u["startChannel"].isIntegral() || !u["channelCount"].isIntegral() ||
                    !u["startChannel"].isConvertibleTo(Json::uintValue) ||
                    !u["channelCount"].isConvertibleTo(Json::uintValue)) {
                    continue;
                }
                std::string address = u["address"].asString();
                uint32_t count = u["channelCount"].asUInt();
                uint32_t start = u["startChannel"].asUInt();
                if (address.empty() || count == 0 || start == 0) {
                    continue;
                }
                // E1.31, ArtNet and KiNet repeat channelCount per universe/port,
                // the same types as in UDPOutput's UniverseRangeFits()
                int type = u["type"].isIntegral() && u["type"].isConvertibleTo(Json::intValue) ? u["type"].asInt() : -1;
                bool repeats = (type >= 0 && type <= 3) || type == 6 || type == 7 || type == 9;
                if (repeats && u["universeCount"].isIntegral() && u["universeCount"].isConvertibleTo(Json::uintValue)) {
                    uint64_t total = (uint64_t)count * std::max(1u, u["universeCount"].asUInt());
                    if (start - 1 + total > FPPD_MAX_CHANNELS) {
                        // UDPOutput doesn't send this one
                        continue;
                    }
                    count = total;
                }
                // channelRanges is a zero-based convention everywhere else --
                // see the GetRequiredChannelRange() implementations, which all
                // report (startChannel - 1).  The universes in co-universes.json
                // store the user-facing one-based start channel, so convert here
                // or every backfilled remote is reported one channel high.
                byAddress[address].emplace_back(start - 1, count);
            }
        }
    }

    std::map<std::string, std::string> result;
    for (auto& [address, ranges] : byAddress) {
        std::sort(ranges.begin(), ranges.end());
        // merge contiguous/overlapping ranges so the reported string is clean
        std::vector<std::pair<uint32_t, uint32_t>> merged;
        for (const auto& r : ranges) {
            if (!merged.empty() && r.first <= (merged.back().first + merged.back().second)) {
                uint32_t end = std::max(merged.back().first + merged.back().second, r.first + r.second);
                merged.back().second = end - merged.back().first;
            } else {
                merged.push_back(r);
            }
        }
        std::string rangeStr = createRanges(merged, 999999);
        result[address] = rangeStr;
        std::string ip = address;
        if (GetIPForHost(ip) && ip != address) {
            result[ip] = rangeStr;
        }
    }
    return result;
}

void MultiSync::ReloadConfiguredOutputRanges() {
    // Build the map outside the lock: GetConfiguredOutputRanges() reads
    // co-universes.json and may run blocking DNS lookups to resolve configured
    // output hostnames. Then swap it in under the lock that guards GetSystems().
    // This runs once at startup and again only when co-universes.json changes.
    std::map<std::string, std::string> ranges = GetConfiguredOutputRanges();
    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    m_configuredOutputRanges = std::move(ranges);
}

Json::Value MultiSync::GetSystems(bool localOnly, bool timestamps) {
    Json::Value result;
    Json::Value systems(Json::arrayValue);

    auto ranges = GetOutputRangesSnapshot(true);
    std::string range = createRanges(*ranges, 999999);

    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    for (auto& sys : m_localSystems) {
        sys.ranges = range;
        systems.append(sys.toJSON(true, timestamps));
    }
    if (!localOnly) {
        // m_configuredOutputRanges is rebuilt only when co-universes.json changes
        // (see ReloadConfiguredOutputRanges()), so this is a plain in-memory map
        // lookup -- no per-call file read and, crucially, no blocking DNS. (This
        // endpoint is polled frequently by the UI and is also invoked indirectly
        // by the config backup generated on every settings change, so the old
        // resolve-per-remote-per-call cost was very visible.) We only backfill a
        // range for remotes that didn't advertise one of their own, and we do it
        // in the emitted JSON rather than mutating the stored system so a later
        // co-universes.json change is still reflected.
        for (auto& sys : m_remoteSystems) {
            Json::Value sysJson = sys.toJSON(false, timestamps);
            if ((sys.ranges.empty() || sys.ranges == "0-0") && !m_configuredOutputRanges.empty()) {
                auto it = m_configuredOutputRanges.find(sys.address);
                if (it == m_configuredOutputRanges.end()) {
                    it = m_configuredOutputRanges.find(sys.hostname);
                }
                if (it != m_configuredOutputRanges.end()) {
                    sysJson["channelRanges"] = it->second;
                }
            }
            systems.append(sysJson);
        }
    }
    result["systems"] = systems;
    return result;
}

// The packet counters are bumped as packets are processed, on the main loop,
// without m_statsLock (only the lookup of a sender's stats takes it), while
// GetSyncStats() reads them and ResetSyncStats() zeroes them from API threads.
// So every access is a relaxed atomic one; MultiSyncStats keeps plain fields,
// as MultiSync.h is a plugin-facing header.
static inline void BumpStat(uint32_t& c) {
    __atomic_fetch_add(&c, 1, __ATOMIC_RELAXED);
}

Json::Value MultiSync::GetSyncStats() {
    Json::Value result;
    Json::Value systems(Json::arrayValue);

    std::unique_lock<std::recursive_mutex> slock(m_statsLock);
    for (auto& a : m_syncStats) {
        MultiSyncStats* stats = (MultiSyncStats*)a.second;
        systems.append(stats->toJSON());
    }
    // m_syncMaster is rewritten from the sync-receive path on the main loop, so
    // it is only ever touched under m_statsLock.  Copy it out here and use the
    // copy below: m_statsLock and m_systemsLock are never held together.
    std::string syncMaster = m_syncMaster;
    slock.unlock();

    result["systems"] = systems;

    std::string masterHostname;

    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    for (auto& sys : m_remoteSystems) {
        if (sys.address == syncMaster)
            masterHostname = sys.hostname;
    }
    lock.unlock();

    result["masterIP"] = syncMaster;
    result["masterHostname"] = masterHostname;
    result["masterPort"] = LookupHTTPPort(syncMaster); // its web UI

    return result;
}

void MultiSync::ResetSyncStats() {
    std::unique_lock<std::recursive_mutex> slock(m_statsLock);
    for (auto& a : m_syncStats) {
        MultiSyncStats* stats = (MultiSyncStats*)a.second;
        __atomic_store_n(&stats->pktCommand, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncSeqOpen, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncSeqStart, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncSeqStop, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncSeqSync, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncMedOpen, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncMedStart, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncMedStop, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktSyncMedSync, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktBlank, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktPing, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktPlugin, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktFPPCommand, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&stats->pktError, 0, __ATOMIC_RELAXED);
    }
}

void MultiSync::Discover() {
    Ping(1);
    PerformHTTPDiscovery();
    PerformTwinklyDiscovery();
}

void MultiSync::PerformHTTPDiscovery() {
    std::string subnetsStr = getSetting("MultiSyncHTTPSubnets");

    if (FileExists(FPP_DIR_CONFIG("/co-universes.json"))) {
        Json::Value outputs = LoadJsonFromFile(FPP_DIR_CONFIG("/co-universes.json"), JsonRoot::Object);
        const Json::Value& cos = outputs["channelOutputs"];
        for (Json::ArrayIndex co = 0; cos.isArray() && co < cos.size(); co++) {
            if (!cos[co].isObject() || !cos[co]["universes"].isArray()) {
                continue;
            }
            const Json::Value& universes = cos[co]["universes"];
            for (Json::ArrayIndex i = 0; i < universes.size(); i++) {
                // shape-checked: this runs at startup, and a wrong type threw
                if (universes[i].isObject() && universes[i]["address"].isString()) {
                    if (subnetsStr != "") {
                        subnetsStr += ",";
                    }
                    subnetsStr += universes[i]["address"].asString();
                }
            }
        }
    }

    if (subnetsStr != "") {
        std::vector<std::string> tokens = split(subnetsStr, ',');
        std::set<std::string> subnets;
        std::set<std::string> exacts;
        // This runs at startup: an unbounded "10.0.0.0/8" (16.7M addresses,
        // held twice) or "[1-100000000]" ran fppd out of memory on every
        // start.  A /16 is the most a scan may cover, octet ranges stay
        // within 0..255, and the total is capped.
        static constexpr size_t MAX_DISCOVERY_ADDRESSES = 65536;
        bool truncated = false;
        auto addAddress = [&subnets, &truncated](const std::string& a) {
            if (subnets.size() >= MAX_DISCOVERY_ADDRESSES) {
                truncated = true;
                return false;
            }
            subnets.insert(a);
            return true;
        };
        for (std::string token : tokens) {
            TrimWhiteSpace(token);
            if (token != "") {
                size_t pos = token.find('[');
                size_t posSlash = token.find('/');
                if (pos != std::string::npos) {
                    std::string rng = token.substr(pos + 1);
                    token = token.substr(0, pos);
                    size_t pos2 = rng.find(']');
                    std::string postfix = "";
                    if (pos2 != (rng.size() - 1)) {
                        postfix = rng.substr(pos2 + 1);
                    }
                    std::vector<std::string> r1 = split(rng, ',');
                    for (const auto& a : r1) {
                        std::vector<std::string> r = split(a, '-');
                        if (r.empty()) {
                            continue;
                        }
                        int start = std::clamp(atoi(r[0].c_str()), 0, 255);
                        int end = r.size() == 2 ? std::clamp(atoi(r[1].c_str()), 0, 255) : start;
                        for (int x = start; x <= end; x++) {
                            if (!addAddress(token + std::to_string(x) + postfix)) {
                                break;
                            }
                        }
                    }
                } else if (posSlash != std::string::npos) {
                    std::vector<std::string> parts = split(token, '/');
                    int prefix = 32;
                    if (parts.size() == 2) {
                        prefix = atoi(parts[1].c_str());
                    }
                    if (prefix < 16 || prefix > 32) {
                        LogWarn(VB_SYNC, "MultiSync HTTP discovery: ignoring %s, only /16 to /32 can be scanned\n",
                                token.c_str());
                        continue;
                    }
                    int ips = 1 << (32 - prefix);
                    // From the network address, whatever host in it was written:
                    // 10.88.0.5/29 is 10.88.0.0/29.
                    uint32_t mask = 0xFFFFFFFFu << (32 - prefix);
                    unsigned long firstIP = htonl(inet_addr(parts[0].c_str())) & mask;
                    // If prefix is a /31 or /32, we scan all IPs, otherwise skip network
                    // and broadcast
                    if (prefix <= 30) {
                        ips -= 2;
                        firstIP++;
                    }
                    struct in_addr ia;
                    char ip[16];
                    for (int i = 0; i < ips; i++) {
                        ia.s_addr = ntohl(firstIP + i);
                        inet_ntop(AF_INET, &ia, ip, sizeof(ip));
                        if (!addAddress(ip)) {
                            break;
                        }
                    }
                } else {
                    std::string address2 = token;
                    GetIPForHost(address2);
                    if (isSupportedForMultisync(address2.c_str(), "") && addAddress(token)) {
                        exacts.insert(token);
                    }
                }
            }
        }
        if (truncated) {
            LogWarn(VB_SYNC, "MultiSync HTTP discovery: more than %zu addresses configured, scanning only the first %zu\n",
                    MAX_DISCOVERY_ADDRESSES, MAX_DISCOVERY_ADDRESSES);
        }
        if (!subnets.empty()) {
            DiscoverViaHTTP(subnets, exacts);
        }
    }
}

// Twinkly's own discovery protocol: a short datagram to UDP 5555, to which every
// light on the segment replies with its address and name.  One broadcast
// enumerates all of them, with none of the per-address cost of an HTTP sweep -
// which matters here because they cannot be found any other way.  They publish
// nothing over mDNS or SSDP and their embedded server answers "/" with a 404, so
// a light that is not already a configured channel output is otherwise invisible.
//
// Nothing here (or in the detector this hands off to) authenticates.  That is
// deliberate: a Twinkly keeps exactly ONE verified token, so logging in would
// invalidate the token a running Twinkly channel output is streaming with.
#define TWINKLY_DISCOVERY_PORT 5555
static const char TWINKLY_DISCOVERY_MSG[] = { 0x01, 'd', 'i', 's', 'c', 'o', 'v', 'e', 'r' };
// Replies are taken only this long after a discovery broadcast, and from at
// most this many addresses per broadcast.  The socket stays open for the life
// of fppd and its port is in every broadcast, so without them any host on the
// LAN could grow the seen set and the probe queue by one entry per source
// address it sent from, for as long as fppd ran.  The lights answer within
// milliseconds.
#define TWINKLY_REPLY_WINDOW_MS 5000
#define TWINKLY_MAX_REPLIES 128
static std::atomic<long long> s_twinklyRepliesUntilMS{ 0 };

bool MultiSync::OpenTwinklyDiscoverySocket() {
    if (m_twinklyDiscoverySock >= 0) {
        return true;
    }
    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        LogWarn(VB_SYNC, "Could not open Twinkly discovery socket: %s\n", FPPstrerror(errno));
        return false;
    }
    int broadcast = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) < 0) {
        LogWarn(VB_SYNC, "Could not set SO_BROADCAST for Twinkly discovery: %s\n", FPPstrerror(errno));
        close(sock);
        return false;
    }
    m_twinklyDiscoverySock = sock;
    std::function<bool(int)> f = [this](int i) {
        return ProcessTwinklyDiscoveryReplies();
    };
    EPollManager::INSTANCE.addFileDescriptor(m_twinklyDiscoverySock, f);
    return true;
}

void MultiSync::PerformTwinklyDiscovery() {
    if (!OpenTwinklyDiscoverySocket()) {
        return;
    }
    {
        std::unique_lock<std::mutex> lock(m_httpProbeLock);
        m_twinklyDiscoverySeen.clear();
    }
    s_twinklyRepliesUntilMS = GetMonotonicTimeMS() + TWINKLY_REPLY_WINDOW_MS;

    // Under m_socketLock, which the sync sends need every frame: never block.
    std::unique_lock<std::mutex> lock(m_socketLock);
    for (auto& a : m_interfaces) {
        struct sockaddr_in bda;
        memset((void*)&bda, 0, sizeof(struct sockaddr_in));
        bda.sin_family = AF_INET;
        bda.sin_port = htons(TWINKLY_DISCOVERY_PORT);
        bda.sin_addr.s_addr = a.second.broadcastAddress;

        if (sendto(m_twinklyDiscoverySock, TWINKLY_DISCOVERY_MSG, sizeof(TWINKLY_DISCOVERY_MSG), MSG_DONTWAIT,
                   (struct sockaddr*)&bda, sizeof(struct sockaddr_in)) < 0) {
            LogDebug(VB_SYNC, "Could not send Twinkly discovery on %s: %s\n",
                     a.second.interfaceName.c_str(), FPPstrerror(errno));
        }
    }
}

// A reply is the device's own address (4 bytes, least significant first), then
// "OK", then its name.  The source address of the datagram is what gets probed
// rather than that embedded copy: it is the address that actually answered, and
// so the one we have to talk to.  The payload is only inspected far enough to
// be reasonably sure this is a light rather than something else listening on
// 5555 -- the HTTP detector is what confirms it.
//
// Always returns false: a true return from an EPollManager callback is fppd's
// signal that bridge data is ready to push out, which this is not.
bool MultiSync::ProcessTwinklyDiscoveryReplies() {
    char buf[256];
    // a bounded number of replies a wakeup, like the other sockets the main
    // loop reads; the socket is level-triggered, so the rest come next pass
    for (int n = 0; n < 1024; n++) {
        struct sockaddr_in src;
        memset(&src, 0, sizeof(src));
        socklen_t slen = sizeof(src);
        ssize_t len = recvfrom(m_twinklyDiscoverySock, buf, sizeof(buf), MSG_DONTWAIT,
                               (struct sockaddr*)&src, &slen);
        if (len <= 0) {
            return false;
        }
        if (len < 7 || buf[4] != 'O' || buf[5] != 'K' || GetMonotonicTimeMS() > s_twinklyRepliesUntilMS) {
            continue;
        }
        char ipStr[INET_ADDRSTRLEN] = { 0 };
        if (!inet_ntop(AF_INET, &src.sin_addr, ipStr, sizeof(ipStr))) {
            continue;
        }
        std::string address(ipStr);
        {
            std::unique_lock<std::mutex> lock(m_httpProbeLock);
            if (m_twinklyDiscoverySeen.size() >= TWINKLY_MAX_REPLIES) {
                continue;
            }
            if (!m_twinklyDiscoverySeen.insert(address).second) {
                // the lights answer each broadcast more than once
                continue;
            }
        }
        LogInfo(VB_SYNC, "Twinkly device answered discovery at %s\n", address.c_str());
        // Through the queue, under the in-flight cap.  Started directly, one
        // per answering address, a burst of replies -- or of datagrams
        // claiming to be replies, from as many addresses -- started that many
        // HTTP probes at once.
        {
            std::unique_lock<std::mutex> lock(m_httpProbeLock);
            QueueHTTPPing(m_httpPingQueue, address);
        }
        PumpHTTPPings();
    }
    return false;
}

void MultiSync::DiscoverIPViaHTTP(const std::string& ip, const std::string& html, bool allowUnknown) {
    LogDebug(VB_SYNC, "Checking HTTP response from %s\n", ip.c_str());

    if (html.size()) {
        std::string d = html;
        if (d.size() > 500) {
            d = d.substr(0, 500);
        }
        LogExcess(VB_SYNC, "IP: %s    Resp: %s\n", ip.c_str(), d.c_str());
    }

    std::string address2 = ip;
    GetIPForHost(address2);

    if (!isSupportedForMultisync(ip.c_str(), "") || !isSupportedForMultisync(address2.c_str(), "")) {
        if (allowUnknown) {
            UpdateSystem(kSysTypeUnknown, 0, 0, UNKNOWN_MODE, ip, ip, "Unknown", "Unknown", "0-0", "Unknown", false, false);
        }
        FinishHTTPDiscovery();
        return;
    }

    NetworkController::DetectControllerViaHTML(ip, html, [this, ip, allowUnknown](NetworkController* nc) {
        if (nc) {
            UpdateSystem(nc->typeId, nc->majorVersion, nc->minorVersion,
                         nc->systemMode, nc->ip, nc->hostname, nc->version,
                         nc->typeStr, nc->ranges, nc->uuid, false, nc->sendingMultiSync);
            ApplyPeerUUIDs(nc->peerUUIDs);
            delete nc;
        } else if (allowUnknown) {
            UpdateSystem(kSysTypeUnknown, 0, 0, UNKNOWN_MODE, ip, ip, "Unknown", "Unknown", "0-0", "Unknown", false, false);
        }
        FinishHTTPDiscovery();
    });
}

// How many addresses in the configured HTTP scan are probed at once.  The
// version this replaced put every address of every configured subnet on one
// curl multi handle in a single burst and blocked until the last one answered;
// a /24 is 254 sockets, and several subnets are common.  That is now spread out,
// because it shares the multi handle with the rest of fppd rather than owning a
// private one -- but it can still be wide, since almost every address in a scan
// has nothing on it and simply burns the connect timeout.
#define HTTP_DISCOVERY_MAX_IN_FLIGHT 48

// The discovery probe cannot be a plain addGet(): it has to keep the options
// the hand-rolled multi handle set.  HTTP09_ALLOWED is the load-bearing one --
// some of the older controllers this is trying to identify answer with a bare
// HTTP/0.9 body, which curl rejects by default.  The timeouts are far tighter
// than CurlManager's defaults for the reason above: most addresses are dead.
static void discoveryGet(const std::string& url, std::function<void(int rc, const std::string& resp)>&& callback) {
    CURL* curl = CurlManager::INSTANCE.createCurl(url);
    // a device merely on the LAN can stream an endless body; detection only
    // ever looks at the start of a page, so a cut-off one is still fine
    CurlManager::limitResponseSize(curl);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_FASTOPEN, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTP09_ALLOWED, 1L);
    CurlManager::INSTANCE.addCURL(url, curl, [callback](CURL* c) {
        CurlManager::CurlPrivateData* data = nullptr;
        long rc = 0;
        curl_easy_getinfo(c, CURLINFO_PRIVATE, &data);
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &rc);
        std::string resp;
        if (data && !data->resp.empty()) {
            resp.assign(reinterpret_cast<char*>(data->resp.data()), data->resp.size());
        }
        callback((int)rc, resp);
    });
}

void MultiSync::DiscoverViaHTTP(const std::set<std::string>& ipSet, const std::set<std::string>& exacts) {
    {
        std::unique_lock<std::mutex> lock(m_httpProbeLock);
        for (auto& ip : ipSet) {
            LogExcess(VB_SYNC, "  %s\n", ip.c_str());
            m_httpDiscoveryQueue.emplace_back(ip, exacts.find(ip) != exacts.end());
        }
    }
    PumpHTTPDiscovery();
}

// Starts scan probes until the cap is reached or the queue runs dry.  Called
// from DiscoverViaHTTP() and again from each completion.
void MultiSync::PumpHTTPDiscovery() {
    while (true) {
        std::string ip;
        bool exact = false;
        {
            std::unique_lock<std::mutex> lock(m_httpProbeLock);
            if (m_httpDiscoveryQueue.empty() || m_httpDiscoveriesInFlight >= HTTP_DISCOVERY_MAX_IN_FLIGHT) {
                return;
            }
            std::tie(ip, exact) = m_httpDiscoveryQueue.front();
            m_httpDiscoveryQueue.pop_front();
            ++m_httpDiscoveriesInFlight;
        }

        // ip may be a hostname, so this must not be a fixed-size buffer
        // (a fixed buffer would silently truncate hostnames and they'd
        //  never get discovered - see issue #2667)
        discoveryGet(buildHttpURL(ip, "/", LookupHTTPPort(ip)), [this, ip, exact](int rc, const std::string& resp) {
            // A 200 is the normal answer.  rc == 0 with a body is the HTTP/0.9
            // case -- there is no status line to report -- and is equally good;
            // rc == 0 with nothing is a transfer that never connected.  This is
            // the same accept/reject the CURLcode-based version made.
            //
            // An `exact` address is one that was configured rather than swept
            // for - a channel output's destination, or an entry the user typed -
            // so anything that answered at all is worth identifying.  Twinkly
            // lights need that: they have no web UI and serve a 404 at "/", and
            // only a follow-up call to their own API says what they are.  The
            // broad sweep stays 200-only, so a subnet full of unrelated devices
            // that 404 does not drag the whole detector chain through each one.
            if (rc == 200 || (rc == 0 && !resp.empty()) || (exact && !resp.empty())) {
                LogDebug(VB_SYNC, "IP %s completed with code %d\n", ip.c_str(), rc);
                DiscoverIPViaHTTP(ip, resp, exact);
                return; // DiscoverIPViaHTTP() releases the slot
            }
            LogDebug(VB_SYNC, "No/Error response from %s.  Response code: %d\n", ip.c_str(), rc);
            FinishHTTPDiscovery();
        });
    }
}

void MultiSync::FinishHTTPDiscovery() {
    {
        std::unique_lock<std::mutex> lock(m_httpProbeLock);
        --m_httpDiscoveriesInFlight;
    }
    PumpHTTPDiscovery();
}

void MultiSync::WriteRuntimeInfoFile() {
    Json::Value v = GetSystems(true, false);
    std::string filename = FPP_DIR_MEDIA("/fpp-info.json");
    Json::Value systems = v["systems"];

    // If there is no network, then delete the file
    // to avoid confusion.
    if (systems.empty()) {
        // remove() returns 0 on success; a file that was never written is
        // not a failure.
        if (remove(filename.c_str()) != 0 && errno != ENOENT) {
            LogWarn(VB_ALL, "Failed to remove file %s: %s\n", filename.c_str(), FPPstrerror(errno));
        }
        LogInfo(VB_ALL, "Not creating %s as no IP addresses found\n", filename.c_str());
        return;
    }

    std::string addresses = "";
    for (int x = 0; x < systems.size(); x++) {
        if (addresses != "") {
            addresses += ",";
        }
        addresses += systems[x]["address"].asString();
    }
    Json::Value local = systems[0];
    local.removeMember("address");
    local["addresses"] = addresses;

    SaveJsonToFile(local, filename);
}

/*
 *
 */
void MultiSync::Ping(int discover, bool broadcast) {
    LogDebug(VB_SYNC, "MultiSync::Ping(%d, %d)\n", discover, broadcast);
    time_t t = time(NULL);
    m_lastPingTime = (unsigned long)t;

    if (m_broadcastSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send ping packet but control socket is not open.\n");
        return;
    }
    setupMulticastReceive(discover ? true : false);

    // update the range for local systems so it's accurate
    auto ranges = GetOutputRangesSnapshot(true);
    std::string range = createRanges(*ranges, 120);

    // Build every packet under m_systemsLock and send once it is released.
    // Dropping the lock mid-loop instead would leave the loop iterating
    // m_localSystems while a network change (FillLocalSystemInfo) rewrites it.
    std::vector<std::vector<char>> packets;
    {
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        for (auto& sys : m_localSystems) {
            std::vector<char> outBuf(768, 0);
            sys.ranges = range;
            outBuf.resize(CreatePingPacket(sys, outBuf.data(), discover));
            packets.push_back(std::move(outBuf));
        }
    }
    for (auto& outBuf : packets) {
        if (broadcast) {
            SendBroadcastPacket(outBuf.data(), outBuf.size());
        } else {
            SendMulticastPacket(outBuf.data(), outBuf.size());
        }
    }

    if (discover) {
        std::set<std::string> remotes;
        AddRemotesFromSetting("MultiSyncExtraRemotes", remotes);
        for (auto& remote : remotes) {
            PingSingleRemote(remote.c_str(), 1);
        }
    }
}
void MultiSync::PeriodicPing() {
    time_t t = time(NULL);
    if (m_lastCheckTime == 0) {
        m_lastCheckTime = (unsigned long)t;
    }
    unsigned long lpt = m_lastPingTime + 60 * 60;
    if (lpt < (unsigned long)t) {
        // once an hour, we'll send a ping letting everyone know we're still here
        // mark ourselves as seen
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        for (auto& sys : m_localSystems) {
            sys.lastSeen = (unsigned long)t;
        }
        lock.unlock();
        Ping();
    }
    // every minute we'll loop through real quick and check for remote instances
    // we haven't heard from in a while
    lpt = m_lastCheckTime + 60;
    bool superLongGap = false;
    if (lpt < (unsigned long)t) {
        m_lastCheckTime = (unsigned long)t;
        // anything we haven't heard from in 80 minutes we will re-ping to force
        unsigned long timeoutRePing = (unsigned long)t - 60 * 80;
        // anything we haven't heard from in 2 hours we will remove.   That would
        // have caused at least 4 pings to have been sent.  If it has responded
        // to any of those 4, it's got to be down/gone.   Remove it.
        unsigned long timeoutRemove = (unsigned long)t - 60 * 120;
        // if we hadn't heard from them in 10 hours, it's likely a clock change
        // event, we'll resend a ping out to all to hopefully get everything
        // updated and new timestamps
        unsigned long timeoutRePingAll = (unsigned long)t - 60 * 600;
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        bool unicastChanged = false;
        // Collect the addresses (by value) and queue the HTTP probes after the
        // loop rather than from inside it.  The probes are asynchronous now, but
        // the reason for the two-step is unchanged: a probe that resolves fast
        // reaches UpdateSystem, which can push_back onto m_remoteSystems (the
        // recursive mutex does not protect against our own thread) and
        // reallocate the vector out from under `it`.
        std::vector<std::string> httpPingAddresses;
        for (auto it = m_remoteSystems.begin(); it != m_remoteSystems.end();) {
            if (it->lastSeen < timeoutRemove) {
                LogInfo(VB_SYNC, "Have not seen %s in over 2 hours, removing\n", it->address.c_str());
                if (it->lastSeen < timeoutRePingAll) {
                    superLongGap = true;
                }
                unicastChanged |= it->supportsUnicast;
                std::string gone = it->address;
                it = m_remoteSystems.erase(it);
                ForgetHTTPPortIfUnused(gone);
            } else if (it->lastSeen < timeoutRePing) {
                if (it->multiSync) {
                    PingSingleRemote(*it, 1);
                } else {
                    httpPingAddresses.push_back(it->address);
                }
                ++it;
            } else {
                ++it;
            }
        }
        // Drop any removed remotes from the cached unicast destination list.
        // Snapshot the surviving targets under m_systemsLock, rebuild after
        // releasing it -- m_unicastUpdateLock is never acquired while
        // m_systemsLock is held.
        bool rebuildUnicast = m_sendUnicast && unicastChanged;
        std::vector<std::string> unicastAddrs;
        if (rebuildUnicast) {
            for (auto& sys : m_remoteSystems) {
                if (sys.supportsUnicast) {
                    unicastAddrs.push_back(sys.address);
                }
            }
        }
        lock.unlock();
        if (rebuildUnicast) {
            UpdateUnicastDestinations(unicastAddrs);
        }
        if (!httpPingAddresses.empty()) {
            // HTTP probes of remotes we haven't heard from in a while.  These
            // used to be blocking curl calls run on a detached thread, because
            // doing them inline on the fppd main loop -- the same thread that
            // drains the MultiSync control socket -- stalled sync-packet
            // processing for the length of the timeouts, which on a remote
            // showed up as the output freezing for a second or two and then
            // jumping to catch up.  They now go through CurlManager, so there is
            // nothing to stall and no thread to keep off the loop.
            {
                std::unique_lock<std::mutex> plock(m_httpProbeLock);
                for (auto& address : httpPingAddresses) {
                    QueueHTTPPing(m_httpPingQueue, address);
                }
            }
            PumpHTTPPings();
        }
    }
    if (superLongGap) {
        Ping(1);
    }

    CheckSystemInfoRefreshes();
    RetryUnresolvedRemotes();
}

// How often a remote's HTTP-fetched detail is refreshed, how soon a failed
// attempt is retried, and how many fetches may be outstanding at once.  The
// cap matters on a large show network: without it the first sweep after
// discovery would open a connection to every remote at the same moment, from a
// player that may be a single-core BeagleBone.  The rest are simply picked up
// by a later sweep.
#define INFO_REFRESH_INTERVAL (30 * 60)
#define INFO_RETRY_INTERVAL (5 * 60)
#define INFO_SCAN_INTERVAL 5
#define INFO_MAX_IN_FLIGHT 4

// Every fetch is delayed by a random slice of a window that grows with the size
// of the known fleet.  INFO_MAX_IN_FLIGHT bounds what one player sends, but the
// dangerous direction is the other one: every peer sees the same discover ping,
// so on a 100-instance show a single fppd restart would otherwise land ~200 HTTP
// requests on the box that just came up -- the box least able to serve them, and
// on a BeagleBone that is a real stall.  A whole-show power-on is the same
// pattern squared, with every box both hammering and being hammered.  Budgeting
// roughly one second of window per known system holds the aggregate arrival rate
// at the target near two requests a second no matter how large the show is.
#define INFO_JITTER_BASE 5
#define INFO_JITTER_MAX 300

// The multisync page needs a fair amount of slow-changing detail about every
// remote -- OS version, host description, background color, git branch/commit,
// whether channel inputs/outputs are enabled, what cape is installed.  It used
// to fetch all of it from the browser, at least one HTTP request per remote per
// page load, which is why the table visibly reflowed as the answers trickled
// in.  fppd already knows every remote and can collect it once per remote per
// INFO_REFRESH_INTERVAL over the async CurlManager, so the UI gets it in the
// very first GetSystems() response.
//
// Runs on the fppd main loop (from PeriodicPing).  It must stay non-blocking:
// the same loop feeds the sync output, which is why every fetch goes through
// CurlManager.
void MultiSync::CheckSystemInfoRefreshes() {
    time_t now = time(nullptr);
    if (now < m_nextInfoScan) {
        return;
    }
    m_nextInfoScan = now + INFO_SCAN_INTERVAL;

    std::vector<std::string> toFetch;
    {
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        // We routinely discover ourselves as a "remote" -- over loopback, and
        // over any address that isn't one of the interface addresses in
        // m_localSystems (a global IPv6 address, typically).  Those entries
        // merge into the local row in the UI, which already has everything
        // about the box serving the page, so probing them is pure waste.
        std::set<std::string> localUUIDs;
        for (auto& sys : m_localSystems) {
            if (!sys.uuid.empty() && sys.uuid != "Unknown") {
                localUUIDs.insert(sys.uuid);
            }
        }
        for (size_t idx = 0; idx < m_remoteSystems.size(); ++idx) {
            MultiSyncSystem& sys = m_remoteSystems[idx];
            // Only full FPP instances: these are FPP's own API endpoints, and
            // anything at or above kSysTypeFalconController is a third-party
            // controller that would just 404 (or worse, be confused by) them.
            if (sys.type == kSysTypeUnknown || sys.type >= kSysTypeFalconController) {
                continue;
            }
            if (sys.infoFetchPending) {
                continue;
            }
            if (localUUIDs.find(sys.uuid) != localUUIDs.end()) {
                continue;
            }
            // Link-local addresses are reachable from here but not from a
            // browser (the IPv6 zone id is specific to this host), which is why
            // the multisync page drops those rows.  Loopback never reaches this
            // list at all -- UpdateSystem() rejects it.
            if (startsWith(sys.address, "169.254.") || startsWith(sys.address, "fe80:")) {
                continue;
            }
            // A device with more than one NIC has one entry per address.  Act
            // on it once and stamp every sibling entry the same way, otherwise
            // the next sweep would pick the siblings up separately;
            // ForEachRemoteMatching() fans the single answer back out to all of
            // them.
            std::string uuid = sys.uuid;
            if (uuid == "Unknown") {
                uuid.clear();
            }
            std::string address = sys.address;
            auto stampSiblings = [&](const std::function<void(MultiSyncSystem&)>& apply) {
                for (auto& other : m_remoteSystems) {
                    if (other.address == address || (!uuid.empty() && other.uuid == uuid)) {
                        apply(other);
                    }
                }
            };

            // infoNextFetch == 0 means due but unscheduled: a remote we have
            // just discovered, or one InvalidateSystemInfo() marked stale after
            // its discover ping.  A changed version string means the remote was
            // upgraded under us, which rewrites most of what we cached -- and on
            // a fleet upgrade that fires everywhere at once, so it earns the
            // same treatment.  Either way, pick a jittered time and come back
            // for it on a later sweep instead of fetching right now.
            if (sys.infoNextFetch == 0 || sys.infoFetchedVersion != sys.version) {
                // Entry count, not device count: a multi-NIC box contributes
                // several, as do non-FPP controllers.  That only ever widens
                // the window, which is the safe direction.
                int window = INFO_JITTER_BASE + (int)m_remoteSystems.size();
                if (window > INFO_JITTER_MAX) {
                    window = INFO_JITTER_MAX;
                }
                time_t when = now + (FPPrand() % window);
                stampSiblings([&](MultiSyncSystem& other) {
                    other.infoNextFetch = when;
                    other.infoFetchedVersion = other.version;
                });
                continue;
            }
            if (now < sys.infoNextFetch) {
                continue;
            }
            // Cap only what is actually sent.  Scheduling above is free and has
            // to keep running even while the cap is reached, or a large fleet
            // would never get its jittered times assigned.  Anything held back
            // here is simply picked up by the next sweep.
            if ((int)toFetch.size() + m_infoFetchesInFlight >= INFO_MAX_IN_FLIGHT) {
                continue;
            }

            stampSiblings([&](MultiSyncSystem& other) {
                other.infoFetchPending = true;
                other.infoFetchedVersion = other.version;
            });
            toFetch.push_back(address);
        }
    }
    for (auto& address : toFetch) {
        FetchSystemInfo(address);
    }
}

void MultiSync::InvalidateSystemInfo(const std::string& address) {
    ForEachRemoteMatching(address, [](MultiSyncSystem& sys) {
        // Due, but unscheduled: the next sweep gives it a jittered time.  Never
        // fetch straight from here -- this runs for every peer that heard the
        // same discover ping, which is exactly the pile-on being avoided.
        sys.infoNextFetch = 0;
    });
}

// One device, one identity.
//
// A box with several addresses gets an entry per address, and a real UUID only
// ever reaches the entry that was actually probed for it -- UpdateSystem()
// matches on the address.  The others keep whatever they were given, which
// since MAC-derived identities exist means a stand-in rather than nothing.  Two
// different identities for one device is worse than none: the UI keys a row on
// the UUID and draws the device twice, and the statistics count it twice, which
// defeats the deduplication the identity exists to provide.
//
// So once any entry knows a real UUID, every other entry for that device adopts
// it.  Guarded the way the UI guards its own hostname fallback: a hostname
// claimed by more than one real UUID is not identifying a device at all -- two
// controllers left on the default name -- so in that case nothing is touched.
//
// This is only about filling in for entries that have no identity of their own.
// A real UUID is never overwritten by another.
// Records identities one device reported for OTHER addresses.  Some vendors
// describe their neighbours but not themselves, so this is the only place those
// devices' identities ever come from.
//
// The hints are kept, not applied once and dropped.  Discovery reaches
// addresses in whatever order it reaches them, so the neighbour describing a
// device is very often probed BEFORE that device is found -- applying only to
// what exists right now would silently lose exactly the identities that arrive
// early.  UpdateSystem() consults the map for every system it touches, so the
// two orders behave the same.
//
// A hint never creates a system: a name in somebody's peer list is not evidence
// that a device is on this network, and a system discovery has not found has no
// business appearing in the list.
void MultiSync::ApplyPeerUUIDs(const std::map<std::string, std::string>& peerUUIDs) {
    if (peerUUIDs.empty()) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    for (const auto& [addr, uuid] : peerUUIDs) {
        if (!addr.empty() && !uuid.empty()) {
            // One device's reply decides how many entries it lists, so a
            // device (or anything answering as one) could grow this for good.
            // Far more than any network's worth of devices.
            if (m_peerUUIDHints.size() >= 4096 && !m_peerUUIDHints.contains(addr)) {
                continue;
            }
            m_peerUUIDHints[addr] = uuid;
        }
    }
    for (auto& sys : m_remoteSystems) {
        ApplyUUIDHint(sys);
    }
}

// Precedence matches MultiSyncSystem::update(): a device's own UUID always
// wins, and a MAC-derived stand-in may only replace another stand-in.
//
// That a hint OVERRIDES an ARP-derived stand-in is deliberate, and it matters:
// the two are not the same value.  An ESP32 running on Ethernet uses base+3 as
// its interface address, so ARP sees a MAC three higher than the one the device
// reports for itself (measured on WLED and on two Baldricks; Genius, which
// reports its interface address rather than the base, matches ARP exactly).
// Both are stable identities for the device -- but they are DIFFERENT stable
// identities, and letting a device carry whichever one its observer happened to
// obtain would split it in two, which is the failure this whole path exists to
// remove.  So the vendor-reported value wins everywhere it is available, and
// ARP stays the fallback for devices no detector could identify at all.
void MultiSync::ApplyUUIDHint(MultiSyncSystem& sys) {
    if (!sys.uuid.empty() && !startsWith(sys.uuid, MAC_UUID_PREFIX)) {
        return;
    }
    auto it = m_peerUUIDHints.find(sys.address);
    if (it != m_peerUUIDHints.end() && !it->second.empty()) {
        sys.uuid = it->second;
    }
}

void MultiSync::ReconcileDeviceIdentity(const std::string& hostname, FPPMode fppMode) {
    if (hostname.empty()) {
        return;
    }
    // A player sending MultiSync pings as MASTER_MODE; update() stores PLAYER_MODE
    if (fppMode == MASTER_MODE) {
        fppMode = PLAYER_MODE;
    }
    auto isStandIn = [](const std::string& u) {
        return u.empty() || startsWith(u, MAC_UUID_PREFIX);
    };

    std::string real;
    for (auto& sys : m_remoteSystems) {
        if (sys.hostname != hostname || sys.fppMode != fppMode || isStandIn(sys.uuid)) {
            continue;
        }
        if (real.empty()) {
            real = sys.uuid;
        } else if (real != sys.uuid) {
            return; // hostname shared by more than one device
        }
    }
    if (real.empty()) {
        return;
    }
    for (auto& sys : m_remoteSystems) {
        if (sys.hostname == hostname && sys.fppMode == fppMode && isStandIn(sys.uuid)) {
            sys.uuid = real;
        }
    }
}

void MultiSync::ForEachRemoteMatching(const std::string& address,
                                      const std::function<void(MultiSyncSystem&)>& apply) {
    std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
    std::string uuid;
    for (auto& sys : m_remoteSystems) {
        if (sys.address == address) {
            uuid = sys.uuid;
            break;
        }
    }
    if (uuid == "Unknown") {
        uuid.clear();
    }
    for (auto& sys : m_remoteSystems) {
        if (sys.address == address || (!uuid.empty() && sys.uuid == uuid)) {
            apply(sys);
        }
    }
}

void MultiSync::FetchSystemInfo(const std::string& address) {
    std::string url = buildHttpURL(address, "/api/system/info", LookupHTTPPort(address));
    ++m_infoFetchesInFlight;
    // `address` is captured by value on purpose: m_remoteSystems is a vector of
    // values that UpdateSystem() push_back()s into, so any pointer or reference
    // to an entry can be dangling by the time this callback runs.  Everything
    // below re-finds the entries by address instead.
    CurlManager::INSTANCE.addGet(url, [this, address](int rc, const std::string& resp) {
        --m_infoFetchesInFlight;
        Json::Value v;
        if (rc != 200 || !LoadJsonFromString(resp, v, JsonRoot::Object)) {
            LogDebug(VB_SYNC, "Could not fetch system info from %s (rc: %d)\n", address.c_str(), rc);
            time_t retryAt = time(nullptr) + INFO_RETRY_INTERVAL;
            ForEachRemoteMatching(address, [retryAt](MultiSyncSystem& sys) {
                sys.infoFetchPending = false;
                // A zero here means InvalidateSystemInfo() ran while this fetch
                // was in flight -- the remote restarted mid-request, so what we
                // just read may already be wrong.  Leave it zero and let the
                // sweep schedule a fresh attempt.
                if (sys.infoNextFetch != 0) {
                    sys.infoNextFetch = retryAt;
                }
            });
            return;
        }

        MultiSyncSystemInfo info;
        info.valid = true;
        info.platform = ReplyString(v, "Platform");
        info.variant = ReplyString(v, "Variant");
        info.subPlatform = ReplyString(v, "SubPlatform");
        info.osVersion = ReplyString(v, "OSVersion");
        info.osRelease = ReplyString(v, "OSRelease");
        info.kernel = ReplyString(v, "Kernel");
        info.hostDescription = ReplyString(v, "HostDescription");
        info.backgroundColor = ReplyString(v, "backgroundColor");
        info.branch = ReplyString(v, "Branch");
        info.localGitVersion = ReplyString(v, "LocalGitVersion");
        info.remoteGitVersion = ReplyString(v, "RemoteGitVersion");
        info.upgradeSource = ReplyString(v, "UpgradeSource");
        if (JsonHas(v, "channelInputsEnabled")) {
            info.channelInputsEnabled = ReplyBool(v, "channelInputsEnabled", false) ? 1 : 0;
        }
        if (JsonHas(v, "channelOutputsEnabled")) {
            info.channelOutputsEnabled = ReplyBool(v, "channelOutputsEnabled", false) ? 1 : 0;
        }
        if (JsonHas(v, "IPs") && v["IPs"].isArray()) {
            for (const auto& ip : v["IPs"]) {
                if (ip.isString()) {
                    info.ips.push_back(ip.asString());
                }
            }
        }

        ForEachRemoteMatching(address, [&info](MultiSyncSystem& sys) {
            sys.systemInfo = info;
        });

        // Chain the cape fetch rather than issuing both at once: it reuses the
        // connection just established and halves the peak request count.
        // infoFetchPending stays set until it finishes so the sweep above does
        // not re-queue this remote in between.
        FetchCapeInfo(address);
    });
}

void MultiSync::FetchCapeInfo(const std::string& address) {
    std::string url = buildHttpURL(address, "/api/cape", LookupHTTPPort(address));
    ++m_infoFetchesInFlight;
    CurlManager::INSTANCE.addGet(url, [this, address](int rc, const std::string& resp) {
        --m_infoFetchesInFlight;
        MultiSyncCapeInfo cape;
        Json::Value v;
        if (rc == 200 && LoadJsonFromString(resp, v, JsonRoot::Object)) {
            cape = MultiSyncCapeInfo::fromCapeJSON(v);
        } else if (rc == 404) {
            // GetCapeInfo() answers 404 with {"id": "No Cape!"} when nothing is
            // installed.  Cache that: it is an answer, not a failure.  (An FPP
            // old enough to predate the route would 404 the same way and be
            // recorded as having no cape, which is what the UI shows for it
            // anyway.)
            cape.valid = true;
            cape.present = false;
        } else {
            // Anything else (connection failure, or an FPP old enough not to
            // have /api/cape at all) leaves capeInfo unset and untrusted.
            LogDebug(VB_SYNC, "Could not fetch cape info from %s (rc: %d)\n", address.c_str(), rc);
        }

        // End of the chain, so this is where the next refresh is scheduled --
        // the system info the caller already stored is good either way, so a
        // cape that could not be read doesn't earn the shorter retry interval.
        time_t nextAt = time(nullptr) + INFO_REFRESH_INTERVAL;
        ForEachRemoteMatching(address, [&cape, nextAt](MultiSyncSystem& sys) {
            if (cape.valid) {
                sys.capeInfo = cape;
            }
            sys.infoFetchPending = false;
            // Zero means the remote sent a discover ping while this fetch was
            // in flight, i.e. it restarted mid-request and what we just stored
            // may already be stale.  Don't paper over that with a 30 minute
            // interval; leave it due so the sweep reschedules.
            if (sys.infoNextFetch != 0) {
                sys.infoNextFetch = nextAt;
            }
        });
    });
}

// How many HTTP probes of unresponsive remotes may be outstanding at once.
// Small on purpose: these run against boxes that are quite possibly down, so
// most of them sit there burning the connect timeout, and the player doing the
// probing may be a single-core BeagleBone.
#define HTTP_PING_MAX_IN_FLIGHT 4

// Starts queued probes until the cap is reached or the queue runs dry.  Called
// from PeriodicPing() on the main loop and again from each completion, which may
// be on another thread -- see m_httpProbeLock.
void MultiSync::PumpHTTPPings() {
    while (true) {
        std::string address;
        {
            std::unique_lock<std::mutex> lock(m_httpProbeLock);
            if (m_httpPingQueue.empty() || m_httpPingsInFlight >= HTTP_PING_MAX_IN_FLIGHT) {
                return;
            }
            address = m_httpPingQueue.front();
            m_httpPingQueue.pop_front();
            // Claimed here, under the same lock as the cap test, so a second
            // pumper cannot read a stale count and overshoot.
            ++m_httpPingsInFlight;
        }
        StartHTTPPing(address);
    }
}

// Probe one address now, outside the queue.  MDNSManager calls this the moment
// it resolves a host, and that probe must not be deferred behind a sweep -- but
// it still has to be counted, or the cap above is measured against a number that
// does not describe reality.  (It is the entry point every caller outside this
// file uses, which is why the accounting lives here rather than in the pump.)
void MultiSync::PingSingleRemoteViaHTTP(const std::string& address) {
    PingSingleRemoteViaHTTP(address, 0);
}

// `port` is where the device said its web server is (an mDNS SRV record); 0
// for "not known", which probes the port its pings reported, or 80.
void MultiSync::PingSingleRemoteViaHTTP(const std::string& address, int port) {
    {
        std::unique_lock<std::mutex> lock(m_httpProbeLock);
        ++m_httpPingsInFlight;
    }
    StartHTTPPing(address, port);
}

// Asks whatever is at `address` for its front page and hands the answer to the
// controller detectors.  Both halves are asynchronous, so this returns as soon
// as the request is queued.  The caller must already have claimed an in-flight
// slot; whichever path below finishes the probe releases it.
void MultiSync::StartHTTPPing(const std::string& address, int port) {
    if (port <= 0) {
        port = LookupHTTPPort(address);
    }
    CurlManager::INSTANCE.addGet(buildHttpURL(address, "", port), [this, address, port](int rc, const std::string& resp) {
        // The address may be queued for a re-ping again from here on: the
        // answer (or the failure) is in.
        {
            std::unique_lock<std::mutex> lock(m_httpProbeLock);
            s_httpPingPending.erase(address);
        }
        // rc == 0 is a transfer that never got an HTTP response at all; any
        // status code means something answered, and the old blocking probe
        // likewise fed a non-200 body to the detectors rather than dropping it.
        if (rc == 0 || resp.empty()) {
            FinishHTTPPing();
            return;
        }
        NetworkController::DetectControllerViaHTML(address, port, resp, [this, address](NetworkController* nc) {
            if (nc) {
                UpdateSystem(nc->typeId, nc->majorVersion, nc->minorVersion,
                             nc->systemMode, nc->ip, nc->hostname, nc->version,
                             nc->typeStr, nc->ranges, nc->uuid, false, nc->sendingMultiSync);
                ApplyPeerUUIDs(nc->peerUUIDs);
                delete nc;
            } else {
                UpdateSystem(kSysTypeUnknown, 0, 0, UNKNOWN_MODE, address,
                             address, "Unknown", "Unknown", "0-0", "Unknown", false, false);
            }
            FinishHTTPPing();
        });
    });
}

// Releases the in-flight slot and starts whatever is next.  Kept separate
// because the probe can end at either of two points above.
void MultiSync::FinishHTTPPing() {
    {
        std::unique_lock<std::mutex> lock(m_httpProbeLock);
        --m_httpPingsInFlight;
    }
    PumpHTTPPings();
}

// Answering a discover ping: one broadcast ping plus a unicast one to the
// asker.  This used to sleep up to 6ms on the main loop per discover ping
// (so the remotes' answers are spread out) and answer every one, so a stream
// of them stalled output and turned every packet into several.  The answer
// now goes out from a one-shot timer a few ms later, and every discover ping
// that arrives while one is pending joins it: one broadcast, plus a unicast to
// each distinct asker (bounded).
static std::mutex s_discoverReplyLock;
static std::set<std::string> s_discoverReplyTargets;
static bool s_discoverReplyArmed = false;

void MultiSync::QueueDiscoverReply(const std::string& address, const std::string& srcIp) {
    std::lock_guard<std::mutex> lock(s_discoverReplyLock);
    for (const std::string* a : { &address, &srcIp }) {
        if (!a->empty() && s_discoverReplyTargets.size() < 64) {
            s_discoverReplyTargets.insert(*a);
        }
    }
    if (s_discoverReplyArmed) {
        return;
    }
    s_discoverReplyArmed = true;
    // a slight random delay so all the remotes don't answer at the same time
    Timers::INSTANCE.addTimer("MultiSyncDiscoverReply", GetTimeMS() + 1 + FPPrand() % 6, [this]() {
        std::set<std::string> targets;
        {
            std::lock_guard<std::mutex> lock(s_discoverReplyLock);
            targets.swap(s_discoverReplyTargets);
            s_discoverReplyArmed = false;
        }
        Ping();
        for (const auto& t : targets) {
            PingSingleRemote(t.c_str(), 0);
        }
    });
}

void MultiSync::PingSingleRemote(const char* address, int discover) {
    MultiSyncSystem sys;

    sys.address = address;

    PingSingleRemote(sys, discover);
}

void MultiSync::PingSingleRemote(MultiSyncSystem& sys, int discover) {
    char outBuf[512];
    memset(outBuf, 0, sizeof(outBuf));
    int len;
    {
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        if (m_localSystems.empty()) {
            return;
        }
        len = CreatePingPacket(m_localSystems[0], outBuf, discover);
    }
    SendUnicastPacket(sys.address, outBuf, len, false);
}
int MultiSync::CreatePingPacket(MultiSyncSystem& sysInfo, char* outBuf, int discover) {
    ControlPkt* cpkt = (ControlPkt*)outBuf;
    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_PING;
    cpkt->extraDataLen = PING_V5_LEN;

    unsigned char* ed = (unsigned char*)(outBuf + 7);
    memset(ed, 0, cpkt->extraDataLen);

    ed[0] = 5;                    // ping version 5
    ed[1] = discover > 0 ? 1 : 0; // 0 = ping, 1 = discover
    ed[2] = sysInfo.type;
    ed[3] = (sysInfo.majorVersion & 0xFF00) >> 8;
    ed[4] = (sysInfo.majorVersion & 0x00FF);
    ed[5] = (sysInfo.minorVersion & 0xFF00) >> 8;
    ed[6] = (sysInfo.minorVersion & 0x00FF);
    ed[7] = sysInfo.fppMode;
    if (sysInfo.sendingMultiSync) {
        ed[7] |= 0x04;
    }
    ed[8] = sysInfo.ipa;
    ed[9] = sysInfo.ipb;
    ed[10] = sysInfo.ipc;
    ed[11] = sysInfo.ipd;

    strncpy((char*)(ed + 12), sysInfo.hostname.c_str(), 64);
    strncpy((char*)(ed + 77), sysInfo.version.c_str(), 40);
    strncpy((char*)(ed + 118), sysInfo.model.c_str(), 40);
    strncpy((char*)(ed + 159), sysInfo.ranges.c_str(), 120);
    // v4: appended after the whole v3 payload, which receivers that predate
    // it never read past.  "Unknown" is getSetting()'s answer for no UUID.
    if (sysInfo.uuid != "Unknown") {
        strncpy((char*)(ed + PING_V3_LEN), sysInfo.uuid.c_str(), PING_UUID_MAX);
    }
    // v5: the port this player's web UI is on, MSB first like the versions.
    int httpPort = s_localHTTPPort;
    ed[PING_V4_LEN] = (httpPort >> 8) & 0xFF;
    ed[PING_V4_LEN + 1] = httpPort & 0xFF;
    return sizeof(ControlPkt) + cpkt->extraDataLen;
}

// The most a sender may put after the ControlPkt header.  Receivers read each
// datagram into a MAX_MS_RCV_BUFSIZE buffer and drop anything that arrives
// truncated, so a larger packet is sent but never acted on.  Every sender
// checks against this one limit and refuses (with an error) rather than send
// something no remote will accept.
static constexpr size_t MAX_MS_PAYLOAD = MAX_MS_RCV_BUFSIZE - sizeof(ControlPkt);

// The sync senders below write filename into a SyncPkt within a 2048-byte
// outBuf; a filename that wouldn't fit in a packet must be rejected before the
// strcpy rather than silently truncated or overflowed.  sizeof(SyncPkt)
// already counts the filename's terminating NUL.
static bool FitsInSyncPacket(const std::string& filename) {
    return (sizeof(SyncPkt) + filename.length()) <= MAX_MS_PAYLOAD;
}

void MultiSync::SendSeqOpenPacket(const std::string& filename) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendSeqOpenPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send start packet but sync socket is not open.\n");
        return;
    }

    LogDebug(VB_SYNC, "SendSeqOpenPacket('%s')\n", filename.c_str());
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendSeqOpenPacket(filename);
    });
    __atomic_store_n(&m_lastFrame, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&m_lastFrameSent, -1, __ATOMIC_RELAXED);

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_OPEN;
    spkt->fileType = SYNC_FILE_SEQ;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

void MultiSync::SendSeqSyncStartPacket(const std::string& filename) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendSeqSyncStartPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send start packet but sync socket is not open.\n");
        return;
    }

    LogDebug(VB_SYNC, "SendSeqSyncStartPacket('%s')\n", filename.c_str());
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendSeqSyncStartPacket(filename);
    });
    __atomic_store_n(&m_lastFrame, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&m_lastFrameSent, -1, __ATOMIC_RELAXED);

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_START;
    spkt->fileType = SYNC_FILE_SEQ;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

/*
 *
 */
void MultiSync::SendSeqSyncStopPacket(const std::string& filename) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendSeqSyncStopPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }
    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send stop packet but sync socket is not open.\n");
        return;
    }
    LogDebug(VB_SYNC, "SendSeqSyncStopPacket(%s)\n", filename.c_str());

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendSeqSyncStopPacket(filename);
    });

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_STOP;
    spkt->fileType = SYNC_FILE_SEQ;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());

    __atomic_store_n(&m_lastFrame, -1, __ATOMIC_RELAXED);
    __atomic_store_n(&m_lastFrameSent, -1, __ATOMIC_RELAXED);
}

/*
 *
 */
void MultiSync::SendSeqSyncPacket(const std::string& filename, int frames, float seconds) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendSeqSyncPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }
    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send sync packet but sync socket is not open.\n");
        return;
    }
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendSeqSyncPacket(filename, frames, seconds);
    });
    // The output thread sends these while the sequence's open, start and
    // stop -- on the playlist's thread -- reset them, so every access is a
    // relaxed atomic one (the members are plain ints in a plugin-facing
    // header).
    __atomic_store_n(&m_lastFrame, frames, __ATOMIC_RELAXED);
    int diff = frames - __atomic_load_n(&m_lastFrameSent, __ATOMIC_RELAXED);
    if (frames > 32) {
        // after 32 frames, we send every 10
        //  that's either twice a second (50ms sequences) or 4 times (25ms)
        if (diff < 10) {
            return;
        }
    } else if (frames && diff < 4) {
        // under 32 frames, we send every 4
        return;
    }
    __atomic_store_n(&m_lastFrameSent, frames, __ATOMIC_RELAXED);

    // LogExcess: sent several times a second for the whole sequence, and a
    // LogDebug is always formatted into the crash ring.
    LogExcess(VB_SYNC, "SendSeqSyncPacket( '%s', %d, %.2f)\n",
             filename.c_str(), frames, seconds);
    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_SYNC;
    spkt->fileType = SYNC_FILE_SEQ;
    spkt->frameNumber = frames;
    spkt->secondsElapsed = seconds;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

void MultiSync::SendMediaOpenPacket(const std::string& filename) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendMediaOpenPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send start packet but sync socket is not open.\n");
        return;
    }
    LogDebug(VB_SYNC, "SendMediaOpenPacket('%s')\n", filename.c_str());

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendMediaOpenPacket(filename);
    });

    m_lastMediaHalfSecond = 0;

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_OPEN;
    spkt->fileType = SYNC_FILE_MEDIA;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}
void MultiSync::SendMediaPreparePacket(const std::string& filename) {
    if (filename.empty() || !FitsInSyncPacket(filename) || m_controlSock < 0) {
        return;
    }
    LogDebug(VB_SYNC, "SendMediaPreparePacket('%s')\n", filename.c_str());

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));
    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));
    InitControlPacket(cpkt);
    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();
    spkt->pktType = SYNC_PKT_PREPARE;
    spkt->fileType = SYNC_FILE_MEDIA;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());
    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

void MultiSync::SendMediaSyncStartPacket(const std::string& filename) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendMediaSyncStartPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send start packet but sync socket is not open.\n");
        return;
    }
    LogDebug(VB_SYNC, "SendMediaSyncStartPacket('%s')\n", filename.c_str());

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendMediaSyncStartPacket(filename);
    });

    m_lastMediaHalfSecond = 0;

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_START;
    spkt->fileType = SYNC_FILE_MEDIA;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

/*
 *
 */
void MultiSync::SendMediaSyncStopPacket(const std::string& filename) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendMediaSyncStopPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send stop packet but sync socket is not open.\n");
        return;
    }
    LogDebug(VB_SYNC, "SendMediaSyncStopPacket(%s)\n", filename.c_str());
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendMediaSyncStopPacket(filename);
    });

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_STOP;
    spkt->fileType = SYNC_FILE_MEDIA;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = 0;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

/*
 *
 */
void MultiSync::SendMediaSyncPacket(const std::string& filename, float seconds) {
    if (filename.empty()) {
        return;
    }
    if (!FitsInSyncPacket(filename)) {
        LogErr(VB_SYNC, "ERROR: SendMediaSyncPacket filename '%s' is too long to send\n", filename.c_str());
        return;
    }

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send sync packet but sync socket is not open.\n");
        return;
    }

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendMediaSyncPacket(filename, seconds);
    });

    int curTS = (seconds * 2.0f);
    if (m_lastMediaHalfSecond == curTS) {
        // not time to send
        return;
    }
    m_lastMediaHalfSecond = curTS;

    LogExcess(VB_SYNC, "SendMediaSyncPacket( '%s', %.2f)\n",
              filename.c_str(), seconds);

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    SyncPkt* spkt = (SyncPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_SYNC;
    cpkt->extraDataLen = sizeof(SyncPkt) + filename.length();

    spkt->pktType = SYNC_PKT_SYNC;
    spkt->fileType = SYNC_FILE_MEDIA;
    spkt->frameNumber = 0;
    spkt->secondsElapsed = seconds;
    strcpy(spkt->filename, filename.c_str());

    SendControlPacket(outBuf, sizeof(ControlPkt) + sizeof(SyncPkt) + filename.length());
}

void MultiSync::SendPluginData(const std::string& name, const uint8_t* data, int len) {
    if (name.empty()) {
        return;
    }
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendPluginData(name, data, len);
    });

    LogDebug(VB_SYNC, "SendPluginData('%s')\n", name.c_str());
    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send plugin data packet but control socket is not open.\n");
        return;
    }

    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    CommandPkt* epkt = (CommandPkt*)(outBuf + sizeof(ControlPkt));

    InitControlPacket(cpkt);
    int nlen = strlen(name.c_str()) + 1; // add the null
    if (len < 0 || ((size_t)nlen + (size_t)len) > MAX_MS_PAYLOAD) {
        LogErr(VB_SYNC, "ERROR: Plugin data packet for '%s' (%d bytes) is too large to send\n",
               name.c_str(), len);
        return;
    }
    cpkt->pktType = CTRL_PKT_PLUGIN;
    cpkt->extraDataLen = len + nlen;

    strcpy(epkt->command, name.c_str());
    memcpy(&epkt->command[nlen], data, len);

    SendControlPacket(outBuf, sizeof(ControlPkt) + len + nlen);
}

/*
 *
 */
void MultiSync::SendBlankingDataPacket(void) {
    LogDebug(VB_SYNC, "SendBlankingDataPacket()\n");

    if (m_controlSock < 0) {
        LogErr(VB_SYNC, "ERROR: Tried to send blanking data packet but control socket is not open.\n");
        return;
    }
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendBlankingDataPacket();
    });
    char outBuf[2048];
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;

    InitControlPacket(cpkt);

    cpkt->pktType = CTRL_PKT_BLANK;
    cpkt->extraDataLen = 0;

    SendControlPacket(outBuf, sizeof(ControlPkt));
}
void MultiSync::addMultiSyncPlugin(MultiSyncPlugin* p) {
    std::unique_lock<std::mutex> lock(m_pluginsLock);
    m_plugins.push_back(p);
}
// Once this returns, no thread is inside p: a plugin removes its hook in its
// shutdown() or destructor and is deleted, and its library unmapped, right
// after, while the output thread may be handing it a frame's sync packet.
void MultiSync::removeMultiSyncPlugin(MultiSyncPlugin* p) {
    std::unique_lock<std::mutex> lock(m_pluginsLock);
    auto a = std::find(m_plugins.begin(), m_plugins.end(), p);
    if (a != m_plugins.end()) {
        m_plugins.erase(a);
    }
    // Not a call of this thread's own: a plugin may remove its hook from inside
    // a callback, which cannot end before this returns.
    auto drained = [p]() {
        return std::none_of(s_pluginCalls.begin(), s_pluginCalls.end(), [p](const PluginCall& c) {
            return c.plugin == p && c.thread != std::this_thread::get_id();
        });
    };
    // Capped, in case the callback is itself waiting for this thread.
    if (!s_pluginCallDone.wait_for(lock, std::chrono::seconds(5), drained)) {
        lock.unlock();
        LogErr(VB_SYNC, "MultiSync plugin %p still in a callback 5 seconds after it was removed; carrying on, fppd may crash if it is freed now\n", (void*)p);
    }
}

/*
 *
 */
void MultiSync::ShutdownSync(void) {
    LogDebug(VB_SYNC, "ShutdownSync()\n");

    // Idempotent, like WLEDAudioSync::Cleanup(): fppd's shutdown calls this and
    // ~MultiSync() calls it again at static-destruction time, by which point the
    // global SettingsConfig may already be gone -- locking its destroyed mutex
    // would throw out of a noexcept destructor.  Unregistering is not a
    // barrier: listeners are called from a copy with no settings lock held, so
    // one may still be running ReloadSyncDestinations() on the settings-reload
    // thread, or be about to start.  Close the gate and wait for those to
    // finish before the sockets below are closed.
    if (!m_settingsListenersRemoved.exchange(true)) {
        for (const char* s : { "MultiSyncRemotes", "MultiSyncExtraRemotes",
                               "MultiSyncBroadcast", "MultiSyncMulticast", "MultiSyncUnicast",
                               "MultiSyncUnicastSubnets" }) {
            unregisterSettingsListener("MultiSync", s);
        }
        unregisterSettingsListener("MultiSync", "HTTPPort");
        std::unique_lock<std::mutex> lock(s_listenerQuiesceLock);
        s_listenersShutdown = true;
        s_listenerQuiesceCV.wait(lock, []() { return s_listenersInFlight == 0; });
    }

    {
        std::unique_lock<std::mutex> pluginLock(m_pluginsLock);
        auto plugins = m_plugins;
        pluginLock.unlock();
        for (auto a : plugins) {
            a->ShutdownSync();
        }
    }
    {
        std::unique_lock<std::mutex> pluginLock(m_pluginsLock);
        m_plugins.clear();
    }

    {
        // A lookup under way can't be waited for; what it finds is dropped.
        std::lock_guard<std::mutex> lock(s_commandLookups->lock);
        if (!s_commandLookups->waiting.empty() && !s_commandLookups->stopped) {
            LogWarn(VB_SYNC, "Stopping: commands for hosts that are still being looked up are not sent\n");
        }
        s_commandLookups->stopped = true;
    }

    std::unique_lock<std::mutex> lock(m_socketLock);
    if (m_broadcastSock >= 0) {
        close(m_broadcastSock);
        m_broadcastSock = -1;
    }

    if (m_controlSock >= 0) {
        close(m_controlSock);
        m_controlSock = -1;
    }

    if (m_twinklyDiscoverySock >= 0) {
        EPollManager::INSTANCE.removeFileDescriptor(m_twinklyDiscoverySock);
        close(m_twinklyDiscoverySock);
        m_twinklyDiscoverySock = -1;
    }

    if (m_receiveSock >= 0) {
        close(m_receiveSock);
        m_receiveSock = -1;
    }
}

/*
 *
 */
int MultiSync::OpenBroadcastSocket(void) {
    LogDebug(VB_SYNC, "OpenBroadcastSocket()\n");

    m_broadcastSock = OpenSocket(AF_INET, SOCK_DGRAM, 0);

    if (m_broadcastSock < 0) {
        LogErr(VB_SYNC, "Error opening MultiSync broadcast socket\n");
        WarningHolder::AddWarning(42, "MultiSync: could not open broadcast socket");
        return 0;
    }

    char loopch = 0;
    if (setsockopt(m_broadcastSock, IPPROTO_IP, IP_MULTICAST_LOOP, (char*)&loopch, sizeof(loopch)) < 0) {
        LogErr(VB_SYNC, "Error setting IP_MULTICAST_LOOP: \n",
               FPPstrerror(errno));
        return 0;
    }

    int broadcast = 1;
    if (setsockopt(m_broadcastSock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast)) < 0) {
        LogErr(VB_SYNC, "Error setting SO_BROADCAST: \n", FPPstrerror(errno));
        return 0;
    }

    return 1;
}

/*
 *
 */
int MultiSync::OpenControlSockets() {
    LogDebug(VB_SYNC, "OpenControlSockets()\n");
    std::unique_lock<std::mutex> openLock(s_controlSockOpenLock);
    if (m_controlSock >= 0) {
        return 1;
    }

    // Set the socket up fully before publishing it, so a sender never sees a
    // half-configured one, and a failed setsockopt() doesn't leave it behind
    // as if the open had succeeded.
    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);

    if (sock < 0) {
        LogErr(VB_SYNC, "Error opening MultiSync socket\n");
        WarningHolder::AddWarning(42, "MultiSync: could not open control socket");
        return 0;
    }

    char loopch = 0;
    if (setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, (char*)&loopch, sizeof(loopch)) < 0) {
        LogErr(VB_SYNC, "Error setting IP_MULTICAST_LOOP: %s\n",
               FPPstrerror(errno));
        close(sock);
        return 0;
    }

    {
        std::unique_lock<std::mutex> lock(m_socketLock);
        m_controlSock = sock;
    }
    // The destination reload resolves hostnames, so don't make other threads
    // wanting the socket wait on it; they can use the socket already.
    openLock.unlock();

    ReloadSyncDestinations();

    FillInInterfaces();

    return 1;
}

// Hands m_destAddr's new contents to the send path.  The caller holds
// m_socketLock: each mmsghdr points at its own element of m_destAddr, so the
// two vectors must be rebuilt together and never observed half-updated by
// SendControlPacketViaMsgs().
void MultiSync::SetSyncDestinations(std::vector<struct sockaddr_in>&& addrs) {
    m_destAddr = std::move(addrs);
    m_destMsgs.clear();
    m_destMsgs.reserve(m_destAddr.size());
    for (size_t x = 0; x < m_destAddr.size(); x++) {
        struct mmsghdr msg;
        memset(&msg, 0, sizeof(msg));

        msg.msg_hdr.msg_name = &m_destAddr[x];
        msg.msg_hdr.msg_namelen = sizeof(sockaddr_in);
        msg.msg_hdr.msg_iov = &m_destIovec;
        msg.msg_hdr.msg_iovlen = 1;
        msg.msg_len = 0;
        m_destMsgs.push_back(msg);
    }
    LogDebug(VB_SYNC, "%d Remote Sync systems configured\n",
             (int)m_destAddr.size());
}

// A remote entered by name that was still booting, or a network that wasn't
// up, when fppd started: look its name up again until it can be, and add it.
// Called on the main loop, about once a second.
void MultiSync::RetryUnresolvedRemotes() {
    // A reload on another thread holds this while it looks names up.  Don't
    // wait for it here, on the thread that reads the sync packets.
    std::unique_lock<std::mutex> updateLock(m_unicastUpdateLock, std::try_to_lock);
    if (!updateLock) {
        return;
    }

    std::map<std::string, uint32_t> found;
    bool running;
    {
        std::lock_guard<std::mutex> l(s_remoteLookups->lock);
        running = s_remoteLookups->running;
        found.swap(s_remoteLookups->found);
    }
    if (s_unresolvedRemotes.empty()) {
        return;
    }

    std::vector<struct sockaddr_in> addrs;
    for (auto& f : found) {
        // Not one that was taken off the list, or loaded, in the meantime
        if (s_unresolvedRemotes.erase(f.first)) {
            LogInfo(VB_SYNC, "Remote hostname %s can be looked up now, syncing it\n", f.first.c_str());
            struct sockaddr_in newRemote;
            memset(&newRemote, 0, sizeof(newRemote));
            newRemote.sin_family = AF_INET;
            newRemote.sin_port = htons(FPP_CTRL_PORT);
            newRemote.sin_addr.s_addr = f.second;
            addrs.push_back(newRemote);
        }
    }
    if (!addrs.empty()) {
        {
            std::unique_lock<std::mutex> lock(m_socketLock);
            addrs.insert(addrs.begin(), m_destAddr.begin(), m_destAddr.end());
            SetSyncDestinations(std::move(addrs));
        }
        updateLock.unlock();
        // It dedupes itself against m_destAddr; see ReloadSyncDestinations().
        if (m_sendUnicast) {
            UpdateUnicastDestinations();
        }
        return;
    }
    if (running) {
        return;
    }

    // Often, as a failed lookup is cached for 30 s and a new network address
    // empties that cache; in between this asks no name server.
    static long long lastLookup = 0;
    long long now = GetMonotonicTimeMS();
    if (now - lastLookup < REMOTE_LOOKUP_INTERVAL_MS) {
        return;
    }
    lastLookup = now;

    std::lock_guard<std::mutex> l(s_remoteLookups->lock);
    s_remoteLookups->running = true;
    try {
        // Detached, and holding only the shared results: a lookup still
        // stalled when fppd stops must not hold it up.
        std::thread([state = s_remoteLookups, names = s_unresolvedRemotes]() {
            SetThreadName("FPP-SyncLookup");
            for (auto& name : names) {
                uint32_t address = 0;
                if (ResolveHostToIPv4(name, address)) {
                    // Each at once: the next name may stall for seconds
                    std::lock_guard<std::mutex> l(state->lock);
                    state->found[name] = address;
                }
            }
            std::lock_guard<std::mutex> l(state->lock);
            state->running = false;
        }).detach();
    } catch (const std::system_error&) {
        s_remoteLookups->running = false; // tried again at the next interval
    }
}

void MultiSync::ReloadSyncDestinations() {
    // Same lock UpdateUnicastDestinations() uses, for the same reason: the
    // resolve step below is slow and runs without m_socketLock, so two
    // overlapping reloads could otherwise finish out of order and leave the
    // older result in place.  Holding it also keeps UpdateUnicastDestinations()
    // from reading m_destAddr for its dedupe set mid-swap.  Nothing in this
    // function may take m_systemsLock while it is held; it is released before
    // the UpdateUnicastDestinations() call at the end, which snapshots the
    // remote list under m_systemsLock and then takes this lock itself.
    std::unique_lock<std::mutex> updateLock(m_unicastUpdateLock);

    std::set<std::string> remotes;
    AddRemotesFromSetting("MultiSyncRemotes", remotes);
    AddRemotesFromSetting("MultiSyncExtraRemotes", remotes);

    // Assign rather than |=: this runs again on every settings change, so a
    // method the user just turned off has to go back to false.
    bool sendBroadcast = getSettingInt("MultiSyncBroadcast") != 0;
    bool sendMulticast = getSettingInt("MultiSyncMulticast") != 0;
    bool sendUnicast = getSettingInt("MultiSyncUnicast") != 0;
    if (remotes.empty() && !sendBroadcast && !sendMulticast && !sendUnicast && m_multiSyncEnabled) {
        // No explicit remotes or send method configured; default to multicast.
        // A list that names no host (only quotes or commas, which is how the
        // old UI saved an empty one) counts as no remotes.
        sendMulticast = true;
    }

    // Resolve into a local list first: getaddrinfo() below is an unbounded
    // network lookup and must not run while m_socketLock is held, since that
    // lock is taken by the send path on the output thread every frame.
    std::vector<struct sockaddr_in> newAddrs;
    s_unresolvedRemotes.clear();
    for (auto& s : remotes) {
        LogDebug(VB_SYNC, "Setting up Remote Sync for %s\n", s.c_str());
        struct sockaddr_in newRemote;
        memset(&newRemote, 0, sizeof(newRemote));

        newRemote.sin_family = AF_INET;
        newRemote.sin_port = htons(FPP_CTRL_PORT);

        // A letter (or a space) means this is a hostname and has to be resolved;
        // anything else is a dotted-quad to parse directly.  The test used to
        // read `... == s.end()`, i.e. "contains no letters", which is backwards:
        // hostnames took the inet_addr() path, came back INADDR_NONE, and were
        // then installed as a destination of 255.255.255.255 -- so every entry
        // that wasn't already an IP address quietly broadcast its sync packets.
        bool isHostname = std::find_if(s.begin(), s.end(), [](char c) { return (isalpha(c) || (c == ' ')); }) != s.end();
        bool valid = true;
        if (isHostname) {
            // Reentrant and cached, unlike gethostbyname(), which shares a
            // single static hostent across the process.
            uint32_t resolved = 0;
            if (!ResolveHostToIPv4(s, resolved)) {
                LogErr(VB_SYNC,
                       "Error looking up Remote hostname: %s\n",
                       s.c_str());
                valid = false;
                s_unresolvedRemotes.insert(s);
            } else {
                newRemote.sin_addr.s_addr = resolved;
            }
        } else {
            newRemote.sin_addr.s_addr = inet_addr(s.c_str());
            if (newRemote.sin_addr.s_addr == INADDR_NONE) {
                LogErr(VB_SYNC, "Error parsing Remote IP address: %s\n", s.c_str());
                valid = false;
            }
        }
        if (valid) {
            newAddrs.push_back(newRemote);
        }
    }

    m_sendBroadcast = sendBroadcast;
    m_sendMulticast = sendMulticast;
    m_sendUnicast = sendUnicast;

    {
        std::unique_lock<std::mutex> lock(m_socketLock);
        SetSyncDestinations(std::move(newAddrs));

        if (!sendUnicast) {
            // "Send to ALL KNOWN remotes" is off, so drop that list rather than
            // leaving a stale copy behind for the next time it is turned on.
            m_unicastDestMsgs.clear();
            m_unicastDestAddr.clear();
        }
    }
    updateLock.unlock();

    // Rebuild the "all known remotes" list too: it dedupes itself against
    // m_destAddr, which just changed.  Must run with both locks released --
    // UpdateUnicastDestinations() snapshots the remote list under m_systemsLock
    // and then takes m_unicastUpdateLock and m_socketLock itself.
    if (sendUnicast) {
        UpdateUnicastDestinations();
    }
}

// Malformed control packets come from whatever else is on the MultiSync port
// (another program, an incompatible version), as fast as it sends them, and
// each was logged with a hex dump: a line or more per packet.  Log the first
// few in each minute, then say how many more were ignored.
static std::mutex badPacketLock;
static long long badPacketWindowMS = 0;
static int badPacketsLogged = 0;
static int badPacketsSuppressed = 0;
static constexpr int BAD_PACKETS_LOGGED_PER_MINUTE = 5;

static bool ShouldLogBadPacket() {
    std::lock_guard<std::mutex> l(badPacketLock);
    long long now = GetMonotonicTimeMS();
    if (!badPacketWindowMS || now - badPacketWindowMS >= 60000) {
        if (badPacketsSuppressed) {
            LogWarn(VB_SYNC, "%d more malformed MultiSync packets ignored in the last minute\n", badPacketsSuppressed);
        }
        badPacketWindowMS = now ? now : 1;
        badPacketsLogged = 0;
        badPacketsSuppressed = 0;
    }
    if (badPacketsLogged < BAD_PACKETS_LOGGED_PER_MINUTE) {
        badPacketsLogged++;
        return true;
    }
    badPacketsSuppressed++;
    return false;
}

// Undelivered sync packets since the last log line about them, and when that
// was (GetMonotonicTimeMS()).  Guarded by m_socketLock; file-static rather
// than members because MultiSync's layout is plugin ABI.  A remote that is
// gone stays gone: logging every failed packet wrote a line per sync packet
// (several a second) to the SD card for the whole show.
static int undeliveredSinceLog = 0;
static long long undeliveredLoggedAt = 0;
static constexpr long long UNDELIVERED_LOG_INTERVAL_MS = 60000;

// The same for the broadcast and multicast sends (ENOBUFS on Wi-Fi, an
// interface that is down or firewalled): logged when it starts, then once a
// minute with a count, rather than for every sync packet on every interface.
// Callers hold m_socketLock.
static int sendFailuresSinceLog = 0;
static long long sendFailureLoggedAt = 0;

static void LogSendFailure(int err) {
    sendFailuresSinceLog++;
    long long now = GetMonotonicTimeMS();
    if (!sendFailureLoggedAt || now - sendFailureLoggedAt >= UNDELIVERED_LOG_INTERVAL_MS) {
        LogErr(VB_SYNC, "Error: Unable to send packet: %s (%d failed sends%s)\n", FPPstrerror(err),
               sendFailuresSinceLog, sendFailureLoggedAt ? " in the last minute" : "");
        sendFailuresSinceLog = 0;
        sendFailureLoggedAt = now ? now : 1;
    }
}

// How long one sync send may keep retrying a destination whose socket buffer is
// full, before skipping it.  These sends run on the channel output thread ahead
// of the frame's channel data, and under m_socketLock, which the main loop's
// media sync sends also take -- so the bound covers both.  See
// SendControlPacketViaMsgs() for why a dropped sync packet is the cheap side.
static constexpr long long SEND_BUDGET_MS = 2;

// One datagram, never blocking for longer than the budget left since startTime.
// A blocking sendto() here once waited for good: Wi-Fi stopped transmitting
// mid-show, the multicast socket's buffer filled, and the channel output thread
// slept in sendto() holding m_socketLock while the main loop queued up behind
// it -- all pixel output froze until a power cycle (issue #3072).
// Returns 0, or the errno of the failed send.
static int SendDatagramBounded(int sock, const void* buf, int len, const struct sockaddr_in& addr,
                               long long startTime) {
    while (true) {
        if (sendto(sock, buf, len, MSG_DONTWAIT, (const struct sockaddr*)&addr, sizeof(addr)) >= 0) {
            return 0;
        }
        int err = errno;
        bool transient = err == EAGAIN || err == EWOULDBLOCK || err == ENOBUFS;
        if (!transient || (GetMonotonicTimeMS() - startTime) >= SEND_BUDGET_MS) {
            return err;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
}

void MultiSync::SendControlPacketViaMsgs(std::vector<struct mmsghdr>& msgs, struct iovec& iovec, void* outBuf, int len) {
    // The msgs vector (and the sockaddrs its entries point at) may be rebuilt
    // concurrently by UpdateUnicastDestinations(), so read its size, point the
    // shared iovec at our buffer, and send all while holding m_socketLock.
    std::unique_lock<std::mutex> lock(m_socketLock);
    int msgCount = msgs.size();
    if (msgCount == 0) {
        return;
    }
    iovec.iov_base = outBuf;
    iovec.iov_len = len;

    // sendmmsg stops at the first message it cannot send and reports how many
    // it did send, so each pass simply resumes at the destination that stopped
    // it.
    //
    // This runs on the channel output thread ahead of the frame's channel data,
    // so the whole call is bounded well inside a frame.  The bound matters more
    // than it looks: a remote that has dropped off the LAN leaves its neighbour
    // entry unresolved, and the kernel then answers sends to it with EAGAIN
    // (not EHOSTUNREACH) for as long as it is gone - measured here at ~97% of
    // sends.  Retrying that for long turns one dead remote into a per-frame
    // stall for every controller, which is exactly what the budget prevents.
    // A skipped sync packet is cheap by comparison: the next frame sends another.
    int outputCount = 0;
    int undelivered = 0;
    // monotonic: on the wall clock a step back during the budget kept this
    // loop retrying, on the channel output thread, for the size of the step
    long long startTime = GetMonotonicTimeMS();
    while (outputCount < msgCount) {
        int sent = sendmmsg(m_controlSock, &msgs[outputCount], msgCount - outputCount, MSG_DONTWAIT);
        if (sent > 0) {
            outputCount += sent;
            continue;
        }
        bool transient = (sent == 0) || errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOBUFS;
        if (transient && (GetMonotonicTimeMS() - startTime) < SEND_BUDGET_MS) {
            // Genuine buffer pressure clears in well under the budget.
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            continue;
        }
        // Either a hard error for this destination, or it is still refusing the
        // packet after the budget.  Step past it rather than retrying or
        // bailing out entirely, so the remaining healthy remotes still get this
        // frame's packet - one unreachable remote must not desync the rest.
        ++outputCount;
        ++undelivered;
    }
    if (undelivered) {
        int err = errno;
        undeliveredSinceLog += undelivered;
        long long now = GetMonotonicTimeMS();
        if (!undeliveredLoggedAt || now - undeliveredLoggedAt >= UNDELIVERED_LOG_INTERVAL_MS) {
            LogErr(VB_SYNC, "Error: Unable to send multisync packet: %s   (%d/%d sent; %d undelivered %s)\n",
                   FPPstrerror(err), msgCount - undelivered, msgCount, undeliveredSinceLog,
                   undeliveredLoggedAt ? "in the last minute" : "");
            undeliveredSinceLog = 0;
            undeliveredLoggedAt = now ? now : 1;
        }
    }
}

// A broadcast is looped back to this host's own sockets (multicast is not:
// IP_MULTICAST_LOOP is off).  An FPP command sent to all hosts is already run
// locally by its sender, and plugin data is meant for the other hosts, so the
// copy that comes back must not be dispatched a second time.  Remember what
// was just sent and drop the matching echo.  Only those two types: other
// local senders (scripts, tools, tests on this box) still get through.
static std::mutex s_ownSendsLock;
static std::deque<std::pair<size_t, long long>> s_ownSends; // hash, monotonic ms

static bool IsEchoCandidate(const void* buf, int len) {
    if (len < (int)sizeof(ControlPkt)) {
        return false;
    }
    uint8_t type = ((const ControlPkt*)buf)->pktType;
    return type == CTRL_PKT_FPPCOMMAND || type == CTRL_PKT_PLUGIN;
}
static size_t HashPacket(const void* buf, int len) {
    return std::hash<std::string_view>{}(std::string_view((const char*)buf, len));
}
static void RememberOwnSend(const void* buf, int len) {
    long long now = GetMonotonicTimeMS();
    std::lock_guard<std::mutex> lock(s_ownSendsLock);
    while (!s_ownSends.empty() && (s_ownSends.size() >= 64 || now - s_ownSends.front().second > 2000)) {
        s_ownSends.pop_front();
    }
    s_ownSends.emplace_back(HashPacket(buf, len), now);
}
static bool IsOwnEcho(const void* buf, int len) {
    size_t h = HashPacket(buf, len);
    long long now = GetMonotonicTimeMS();
    std::lock_guard<std::mutex> lock(s_ownSendsLock);
    for (auto it = s_ownSends.begin(); it != s_ownSends.end(); ++it) {
        if (it->first == h && now - it->second <= 2000) {
            s_ownSends.erase(it);
            return true;
        }
    }
    return false;
}

void MultiSync::SendControlPacket(void* outBuf, int len) {
    if (WillLog(LOG_EXCESSIVE, VB_SYNC)) {
        LogExcess(VB_SYNC, "SendControlPacket()\n");
        HexDump("Sending Control packet with contents:", outBuf, len, VB_SYNC);
    }

    // Statically-configured unicast remotes (MultiSyncRemotes/ExtraRemotes).
    SendControlPacketViaMsgs(m_destMsgs, m_destIovec, outBuf, len);

    // All known FPP remotes in Remote mode (MultiSyncUnicast setting).
    if (m_sendUnicast) {
        SendControlPacketViaMsgs(m_unicastDestMsgs, m_unicastDestIovec, outBuf, len);
    }
    if (m_sendMulticast) {
        SendMulticastPacket(outBuf, len);
    }
    if (m_sendBroadcast) {
        SendBroadcastPacket(outBuf, len);
    }
}

void MultiSync::UpdateUnicastDestinations() {
    // Snapshot the addresses to resolve while holding m_systemsLock only
    // briefly, then release it before the rebuild.  The rebuild takes
    // m_unicastUpdateLock, which must never be acquired while m_systemsLock is
    // held (see the overload below), so the snapshot and the rebuild cannot
    // share a lock scope.
    std::vector<std::string> addrsToResolve;
    {
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        for (auto& sys : m_remoteSystems) {
            if (sys.supportsUnicast) {
                addrsToResolve.push_back(sys.address);
            }
        }
    }
    UpdateUnicastDestinations(addrsToResolve);
}

void MultiSync::UpdateUnicastDestinations(const std::vector<std::string>& addrsToResolve) {
    // Serialize rebuilds against each other -- DNS resolution below happens
    // without any other lock held, so without this, two overlapping calls could
    // interleave and the slower resolution could finish last and clobber a
    // newer result.  Callers must not hold m_systemsLock here: ReloadSyncDestinations()
    // holds this lock and its tail reaches m_systemsLock through the no-arg
    // overload, so taking the two in the other order would deadlock.
    std::unique_lock<std::mutex> updateLock(m_unicastUpdateLock);

    // getaddrinfo() (via GetIPForHost()) is an unbounded, potentially slow
    // DNS/mDNS lookup, which is why the caller resolves from a snapshot rather
    // than iterating m_remoteSystems here: resolving under m_systemsLock used to
    // stall every other m_systemsLock caller (notably the frequently-polled
    // GetSystems()) for as long as the lookup took.  GetIPForHost() itself is
    // reentrant/thread-safe, so it's fine to call without any MultiSync lock held.
    // Optional subnet filter: with one set, only remotes inside it are
    // unicast to.  Empty (the default) means every known remote.  If no
    // entry parses, the filter is treated as unset rather than silencing
    // every remote over a typo.
    auto subnetFilter = ParseUnicastSubnetFilter();
    std::vector<struct sockaddr_in> newAddrs;
    for (auto& address : addrsToResolve) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(FPP_CTRL_PORT);

        std::string ipAd = address;
        if (GetIPForHost(ipAd)) {
            addr.sin_addr.s_addr = inet_addr(ipAd.c_str());
        } else {
            addr.sin_addr.s_addr = inet_addr(address.c_str());
        }
        // Skip anything that didn't resolve to a usable IPv4 address
        // (e.g. an IPv6-only peer); sockaddr_in can't represent it.
        if (addr.sin_addr.s_addr == INADDR_NONE || addr.sin_addr.s_addr == 0) {
            continue;
        }
        if (!subnetFilter.empty() &&
            std::none_of(subnetFilter.begin(), subnetFilter.end(), [&addr](const auto& f) {
                return (addr.sin_addr.s_addr & f.second) == f.first;
            })) {
            LogDebug(VB_SYNC, "Not unicasting MultiSync to %s: outside MultiSyncUnicastSubnets\n",
                     address.c_str());
            continue;
        }
        newAddrs.push_back(addr);
    }

    // Build the new sockaddr list, then swap it into place under m_socketLock.
    // m_socketLock is the innermost lock here and is never held while acquiring
    // m_systemsLock, matching the m_systemsLock -> m_socketLock order used by Ping().
    std::unique_lock<std::mutex> lock(m_socketLock);
    // Skip any address already covered by the statically-configured remote list
    // (m_destAddr, rebuilt by ReloadSyncDestinations(), which holds the same
    // m_unicastUpdateLock we hold here while it swaps) so
    // a remote that is both individually selected for unicast AND picked up by
    // "all known remotes" only receives each packet once.  The same set also
    // dedupes the all-known list against itself (e.g. a remote known under both
    // a hostname and an IP).
    std::set<uint32_t> seen;
    for (auto& s : m_destAddr) {
        seen.insert(s.sin_addr.s_addr);
    }
    m_unicastDestAddr.clear();
    m_unicastDestAddr.reserve(newAddrs.size());
    for (auto& addr : newAddrs) {
        if (seen.insert(addr.sin_addr.s_addr).second) {
            m_unicastDestAddr.push_back(addr);
        }
    }
    m_unicastDestMsgs.clear();
    m_unicastDestMsgs.reserve(m_unicastDestAddr.size());
    for (size_t x = 0; x < m_unicastDestAddr.size(); x++) {
        struct mmsghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_hdr.msg_name = &m_unicastDestAddr[x];
        msg.msg_hdr.msg_namelen = sizeof(sockaddr_in);
        msg.msg_hdr.msg_iov = &m_unicastDestIovec;
        msg.msg_hdr.msg_iovlen = 1;
        msg.msg_len = 0;
        m_unicastDestMsgs.push_back(msg);
    }
    LogDebug(VB_SYNC, "%d unicast MultiSync destinations (all known remotes)\n",
             (int)m_unicastDestMsgs.size());
}
void MultiSync::SendBroadcastPacket(void* outBuf, int len) {
    if (WillLog(LOG_EXCESSIVE, VB_SYNC)) {
        HexDump("Sending Broadcast packet with contents:", outBuf, len, VB_SYNC);
    }

    bool echoes = IsEchoCandidate(outBuf, len);
    std::unique_lock<std::mutex> lock(m_socketLock);
    long long startTime = GetMonotonicTimeMS();
    for (auto& a : m_interfaces) {
        struct sockaddr_in bda;
        memset((void*)&bda, 0, sizeof(struct sockaddr_in));
        bda.sin_family = AF_INET;
        bda.sin_port = htons(FPP_CTRL_PORT);
        bda.sin_addr.s_addr = a.second.broadcastAddress;

        // One datagram per interface, and each comes back to us: remember
        // each one, or the second interface's echo runs the command again.
        if (echoes) {
            RememberOwnSend(outBuf, len);
        }

        if (int err = SendDatagramBounded(m_broadcastSock, outBuf, len, bda, startTime))
            LogSendFailure(err);
    }
}
void MultiSync::SendMulticastPacket(void* outBuf, int len) {
    std::unique_lock<std::mutex> lock(m_socketLock);
    long long startTime = GetMonotonicTimeMS();
    for (auto& a : m_interfaces) {
        struct sockaddr_in bda;
        memset((void*)&bda, 0, sizeof(struct sockaddr_in));
        bda.sin_family = AF_INET;
        bda.sin_port = htons(FPP_CTRL_PORT);
        bda.sin_addr.s_addr = MULTISYNC_MULTICAST_ADD;

        if (a.second.multicastSocket == -1) {
            // create the socket
            a.second.multicastSocket = OpenSocket(AF_INET, SOCK_DGRAM, 0);

            if (a.second.multicastSocket < 0) {
                LogErr(VB_SYNC, "Error opening Multicast socket for %s\n", a.second.interfaceName.c_str());
            } else {
                char loopch = 0;
                if (setsockopt(a.second.multicastSocket, IPPROTO_IP, IP_MULTICAST_LOOP, (char*)&loopch, sizeof(loopch)) < 0) {
                    LogErr(VB_SYNC, "Error setting IP_MULTICAST_LOOP for %s: %s\n", a.second.interfaceName.c_str(), FPPstrerror(errno));
                }
#ifdef PLATFORM_OSX
                int idx = if_nametoindex(a.second.interfaceName.c_str());
                if (setsockopt(a.second.multicastSocket, IPPROTO_IP, IP_BOUND_IF, &idx, sizeof(idx)) < 0) {
                    LogErr(VB_SYNC, "Error setting IP_MULTICAST Device for %s: %s\n", a.second.interfaceName.c_str(), FPPstrerror(errno));
                }
#else
                if (setsockopt(a.second.multicastSocket, SOL_SOCKET, SO_BINDTODEVICE, a.second.interfaceName.c_str(), a.second.interfaceName.size()) < 0) {
                    LogErr(VB_SYNC, "Error setting IP_MULTICAST Device for %s: %s\n", a.second.interfaceName.c_str(), FPPstrerror(errno));
                }
#endif
            }
        }

        if (a.second.multicastSocket >= 0) {
            if (int err = SendDatagramBounded(a.second.multicastSocket, outBuf, len, bda, startTime))
                LogSendFailure(err);
        }
    }
}
int MultiSync::SendUnicastPacket(const std::string& address, void* outBuf, int len, bool retry) {
    if (WillLog(LOG_EXCESSIVE, VB_SYNC)) {
        LogExcess(VB_SYNC, "SendControlPacket()\n");
        HexDump("Sending Control packet with contents:", outBuf, len, VB_SYNC);
    }
    struct sockaddr_in dest_addr;
    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.sin_family = AF_INET;

    std::string ipAd = address;
    if (GetIPForHost(ipAd)) {
        dest_addr.sin_addr.s_addr = inet_addr(ipAd.c_str());
    } else {
        dest_addr.sin_addr.s_addr = inet_addr(address.c_str());
    }
    dest_addr.sin_port = htons(FPP_CTRL_PORT);
    std::unique_lock<std::mutex> lock(m_socketLock);
    // A start time of 0 leaves no budget, so one attempt
    long long startTime = retry ? GetMonotonicTimeMS() : 0;
    if (m_controlSock >= 0) {
        return SendDatagramBounded(m_controlSock, outBuf, len, dest_addr, startTime);
    }
    int uSock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (uSock < 0) {
        int err = errno;
        LogErr(VB_SYNC, "Error opening Unicast socket\n");
        return err;
    }
    int err = SendDatagramBounded(uSock, outBuf, len, dest_addr, startTime);
    close(uSock);
    return err;
}

bool MultiSync::FillInInterfaces() {
    struct ifaddrs *interfaces, *tmp;
    getifaddrs(&interfaces);
    tmp = interfaces;

    bool change = false;
    // An interface can hold its 169.254 fallback and a DHCP/static address at
    // the same time.  Only one is kept per interface, so prefer the routable
    // one, whatever order getifaddrs() lists them in.
    std::set<std::string> haveRoutable;

    std::unique_lock<std::mutex> lock(m_socketLock);
    std::map<std::string, std::string> before;
    for (auto& [name, info] : m_interfaces) {
        before[name] = info.interfaceAddress;
    }
    while (tmp) {
        if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET) {
            // Check if interface is UP and RUNNING before adding it
            if (isSupportedForMultisync("", tmp->ifa_name) && 
                (tmp->ifa_flags & IFF_UP) && 
                (tmp->ifa_flags & IFF_RUNNING)) {
                // skip the usb* interfaces as we won't support multisync on those
#ifdef PLATFORM_OSX
                struct sockaddr_in* ba = (struct sockaddr_in*)(tmp->ifa_dstaddr);
#else
                struct sockaddr_in* ba = (struct sockaddr_in*)(tmp->ifa_ifu.ifu_broadaddr);
#endif
                struct sockaddr_in* sa = (struct sockaddr_in*)(tmp->ifa_addr);
                char abuf[INET_ADDRSTRLEN] = {0};
                inet_ntop(AF_INET, &sa->sin_addr, abuf, sizeof(abuf));
                if (IsIPv4LinkLocal(abuf) && haveRoutable.contains(tmp->ifa_name)) {
                    tmp = tmp->ifa_next;
                    continue;
                }
                if (!IsIPv4LinkLocal(abuf)) {
                    haveRoutable.insert(tmp->ifa_name);
                }

                NetInterfaceInfo& info = m_interfaces[tmp->ifa_name];
                change |= info.interfaceName == "";
                info.interfaceName = tmp->ifa_name;
                info.interfaceAddress = abuf;
                info.address = sa->sin_addr.s_addr;
                info.broadcastAddress = ba->sin_addr.s_addr;
            }
        } else if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET6) {
            // FIXME for ipv6 multisync
        }
        tmp = tmp->ifa_next;
    }
    freeifaddrs(interfaces);
    for (auto& [name, info] : m_interfaces) {
        auto it = before.find(name);
        change |= it == before.end() || it->second != info.interfaceAddress;
    }
    return change;
}
bool MultiSync::RemoveInterface(const std::string& interface) {
    std::unique_lock<std::mutex> lock(m_socketLock);
    auto it = m_interfaces.find(interface);
    if (it != m_interfaces.end()) {
        LogDebug(VB_SYNC, "Removing interface %s - %s\n", it->second.interfaceName.c_str(), it->second.interfaceAddress.c_str());

        struct ip_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr.s_addr = inet_addr(MULTISYNC_MULTICAST_ADDRESS);
        mreq.imr_interface.s_addr = it->second.address;
        int rc = 0;
        if ((rc = setsockopt(m_receiveSock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq))) < 0) {
            LogDebug(VB_SYNC, "   Did not drop Multicast membership for interface %s - %s\n", it->second.interfaceName.c_str(), it->second.interfaceAddress.c_str());
        }
        m_interfaces.erase(it);
        return true;
    }
    return false;
}

/*
 *
 */
void MultiSync::InitControlPacket(ControlPkt* pkt) {
    bzero(pkt, sizeof(ControlPkt));

    pkt->fppd[0] = 'F';
    pkt->fppd[1] = 'P';
    pkt->fppd[2] = 'P';
    pkt->fppd[3] = 'D';
    pkt->pktType = 0;
    pkt->extraDataLen = 0;
}

/*
 *
 */
int MultiSync::OpenReceiveSocket(void) {
    LogDebug(VB_SYNC, "OpenReceiveSocket()\n");

    int UniverseOctet[2];
    int i;
    char strMulticastGroup[16];

    /* set up socket */
    m_receiveSock = OpenSocket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (m_receiveSock < 0) {
        LogErr(VB_SYNC, "Error opening Receive socket; %s\n", FPPstrerror(errno));
        WarningHolder::AddWarning(42, "MultiSync: could not open receive socket");
        return 0;
    }
    LogDebug(VB_SYNC, "Receive socket: %d\n", m_receiveSock);

    // The default buffer (212992 bytes) holds about 166 datagrams -- each
    // costs ~1.3KB of it whatever its size -- so any stall of the main loop
    // (an output reload, a burst of pings from a large show) dropped sync and
    // ping packets in the kernel.  1MB (the kernel doubles it) holds ~1600.
    // A plain SO_RCVBUF is clamped to rmem_max, which only fppinit raises (to
    // 8MB): where it hasn't run, the request came back at the default.  So
    // force it first, as the bridge sockets do (fppd runs as root).
    int rcvBuf = 1024 * 1024;
    bool forced = false;
#ifdef SO_RCVBUFFORCE
    forced = setsockopt(m_receiveSock, SOL_SOCKET, SO_RCVBUFFORCE, &rcvBuf, sizeof(rcvBuf)) == 0;
#endif
    if (!forced && setsockopt(m_receiveSock, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf)) < 0) {
        LogWarn(VB_SYNC, "Error setting SO_RCVBUF on the receive socket; %s\n", FPPstrerror(errno));
    }

    bzero((char*)&m_receiveSrcAddr, sizeof(m_receiveSrcAddr));
    m_receiveSrcAddr.sin_family = AF_INET;
    m_receiveSrcAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    m_receiveSrcAddr.sin_port = htons(FPP_CTRL_PORT);

    int optval = 1;
    if (setsockopt(m_receiveSock, SOL_SOCKET, SO_REUSEPORT, &optval, sizeof(optval)) < 0) {
        LogErr(VB_SYNC, "Error turning on SO_REUSEPORT; %s\n", FPPstrerror(errno));
        return 0;
    }

    // Bind the socket to address/port
    if (bind(m_receiveSock, (struct sockaddr*)&m_receiveSrcAddr, sizeof(m_receiveSrcAddr)) < 0) {
        LogErr(VB_SYNC, "Error binding socket; %s\n", FPPstrerror(errno));
        WarningHolder::AddWarning(42, "MultiSync: could not bind receive socket (port in use?)");
        return 0;
    }

    if (setsockopt(m_receiveSock, IPPROTO_IP, IP_PKTINFO, &optval, sizeof(optval)) < 0) {
        LogErr(VB_SYNC, "Error calling setsockopt; %s\n", FPPstrerror(errno));
        return 0;
    }

    if (getFPPmode() == REMOTE_MODE) {
        int remoteOffsetInt = getSettingInt("remoteOffset");
        if (remoteOffsetInt)
            m_remoteOffset = (float)remoteOffsetInt * -0.001;
        else
            m_remoteOffset = 0.0;

        LogDebug(VB_SYNC, "Using remoteOffset of %.3f\n", m_remoteOffset);
    }

    memset(rcvMsgs, 0, sizeof(rcvMsgs));
    for (int i = 0; i < MAX_MS_RCV_MSG; i++) {
        rcvIovecs[i].iov_base = rcvBuffers[i];
        rcvIovecs[i].iov_len = MAX_MS_RCV_BUFSIZE;
        rcvMsgs[i].msg_hdr.msg_iov = &rcvIovecs[i];
        rcvMsgs[i].msg_hdr.msg_iovlen = 1;
        rcvMsgs[i].msg_hdr.msg_name = &rcvSrcAddr[i];
        rcvMsgs[i].msg_hdr.msg_namelen = sizeof(struct sockaddr_storage);
        rcvMsgs[i].msg_hdr.msg_control = &rcvCmbuf[i];
        rcvMsgs[i].msg_hdr.msg_controllen = 0x100;
    }

    setupMulticastReceive(false);
    return 1;
}
bool MultiSync::isSupportedForMultisync(const char* address, const char* intface) {
    if (strlen(address) > 3 && address[0] == '1' && address[1] == '2' && address[2] == '7') {
        // the entire 127.* subnet is localhost
        return false;
    }
    if (!strncmp(intface, "usb", 3) || !strcmp(intface, "lo") || !strncmp(intface, "tether", 6) || !strncmp(intface, "SoftAp", 6)) {
        return false;
    }
    return true;
}

void MultiSync::setupMulticastReceive(bool cycle) {
    LogDebug(VB_SYNC, "setupMulticastReceive()\n");
    // loop through all the interfaces and subscribe to the group
    std::unique_lock<std::mutex> lock(m_socketLock);
    for (auto& a : m_interfaces) {
        LogDebug(VB_SYNC, "   Adding interface %s - %s\n", a.second.interfaceName.c_str(), a.second.interfaceAddress.c_str());
        struct ip_mreq mreq;
        memset(&mreq, 0, sizeof(mreq));
        mreq.imr_multiaddr.s_addr = inet_addr(MULTISYNC_MULTICAST_ADDRESS);
        mreq.imr_interface.s_addr = a.second.address;
        int rc = 0;
        if (cycle) {
            setsockopt(m_receiveSock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
        }
        if ((rc = setsockopt(m_receiveSock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq))) < 0) {
            if (m_broadcastSock < 0) {
                // first time through, log as warning, otherwise error is likely due to already being subscribed
                LogWarn(VB_SYNC, "   Could not setup Multicast Group for interface %s    rc: %d\n", a.second.interfaceName.c_str(), rc);
            } else {
                LogDebug(VB_SYNC, "   Could not setup Multicast Group for interface %s    rc: %d\n", a.second.interfaceName.c_str(), rc);
            }
        }
    }
}

// True if a later message in this recvmmsg batch supersedes message i (same
// sync file type and sync packet type), so only the newest need be acted on.
// Entries are one per received message, with a null buffer for messages that
// were not received or are too short to hold a ControlPkt, so the indexes line
// up with the msg indexes the caller uses.  Only packets long enough to hold
// the SyncPkt that follows the header can be compared.
static bool shouldSkipPacket(int i, int num, const std::vector<std::pair<unsigned char*, int>>& rcvBuffers) {
    constexpr int MIN_SYNC_LEN = (int)(sizeof(ControlPkt) + sizeof(SyncPkt));
    if (rcvBuffers[i].first == nullptr || rcvBuffers[i].second < MIN_SYNC_LEN) {
        return false;
    }
    ControlPkt* pkt = (ControlPkt*)(rcvBuffers[i].first);
    if (pkt->pktType != CTRL_PKT_SYNC) {
        return false;
    }
    SyncPkt* spkt = (SyncPkt*)(((char*)pkt) + sizeof(ControlPkt));
    for (int x = i + 1; x < num; x++) {
        if (rcvBuffers[x].first == nullptr || rcvBuffers[x].second < MIN_SYNC_LEN) {
            continue;
        }
        ControlPkt* npkt = (ControlPkt*)(rcvBuffers[x].first);
        if (npkt->pktType != CTRL_PKT_SYNC) {
            continue;
        }
        SyncPkt* snpkt = (SyncPkt*)(((char*)npkt) + sizeof(ControlPkt));
        if (spkt->fileType == snpkt->fileType && spkt->pktType == snpkt->pktType) {
            return true;
        }
    }
    return false;
}

/*
 *
 */
void MultiSync::ProcessControlPacket(bool pingOnly) {
    LogExcess(VB_SYNC, "ProcessControlPacket()\n");

    ControlPkt* pkt;

    int msgcnt = recvmmsg(m_receiveSock, rcvMsgs, MAX_MS_RCV_MSG, MSG_DONTWAIT, nullptr);
    // Batches read per wakeup: the socket is level-triggered, so the rest is
    // read on the next pass.  Draining until empty let a flood of packets keep
    // the main loop in here for as long as it lasted.
    int batches = 1;
    while (msgcnt > 0) {
        // One entry per received message, buffer and length, so that the
        // indexes shouldSkipPacket() walks are the same msg indexes used below.
        // Messages that failed or are too short for a ControlPkt get a null
        // placeholder rather than being left out of the vector.
        std::vector<std::pair<unsigned char*, int>> v;
        v.reserve(msgcnt);
        for (int msg = 0; msg < msgcnt; msg++) {
            int len = rcvMsgs[msg].msg_len;
            if (len < (int)sizeof(ControlPkt)) {
                v.emplace_back(nullptr, 0);
                continue;
            }
            unsigned char* inBuf = rcvBuffers[msg];
            inBuf[len] = 0;
            v.emplace_back(inBuf, len);
        }
        LogExcess(VB_SYNC, "ProcessControlPacket msgcnt: %d\n", msgcnt);
        for (int msg = 0; msg < msgcnt; msg++) {
            int len = rcvMsgs[msg].msg_len;
            if (len <= 0) {
                // an empty datagram: recvmmsg() itself succeeded (a failure
                // ends the batch), so there is no error to report
                continue;
            }
            unsigned char* inBuf = rcvBuffers[msg];

            if (len < sizeof(ControlPkt)) {
                if (ShouldLogBadPacket()) {
                    LogErr(VB_SYNC, "Error: Received control packet too short\n");
                    HexDump("Received data:", (void*)inBuf, len, VB_SYNC);
                }
                continue;
            }
            if (shouldSkipPacket(msg, msgcnt, v)) {
                LogExcess(VB_SYNC, "Skipping sync packet %d/%d\n", msg, msgcnt);
                continue;
            }

            char tmpIP[INET_ADDRSTRLEN];
            inet_ntop(rcvSrcAddr[msg].ss_family, &(((struct sockaddr_in*)&rcvSrcAddr[msg])->sin_addr), tmpIP, INET_ADDRSTRLEN);
            std::string sourceIP(tmpIP);
            std::string hostname;

            // Both system lists have to be read under m_systemsLock: UpdateSystem()
            // runs on the HTTP/mDNS probe threads and can push_back onto
            // m_remoteSystems, reallocating it out from under this loop.  The
            // stats map work below then runs under m_statsLock alone -- the two
            // locks are never held at the same time.
            bool isLocal = false;
            {
                std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
                for (auto& sys : m_localSystems) {
                    if (sys.address == sourceIP) {
                        isLocal = true;
                    }
                }
                if (!isLocal) {
                    for (auto& sys : m_remoteSystems) {
                        if (sys.address == sourceIP)
                            hostname = sys.hostname;
                    }
                }
            }

            pkt = (ControlPkt*)inBuf;

            if ((pkt->fppd[0] != 'F') ||
                (pkt->fppd[1] != 'P') ||
                (pkt->fppd[2] != 'P') ||
                (pkt->fppd[3] != 'D')) {
                if (ShouldLogBadPacket()) {
                    LogErr(VB_SYNC, "Error: Invalid Received Control Packet, missing 'FPPD' header\n");
                    HexDump("Received data:", (void*)inBuf, len, VB_SYNC);
                }
                continue;
            }

            if (len != (sizeof(ControlPkt) + pkt->extraDataLen)) {
                if (ShouldLogBadPacket()) {
                    LogErr(VB_SYNC, "Error: Expected %d data bytes, received %d\n",
                           pkt->extraDataLen, len - sizeof(ControlPkt));
                    HexDump("Received data:", (void*)inBuf, len, VB_SYNC);
                }
                continue;
            }

            if (WillLog(LOG_EXCESSIVE, VB_SYNC)) {
                HexDump("Received MultiSync packet with contents:", (void*)inBuf, len, VB_SYNC);
            }

            // Per-sender stats, created only for a well-formed packet (any
            // datagram from a new, possibly spoofed, source used to add one),
            // and only up to MAX_SYNC_STATS senders.  Entries are never freed
            // (their pointers are used after m_statsLock is released), so a
            // sender past the cap simply isn't tracked.
            static constexpr size_t MAX_SYNC_STATS = 1024;
            MultiSyncStats tempStats("", "");
            MultiSyncStats* stats = &tempStats;
            if (!isLocal) {
                std::unique_lock<std::recursive_mutex> slock(m_statsLock);
                auto a = m_syncStats.find(sourceIP);
                if (a != m_syncStats.end()) {
                    stats = (MultiSyncStats*)a->second;
                } else if (m_syncStats.size() < MAX_SYNC_STATS) {
                    stats = new MultiSyncStats(sourceIP, hostname);
                    m_syncStats[sourceIP] = stats;
                }
                stats->lastReceiveTime = time(NULL);
            }

            if (isLocal && IsEchoCandidate(inBuf, len) && IsOwnEcho(inBuf, len)) {
                continue; // our own broadcast, looped back (see IsOwnEcho)
            }

            if (!pingOnly || pkt->pktType == CTRL_PKT_PING) {
                switch (pkt->pktType) {
                case CTRL_PKT_CMD:
                    ProcessCommandPacket(pkt, len, stats);
                    break;
                case CTRL_PKT_SYNC:
                    if (getFPPmode() == REMOTE_MODE) {
                        ProcessSyncPacket(pkt, len, stats);
                    }
                    break;
                case CTRL_PKT_BLANK:
                    if (getFPPmode() == REMOTE_MODE) {
                        ForEachPlugin([&](MultiSyncPlugin* a) {
                            a->ReceivedBlankingDataPacket();
                        });
                        BumpStat(stats->pktBlank);
                        sequence->SendBlankingData();
                    }
                    break;
                case CTRL_PKT_PING: {
                    struct sockaddr_in* inAddr = (struct sockaddr_in*)(&rcvSrcAddr[msg]);
                    char ipbuf[INET_ADDRSTRLEN] = {0};
                    inet_ntop(AF_INET, &inAddr->sin_addr, ipbuf, sizeof(ipbuf));
                    std::string ip = ipbuf;
                    ProcessPingPacket(pkt, len, sourceIP, stats, ip);
                    break;
                }
                case CTRL_PKT_PLUGIN:
                    ProcessPluginPacket(pkt, len, stats);
                    break;
                case CTRL_PKT_FPPCOMMAND:
                    ProcessFPPCommandPacket(pkt, len, stats);
                    break;
                }
            }
        }
        msgcnt = ++batches > 64 ? 0 : recvmmsg(m_receiveSock, rcvMsgs, MAX_MS_RCV_MSG, MSG_DONTWAIT, nullptr);
    }
}

void MultiSync::OpenSyncedSequence(const std::string& filename) {
    LogDebug(VB_SYNC, "OpenSyncedSequence(%s)\n", filename.c_str());

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedSeqOpenPacket(filename);
    });
    ResetMasterPosition();
    sequence->OpenSequenceFile(filename);
}

void MultiSync::StartSyncedSequence(const std::string& filename) {
    LogDebug(VB_SYNC, "StartSyncedSequence(%s)\n", filename.c_str());

    ResetMasterPosition();
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedSeqSyncStartPacket(filename);
    });
    if (!sequence->IsSequenceRunning(filename) && !sequence->IsSequenceRunning("fallback.fseq")) {
        sequence->StartSequence(filename, 0);
    }
}

void MultiSync::StopSyncedSequence(const std::string& filename) {
    LogDebug(VB_SYNC, "StopSyncedSequence(%s)\n", filename.c_str());
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedSeqSyncStopPacket(filename);
    });
    sequence->CloseIfOpen(filename);
}
void MultiSync::SyncStopAll() {
    LogDebug(VB_SYNC, "SyncStopAll()\n");
    sequence->CloseSequenceFile();
    if (!mediaOutput) {
        return;
    }
    CloseMediaOutput();
}

void MultiSync::SyncPlaylistToMS(uint64_t ms, const std::string& pl, bool sendSyncPackets) {
    SyncPlaylistToMS(ms, -1, pl, sendSyncPackets);
}

void MultiSync::SyncPlaylistToMS(uint64_t ms, int pos, const std::string& pl, bool sendSyncPackets) {
    if (Player::INSTANCE.GetPlaylistName() != pl) {
        if (pl == "") {
            return;
        }
        Player::INSTANCE.Load(pl);
    }

    int desiredpos = pos;
    if (pos <= -1) {
        desiredpos = Player::INSTANCE.FindPosForMS(ms, pos == -2);
    }

    float seconds = ms;
    seconds /= 1000;
    if (desiredpos >= 0) {
        if (m_controlSock < 0 && sendSyncPackets) {
            OpenControlSockets();
        }

        std::string seq, med;
        Player::INSTANCE.GetFilenamesForPos(desiredpos, seq, med);
        if (seq != "") {
            if (!sequence->IsSequenceRunning(seq)) {
                if (sequence->IsSequenceRunning()) {
                    if (sendSyncPackets)
                        SendSeqSyncStopPacket(sequence->GetSeqFilenameCopy());
                    sequence->CloseSequenceFile();
                }
                ResetMasterPosition();
                sequence->OpenSequenceFile(seq.c_str());
                if (sendSyncPackets)
                    SendSeqOpenPacket(seq);
                int frame = ms / sequence->GetSeqStepTime();
                sequence->StartSequence(seq.c_str(), frame);
                if (sendSyncPackets)
                    SendSeqSyncStartPacket(seq);
            } else {
                int frame = ms / sequence->GetSeqStepTime();
                SyncSyncedSequence(seq.c_str(), frame, seconds);
                if (sendSyncPackets)
                    SendSeqSyncPacket(seq, frame, seconds);
            }
        }
        if (med != "") {
            if (mediaOutput && !MatchesRunningMediaFilename(med.c_str())) {
                // Stop the media that is playing, by its own name, as the
                // sequence branch above does.
                std::string running;
                {
                    std::unique_lock<std::mutex> lock(mediaOutputLock);
                    if (mediaOutput) {
                        running = mediaOutput->m_mediaFilename;
                    }
                }
                if (!running.empty()) {
                    StopSyncedMedia(running);
                    // StopSyncedMedia() matches by media name and can miss
                    // the output's own; this is a no-op once it has closed it.
                    CloseMediaOutput();
                    // CloseMediaOutput() sends the stop when MultiSync is on.
                    if (sendSyncPackets && !isMultiSyncEnabled())
                        SendMediaSyncStopPacket(running);
                }
            }
            if (!mediaOutput) {
                OpenSyncedMedia(med.c_str());
                if (sendSyncPackets)
                    SendMediaOpenPacket(med);
                StartSyncedMedia(med.c_str());
                if (sendSyncPackets)
                    SendMediaSyncStartPacket(med);
            }
            UpdateMasterMediaPosition(med.c_str(), seconds);
            if (sendSyncPackets)
                SendMediaSyncPacket(med, seconds);
        }
    }
}

/*
 *
 */
void MultiSync::SyncSyncedSequence(const std::string& filename, int frameNumber, float secondsElapsed) {
    LogExcess(VB_SYNC, "SyncSyncedSequence('%s', %d, %.2f)\n",
              filename.c_str(), frameNumber, secondsElapsed);

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedSeqSyncPacket(filename, frameNumber, secondsElapsed);
    });
    if (!sequence->IsSequenceRunning(filename) && !sequence->IsSequenceRunning("fallback.fseq")) {
        sequence->StartSequence(filename, frameNumber);
    }
    if (sequence->IsSequenceRunning(filename)) {
        double framePosition = frameNumber;
        if (secondsElapsed > 0.0001f) {
            // recalculate the frame number based on the seconds, which carry
            // remoteOffset: kept whole, the lights would move by the offset
            // rounded to a frame (+30 ms at 20 fps moved them 50 ms).
            framePosition = secondsElapsed * 1000.0 / sequence->GetSeqStepTime();
            frameNumber = std::round(framePosition);
        }
        UpdateMasterPosition(frameNumber, framePosition);
    }
}

void MultiSync::OpenSyncedMedia(const std::string& filename) {
    LogDebug(VB_SYNC, "OpenSyncedMedia(%s)\n", filename.c_str());

    if (mediaOutput) {
        LogDebug(VB_SYNC, "Start media %s received while playing media %s\n",
                 filename.c_str(), mediaOutput->m_mediaFilename.c_str());

        CloseMediaOutput();
    }
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedMediaOpenPacket(filename);
    });

    m_lastSyncedMediaPacketMS = (uint64_t)GetTimeMS();
    OpenMediaOutput(filename);
}

void MultiSync::PrepareSyncedMedia(const std::string& filename) {
    LogDebug(VB_SYNC, "PrepareSyncedMedia(%s)\n", filename.c_str());
    PrepareRemoteMediaOutput(filename);
}

void MultiSync::StartSyncedMedia(const std::string& filename, float secondsElapsed) {
    LogDebug(VB_SYNC, "StartSyncedMedia(%s, %.2f)\n", filename.c_str(), secondsElapsed);
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedMediaSyncStartPacket(filename);
    });
    int msTime = (secondsElapsed > 0.0f) ? (int)(secondsElapsed * 1000.0f) : 0;
    m_lastSyncedMediaPacketMS = (uint64_t)GetTimeMS();
    StartMediaOutput(filename, msTime);
}

/*
 *
 */
void MultiSync::StopSyncedMedia(const std::string& filename) {
    LogDebug(VB_SYNC, "StopSyncedMedia(%s)\n", filename.c_str());
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedMediaSyncStopPacket(filename);
    });

    m_lastSyncedMediaPacketMS = 0;

    if (!mediaOutput) {
        return;
    }

    if (MatchesRunningMediaFilename(filename)) {
        LogDebug(VB_SYNC, "Stopping synced media: %s\n", mediaOutput->m_mediaFilename.c_str());
        CloseMediaOutput();
    }
}

/*
 * Close a synced media output that has run to its end while the player has
 * gone away (issue #2727: a wedged-decoder restart on the player left both
 * remotes holding an EOS'd pipeline forever -- slot still active, /dev/video10
 * and dmabufs still held -- while the UI happily reported "playing").
 *
 * The trigger is deliberately NOT "sync packets went quiet".  A remote's media
 * free-runs on its own clock, so a network glitch mid-clip is harmless: the
 * clip keeps playing and UpdateMasterMediaPosition nudges it back when packets
 * resume.  Tearing that down on packet silence would turn a glitch into a
 * visible outage.  The unrecoverable state is a clip that has ENDED with the
 * player gone -- nothing but a sync packet can ever move it forward again.
 *
 * The normal end-of-clip-to-next-clip gap on a remote is ~13ms, so the default
 * grace of 10s is ~750x the real-world gap; a glitch straddling a clip boundary
 * costs at most the last frame going away early, and the next START packet
 * opens a fresh output as usual.
 */
void MultiSync::CheckSyncedMediaIdleTimeout() {
    uint64_t last = m_lastSyncedMediaPacketMS;
    if (last == 0) {
        return; // no synced media open
    }
    // 0 disables the watchdog
    int timeoutSec = getSettingInt("RemoteSyncedMediaIdleTimeout", 10);
    if (timeoutSec <= 0) {
        return;
    }
    if (((uint64_t)GetTimeMS() - last) < (uint64_t)(timeoutSec * 1000)) {
        return;
    }

    std::string filename;
    {
        std::unique_lock<std::mutex> lock(mediaOutputLock);
        if (!mediaOutput) {
            m_lastSyncedMediaPacketMS = 0;
            return;
        }
        if (mediaOutput->IsPlaying()) {
            return; // still playing -- free-running through a sync gap is fine
        }
        filename = mediaOutput->m_mediaFilename;
    }

    LogWarn(VB_SYNC, "Synced media '%s' finished and no sync packet received in %d seconds "
                     "- player appears to have gone away, closing media output\n",
            filename.c_str(), timeoutSec);
    m_lastSyncedMediaPacketMS = 0;
    CloseMediaOutput();
}

/*
 *
 */
void MultiSync::SyncSyncedMedia(const std::string& filename, int frameNumber, float secondsElapsed) {
    LogExcess(VB_SYNC, "SyncSyncedMedia('%s', %d, %.2f)\n",
              filename.c_str(), frameNumber, secondsElapsed);
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedMediaSyncPacket(filename, secondsElapsed);
    });

    m_lastSyncedMediaPacketMS = (uint64_t)GetTimeMS();
    UpdateMasterMediaPosition(filename, secondsElapsed);
}

/*
 *
 */
// A file name from a sync packet, as a name relative to the media folder it is
// looked up in, or false if it can't be one.  Masters send what they play: a
// name, a path below the folder, or -- for a random media item -- the full
// path on the master.  That full path is cut down to what follows its
// music/videos/sequences folder, which also makes it work on a remote whose
// media directory is elsewhere.  Anything else absolute, and any "..", is
// refused: the name is network input, and a remote opened whatever existing
// file it named.
static bool SyncFilenameToMediaRelative(std::string& name, uint8_t fileType) {
    if (name.empty()) {
        return false;
    }
    if (name[0] == '/') {
        static const char* const seqDirs[] = { "/sequences/", nullptr };
        static const char* const mediaDirs[] = { "/music/", "/videos/", nullptr };
        bool found = false;
        for (const char* const* d = (fileType == SYNC_FILE_SEQ) ? seqDirs : mediaDirs; *d && !found; d++) {
            size_t pos = name.find(*d);
            if (pos != std::string::npos) {
                name = name.substr(pos + strlen(*d));
                found = true;
            }
        }
        if (!found) {
            return false;
        }
    }
    size_t start = 0;
    while (start <= name.size()) {
        size_t end = name.find('/', start);
        if (end == std::string::npos) {
            end = name.size();
        }
        if (name.compare(start, end - start, "..") == 0 && end - start == 2) {
            return false;
        }
        start = end + 1;
    }
    return !name.empty() && name.back() != '/';
}

void MultiSync::ProcessSyncPacket(ControlPkt* pkt, int len, MultiSyncStats* stats) {
    if (pkt->extraDataLen < sizeof(SyncPkt)) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "Error: Invalid length of received sync packet\n");
            HexDump("Received data:", (void*)pkt, len, VB_SYNC);
        }
        BumpStat(stats->pktError);
        return;
    }

    {
        // Read by GetSyncStats() on an API thread; m_statsLock is the lock the
        // two sides share.  Do not reach for m_systemsLock while holding it.
        std::unique_lock<std::recursive_mutex> slock(m_statsLock);
        m_syncMaster = stats->sourceIP;
    }

    SyncPkt* spkt = (SyncPkt*)(((char*)pkt) + sizeof(ControlPkt));

    // filename is a flexible char[1]: read it no further than the packet goes,
    // terminated or not.
    size_t nameMax = pkt->extraDataLen - offsetof(SyncPkt, filename);
    std::string filename(spkt->filename, strnlen(spkt->filename, nameMax));
    float secondsIn = spkt->secondsElapsed;

    // LogExcess: every sync packet on a remote (10+/s), and a LogDebug is
    // always formatted into the crash ring.
    LogExcess(VB_SYNC, "ProcessSyncPacket()   filename: %s    type: %d   filetype: %d   frameNumber: %d   secondsElapsed: %0.2f\n",
             TruncateForLog(filename).c_str(), spkt->pktType, spkt->fileType, spkt->frameNumber, secondsIn);

    if (!SyncFilenameToMediaRelative(filename, spkt->fileType)) {
        // A master sends one of these several times a second; say it once.
        static std::string s_lastRefused;
        if (filename != s_lastRefused) {
            s_lastRefused = filename;
            LogWarn(VB_SYNC, "Ignoring sync packets from %s for '%s': not a name in the media folders\n",
                    stats->sourceIP.c_str(), TruncateForLog(filename).c_str());
        }
        BumpStat(stats->pktError);
        return;
    }
    // A NaN passes every "< 0" test and the int conversions downstream are
    // undefined for it, as for anything past INT_MAX milliseconds.
    if (!std::isfinite(secondsIn) || secondsIn < 0.0f) {
        secondsIn = 0.0f;
    } else if (secondsIn > 86400.0f) {
        secondsIn = 86400.0f;
    }
    // The same bound for the frame number, at the fastest frame rate (1 ms):
    // it is unsigned on the wire and an int from here on, so 2^31 and up went
    // negative, and the frameNumber - 1 downstream overflowed at INT_MIN.
    uint32_t wireFrame = spkt->frameNumber;
    const int frameNumber = (int)std::min<uint32_t>(wireFrame, 86400u * 1000u);

    float secondsElapsed = 0.0;

    if (spkt->fileType == SYNC_FILE_SEQ) {
        switch (spkt->pktType) {
        case SYNC_PKT_OPEN:
            OpenSyncedSequence(filename);
            BumpStat(stats->pktSyncSeqOpen);
            break;
        case SYNC_PKT_START:
            StartSyncedSequence(filename);
            BumpStat(stats->pktSyncSeqStart);
            break;
        case SYNC_PKT_STOP:
            StopSyncedSequence(filename);
            BumpStat(stats->pktSyncSeqStop);
            break;
        case SYNC_PKT_SYNC:
            secondsElapsed = secondsIn - m_remoteOffset;
            if (secondsElapsed < 0)
                secondsElapsed = 0.0;

            SyncSyncedSequence(filename,
                               frameNumber, secondsElapsed);
            BumpStat(stats->pktSyncSeqSync);
            break;
        }
    } else if (spkt->fileType == SYNC_FILE_MEDIA) {
        switch (spkt->pktType) {
        case SYNC_PKT_OPEN:
            OpenSyncedMedia(filename);
            BumpStat(stats->pktSyncMedOpen);
            break;
        case SYNC_PKT_PREPARE:
            PrepareSyncedMedia(filename);
            break;
        case SYNC_PKT_START:
            secondsElapsed = secondsIn - m_remoteOffset;
            if (secondsElapsed < 0)
                secondsElapsed = 0.0;

            StartSyncedMedia(filename, secondsElapsed);
            BumpStat(stats->pktSyncMedStart);
            break;
        case SYNC_PKT_STOP:
            StopSyncedMedia(filename);
            BumpStat(stats->pktSyncMedStop);
            break;
        case SYNC_PKT_SYNC:
            secondsElapsed = secondsIn - m_remoteOffset;
            if (secondsElapsed < 0)
                secondsElapsed = 0.0;

            SyncSyncedMedia(filename,
                            frameNumber, secondsElapsed);
            BumpStat(stats->pktSyncMedSync);
            break;
        }
    }
}

/*
 *
 */
void MultiSync::ProcessCommandPacket(ControlPkt* pkt, int len, MultiSyncStats* stats) {
    LogDebug(VB_SYNC, "ProcessCommandPacket()\n");

    if (pkt->extraDataLen < sizeof(CommandPkt)) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "Error: Invalid length of received command packet\n");
            HexDump("Received data:", (void*)pkt, len, VB_SYNC);
        }
        BumpStat(stats->pktError);
        return;
    }

    BumpStat(stats->pktCommand);

    CommandPkt* cpkt = (CommandPkt*)(((char*)pkt) + sizeof(ControlPkt));

    // CommandPkt is a flexible char[1] with no length field of its own, so the
    // command text is only as terminated as the sender chose to make it. Bound
    // the read by the packet's own extraDataLen before handing it to the log
    // (which is remote-supplied and unbounded, hence TruncateForLog too).
    LogDebug(VB_COMMAND, "Legacy command \"%s\" received from remote host %s (%s)\n",
            TruncateForLog(std::string(cpkt->command, strnlen(cpkt->command, pkt->extraDataLen))).c_str(),
            stats->hostname.c_str(), stats->sourceIP.c_str());

    char response[1500];
    char* r2 = ProcessCommand(cpkt->command, response);
    if (r2) {
        free(r2);
    }
}

/*
 *
 */
void MultiSync::ProcessPingPacket(ControlPkt* pkt, int len, const std::string& srcIp, MultiSyncStats* stats, const std::string& incomingIp) {
    LogDebug(VB_SYNC, "ProcessPingPacket()\n");

    if (pkt->extraDataLen < 169) { // v1 packet length
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "ERROR: Invalid length of received Ping packet\n");
            HexDump("Received data:", (void*)pkt, len, VB_SYNC);
        }
        BumpStat(stats->pktError);
        return;
    }

    unsigned char* extraData = (unsigned char*)(((char*)pkt) + sizeof(ControlPkt));

    unsigned char pingVersion = extraData[0];

    if ((pingVersion == 1) && (pkt->extraDataLen > 169)) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "ERROR: Ping v1 packet too long: %d\n", pkt->extraDataLen);
            HexDump("Received data:", (void*)pkt, len, VB_SYNC);
        }
        BumpStat(stats->pktError);
        return;
    }
    if ((pingVersion == 2) && (pkt->extraDataLen > 214)) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "ERROR: Ping v2 packet too long %d\n", pkt->extraDataLen);
            HexDump("Received data:", (void*)pkt, len, VB_SYNC);
        }
        BumpStat(stats->pktError);
        return;
    }
    int discover = extraData[1];

    MultiSyncSystemType type = (MultiSyncSystemType)extraData[2];

    unsigned int majorVersion = ((unsigned int)extraData[3] << 8) | extraData[4];
    unsigned int minorVersion = ((unsigned int)extraData[5] << 8) | extraData[6];

    FPPMode systemMode = (FPPMode)extraData[7];

    bool isInstance = true;
    std::string address;
    if (extraData[8] == 0 && extraData[9] == 0 && extraData[10] == 0 && extraData[11] == 0) {
        if (discover) {
            // No ip address in packet, this is a ping/discovery packet
            // from something (xLights?) that is just trying to
            // get a list of FPP instances, we won't record this
            isInstance = false;
            address = "0.0.0.0";
        } else if (!incomingIp.empty()) {
            address = incomingIp;
        } else {
            isInstance = false;
            address = "0.0.0.0";
        }
    } else {
        char addrStr[16];
        memset(addrStr, 0, sizeof(addrStr));
        snprintf(addrStr, 16, "%d.%d.%d.%d", extraData[8], extraData[9],
                 extraData[10], extraData[11]);
        address = addrStr;
    }

    char tmpStr[128];
    // Bounded copy of a packet string field. The packet tail is not guaranteed
    // to be NUL-terminated and may be longer than tmpStr, so clamp to both the
    // field's own size and the destination buffer to avoid a stack overflow /
    // over-read.
    auto copyField = [&](int fieldOffset) -> std::string {
        int avail = (int)pkt->extraDataLen - fieldOffset;
        if (avail < 0) {
            avail = 0;
        }
        int toCopy = std::min(avail, (int)(sizeof(tmpStr) - 1));
        memset(tmpStr, 0, sizeof(tmpStr));
        memcpy(tmpStr, (char*)(extraData + fieldOffset), toCopy);
        return std::string(tmpStr);
    };
    std::string hostname = copyField(12);
    std::string version = copyField(77);
    std::string typeStr = copyField(118);
    // End of v1 packet fields

    std::string ranges;
    if ((pkt->extraDataLen) > 169) {
        ranges = copyField(166 - 7);
    }

    bool isLocal = false;
    {
        // Only m_interfaces needs m_socketLock; released before UpdateSystem()
        // below so it isn't held across a call that can re-enter m_socketLock
        // via UpdateUnicastDestinations() (m_socketLock is non-recursive).
        std::unique_lock<std::mutex> lock(m_socketLock);
        for (auto& a : m_interfaces) {
            if (address == a.second.interfaceAddress) {
                isLocal = true;
            }
        }
    }

    // v4: the sender's SystemUUID, so every address a device pings from can be
    // tied to the one device without an HTTP round trip.  Gated on length
    // rather than version, so anything that appends further still carries it.
    std::string pktUUID;
    if (pkt->extraDataLen >= PING_V4_LEN) {
        pktUUID = copyField(PING_V3_LEN).substr(0, PING_UUID_MAX);
        if (std::any_of(pktUUID.begin(), pktUUID.end(), [](unsigned char c) { return !isgraph(c); })) {
            pktUUID.clear();
        }
    }

    // v5: the port the sender's web UI is on.  Without it, 80: the sender
    // predates the field, and every FPP that does serves its UI there.
    int httpPort = 80;
    if (pkt->extraDataLen >= PING_V5_LEN) {
        httpPort = ((int)extraData[PING_V4_LEN] << 8) | extraData[PING_V4_LEN + 1];
        if (httpPort == 0) {
            httpPort = 80;
        }
    }

    if (isInstance) {
        std::string uuid = isLocal ? getSetting("SystemUUID") : (pktUUID.empty() ? "Unknown" : pktUUID);
        multiSync->UpdateSystem(type, majorVersion, minorVersion,
                                systemMode, address, hostname, version,
                                typeStr, ranges, uuid, true,
                                systemMode & 0x04 ? true : false);
        if (!isLocal) {
            multiSync->NoteHTTPPort(address, httpPort);
        }

        // A discover ping is what an instance sends as its fppd starts (fppd.cpp
        // calls Discover() during startup), and a restart is exactly when most
        // of what we cache about a peer changes -- channel inputs/outputs, host
        // description, background color, anything else that needed a restart to
        // take effect.  Clearing the fetch timestamp makes the next sweep re-ask
        // within INFO_SCAN_INTERVAL instead of serving up to
        // INFO_REFRESH_INTERVAL of stale detail.  The cached values themselves
        // are left in place so the UI doesn't blank out mid-refetch.
        //
        // This cannot amplify into a fetch storm: a discover ping is only ever
        // answered with plain (non-discover) pings, so one restart invalidates
        // one system on each peer.  xLights' discovery ping is also a discover
        // ping, but it carries no address and so never reaches this branch.
        if (discover && !isLocal) {
            multiSync->InvalidateSystemInfo(address);
        }
    }
    if (discover) {
        if ((hostname != m_hostname) && !isLocal) {
            QueueDiscoverReply(address, srcIp);
        }
    }

    BumpStat(stats->pktPing);
}

void MultiSync::ProcessPluginPacket(ControlPkt* pkt, int plen, MultiSyncStats* stats) {
    LogDebug(VB_SYNC, "ProcessPluginPacket()\n");
    CommandPkt* cpkt = (CommandPkt*)(((char*)pkt) + sizeof(ControlPkt));
    int len = pkt->extraDataLen;
    char* pn = &cpkt->command[0];
    // The plugin name must be NUL-terminated within the extra data.  An
    // unterminated name would otherwise run strlen() out to the terminator the
    // receive loop writes one byte past the datagram, making nlen larger than
    // the data actually present and leaving a negative len for the plugins --
    // which they take as a size_t and read far past the buffer.
    int nlen = (int)strnlen(pn, (size_t)len);
    if (nlen >= len) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "Error: plugin packet name is not terminated within %d bytes of data\n", len);
        }
        BumpStat(stats->pktError);
        return;
    }
    nlen++; // include the terminator
    len -= nlen;
    uint8_t* data = (uint8_t*)&cpkt->command[nlen];

    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->ReceivedPluginData(pn, data, len);
    });
    PluginManager::INSTANCE.multiSyncData(pn, data, len);

    BumpStat(stats->pktPlugin);
}

static bool MyHostMatches(const std::string& host, const std::string& hostName, std::vector<MultiSyncSystem>& localSystems) {
    std::vector<std::string> names = split(host, ',');
    if (std::find(names.begin(), names.end(), hostName) != names.end()) {
        return true;
    }
    for (auto& h : names) {
        for (auto& ls : localSystems) {
            if (h == ls.address || h == ls.hostname) {
                return true;
            }
        }
    }
    return false;
}

void MultiSync::ProcessFPPCommandPacket(ControlPkt* pkt, int len, MultiSyncStats* stats) {
    // The caller has already checked len == sizeof(ControlPkt) + extraDataLen,
    // so the packet's own data ends at `end`.  Every field below has to be
    // parsed strictly against that bound: a truncated or crafted packet whose
    // strings are not terminated inside it would otherwise be read out of the
    // stale contents of this reusable receive buffer -- and, for the last row of
    // that array, past the end of it -- and the result handed to CommandManager.
    const char* b = (const char*)pkt;
    const char* end = b + sizeof(ControlPkt) + pkt->extraDataLen;
    const char* pos = b + sizeof(ControlPkt);

    auto readString = [&pos, end](std::string& out) {
        if (pos >= end) {
            return false;
        }
        size_t avail = (size_t)(end - pos);
        size_t slen = strnlen(pos, avail);
        if (slen == avail) {
            // ran to the end of the packet without finding a terminator
            return false;
        }
        out.assign(pos, slen);
        pos += slen + 1;
        return true;
    };

    if (pos >= end) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "Error: truncated FPP Command packet\n");
        }
        BumpStat(stats->pktError);
        return;
    }
    // Unsigned: as a signed char an argument count above 127 reads as negative
    // and silently skips the whole argument list.
    uint8_t numArgs = (uint8_t)*pos++;

    std::string host;
    std::string cmd;
    if (!readString(host) || !readString(cmd)) {
        if (ShouldLogBadPacket()) {
            LogErr(VB_SYNC, "Error: truncated FPP Command packet\n");
        }
        BumpStat(stats->pktError);
        return;
    }

    std::vector<std::string> args;
    for (uint8_t x = 0; x < numArgs; x++) {
        std::string arg;
        if (!readString(arg)) {
            if (ShouldLogBadPacket()) {
                LogErr(VB_SYNC, "Error: FPP Command packet claims %d arguments but only holds %d\n",
                       (int)numArgs, (int)args.size());
            }
            BumpStat(stats->pktError);
            return;
        }
        args.push_back(std::move(arg));
    }
    bool matches;
    if (host == "") {
        matches = true;
    } else {
        // Copy m_localSystems under m_systemsLock and release it before
        // evaluating/running -- MyHostMatches only needs a snapshot, and this
        // function must not hold m_systemsLock across CommandManager::run() or
        // the plugin callbacks below.
        std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
        std::vector<MultiSyncSystem> localSystems = m_localSystems;
        lock.unlock();
        matches = MyHostMatches(host, m_hostname, localSystems);
    }
    if (matches) {
        BumpStat(stats->pktFPPCommand);
        // Remote-supplied and unbounded - truncate. (The args are covered by
        // CommandManager::run()'s own log line below.)
        LogDebug(VB_COMMAND, "Command \"%s\" received from remote host %s (%s)\n",
                TruncateForLog(cmd).c_str(), stats->hostname.c_str(), stats->sourceIP.c_str());
        ForEachPlugin([&](MultiSyncPlugin* a) {
            a->ReceivedFPPCommandPacket(cmd, args);
        });
        CommandManager::INSTANCE.run(cmd, args);
    }
}

// One FPP Command packet, naming `host` ("" for every one), to `address` or, with
// none, to the usual sync destinations.
void MultiSync::SendFPPCommandTo(const std::string& host, const std::string& address, const std::string& cmd, const std::vector<std::string>& args) {
    char outBuf[2048];
    static_assert(sizeof(ControlPkt) + MAX_MS_PAYLOAD <= sizeof(outBuf), "outBuf must hold the largest packet");
    bzero(outBuf, sizeof(outBuf));

    ControlPkt* cpkt = (ControlPkt*)outBuf;
    InitControlPacket(cpkt);
    cpkt->pktType = CTRL_PKT_FPPCOMMAND;

    int pos = sizeof(ControlPkt);
    auto appendField = [&](const std::string& v) {
        memcpy(&outBuf[pos], v.c_str(), v.length() + 1);
        pos += v.length() + 1;
    };
    outBuf[pos++] = (unsigned char)args.size();
    appendField(host);
    appendField(cmd);
    for (auto& a : args) {
        appendField(a);
    }
    cpkt->extraDataLen = pos - sizeof(ControlPkt);

    if (address.empty()) {
        SendControlPacket(outBuf, pos);
    } else if (int err = SendUnicastPacket(address, outBuf, pos, true)) {
        // Not repeated like a sync packet, so it is lost to that host
        LogErr(VB_SYNC, "ERROR: FPP Command \"%s\" not sent to %s (%s): %s\n",
               TruncateForLog(cmd).c_str(), host.c_str(), address.c_str(), FPPstrerror(err));
    }
}

void MultiSync::SendFPPCommandPacket(const std::string& host, const std::string& cmd, const std::vector<std::string>& args) {
    if (m_controlSock < 0) {
        OpenControlSockets();
    }
    if (m_controlSock < 0) {
        OpenControlSockets();
        LogErr(VB_SYNC, "ERROR: Tried to send FPP Command packet but sync socket is not open.\n");
        return;
    }
    LogDebug(VB_SYNC, "SendFPPCommandPacket\n");
    ForEachPlugin([&](MultiSyncPlugin* a) {
        a->SendFPPCommandPacket(host, cmd, args);
    });
    // The argument count goes out as one byte, so more than 255 would wrap and
    // the remote would read a different command than this host runs.
    if (args.size() > 255) {
        LogErr(VB_SYNC, "ERROR: FPP Command \"%s\" has %d arguments, more than a MultiSync packet can carry\n",
               TruncateForLog(cmd).c_str(), (int)args.size());
        return;
    }
    // Who gets it: the host the packet names ("" for every one), and where it
    // is sent ("" for the usual sync destinations).
    std::vector<std::pair<std::string, std::string>> targets;
    CommandLookup lookup;
    bool runHere = false;
    if (host == "") {
        targets.emplace_back("", "");
        // Run it here directly: multicast and unicast don't loop back, and the
        // broadcast copies that do are dropped as our own (IsOwnEcho).
        runHere = true;
    } else {
        // Each named host gets a packet of its own, sent straight to it: the
        // usual destinations need not include it (a player, or one added by
        // hand).  It names that host alone, so nothing else runs it, and a
        // system named twice, by name and by the address chosen for that name,
        // is sent it once.
        for (auto& name : split(host, ',')) {
            TrimWhiteSpace(name);
            if (name.empty()) {
                continue;
            }
            // The addresses it is listed under and when each was seen, by system
            std::map<std::string, std::vector<std::pair<unsigned long, std::string>>> known;
            {
                // This can run on API/command threads, so neither list of
                // systems may be read without m_systemsLock.
                std::unique_lock<std::recursive_mutex> lock(m_systemsLock);
                if (MyHostMatches(name, m_hostname, m_localSystems)) {
                    runHere = true;
                    // Should another name turn out to be this system too
                    for (auto& sys : m_localSystems) {
                        lookup.addresses.insert(sys.address);
                    }
                    continue;
                }
                for (auto& sys : m_remoteSystems) {
                    if (sys.hostname == name && sys.address.find(':') == std::string::npos) {
                        known[sys.uuid.empty() ? sys.address : sys.uuid].emplace_back(sys.lastSeen, sys.address);
                    }
                }
            }
            if (known.empty()) {
                known[name].emplace_back(0, name);
            }
            for (auto& k : known) {
                std::string address = AddressToReach(k.second);
                struct in_addr numeric;
                if (inet_pton(AF_INET, address.c_str(), &numeric) != 1) {
                    lookup.hosts.emplace(address, name); // once, if it is listed twice
                } else if (lookup.addresses.insert(address).second) {
                    targets.emplace_back(name, address);
                }
            }
        }
    }

    // Payload: arg count, then host, cmd and each arg NUL-terminated.  Sized
    // up front so a command too large for one packet is refused as a whole
    // rather than sent truncated (or dropped by every receiver) while this
    // host runs it in full.
    size_t longestName = 0;
    for (auto& t : targets) {
        longestName = std::max(longestName, t.first.length());
    }
    for (auto& h : lookup.hosts) {
        // SendCommandsToLookedUpHosts() adds "," and the address, 15 at most
        longestName = std::max(longestName, h.second.length() + INET_ADDRSTRLEN);
    }
    size_t payloadLen = 1 + longestName + 1 + cmd.length() + 1;
    for (auto& a : args) {
        payloadLen += a.length() + 1;
    }
    if ((!targets.empty() || !lookup.hosts.empty()) && payloadLen > MAX_MS_PAYLOAD) {
        LogErr(VB_SYNC, "ERROR: FPP Command \"%s\" (%d bytes) is too large for a MultiSync packet, not sent%s\n",
               TruncateForLog(cmd).c_str(), (int)payloadLen, runHere ? " or run" : "");
        return;
    }

    for (auto& t : targets) {
        SendFPPCommandTo(t.first, t.second, cmd, args);
    }
    if (!lookup.hosts.empty()) {
        lookup.cmd = cmd;
        lookup.args = args;
        SendCommandsToLookedUpHosts(std::move(lookup));
    }
    if (runHere) {
        LogDebug(VB_COMMAND, "Command \"%s\" is for this host, running it here\n", cmd.c_str());
        CommandManager::INSTANCE.run(cmd, args);
    }
}

// Sends a command to hosts whose address has to be looked up, each as soon as
// its lookup has ended.
void MultiSync::SendCommandsToLookedUpHosts(CommandLookup&& lookup) {
    // Detached, and touching this object only while not stopped: a lookup still
    // stalled when fppd stops must not hold it up.
    auto lookUpAndSend = [this, state = s_commandLookups](const std::string& toLookUp) {
        std::string address = toLookUp;
        bool found = GetIPForHost(address);
        std::lock_guard<std::mutex> l(state->lock);
        auto waiting = std::move(state->waiting[toLookUp]);
        state->waiting.erase(toLookUp);
        if (state->stopped) {
            return;
        }
        if (found) {
            state->failed.erase(toLookUp);
        } else if (state->failed.insert(toLookUp).second) {
            LogWarn(VB_SYNC, "Could not look up the address of %s, commands for it go to the usual MultiSync destinations\n", toLookUp.c_str());
        }
        for (auto& c : waiting) {
            const std::string& name = c->hosts[toLookUp];
            if (!found) {
                // Broadcast or multicast may still reach it.
                SendFPPCommandTo(name, "", c->cmd, c->args);
            } else if (c->addresses.insert(address).second) {
                // The name need not be the one the host goes by, such as
                // porch.local for porch, so name its address too: a host
                // that is not named in the packet ignores it.
                SendFPPCommandTo(name + "," + address, address, c->cmd, c->args);
            }
        }
    };

    auto shared = std::make_shared<CommandLookup>(std::move(lookup));
    std::vector<std::string> names; // that aren't being looked up yet
    {
        std::lock_guard<std::mutex> l(s_commandLookups->lock);
        for (auto& h : shared->hosts) {
            auto& waiting = s_commandLookups->waiting[h.first];
            if (waiting.empty()) {
                names.push_back(h.first);
            }
            waiting.push_back(shared);
        }
    }
    for (auto& name : names) {
        try {
            std::thread([lookUpAndSend, name]() {
                SetThreadName("FPP-CmdLookup");
                lookUpAndSend(name);
            }).detach();
        } catch (const std::system_error&) {
            lookUpAndSend(name); // no thread to be had: wait for the lookup here
        }
    }
}

MultiSyncStats::MultiSyncStats(std::string ip, std::string host) :
    sourceIP(ip),
    hostname(host),
    pktCommand(0),
    pktSyncSeqOpen(0),
    pktSyncSeqStart(0),
    pktSyncSeqStop(0),
    pktSyncSeqSync(0),
    pktSyncMedOpen(0),
    pktSyncMedStart(0),
    pktSyncMedStop(0),
    pktSyncMedSync(0),
    pktBlank(0),
    pktPing(0),
    pktPlugin(0),
    pktFPPCommand(0),
    pktError(0) {
    lastReceiveTime = time(NULL);
}

Json::Value MultiSyncStats::toJSON() {
    Json::Value result;

    result["sourceIP"] = sourceIP;
    result["hostname"] = hostname;

    char timeStr[34];
    memset(timeStr, 0, sizeof(timeStr));
    struct tm tm;
    localtime_r(&lastReceiveTime, &tm);
    snprintf(timeStr, sizeof(timeStr), "%4d-%.2d-%.2d %.2d:%.2d:%.2d",
             1900 + tm.tm_year, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);

    result["lastReceiveTime"] = timeStr;
    result["pktCommand"] = __atomic_load_n(&pktCommand, __ATOMIC_RELAXED);
    result["pktSyncSeqOpen"] = __atomic_load_n(&pktSyncSeqOpen, __ATOMIC_RELAXED);
    result["pktSyncSeqStart"] = __atomic_load_n(&pktSyncSeqStart, __ATOMIC_RELAXED);
    result["pktSyncSeqStop"] = __atomic_load_n(&pktSyncSeqStop, __ATOMIC_RELAXED);
    result["pktSyncSeqSync"] = __atomic_load_n(&pktSyncSeqSync, __ATOMIC_RELAXED);
    result["pktSyncMedOpen"] = __atomic_load_n(&pktSyncMedOpen, __ATOMIC_RELAXED);
    result["pktSyncMedStart"] = __atomic_load_n(&pktSyncMedStart, __ATOMIC_RELAXED);
    result["pktSyncMedStop"] = __atomic_load_n(&pktSyncMedStop, __ATOMIC_RELAXED);
    result["pktSyncMedSync"] = __atomic_load_n(&pktSyncMedSync, __ATOMIC_RELAXED);
    result["pktBlank"] = __atomic_load_n(&pktBlank, __ATOMIC_RELAXED);
    result["pktPing"] = __atomic_load_n(&pktPing, __ATOMIC_RELAXED);
    result["pktPlugin"] = __atomic_load_n(&pktPlugin, __ATOMIC_RELAXED);
    result["pktFPPCommand"] = __atomic_load_n(&pktFPPCommand, __ATOMIC_RELAXED);
    result["pktError"] = __atomic_load_n(&pktError, __ATOMIC_RELAXED);

    return result;
}
