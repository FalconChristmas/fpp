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

#ifdef PLATFORM_OSX
#include <netinet/udp.h>
#endif

#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <errno.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <map>
#include <memory>
#include <set>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#include "EPollManager.h"
#include "FileMonitor.h"
#include "Sequence.h"
#include "Timers.h"
#include "Warnings.h"
#include "common.h"
#include "e131defs.h"
#include "fppversion.h"
#include "log.h"
#include "settings.h"
#include "channeloutput/ChannelOutputSetup.h"
#include "channeloutput/DDP.h"
#include "channeloutput/Universe.h"
#include "channeloutput/channeloutputthread.h"
#include "commands/Commands.h"

#include "channeloutput/serialutil.h"
#include "util/GPIOUtils.h"

#include "e131bridge.h"
#include "SysSocket.h"

#ifndef PLATFORM_OSX
#include <linux/filter.h>
#endif

#define BRIDGE_INVALID_UNIVERSE_INDEX 0xFFFFFF
// Cached "looked it up, not configured" marker, distinct from the
// "never looked up" state above. Internal to the universe caches.
#define BRIDGE_UNIVERSE_NOT_FOUND 0xFFFFFE

static int bridgeSock = -1;
static int ddpSock = -1;
static std::atomic<int> artnetSock = -1;
static volatile bool artnetSocketAsInput = false;

static long long last_packet_time = GetTimeMS();
static constexpr long long DEFAULT_EXPIRE_MS = 1000;
static long long expireOffSet = DEFAULT_EXPIRE_MS; // the Timeout of ci-universes.json

// When true, the bridge tracks the active source per universe and prefers
// the highest-priority sender. For E1.31 the priority comes from the packet
// header; for ArtNet (which has no priority field) all senders share the
// same priority so it reduces to first-source-wins with timeout failover.
// A lower-priority source only takes over if the current source stops
// sending for longer than expireOffSet.
static std::atomic<bool> sourcePriorityEnabled{false};

// Where the packet being handled came from.  Each receive path sets it
// before handing a packet on: ArtNet handlers read it (they get no source
// without changing the public AddArtNetOpcodeHandler signature), and so does
// the bridging-while-playing warning.  The protocol is set once per wakeup
// (StartBridgeWakeup) and ip per packet, so a packet costs one store.
// Main loop only.
struct BridgeSource {
    const char* protocol = ""; // a string literal
    in_addr_t ip = 0;          // network inputs; 0 for DMX
    // GetMonotonicTimeMS(), read by the warning the first time it needs it in
    // a wakeup and 0 until then: on a BBB or Pi Zero, with no ARM arch timer,
    // every clock read is a syscall, and most wakeups never warn.
    long long nowMS = 0;
};
static BridgeSource currentBridgeSource;
static inline void StartBridgeWakeup(const char* protocol) {
    currentBridgeSource.protocol = protocol;
    currentBridgeSource.ip = 0;
    currentBridgeSource.nowMS = 0;
}
// Received length of the ArtNet packet being handled, set alongside it.
static int currentArtNetPacketLen = 0;

// The per-universe counters are bumped by the packet path, and read and reset
// from the HTTP threads, so every access is a relaxed atomic one: a reset
// racing an increment was a data race, as was the stats read itself.
// UniverseEntry keeps plain fields (its layout is shared), hence the builtins.
static inline void StatAdd(uint32_t& c, uint32_t n) {
    __atomic_fetch_add(&c, n, __ATOMIC_RELAXED);
}
static inline uint32_t StatLoad(const uint32_t& c) {
    return __atomic_load_n(&c, __ATOMIC_RELAXED);
}
static inline void StatStore(uint32_t& c, uint32_t v) {
    __atomic_store_n(&c, v, __ATOMIC_RELAXED);
}

// Evaluate whether to accept a packet from the given source for this
// universe under the priority-aware policy. Updates the entry's active
// source state as a side effect. Returns true if the packet should be
// applied; false if it should be suppressed. sourceJustSwitched is set to
// true when the caller should skip sequence-number error counting for this
// packet because the active source identifier just changed.
static inline bool EvaluateSource(UniverseEntry& entry,
                                  const uint8_t* sourceId,
                                  uint8_t priority,
                                  bool& sourceJustSwitched) {
    sourceJustSwitched = false;
    // The active source's age is on the monotonic clock.  It was the packets'
    // wall-clock time: a step back kept a stopped source "active" for the size
    // of the step, so the backup source stayed suppressed and the output froze
    // on the last frame of the one that stopped.
    long long packetTime = GetMonotonicTimeMS();
    bool idMatches = entry.activeSourceValid &&
                     memcmp(entry.activeSourceId, sourceId, 16) == 0;
    bool expired = entry.activeSourceValid &&
                   (packetTime - entry.activeSourceLastTime) > expireOffSet;

    if (!entry.activeSourceValid || expired || priority > entry.activeSourcePriority) {
        if (entry.activeSourceValid && !idMatches) {
            sourceJustSwitched = true;
        }
        memcpy(entry.activeSourceId, sourceId, 16);
        entry.activeSourcePriority = priority;
        entry.activeSourceLastTime = packetTime;
        entry.activeSourceValid = true;
        return true;
    }
    if (idMatches) {
        entry.activeSourcePriority = priority;
        entry.activeSourceLastTime = packetTime;
        return true;
    }
    // Lower-or-equal priority from a different source while the current
    // source is still active; suppress it.
    StatAdd(entry.suppressedPackets, 1);
    return false;
}

#define MAX_MSG 64
// Batches of MAX_MSG read per wakeup.  The sockets are level-triggered, so
// what is left is read on the next pass; draining until empty let a sender
// faster than fppd keep the main loop in here for good.
static constexpr int MAX_BATCHES_PER_WAKEUP = 64;
#define BUFSIZE 1500
static struct mmsghdr msgs[MAX_MSG];
static struct iovec iovecs[MAX_MSG];
static uint8_t buffers[MAX_MSG][BUFSIZE + 1];
static struct sockaddr_in inAddress[MAX_MSG];

// One lookup cache per protocol: E1.31 and ArtNet number their universes
// independently, so ArtNet universe N and E1.31 universe N are different
// inputs and a packet must only ever land on an entry of its own protocol.
// ArtNet's Port-Address is 15 bits.
static unsigned int E131UniverseCache[65536];
static unsigned int ArtNetUniverseCache[32768];

static std::vector<UniverseEntry> InputUniverses;
static int InputUniverseCount;

// DMX serial inputs live apart from the UDP universe list. The UDP reload
// path rebuilds InputUniverses from scratch, so anything else stored in that
// vector is destroyed (and any index captured by an epoll callback goes
// stale) on every ci-universes.json change. shared_ptr gives each DMX entry
// an identity that survives both reload paths.
static std::vector<std::shared_ptr<UniverseEntry>> DMXInputs;

// Guards the STRUCTURE of InputUniverses/DMXInputs. Reloads (main loop) swap
// the containers while GetE131UniverseBytesReceived/ResetBytesReceived run on
// the HTTP server's worker threads; without this a stats poll during a config
// reload reads a vector mid-rebuild. The packet path runs on the same
// main-loop thread as every mutation, so it deliberately does NOT take this -
// a freed vector is the danger, not a counter being bumped meanwhile.
static std::mutex universesStructureLock;

static std::atomic<uint64_t> ddpBytesReceived{0};
static std::atomic<uint32_t> ddpPacketsReceived{0};
static std::atomic<uint32_t> ddpErrors{0};

static uint32_t ddpLastSequence = 0;
static uint32_t ddpLastChannel = 0;
// The channel range DDP has covered.  Written only by the main loop's packet
// handler, read by the stats endpoint from the HTTP threads.
static std::atomic<uint32_t> ddpMinChannel{0xFFFFFFF};
static std::atomic<uint32_t> ddpMaxChannel{0};

static std::atomic<uint32_t> e131Errors{0};
static std::atomic<uint32_t> e131SyncPackets{0};
static UniverseEntry unknownUniverse;

// Sync universes we've auto-joined the multicast group for, based on the
// sync-address field advertised in received data packets. Lets sync packets
// reach the bridge even when the sync universe isn't a configured input.
// Capped: every new one costs a getifaddrs() and a join per interface on the
// main loop, and the field comes from whoever sends a packet, so a stream
// with a different sync address in each packet would otherwise join groups
// (and stall the loop) without limit.  A real show uses one or two.
static std::set<int> joinedSyncUniverses;
static constexpr size_t MAX_JOINED_SYNC_UNIVERSES = 16;
static bool syncUniverseCapLogged = false;

// Set by the receive path, read by status and the main loop.
static std::atomic<bool> bridgeDataReceived{ false };

static std::map<int, std::function<bool(uint8_t* data, long long packetTime)>> ArtNetOpcodeHandlers;

// The ArtNet socket is shared by everything that speaks ArtNet: the protocol
// fixes the port, so the bridge and any plugin extending ArtNet necessarily
// receive on one descriptor. Its epoll registration therefore belongs HERE and
// nowhere else, driven by whether any opcode handler currently wants packets.
//
// It used to be registered by each interested party instead, which does not
// work for a shared descriptor. EPollManager holds one callback per fd, so the
// second registration silently replaced the first, and the first removal took
// the descriptor out of the epoll set for everyone - unloading a plugin that
// had registered it stopped the bridge receiving ArtNet entirely. Keeping it
// here also means the callback is always FPP's own, never a plugin's, so an
// unloaded plugin can never leave the loop dispatching into an unmapped
// library.
//
// While a handler is waiting for a socket that could not be opened (another
// program holds 6454), a main-loop timer keeps calling back in here.  The
// socket can appear without this function running at all -- the ArtNet
// output asks for it from the output thread on every frame -- and nothing
// else would put it in the epoll set: ArtNet input stayed dead after the
// port came free, with the warning that said so already taken down.  The
// timer also retries the port itself when nothing else asks for it.
static constexpr const char* ARTNET_INPUT_RETRY_TIMER = "ArtNetInputRetry";
static bool artnetInputRetryRunning = false;

static void UpdateArtNetInputRegistration() {
    bool wanted = !ArtNetOpcodeHandlers.empty();
    if (wanted && artnetSock < 0) {
        // A handler wants ArtNet packets on a player that has no ArtNet input
        // of its own, so there is no socket yet. Create it - this is what the
        // callers who used to register the descriptor themselves were doing by
        // calling CreateArtNetSocket(), and without it a plugin's triggers
        // would silently stop working wherever the bridge has no ArtNet.
        // After a failure this returns at once until its retry interval is up.
        CreateArtNetSocket();
    }
    bool waiting = wanted && artnetSock < 0;
    if (waiting != artnetInputRetryRunning) {
        artnetInputRetryRunning = waiting;
        if (waiting) {
            Timers::INSTANCE.addPeriodicTimer(ARTNET_INPUT_RETRY_TIMER, 1000, []() {
                UpdateArtNetInputRegistration();
            });
        } else {
            Timers::INSTANCE.stopPeriodicTimer(ARTNET_INPUT_RETRY_TIMER);
        }
    }
    if (artnetSock < 0) {
        return;
    }
    if (wanted && !artnetSocketAsInput) {
        std::function<bool(int)> f = [](int i) {
            return Bridge_ReceiveArtNetData();
        };
        EPollManager::INSTANCE.addFileDescriptor(artnetSock, f);
        artnetSocketAsInput = true;
    } else if (!wanted && artnetSocketAsInput) {
        EPollManager::INSTANCE.removeFileDescriptor(artnetSock);
        artnetSocketAsInput = false;
    }
}

void AddArtNetOpcodeHandler(int opCode, std::function<bool(uint8_t* data, long long packetTime)> handler) {
    ArtNetOpcodeHandlers[opCode] = handler;
    UpdateArtNetInputRegistration();
}
void RemoveArtNetOpcodeHandler(int opCode) {
    ArtNetOpcodeHandlers.erase(opCode);
    UpdateArtNetInputRegistration();
}

// Changed by input config reloads, read by the output thread.
static std::atomic<bool> hasUDP{ false };
static std::atomic<bool> hasDMX{ false };
bool InputsEnabled() {
    return hasUDP || hasDMX;
}

// prototypes for functions below
// These return true to have the data sent out now, on a sync packet or a DDP
// push.  Not while the data is ignored for a running sequence: there is
// nothing new to send.
bool Bridge_StoreData(uint8_t* bridgeBuffer, long long packetTime, int msgLen);
bool Bridge_StoreDDPData(uint8_t* bridgeBuffer, long long packetTime, int msgLen);
void BridgeShutdownUDP(bool reloading);
int Bridge_GetIndexFromUniverseNumber(int universe, bool artnet);
void InputUniversesPrint();
inline void SetBridgeData(uint8_t* data, int startChannel, int len, long long packetTime);
inline void CommitBridgeData();

// Size the receive buffer on a bridge input socket. A show pushing several
// hundred universes delivers a full frame as one back-to-back burst (hundreds
// of packets), and the main loop can stall for a frame or two doing output
// processing before it drains the socket. If the receive buffer is too small
// the kernel tail-drops that burst. A plain SO_RCVBUF request is silently
// clamped to net.core.rmem_max, so scale the request to the packets in a frame
// and try SO_RCVBUFFORCE first (fppd runs as root, so CAP_NET_ADMIN lets it
// bypass rmem_max); fall back to the clamped SO_RCVBUF otherwise.
static void SetBridgeReceiveBufferSize(int sock, long packetsPerFrame) {
    // ~4KB/packet leaves several frames of burst headroom even after the
    // kernel's per-packet accounting overhead; clamp to a floor and ceiling.
    long desired = packetsPerFrame * 4096;
    if (desired < 512 * 1024) {
        desired = 512 * 1024;
    } else if (desired > 16 * 1024 * 1024) {
        desired = 16 * 1024 * 1024;
    }
    int bufSize = (int)desired;
    bool forced = false;
#ifdef SO_RCVBUFFORCE
    forced = setsockopt(sock, SOL_SOCKET, SO_RCVBUFFORCE, &bufSize, sizeof(bufSize)) == 0;
#endif
    if (!forced) {
        // Not privileged (or unsupported): plain request, clamped to rmem_max.
        setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &bufSize, sizeof(bufSize));
    }
    int actual = 0;
    socklen_t len = sizeof(actual);
    if (getsockopt(sock, SOL_SOCKET, SO_RCVBUF, &actual, &len) == 0) {
        LogDebug(VB_E131BRIDGE, "Bridge socket %d recv buffer: requested %d, granted %d\n",
                 sock, bufSize, actual);
    }
}

// E1.31 and ArtNet send a packet per configured input universe.  DDP input
// is not configured by universe -- it lands anywhere in the channel buffer --
// so a box fed only DDP counted no universes and got the floor, about 450
// full packets: two frames of a few hundred thousand channels.  A sender
// sends the channels the outputs here use, up to 1440 to a packet, so count
// the packets that cover each output range.
static long DDPPacketsPerFrame() {
    long packets = 0;
    auto ranges = GetOutputRangesSnapshot();
    for (const auto& r : *ranges) {
        packets += ((long)r.second + 1439) / 1440;
    }
    return packets;
}

void Bridge_OutputRangesChanged() {
    if (ddpSock >= 0) {
        SetBridgeReceiveBufferSize(ddpSock, DDPPacketsPerFrame());
    }
}

// Why ArtNet is off (or is sending from another port), as shown in the
// warning banner; empty while the socket is fine.  The ArtNet port is fixed
// by the protocol, so another program holding it (a second player, xLights,
// a plugin) is an ordinary condition, not a fault.
static constexpr int WARNING_ID_ARTNET_PORT = 54;
static std::string artnetPortWarning;
// When the last attempt to open the socket failed (GetMonotonicTimeMS()), 0
// if it didn't.  An ArtNet output asks for the socket on every frame while it
// has none, and every attempt used to log an error: 20-40 lines a second to
// the log for as long as the port stayed taken.  Attempts from there are made
// at most every ARTNET_RETRY_MS.
static long long artnetFailedAt = 0;
static constexpr long long ARTNET_RETRY_MS = 10000;
static std::mutex artnetSocketMutex;
// the socket's reuseport group hands all its input to it (CreateArtNetSocket)
static bool artnetSteered = false;

// Caller holds artnetSocketMutex.
static void SetArtNetPortWarning(const std::string& msg) {
    if (msg == artnetPortWarning) {
        return;
    }
    if (!artnetPortWarning.empty()) {
        WarningHolder::RemoveWarning(WARNING_ID_ARTNET_PORT, artnetPortWarning);
    }
    artnetPortWarning = msg;
    if (!msg.empty()) {
        LogWarn(VB_E131BRIDGE, "%s\n", msg.c_str());
        WarningHolder::AddWarning(WARNING_ID_ARTNET_PORT, msg);
    }
}

int CreateArtNetSocket(uint32_t sourceAddr, bool allowPortChange) {
    std::lock_guard<std::mutex> lock(artnetSocketMutex);
    if (artnetSock >= 0) {
        return artnetSock;
    }
    // Callers that can fall back to another port (output setup, a network
    // change) always try: they are rare, and the fallback is what lets ArtNet
    // output run at all while the port is taken.
    long long now = GetMonotonicTimeMS();
    if (!allowPortChange && artnetFailedAt && now - artnetFailedAt < ARTNET_RETRY_MS) {
        return -1;
    }
    auto failed = [now](const std::string& msg) {
        artnetFailedAt = now ? now : 1;
        // Logged once, when it changes; the warning says it from then on.
        SetArtNetPortWarning(msg);
        return -1;
    };

    int artnetSockT = OpenSocket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (artnetSockT < 0) {
        // As for a failed bind below: run without ArtNet, don't exit().
        return failed(std::string("ArtNet is off: could not create its socket (") + FPPstrerror(errno) + ")");
    }
    int enable = 1;
    // need to be able to send broadcast for ArtPollReply
    setsockopt(artnetSockT, SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable));
    enable = 1;
#ifdef PLATFORM_OSX
    setsockopt(artnetSockT, IPPROTO_UDP, UDP_NOCKSUM, (void*)&enable, sizeof enable);
#else
    setsockopt(artnetSockT, SOL_SOCKET, SO_NO_CHECK, (void*)&enable, sizeof enable);
#endif
    SetBridgeReceiveBufferSize(artnetSockT, InputUniverseCount);
    int bufSize = 512 * 1024;
    setsockopt(artnetSockT, SOL_SOCKET, SO_SNDBUF, &bufSize, sizeof(bufSize));

    // A local: CreateArtNetSocket runs on the output thread as well as the
    // main loop, and a bind address shared with OpenBridgeSocket could be
    // rewritten between filling it in and bind().
    struct sockaddr_in addr;
    memset((char*)&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = sourceAddr == 0 ? htonl(INADDR_ANY) : (in_addr_t)sourceAddr;
    addr.sin_port = htons(0x1936); // artnet port
    std::string warning;
#ifndef PLATFORM_OSX
    // Lets the per-controller Art-Net send sockets (CreateArtNetSendSocket)
    // share this address and port.  Only sockets of this process's user can
    // join, and each of them has to ask for it too.
    setsockopt(artnetSockT, SOL_SOCKET, SO_REUSEPORT, &enable, sizeof(enable));
#endif
    // Bind the socket to address/port
    if (bind(artnetSockT, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        std::string why = FPPstrerror(errno);
        if (!allowPortChange) {
            close(artnetSockT);
            return failed("ArtNet is off: could not open UDP port 6454 (" + why + ")");
        }
        addr.sin_port = htons(0); // let OS pick port
        if (bind(artnetSockT, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
            std::string why2 = FPPstrerror(errno);
            close(artnetSockT);
            return failed("ArtNet is off: could not open UDP port 6454 (" + why + ") or any other port (" + why2 + ")");
        }
        // Output still works from here, but nothing reaches ArtNet input or
        // ArtPoll on 6454 until the socket is opened again.
        // Nothing retries 6454 once a socket is open on another port, so this
        // stays up until FPPD restarts (or the output interface changes) --
        // and says so.
        warning = "ArtNet input is off and ArtNet output is sent from another port: could not open UDP port 6454 (" + why +
                  "). Restart FPPD once the port is free.";
    }
#ifndef PLATFORM_OSX
    // Every unicast packet for the port comes here, never to a send socket
    // sharing it: a reuseport group hands each packet to the member its
    // program picks, and this one picks member 0, which is this socket - the
    // group is created by this bind, and the socket is only closed at
    // shutdown.  (Broadcasts go to every member; the send sockets drop theirs.)
    struct sock_filter steer[] = { BPF_STMT(BPF_RET | BPF_K, 0) };
    struct sock_fprog steerProg = { 1, steer };
    if (setsockopt(artnetSockT, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &steerProg, sizeof(steerProg)) == 0) {
        artnetSteered = true;
    } else {
        LogWarn(VB_E131BRIDGE, "Could not steer ArtNet input to its socket (%s): Art-Net from the ArtNet port goes out on one shared socket\n",
                FPPstrerror(errno));
    }
#endif
    artnetFailedAt = 0;
    SetArtNetPortWarning(warning);
    if (warning.empty()) {
        LogDebug(VB_E131BRIDGE, "ArtNet socket open on UDP port 6454\n");
    }
    artnetSock = artnetSockT;
    return artnetSock;
}

bool ArtNetSocketOpen() {
    return artnetSock >= 0;
}

// Whether the kernel takes the reuseport steering program the per-controller
// send sockets depend on (Linux 4.5 and later), tried once on a throwaway
// socket so the answer doesn't depend on whether the ArtNet socket is open yet.
bool ArtNetSendSocketsSupported() {
#ifdef PLATFORM_OSX
    return false;
#else
    static const bool supported = []() {
        int s = OpenSocket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) {
            return false;
        }
        int enable = 1;
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        struct sock_filter steer[] = { BPF_STMT(BPF_RET | BPF_K, 0) };
        struct sock_fprog steerProg = { 1, steer };
        bool ok = setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &enable, sizeof(enable)) == 0 &&
                  bind(s, (struct sockaddr*)&addr, sizeof(addr)) == 0 &&
                  setsockopt(s, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &steerProg, sizeof(steerProg)) == 0;
        close(s);
        return ok;
    }();
    return supported;
#endif
}

int CreateArtNetSendSocket() {
#ifdef PLATFORM_OSX
    return -1;
#else
    if (CreateArtNetSocket() < 0) {
        return -1;
    }
    std::lock_guard<std::mutex> lock(artnetSocketMutex);
    if (artnetSock < 0 || !artnetSteered) {
        // without the steering, a send socket could be handed input meant
        // for the bridge
        return -1;
    }
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    if (getsockname(artnetSock, (struct sockaddr*)&addr, &len) != 0) {
        return -1;
    }
    int s = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return -1;
    }
    int enable = 1;
    setsockopt(s, SOL_SOCKET, SO_NO_CHECK, (void*)&enable, sizeof enable);
    // Drop whatever is delivered here: broadcasts reach every socket on the
    // port, and nothing reads this one.
    struct sock_filter dropAll[] = { BPF_STMT(BPF_RET | BPF_K, 0) };
    struct sock_fprog dropProg = { 1, dropAll };
    // Bound, not connect()ed: a connected socket outranks the group for
    // packets from its peer and would take that controller's replies.
    if (setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &enable, sizeof(enable)) != 0 ||
        setsockopt(s, SOL_SOCKET, SO_ATTACH_FILTER, &dropProg, sizeof(dropProg)) != 0 ||
        bind(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        LogDebug(VB_E131BRIDGE, "Could not open an ArtNet send socket: %s\n", FPPstrerror(errno));
        close(s);
        return -1;
    }
    return s;
#endif
}

void ResetArtNetSocketFailure() {
    // A config reload may have removed whatever wanted ArtNet, and then
    // nothing would ever retry and take the warning down.  Forget the failure
    // instead: anything that still needs the socket asks again straight away
    // and raises the warning again if the port is still taken.
    std::lock_guard<std::mutex> lock(artnetSocketMutex);
    if (artnetSock < 0) {
        artnetFailedAt = 0;
        SetArtNetPortWarning("");
    }
}

// Network/DMX input problems.  Shares its id with the ArtNet port warning
// above; each message is stored where it is raised and retracted by the next
// reload of the config that produced it.
static constexpr int WARNING_ID_INPUT = 54;

// Total universe entries across every row of ci-universes.json.  Each row is
// already held to 65536 (a universe number is 16 bits), but a hundred such
// rows built millions of entries -- hundreds of MB on a device with 512MB.
// 65536 is more than any real input config: every E1.31 universe.
static constexpr size_t MAX_INPUT_UNIVERSES = 65536;
static std::string universeCapWarning;

/*
 *
 */
bool LoadInputUniversesFromFile(void) {
    // The previous load's cap warning; raised again below if still true.
    if (!universeCapWarning.empty()) {
        WarningHolder::RemoveWarning(WARNING_ID_INPUT, universeCapWarning);
        universeCapWarning.clear();
    }
    // Built locally and swapped in under universesStructureLock at the end so
    // an HTTP-thread stats reader never sees the vector mid-rebuild.
    std::vector<UniverseEntry> newUniverses;
    bool truncated = false;
    std::string filename = FPP_DIR_CONFIG("/ci-universes.json");

    LogDebug(VB_E131BRIDGE, "Opening File Now %s\n", filename.c_str());

    if (!FileExists(filename)) {
        // Normal on any player with no bridge input configured, which is most of
        // them -- not an error.  (ci-dmx.json below already treats its own
        // absence this way.)
        LogDebug(VB_E131BRIDGE, "Universe file %s does not exist\n",
                 filename.c_str());
        expireOffSet = DEFAULT_EXPIRE_MS;
        return false;
    }

    Json::Value root;
    if (!LoadJsonFromFile(filename, root, JsonRoot::Object)) {
        LogErr(VB_E131BRIDGE, "Error parsing %s\n", filename.c_str());
        return false;
    }

    Json::Value outputs = root["channelInputs"];

    std::string type;
    int start = 0;
    int count = 0;

    bool enabled = false;
    // Not the last load's: a Timeout that was cleared is the default again.
    long long expire = DEFAULT_EXPIRE_MS;
    // Every value comes out of a file a user or an API may have written with
    // the wrong JSON type, and jsoncpp throws on those: an entry or a universe
    // that can't be read is skipped (with a warning) instead of the exception
    // reaching std::terminate during startup.
    if (!outputs.isArray()) {
        if (!outputs.isNull()) {
            WarningHolder::InvalidConfigEntry("ci-universes.json", "channelInputs is not a list");
        }
        outputs = Json::Value(Json::arrayValue);
    }
    for (int c = 0; c < outputs.size(); c++) {
        try {
            const Json::Value& o = outputs[c];
            if (o["type"].asString() != "universes")
                continue;

            if (o["enabled"].asInt() == 0)
                continue;

            if (o.isMember("timeout")) {
                if (!o["timeout"].isNull()) {
                    expire = std::max(o["timeout"].asInt(), 10);
                }
            }

            Json::Value univs = o["universes"];
            if (!univs.isArray()) {
                univs = Json::Value(Json::arrayValue);
            }
            enabled = true;
            for (int i = 0; i < univs.size(); i++) {
                try {
                    const Json::Value& u = univs[i];
                    int active = u["active"].asInt();
                    if (!active) {
                        continue;
                    }
                    // read everything before adding anything, so a bad field
                    // can't leave half a universe range behind
                    int universe = u["id"].asInt();
                    int count = u.get("universeCount", Json::Value(1)).asInt();
                    int startChannel = u["startChannel"].asInt();
                    int channelCount = u["channelCount"].asInt();
                    int type = u["type"].asInt();
                    std::string address = type == 1 ? u["address"].asString() : std::string();
                    int priority = u["priority"].asInt();
                    // universe numbers are 16 bits: a bigger count only built
                    // entries nothing can address (and a huge one, millions)
                    count = std::clamp(count, 0, 65536);
                    if (type < 0 || type > 3) {
                        continue;
                    }
                    for (int x = 0; x < count; ++x) {
                        if (newUniverses.size() >= MAX_INPUT_UNIVERSES) {
                            truncated = true;
                            break;
                        }
                        UniverseEntry entry;
                        entry.active = active;
                        entry.universe = universe + x;
                        entry.startAddress = startChannel;
                        entry.size = channelCount;
                        entry.type = type;
                        if (type == 1) { // UnicastAddress
                            snprintf(entry.unicastAddress, sizeof(entry.unicastAddress), "%s", address.c_str());
                        } else { // Multicast, ArtNet
                            entry.unicastAddress[0] = 0;
                        }
                        entry.priority = priority;
                        startChannel += channelCount;
                        newUniverses.push_back(entry);
                    }
                } catch (const std::exception& e) {
                    WarningHolder::InvalidConfigEntry("ci-universes.json", e.what());
                }
            }
        } catch (const std::exception& e) {
            WarningHolder::InvalidConfigEntry("ci-universes.json", e.what());
        }
    }
    if (truncated) {
        universeCapWarning = "Channel Inputs: only the first " + std::to_string(MAX_INPUT_UNIVERSES) +
                             " input universes are used; the rest of ci-universes.json is ignored";
        LogWarn(VB_E131BRIDGE, "%s\n", universeCapWarning.c_str());
        WarningHolder::AddWarning(WARNING_ID_INPUT, universeCapWarning);
    }

    expireOffSet = expire;

    std::lock_guard<std::mutex> lg(universesStructureLock);
    InputUniverses = std::move(newUniverses);
    InputUniverseCount = InputUniverses.size();
    return enabled;
}

// Ranges written since the last CommitBridgeData(). A receive callback
// drains a burst of packets in one go; deferring the range bookkeeping to a
// single commit takes the sequence's range lock once per burst instead of
// once per packet. Every path that calls SetBridgeData must commit before
// returning to the epoll loop.
static std::vector<std::pair<uint32_t, uint32_t>> pendingBridgeRanges;

// "Received <protocol> data from <sender> while a sequence is running;
// ignored", while Bridge Data Priority is "Warn If Sequence Running" (which
// also drops the data; the warning-11 help page explains the setting).  One
// warning, naming the first sender: another sender while it stands changes
// it, once, to "... from <sender> and others ...", so a flood of senders
// can't add warnings.  Refreshed at most once a second, and gone 60s after
// the data stops.  Main loop only.
static struct {
    BridgeSource first;
    bool others = false;
    std::string message;    // as raised, to take it down when it changes; empty until then
    long long raisedAt = 0; // GetMonotonicTimeMS()
} bridgeDuringSequence;

static void WarnBridgeDataDuringSequence() {
    BridgeSource& src = currentBridgeSource;
    if (src.nowMS == 0) {
        src.nowMS = GetMonotonicTimeMS();
    }
    auto& w = bridgeDuringSequence;
    long long now = src.nowMS;
    // The monotonic clock starts at boot, so raisedAt = 0 alone would make a
    // warning look raised in the first minute of uptime: check the message.
    bool standing = !w.message.empty() && now - w.raisedAt <= 60 * 1000LL;
    bool sameSender = !strcmp(src.protocol, w.first.protocol) && src.ip == w.first.ip;
    if (standing && (sameSender || w.others)) {
        if (now - w.raisedAt >= 1000) {
            w.raisedAt = now;
            WarningHolder::AddWarningTimeout(60, 11, w.message);
        }
        return;
    }
    if (standing) {
        w.others = true;
        WarningHolder::RemoveWarning(11, w.message);
    } else {
        w.first = src;
        w.others = false;
    }
    std::string from;
    if (strcmp(w.first.protocol, "DMX")) {
        char abuf[INET_ADDRSTRLEN] = { 0 };
        struct in_addr a;
        a.s_addr = w.first.ip;
        inet_ntop(AF_INET, &a, abuf, sizeof(abuf));
        from = std::string(" from ") + abuf;
    }
    w.message = std::string("Received ") + w.first.protocol + " data" + from +
                (w.others ? " and others" : "") + " while a sequence is running; ignored";
    w.raisedAt = now;
    LogDebug(VB_E131BRIDGE, "%s\n", w.message.c_str());
    // id 11: www/warnings-definitions.json, www/help/warning-helpers/warning-11.md
    WarningHolder::AddWarningTimeout(60, 11, w.message);
}

inline void SetBridgeData(uint8_t* data, int startChannel, int len, long long packetTime) {
    last_packet_time = packetTime;
    // Every received packet.  Only status reads it ("bridging"), and nothing
    // is published through it, so it needs no barriers.
    bridgeDataReceived.store(true, std::memory_order_relaxed);
    bool warnDue = false;
    if (sequence->WriteBridgeData(data, startChannel, len, warnDue)) {
        pendingBridgeRanges.emplace_back(startChannel, len);
    } else if (warnDue) {
        WarnBridgeDataDuringSequence();
    }
}
inline void CommitBridgeData() {
    if (!pendingBridgeRanges.empty()) {
        // Expiry is on the monotonic clock (as Sequence compares it).  It was
        // the packets' wall-clock time, so a clock stepping back kept stale
        // bridge pixels over the sequence for as long as the step; and the
        // serial-input path, whose time already included the timeout, got it
        // added twice.
        sequence->CommitBridgeRanges(pendingBridgeRanges, GetMonotonicTimeMS() + expireOffSet);
        pendingBridgeRanges.clear();
    }
}

// Add or drop multicast-group membership for the 239.255.x.y address
// associated with an E1.31 universe across every non-loopback IPv4
// interface. Op is IP_ADD_MEMBERSHIP or IP_DROP_MEMBERSHIP.
static void ChangeE131MulticastMembership(int universe, int op) {
    if (bridgeSock < 0 || universe <= 0) {
        return;
    }
    struct ip_mreq mreq;
    char strMulticastGroup[16];
    snprintf(strMulticastGroup, sizeof(strMulticastGroup), "239.255.%d.%d",
             universe / 256, universe % 256);
    mreq.imr_multiaddr.s_addr = inet_addr(strMulticastGroup);

    const char* action = (op == IP_ADD_MEMBERSHIP) ? "Adding" : "Removing";
    LogInfo(VB_E131BRIDGE, "%s group %s\n", action, strMulticastGroup);

    struct ifaddrs* interfaces;
    if (getifaddrs(&interfaces) < 0) {
        return;
    }
    char address[16];
    address[0] = 0;
    int multicastJoined = 0;
    for (struct ifaddrs* tmp = interfaces; tmp; tmp = tmp->ifa_next) {
        if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET) {
            GetInterfaceAddress(tmp->ifa_name, address, NULL, NULL);
            if (strcmp(address, "127.0.0.1")) {
                mreq.imr_interface.s_addr = inet_addr(address);
                if (setsockopt(bridgeSock, IPPROTO_IP, op, &mreq, sizeof(mreq)) < 0) {
                    LogWarn(VB_E131BRIDGE, "   %s multicast group %s failed on interface %s: %s\n",
                            action, strMulticastGroup, tmp->ifa_name, FPPstrerror(errno));
                }
                multicastJoined = 1;
            }
        }
    }
    if (!multicastJoined && op == IP_ADD_MEMBERSHIP) {
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(bridgeSock, IPPROTO_IP, op, &mreq, sizeof(mreq)) < 0) {
            LogWarn(VB_E131BRIDGE, "   Could not setup Multicast Group %s on default interface\n",
                    strMulticastGroup);
        }
    }
    freeifaddrs(interfaces);
}

/*
 * Read data waiting for us
 */
bool Bridge_ReceiveE131Data(void) {
    //	LogExcess(VB_E131BRIDGE, "Bridge_ReceiveData()\n");
    bool sync = false;
    long long packetTime = GetTimeMS();
    StartBridgeWakeup("E1.31");
    int msgcnt = recvmmsg(bridgeSock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    int batches = 1;
    while (msgcnt > 0) {
        for (int x = 0; x < msgcnt; x++) {
            currentBridgeSource.ip = inAddress[x].sin_addr.s_addr;
            sync |= Bridge_StoreData((uint8_t*)buffers[x], packetTime, msgs[x].msg_len);
        }
        msgcnt = ++batches > MAX_BATCHES_PER_WAKEUP ? 0 : recvmmsg(bridgeSock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    }
    CommitBridgeData();
    return sync;
}
bool Bridge_ReceiveDDPData(void) {
    //    LogExcess(VB_E131BRIDGE, "Bridge_ReceiveData()\n");
    int msgcnt = recvmmsg(ddpSock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    int batches = 1;
    bool sync = false;
    long long packetTime = GetTimeMS();
    StartBridgeWakeup("DDP");
    while (msgcnt > 0) {
        for (int x = 0; x < msgcnt; x++) {
            currentBridgeSource.ip = inAddress[x].sin_addr.s_addr;
            sync |= Bridge_StoreDDPData((uint8_t*)buffers[x], packetTime, msgs[x].msg_len);
        }
        msgcnt = ++batches > MAX_BATCHES_PER_WAKEUP ? 0 : recvmmsg(ddpSock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    }
    CommitBridgeData();
    return sync;
}
bool Bridge_ReceiveArtNetData(void) {
    int msgcnt = recvmmsg(artnetSock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    int batches = 1;
    bool sync = false;
    long long packetTime = GetTimeMS();
    StartBridgeWakeup("ArtNet");
    while (msgcnt > 0) {
        for (int x = 0; x < msgcnt; x++) {
            uint8_t* bridgeBuffer = (uint8_t*)buffers[x];
            // The buffers are reused, so bytes past msg_len are stale data
            // from an earlier packet; too-short packets must not reach the
            // signature/opcode checks at all.
            if (msgs[x].msg_len < 12) {
                continue;
            }
            if (bridgeBuffer[0] != 'A' || bridgeBuffer[1] != 'r' || bridgeBuffer[2] != 't' || bridgeBuffer[3] != '-' || bridgeBuffer[4] != 'N' || bridgeBuffer[5] != 'e' || bridgeBuffer[6] != 't' || bridgeBuffer[7] != 0 || bridgeBuffer[11] != 0xE) { // version must be 14
                continue;
            }
            int opCode = (bridgeBuffer[9] << 8) | bridgeBuffer[8];
            auto cb = ArtNetOpcodeHandlers.find(opCode);
            if (cb != ArtNetOpcodeHandlers.end()) {
                currentBridgeSource.ip = inAddress[x].sin_addr.s_addr;
                currentArtNetPacketLen = msgs[x].msg_len;
                sync |= cb->second(bridgeBuffer, packetTime);
            }
        }
        msgcnt = ++batches > MAX_BATCHES_PER_WAKEUP ? 0 : recvmmsg(artnetSock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    }
    CommitBridgeData();
    return sync;
}

// A bridge input port that can't be opened (another program already has it)
// leaves that input off with a warning; fppd used to exit(1) here, which on a
// reload of the input config took a running show down from the main loop, and
// systemd's restart then failed the same way. Each (re)initialization retracts
// what the last one raised, so the banner clears once the port is free and the
// input config is saved again or fppd restarts.
static constexpr int WARNING_ID_BRIDGE_PORT = 72;
static std::vector<std::string> bridgePortWarnings;

static int OpenBridgeSocket(const char* what, int port, long packetsPerFrame) {
    int sock = OpenSocket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    const char* step = "socket";
    if (sock >= 0) {
        struct sockaddr_in addr;
        memset((char*)&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);
        if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            SetBridgeReceiveBufferSize(sock, packetsPerFrame);
            return sock;
        }
        step = "bind";
    }
    int err = errno;
    LogErr(VB_E131BRIDGE, "e131bridge %s %s failed on UDP port %d: %s\n", what, step, port, FPPstrerror(err));
    if (sock >= 0) {
        close(sock);
    }
    std::string msg = std::string(what) + " input is off: could not open UDP port " + std::to_string(port) +
                      " (" + FPPstrerror(err) + ")";
    WarningHolder::AddWarning(WARNING_ID_BRIDGE_PORT, msg);
    bridgePortWarnings.push_back(msg);
    return -1;
}

bool Bridge_Initialize_Internal(bool& hasArtNet) {
    LogExcess(VB_E131BRIDGE, "Bridge_Initialize()\n");

    for (const auto& w : bridgePortWarnings) {
        WarningHolder::RemoveWarning(WARNING_ID_BRIDGE_PORT, w);
    }
    bridgePortWarnings.clear();

    // prepare the msg receive buffers
    memset(msgs, 0, sizeof(msgs));
    for (int i = 0; i < MAX_MSG; i++) {
        iovecs[i].iov_base = buffers[i];
        iovecs[i].iov_len = BUFSIZE;
        msgs[i].msg_hdr.msg_iov = &iovecs[i];
        msgs[i].msg_hdr.msg_iovlen = 1;
        msgs[i].msg_hdr.msg_namelen = sizeof(struct sockaddr_in);
        msgs[i].msg_hdr.msg_name = &inAddress[i];
    }

    /* Initialize our Universe Index lookup caches */
    for (auto& c : E131UniverseCache) {
        c = BRIDGE_INVALID_UNIVERSE_INDEX;
    }
    for (auto& c : ArtNetUniverseCache) {
        c = BRIDGE_INVALID_UNIVERSE_INDEX;
    }

    bool enabled = LoadInputUniversesFromFile();
    hasUDP = enabled;
    bool disableFakeBridges = getSettingInt("DisableFakeNetworkBridges");

    LogInfo(VB_E131BRIDGE, "Universe Count = %d\n", InputUniverseCount);
    InputUniversesPrint();

    if (enabled || !disableFakeBridges) {
        ddpSock = OpenBridgeSocket("DDP", DDP_PORT, DDPPacketsPerFrame());
    }

    hasArtNet = false;
    bool hase131 = false;
    if (enabled) {
        for (int i = 0; i < InputUniverseCount; i++) {
            if (InputUniverses[i].type == E131_TYPE_MULTICAST || InputUniverses[i].type == E131_TYPE_UNICAST) {
                hase131 = true;
            } else if (InputUniverses[i].type == ARTNET_TYPE_BROADCAST || InputUniverses[i].type == ARTNET_TYPE_UNICAST) {
                hasArtNet = true;
            }
        }
    }

    if (hase131 || !disableFakeBridges) {
        int UniverseOctet[2];
        struct ip_mreq mreq;
        char strMulticastGroup[16];
        bridgeSock = OpenBridgeSocket("E1.31", E131_DEST_PORT, InputUniverseCount);

        // get all the addresses
        struct ifaddrs *interfaces, *tmp;
        getifaddrs(&interfaces);

        char address[16];
        address[0] = 0;
        // Join the multicast groups (none without a socket to join them on)
        for (int i = 0; bridgeSock >= 0 && i < InputUniverseCount; i++) {
            if (InputUniverses[i].type == E131_TYPE_MULTICAST) {
                UniverseOctet[0] = InputUniverses[i].universe / 256;
                UniverseOctet[1] = InputUniverses[i].universe % 256;
                snprintf(strMulticastGroup, sizeof(strMulticastGroup), "239.255.%d.%d", UniverseOctet[0], UniverseOctet[1]);
                mreq.imr_multiaddr.s_addr = inet_addr(strMulticastGroup);

                LogInfo(VB_E131BRIDGE, "Adding group %s\n", strMulticastGroup);

                // add group to groups to listen for on eth0 and wlan0 if it exists
                int multicastJoined = 0;
                tmp = interfaces;
                // loop through all the interfaces and subscribe to the group
                while (tmp) {
                    // struct sockaddr_in *sin = (struct sockaddr_in *)tmp->ifa_addr;
                    // strcpy(address, inet_ntoa(sin->sin_addr));
                    if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET) {
                        GetInterfaceAddress(tmp->ifa_name, address, NULL, NULL);
                        if (strcmp(address, "127.0.0.1")) {
                            LogDebug(VB_E131BRIDGE, "   Adding interface %s - %s\n", tmp->ifa_name, address);
                            mreq.imr_interface.s_addr = inet_addr(address);
                            if (setsockopt(bridgeSock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                                LogWarn(VB_E131BRIDGE, "   Could not setup Multicast Group for interface %s\n", tmp->ifa_name);
                            }
                            multicastJoined = 1;
                        }
                    } else if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET6) {
                        // FIXME for ipv6 multicast
                        // LogDebug(VB_E131BRIDGE, "   Inet6 interface %s\n", tmp->ifa_name);
                    }
                    tmp = tmp->ifa_next;
                }

                if (!multicastJoined) {
                    LogDebug(VB_E131BRIDGE, "  Binding to default interface\n");
                    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
                    if (setsockopt(bridgeSock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
                        LogWarn(VB_E131BRIDGE, "   Could not setup Multicast Group\n");
                    }
                }
            }
        }
        freeifaddrs(interfaces);
    }

    if (hasArtNet) {
        CreateArtNetSocket();
    }

    return enabled;
}

static void removeMulticastGroups() {
    for (int i = 0; i < InputUniverseCount; i++) {
        if (InputUniverses[i].type == E131_TYPE_MULTICAST) {
            ChangeE131MulticastMembership(InputUniverses[i].universe, IP_DROP_MEMBERSHIP);
        }
    }
    for (int u : joinedSyncUniverses) {
        ChangeE131MulticastMembership(u, IP_DROP_MEMBERSHIP);
    }
    joinedSyncUniverses.clear();
    syncUniverseCapLogged = false;
}

bool Bridge_StoreData(uint8_t* bridgeBuffer, long long packetTime, int msgLen) {
    // The receive buffers are reused across packets, so anything beyond
    // msgLen is stale data from an earlier packet. Never interpret it.
    if (msgLen <= E131_VECTOR_INDEX) {
        e131Errors++;
        return false;
    }
    if ((bridgeBuffer[E131_VECTOR_INDEX] == VECTOR_ROOT_E131_DATA) &&
        (msgLen >= E131_HEADER_LENGTH) &&
        (bridgeBuffer[E131_START_CODE] == 0x00)) {
        uint32_t universe = ((int)bridgeBuffer[E131_UNIVERSE_INDEX] << 8) + bridgeBuffer[E131_UNIVERSE_INDEX + 1];

        // If the sender advertises a sync universe, make sure we're subscribed
        // to its multicast group so the sync packets reach us. Data is still
        // applied immediately; this only ensures the sync counter updates and
        // sets the stage for any future buffered-until-sync handling.
        int syncUniverse = ((int)bridgeBuffer[E131_SYNC_ADDRESS_INDEX] << 8) +
                           bridgeBuffer[E131_SYNC_ADDRESS_INDEX + 1];
        if (syncUniverse > 0 &&
            Bridge_GetIndexFromUniverseNumber(syncUniverse, false) == BRIDGE_INVALID_UNIVERSE_INDEX &&
            !joinedSyncUniverses.contains(syncUniverse)) {
            if (joinedSyncUniverses.size() < MAX_JOINED_SYNC_UNIVERSES) {
                joinedSyncUniverses.insert(syncUniverse);
                ChangeE131MulticastMembership(syncUniverse, IP_ADD_MEMBERSHIP);
            } else if (!syncUniverseCapLogged) {
                syncUniverseCapLogged = true;
                LogWarn(VB_E131BRIDGE, "Not joining E1.31 sync universe %d: already joined %d sync universes\n",
                        syncUniverse, (int)MAX_JOINED_SYNC_UNIVERSES);
            }
        }

        uint32_t universeIndex = Bridge_GetIndexFromUniverseNumber(universe, false);
        if (universeIndex != BRIDGE_INVALID_UNIVERSE_INDEX) {
            bool sourceJustSwitched = false;
            if (sourcePriorityEnabled.load(std::memory_order_relaxed)) {
                uint8_t sourceId[16];
                memcpy(sourceId, &bridgeBuffer[E131_CID_INDEX], E131_CID_LENGTH);
                if (!EvaluateSource(InputUniverses[universeIndex], sourceId,
                                    bridgeBuffer[E131_PRIORITY_INDEX],
                                    sourceJustSwitched)) {
                    return false;
                }
            }

            uint32_t sn = bridgeBuffer[E131_SEQUENCE_INDEX];
            if (!sourceJustSwitched && StatLoad(InputUniverses[universeIndex].packetsReceived) != 0) {
                if (StatLoad(InputUniverses[universeIndex].lastSequenceNumber) == 255) {
                    // some wrap from 255 -> 1 and some from 255 -> 0, spec doesn't say which
                    if (sn != 0 && sn != 1) {
                        StatAdd(InputUniverses[universeIndex].errorPackets, 1);
                    }
                } else if ((StatLoad(InputUniverses[universeIndex].lastSequenceNumber) + 1) != sn) {
                    StatAdd(InputUniverses[universeIndex].errorPackets, 1);
                }
            }
            StatStore(InputUniverses[universeIndex].lastSequenceNumber, sn);

            // Only store what the packet actually carries: the smaller of the
            // configured universe size, the bytes physically received, and the
            // DMP property count (which includes the start code). Copying the
            // configured size regardless (as this used to) put stale bytes
            // from a previous packet on the wire whenever a packet was short.
            uint32_t dataLen = InputUniverses[universeIndex].size;
            dataLen = std::min(dataLen, (uint32_t)(msgLen - E131_HEADER_LENGTH));
            uint32_t propCount = ((uint32_t)bridgeBuffer[E131_COUNT_INDEX] << 8) | bridgeBuffer[E131_COUNT_INDEX + 1];
            if (propCount > 0) {
                dataLen = std::min(dataLen, propCount - 1);
            }
            SetBridgeData(&bridgeBuffer[E131_HEADER_LENGTH],
                          InputUniverses[universeIndex].startAddress - 1,
                          dataLen,
                          packetTime);
            StatAdd(InputUniverses[universeIndex].bytesReceived, dataLen);
            StatAdd(InputUniverses[universeIndex].packetsReceived, 1);
        } else {
            StatAdd(unknownUniverse.packetsReceived, 1);
            uint32_t len = bridgeBuffer[16] & 0xF;
            len <<= 8;
            len += bridgeBuffer[17];
            StatAdd(unknownUniverse.bytesReceived, len);
            // Per packet; unknownUniverse already counts these.
            LogExcess(VB_E131BRIDGE, "Received e1.31 data packet for unconfigured universe %d\n", universe);
        }
    } else if (bridgeBuffer[E131_VECTOR_INDEX] == VECTOR_ROOT_E131_EXTENDED &&
               msgLen > E131_EXTENDED_PACKET_TYPE_INDEX) {
        if (bridgeBuffer[E131_EXTENDED_PACKET_TYPE_INDEX] == VECTOR_E131_EXTENDED_SYNCHRONIZATION) {
            e131SyncPackets++;
            return !sequence->IsIgnoringBridgeData();
        }
        e131Errors++;
        LogDebug(VB_E131BRIDGE, "Unknown e1.31 extended packet type %d\n", (int)bridgeBuffer[E131_EXTENDED_PACKET_TYPE_INDEX]);
    } else {
        e131Errors++;
        LogDebug(VB_E131BRIDGE, "Unknown e1.31 packet type %d, start code %d\n", (int)bridgeBuffer[E131_VECTOR_INDEX], (int)bridgeBuffer[E131_START_CODE]);
    }
    return false;
}

bool Bridge_HandleArtNetSync(uint8_t* bridgeBuffer, long long packetTime) {
    // sync packet
    return !sequence->IsIgnoringBridgeData();
}
bool Bridge_StoreArtNetData(uint8_t* bridgeBuffer, long long packetTime) {
    if (bridgeBuffer[9] == 0x50 && bridgeBuffer[8] == 0x00) {
        // data packet; 18 byte ArtDMX header, then the channel data
        if (currentArtNetPacketLen < 18) {
            return false;
        }
        uint32_t sn = bridgeBuffer[12];

        uint32_t univ = bridgeBuffer[15];
        univ <<= 8;
        univ &= 0x7F00;
        univ |= bridgeBuffer[14];

        uint32_t len = bridgeBuffer[16];
        len <<= 8;
        len &= 0x7F00;
        len += bridgeBuffer[17];
        // never trust the header's length beyond what actually arrived
        len = std::min(len, (uint32_t)(currentArtNetPacketLen - 18));
        uint32_t universeIndex = Bridge_GetIndexFromUniverseNumber(univ, true);
        if (universeIndex != BRIDGE_INVALID_UNIVERSE_INDEX) {
            bool sourceJustSwitched = false;
            if (sourcePriorityEnabled.load(std::memory_order_relaxed)) {
                // ArtNet has no priority field in ArtDMX; key on source IP
                // and use a constant priority so all sources tie. The helper
                // then reduces to first-source-wins with timeout failover.
                uint8_t sourceId[16] = {};
                memcpy(sourceId, &currentBridgeSource.ip, sizeof(currentBridgeSource.ip));
                if (!EvaluateSource(InputUniverses[universeIndex], sourceId,
                                    100, sourceJustSwitched)) {
                    return false;
                }
            }

            if (!sourceJustSwitched && StatLoad(InputUniverses[universeIndex].packetsReceived) != 0) {
                uint32_t last = StatLoad(InputUniverses[universeIndex].lastSequenceNumber);
                // 0 after 0 is a sender that doesn't number its packets; some
                // wrap from 255 -> 1 and some from 255 -> 0
                bool inOrder = sn == last + 1 || (last == 0 && sn == 0) || (last == 255 && sn <= 1);
                if (!inOrder) {
                    StatAdd(InputUniverses[universeIndex].errorPackets, 1);
                }
            }
            StatStore(InputUniverses[universeIndex].lastSequenceNumber, sn);
            StatAdd(InputUniverses[universeIndex].bytesReceived, std::min(InputUniverses[universeIndex].size, len));
            StatAdd(InputUniverses[universeIndex].packetsReceived, 1);

            SetBridgeData(&bridgeBuffer[18],
                          InputUniverses[universeIndex].startAddress - 1,
                          std::min(InputUniverses[universeIndex].size, len),
                          packetTime);

        } else {
            StatAdd(unknownUniverse.packetsReceived, 1);
            // len already holds the ArtDMX data length (15-bit field), clamped
            // to what was actually received.
            StatAdd(unknownUniverse.bytesReceived, len);
            // Per packet; unknownUniverse already counts these.
            LogExcess(VB_E131BRIDGE, "Received ArtNet data packet for unconfigured universe %d\n", univ);
        }
    }
    return false;
}
bool Bridge_HandleArtNetPoll(uint8_t* bridgeBuffer, long long packetTime) {
    if (bridgeBuffer[9] == 0x20 && bridgeBuffer[8] == 0x00) {
        // ArtNet Poll, need to send a reply
        char buf[512];
        memset(buf, 0, sizeof(buf));
        strcpy(buf, "Art-Net");
        buf[9] = 0x21; // PollReply
        buf[10] = 0;   // IP
        buf[11] = 0;
        buf[12] = 0;
        buf[13] = 0;
        buf[14] = 0x36; // port
        buf[15] = 0x19;

        buf[16] = std::atoi(getFPPMajorVersion());
        buf[17] = std::atoi(getFPPMinorVersion());

        buf[18] = 0; // universes?
        buf[19] = 0;

        buf[20] = 0; // OEM value?
        buf[21] = 0;

        buf[23] = 0; // status1

        buf[24] = 0; // ESTA
        buf[25] = 0;

        std::string hostname = getSetting("HostName");

        if (hostname == "") {
            hostname = "FPP";
        }
        // Zero the fields first so snprintf's truncation doesn't leave stale bytes
        // from a previous packet, then bounded-copy.
        memset(&buf[26], 0, 18);
        memset(&buf[44], 0, 64);
        memset(&buf[108], 0, 64);
        // Bounded copy — HostName is user-controlled via /api/settings and could be up to 255 chars.
        // Original strcpy could overflow buf[512] (18 bytes at 26, 64 bytes at 44). snprintf truncates safely.
        snprintf(&buf[26], 18, "%s", hostname.c_str());  // HOSTNAME (18 bytes)
        snprintf(&buf[44], 64, "%s", hostname.c_str());  // Description (64 bytes)
        // buf[108] Status stays empty — memset already zeroed it, no snprintf needed

        // ArtPollReply: advertise the ArtNet input universes actually configured.
        // Previously this was hardcoded to 4 ports on universe 0 (all SwIn 0),
        // so a controller polling FPP always saw universe 0 regardless of
        // Settings > Channel Inputs (issue #2927). Populate from InputUniverses
        // where type is ArtNet. Non-breaking: packet stays 240 bytes, IP/port/
        // version/hostname unchanged — only the 16 universe-advertising bytes
        // (172-193) now reflect configuration. Capped at 4 ports per spec.
        std::vector<uint32_t> artNetUniverses;
        {
            std::lock_guard<std::mutex> lg(universesStructureLock);
            for (auto &ue : InputUniverses) {
                if (ue.type == ARTNET_TYPE_BROADCAST || ue.type == ARTNET_TYPE_UNICAST) {
                    artNetUniverses.push_back(ue.universe);
                }
            }
        }
        int numPorts = std::min<int>((int)artNetUniverses.size(), 4);
        // Preserve historical big-endian NumPorts encoding (0,4 = 4 ports).
        buf[172] = 0;
        buf[173] = (char)numPorts;
        for (int i = 0; i < 4; ++i) {
            bool active = (i < numPorts);
            buf[174 + i] = active ? (char)0xc0 : 0; // PortTypes: DMX512
            buf[178 + i] = active ? (char)0x08 : 0; // GoodInput: port enabled
            buf[182 + i] = 0;                        // GoodOutput: no ArtNet outputs
            // SwIn: low 8 bits of PortAddress (exact for 0-255, best-effort >255,
            // far better than always-0). SwOut unused (bridge is input-only).
            buf[186 + i] = active ? (char)(artNetUniverses[i] & 0xFF) : 0;
            buf[190 + i] = 0;
        }

        char addressBuf[128];
        // get all the addresses
        struct ifaddrs *interfaces, *tmp;
        getifaddrs(&interfaces);
        tmp = interfaces;
        while (tmp) {
            if (tmp->ifa_addr && tmp->ifa_addr->sa_family == AF_INET) {
                // Check if interface is UP and RUNNING before sending ArtNet poll response
                if (strncmp("usb", tmp->ifa_name, 3) != 0 && strncmp("lo", tmp->ifa_name, 2) != 0 && tmp->ifa_addr &&
                    (tmp->ifa_flags & IFF_UP) && (tmp->ifa_flags & IFF_RUNNING)) {
                    struct sockaddr_in* sain = (struct sockaddr_in*)tmp->ifa_addr;
                    unsigned long s_addr = sain->sin_addr.s_addr;
                    buf[13] = s_addr >> 24; // IP
                    buf[12] = s_addr >> 16;
                    buf[11] = s_addr >> 8;
                    buf[10] = s_addr & 0xFF;

                    struct sockaddr_in s;
                    memset(&s, '\0', sizeof(struct sockaddr_in));
                    s.sin_family = AF_INET;
                    s.sin_port = (in_port_t)htons(0x1936);
                    s.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                    sendto(artnetSock, buf, 240, 0, (struct sockaddr*)&s, sizeof(struct sockaddr_in));
                }
            }
            tmp = tmp->ifa_next;
        }
        freeifaddrs(interfaces);
    }
    return false;
}
bool Bridge_StoreDDPData(uint8_t* bridgeBuffer, long long packetTime, int msgLen) {
    bool push = false;
    // The receive buffers are reused, so bytes past msgLen are stale data
    // from an earlier packet. A malformed packet must not force an output
    // cycle either, so error paths return false rather than a push flag
    // read from garbage.
    if (msgLen < 4) {
        ddpErrors++;
        return false;
    }
    if (bridgeBuffer[3] == 1) {
        ddpPacketsReceived++;
        bool tc = bridgeBuffer[0] & DDP_TIMECODE_FLAG;
        push = bridgeBuffer[0] & DDP_PUSH_FLAG;

        int ddpOffset = tc ? 14 : 10;
        if (msgLen < ddpOffset) {
            ddpErrors++;
            return false;
        }

        uint32_t chan = bridgeBuffer[4];
        chan <<= 8;
        chan += bridgeBuffer[5];
        chan <<= 8;
        chan += bridgeBuffer[6];
        chan <<= 8;
        chan += bridgeBuffer[7];

        uint32_t len = bridgeBuffer[8] << 8;
        len += bridgeBuffer[9];

        // Drop the packet if the length or channel map is out of bounds. Reading
        // `len` bytes from the receive buffer (beyond what was actually received),
        // or writing beyond the bridge buffer (FPPD_MAX_CHANNEL_NUM), would leak
        // stale data or corrupt memory. 64-bit arithmetic avoids uint32 overflow
        // of the channel+length sum.
        if ((uint64_t)len > (uint64_t)(msgLen - ddpOffset) ||
            (uint64_t)chan + (uint64_t)len > (uint64_t)FPPD_MAX_CHANNELS) { // not into the reserved OFF/WHITE channels
            ddpErrors++;
            return false;
        }

        uint32_t sn = bridgeBuffer[1] & 0xF;
        if (sn) {
            bool isErr = false;
            if (ddpLastSequence) {
                if (sn == 1) {
                    if (ddpLastSequence != 15) {
                        isErr = true;
                    }
                } else if ((sn - 1) != ddpLastSequence) {
                    isErr = true;
                }
            }
            if (isErr) {
                ddpErrors++;
                // printf("%d   %d    %d  %d\n", sn, ddpLastSequence, chan, ddpLastChannel);
            }
            ddpLastSequence = sn;
            ddpLastChannel = chan + len;
        }

        ddpMinChannel.store(std::min(ddpMinChannel.load(std::memory_order_relaxed), chan + 1),
                            std::memory_order_relaxed);
        ddpMaxChannel.store(std::max(ddpMaxChannel.load(std::memory_order_relaxed), chan + len),
                            std::memory_order_relaxed);

        SetBridgeData(&bridgeBuffer[ddpOffset],
                      chan,
                      len,
                      packetTime);
        ddpBytesReceived += len;
    } else if (bridgeBuffer[0] & 0x02 && bridgeBuffer[3] == 250) {
        // Queries and other non-data packets are ordinary DDP traffic FPP
        // doesn't answer; printed one per packet, they filled the journal.
        LogExcess(VB_E131BRIDGE, "DDP query config packet: %d\n", (int)bridgeBuffer[3]);
    } else if (bridgeBuffer[0] & 0x02 && bridgeBuffer[3] == 251) {
        LogExcess(VB_E131BRIDGE, "DDP query status packet: %d\n", (int)bridgeBuffer[3]);
    } else {
        LogExcess(VB_E131BRIDGE, "DDP packet for id %d ignored\n", (int)bridgeBuffer[3]);
    }
    return push && !sequence->IsIgnoringBridgeData();
}

static inline bool IsArtNetInputType(int type) {
    return type == ARTNET_TYPE_BROADCAST || type == ARTNET_TYPE_UNICAST;
}

// universe is a received packet's universe number (16 bits for E1.31, 15 for
// ArtNet), so it is always inside its protocol's cache.
inline int Bridge_GetIndexFromUniverseNumber(int universe, bool artnet) {
    unsigned int* cache = artnet ? ArtNetUniverseCache : E131UniverseCache;
    unsigned int cached = cache[universe];
    if (cached == BRIDGE_UNIVERSE_NOT_FOUND)
        return BRIDGE_INVALID_UNIVERSE_INDEX;
    if (cached != BRIDGE_INVALID_UNIVERSE_INDEX)
        return cached;

    for (int index = 0; index < InputUniverseCount; index++) {
        if (universe == InputUniverses[index].universe &&
            IsArtNetInputType(InputUniverses[index].type) == artnet) {
            cache[universe] = index;
            return index;
        }
    }
    // Cache the miss too. The sync-address check runs this for every data
    // packet, and the advertised sync universe is normally not a configured
    // input, so an uncached miss meant a full scan of the universe list per
    // packet. The cache is rebuilt from scratch on every UDP reload.
    cache[universe] = BRIDGE_UNIVERSE_NOT_FOUND;
    return BRIDGE_INVALID_UNIVERSE_INDEX;
}

void ResetBytesReceived() {
    // Callable from the HTTP server's worker threads.
    std::lock_guard<std::mutex> lg(universesStructureLock);
    for (int i = 0; i < InputUniverseCount; i++) {
        StatStore(InputUniverses[i].bytesReceived, 0);
        StatStore(InputUniverses[i].packetsReceived, 0);
        StatStore(InputUniverses[i].errorPackets, 0);
        StatStore(InputUniverses[i].lastSequenceNumber, 0);
        StatStore(InputUniverses[i].suppressedPackets, 0);
    }
    for (auto& entry : DMXInputs) {
        StatStore(entry->bytesReceived, 0);
        StatStore(entry->packetsReceived, 0);
        StatStore(entry->errorPackets, 0);
        StatStore(entry->lastSequenceNumber, 0);
    }
    ddpBytesReceived = 0;
    ddpPacketsReceived = 0;
    ddpErrors = 0;
    e131Errors = 0;
    StatStore(unknownUniverse.bytesReceived, 0);
    StatStore(unknownUniverse.packetsReceived, 0);
    e131SyncPackets = 0;
}

Json::Value GetE131UniverseBytesReceived() {
    // Callable from the HTTP server's worker threads; the lock keeps a config
    // reload from rebuilding the universe lists under this iteration. The
    // counters themselves are read atomically (StatLoad).
    std::lock_guard<std::mutex> lg(universesStructureLock);
    Json::Value result;
    Json::Value universes(Json::arrayValue);

    int i;

    if (ddpBytesReceived) {
        Json::Value ddpUniverse;
        ddpUniverse["id"] = "DDP";

        uint32_t minChannel = ddpMinChannel.load(std::memory_order_relaxed);
        uint32_t maxChannel = ddpMaxChannel.load(std::memory_order_relaxed);
        if (maxChannel > minChannel) {
            std::stringstream ss;
            ss << minChannel << "-" << maxChannel;
            std::string chanRange = ss.str();
            ddpUniverse["startChannel"] = chanRange;
        } else {
            ddpUniverse["startChannel"] = "-";
        }

        std::stringstream ss;
        ss << ddpBytesReceived;
        std::string bytesReceived = ss.str();
        ddpUniverse["bytesReceived"] = bytesReceived;

        std::stringstream pr;
        pr << ddpPacketsReceived;
        std::string packetsReceived = pr.str();
        ddpUniverse["packetsReceived"] = packetsReceived;

        std::stringstream er;
        er << ddpErrors;
        std::string errors = er.str();
        ddpUniverse["errors"] = errors;
        ddpUniverse["suppressedPackets"] = "-";
        universes.append(ddpUniverse);
    }

    for (i = 0; i < InputUniverseCount; i++) {
        Json::Value universe;

        universe["id"] = InputUniverses[i].universe;
        universe["startChannel"] = InputUniverses[i].startAddress;

        universe["bytesReceived"] = std::to_string(StatLoad(InputUniverses[i].bytesReceived));
        universe["packetsReceived"] = std::to_string(StatLoad(InputUniverses[i].packetsReceived));
        universe["errors"] = std::to_string(StatLoad(InputUniverses[i].errorPackets));
        universe["suppressedPackets"] = std::to_string(StatLoad(InputUniverses[i].suppressedPackets));

        universes.append(universe);
    }
    for (auto& entry : DMXInputs) {
        Json::Value universe;

        universe["id"] = entry->dmxDevice;
        universe["startChannel"] = entry->startAddress;

        universe["bytesReceived"] = std::to_string(StatLoad(entry->bytesReceived));
        universe["packetsReceived"] = std::to_string(StatLoad(entry->packetsReceived));
        universe["errors"] = std::to_string(StatLoad(entry->errorPackets));
        universe["suppressedPackets"] = "-";

        universes.append(universe);
    }
    if (e131Errors) {
        Json::Value universe;

        universe["id"] = "E1.31 Errors";
        universe["startChannel"] = "-";
        universe["bytesReceived"] = "-";
        universe["packetsReceived"] = "-";

        std::stringstream er;
        er << e131Errors;
        std::string errors = er.str();
        universe["errors"] = errors;
        universe["suppressedPackets"] = "-";

        universes.append(universe);
    }
    if (StatLoad(unknownUniverse.packetsReceived)) {
        Json::Value universe;

        universe["id"] = "Ignored";
        universe["startChannel"] = "-";

        std::stringstream er;
        er << e131Errors;
        std::string errors = er.str();

        std::stringstream ss;
        ss << StatLoad(unknownUniverse.bytesReceived);
        std::string bytesReceived = ss.str();
        universe["bytesReceived"] = bytesReceived;

        std::stringstream pr;
        pr << StatLoad(unknownUniverse.packetsReceived);
        std::string packetsReceived = pr.str();
        universe["packetsReceived"] = packetsReceived;

        universe["errors"] = "-";
        universe["suppressedPackets"] = "-";

        universes.append(universe);
    }
    if (e131SyncPackets) {
        Json::Value universe;

        universe["id"] = "E1.31 Sync";
        universe["startChannel"] = "-";
        universe["bytesReceived"] = "-";

        std::stringstream er;
        er << e131SyncPackets;
        std::string sync = er.str();
        universe["packetsReceived"] = sync;

        universe["errors"] = "-";
        universe["suppressedPackets"] = "-";

        universes.append(universe);
    }

    result["universes"] = universes;

    return result;
}

void InputUniversesPrint() {
    for (int i = 0; i < InputUniverseCount; i++) {
        if (InputUniverses[i].type < 2) {
            LogDebug(VB_E131BRIDGE, "E1.31 Universe: %d:%d:%d:%d:%d  %s\n",
                     InputUniverses[i].active,
                     InputUniverses[i].universe,
                     InputUniverses[i].startAddress,
                     InputUniverses[i].size,
                     InputUniverses[i].type,
                     InputUniverses[i].unicastAddress);
        } else {
            LogDebug(VB_E131BRIDGE, "ArtNet Universe: %d:%d:%d:%d:%d  %s\n",
                     InputUniverses[i].active,
                     InputUniverses[i].universe,
                     InputUniverses[i].startAddress,
                     InputUniverses[i].size,
                     InputUniverses[i].type,
                     InputUniverses[i].unicastAddress);
        }
    }
}

// "Received <protocol> data from <ip>" warnings for data arriving with no
// input configured.  Each source's warning times out 10s after it was last
// raised, so it is re-raised at most every 5s while the source keeps sending,
// rather than on every wakeup; and only the first few sources get their own
// warning -- the source address is whatever the packet says, so a flood with
// a new one per packet grew the warning list (walked on every add) without
// limit.  The rest share one warning.  Main loop only.
static constexpr int FAKE_BRIDGE_WARNING_SECONDS = 10;
static constexpr long long FAKE_BRIDGE_RERAISE_MS = 5000;
static constexpr size_t MAX_FAKE_BRIDGE_SOURCES = 8;
struct FakeBridgeSources {
    std::map<in_addr_t, long long> raisedAt; // GetMonotonicTimeMS()
    long long othersRaisedAt = 0;
};
static std::map<std::string, FakeBridgeSources> fakeBridgeSources;

bool AddWarningForProtocol(int sock, const std::string& protocol) {
    FakeBridgeSources& seen = fakeBridgeSources[protocol];
    long long now = GetMonotonicTimeMS();
    // A source whose warning has timed out no longer holds a slot.
    std::erase_if(seen.raisedAt, [now](const auto& e) {
        return now - e.second > FAKE_BRIDGE_WARNING_SECONDS * 1000;
    });
    int msgcnt = recvmmsg(sock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    int batches = 1;
    while (msgcnt > 0) {
        for (int x = 0; x < msgcnt; x++) {
            struct in_addr i = inAddress[x].sin_addr;
            in_addr_t at = i.s_addr;
            if (msgs[x].msg_len < 4) {
                continue;
            }
            if (protocol == "DDP" && buffers[x][3] != 1) {
                // non pixel DDP data, possibly a broadcast discovery packet or sync packet or similar
                continue;
            }
            auto it = seen.raisedAt.find(at);
            if (it != seen.raisedAt.end()) {
                if (now - it->second < FAKE_BRIDGE_RERAISE_MS) {
                    continue;
                }
                it->second = now;
            } else if (seen.raisedAt.size() < MAX_FAKE_BRIDGE_SOURCES) {
                seen.raisedAt[at] = now;
            } else {
                if (seen.othersRaisedAt && now - seen.othersRaisedAt < FAKE_BRIDGE_RERAISE_MS) {
                    continue;
                }
                seen.othersRaisedAt = now;
                std::string ne = "Received " + protocol + " data from other sources as well";
                LogDebug(VB_E131BRIDGE, "%s\n", ne.c_str());
                WarningHolder::AddWarningTimeout(ne, FAKE_BRIDGE_WARNING_SECONDS);
                continue;
            }
            char abuf[INET_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET, &inAddress[x].sin_addr, abuf, sizeof(abuf));
            std::string ne = "Received " + protocol + " data from " + abuf;
            LogDebug(VB_E131BRIDGE, "%s\n", ne.c_str());
            WarningHolder::AddWarningTimeout(ne, FAKE_BRIDGE_WARNING_SECONDS);
        }
        msgcnt = ++batches > MAX_BATCHES_PER_WAKEUP ? 0 : recvmmsg(sock, msgs, MAX_MSG, MSG_DONTWAIT, nullptr);
    }
    return false;
}

// The "could not open" warnings the last DMX reload raised, retracted by the
// next one: saving the DMX input config again is how a user retries after
// plugging the adapter in or fixing the device name.
static std::vector<std::string> dmxInputWarnings;

static void BridgeReloadDMXInputs() {
    hasDMX = false;
    for (const auto& w : dmxInputWarnings) {
        WarningHolder::RemoveWarning(WARNING_ID_INPUT, w);
    }
    dmxInputWarnings.clear();
    // remove any existing DMX inputs
    std::vector<std::shared_ptr<UniverseEntry>> oldDMX;
    {
        std::lock_guard<std::mutex> lg(universesStructureLock);
        oldDMX.swap(DMXInputs);
    }
    for (auto& entry : oldDMX) {
        // close the serial port
        EPollManager::INSTANCE.removeFileDescriptor(entry->inFile);
        SerialClose(entry->inFile);
    }
    oldDMX.clear();

    // load the DMX inputs from the config file
    std::string filename = FPP_DIR_CONFIG("/ci-dmx.json");
    if (FileExists(filename)) {
        Json::Value root;
        if (LoadJsonFromFile(filename, root, JsonRoot::Object)) {
            Json::Value outputs = root["channelInputs"];
            if (!outputs.isArray()) {
                outputs = Json::Value(Json::arrayValue);
            }
            for (int c = 0; c < outputs.size(); c++) {
                // Read the entry inside a try: a value of the wrong JSON type
                // threw out of this file-monitor callback, at startup, to
                // std::terminate.  Such an entry is skipped.
                std::string type;
                int start = 0;
                int count = 0;
                bool denabled = false;
                std::string device;
                try {
                    const Json::Value& o = outputs[c];
                    type = o["type"].asString();
                    if (type == "dmx") {
                        start = o["startAddress"].asInt();
                        count = o["channelCount"].asInt();
                        denabled = o["enabled"].asBool();
                        device = o["device"].asString();
                    }
                } catch (const std::exception& e) {
                    WarningHolder::InvalidConfigEntry("ci-dmx.json", e.what());
                    continue;
                }
                if (type == "dmx") {
                    if (denabled) {
                        std::string devPath = "/dev/" + device;
                        PinCapabilities::getPinByUART(device + "-rx").configPin("uart");
                        int dmxIn = SerialOpen(devPath.c_str(), 250000, "N82", false);
                        if (dmxIn > 0) {
                            auto entry = std::make_shared<UniverseEntry>();
                            entry->active = 1;
                            entry->universe = 0;
                            entry->startAddress = start - 1;
                            entry->size = count;
                            entry->type = DMX_TYPE;
                            entry->inFile = dmxIn;
                            entry->unicastAddress[0] = 0;
                            entry->dmxDevice = device;
                            entry->lastTimestamp = 0;
                            entry->priority = 0;
                            {
                                std::lock_guard<std::mutex> lg(universesStructureLock);
                                DMXInputs.push_back(entry);
                            }
                            std::function<bool(int)> f = [entry, count](int i) {
                                uint8_t buffer[513] = { 0, 0, 0, 0 };
                                int sz = read(i, buffer, sizeof(buffer));
                                long long commitTime = 0;
                                StartBridgeWakeup("DMX");
                                while (sz > 0) {
                                    uint64_t ts = GetMonotonicTimeMicros(); // DMX break detection: an interval
                                    uint64_t diff = ts - entry->lastTimestamp;
                                    entry->lastTimestamp = ts;

                                    if (sz > 0 && buffer[0] == 0 && diff > 3000) {
                                        // it's a reset...
                                        commitTime = (ts / 1000) + expireOffSet;
                                        SetBridgeData(&buffer[1], entry->startAddress, std::min(sz - 1, count), commitTime);
                                        entry->lastIndex = sz - 1;
                                        StatAdd(entry->packetsReceived, 1);
                                        sz -= 1;
                                    } else if (diff < 3000) {
                                        int num = sz;
                                        if (count < entry->lastIndex) {
                                            num = 0;
                                        } else if (count < entry->lastIndex + sz) {
                                            num = count - entry->lastIndex;
                                        }
                                        if (num) {
                                            commitTime = (ts / 1000) + expireOffSet;
                                            SetBridgeData(buffer, entry->startAddress + entry->lastIndex, num, commitTime);
                                        }
                                        entry->lastIndex += sz;
                                    } else {
                                        sz = 0;
                                        StatAdd(entry->errorPackets, 1);
                                    }
                                    StatAdd(entry->bytesReceived, sz);
                                    sz = read(i, buffer, sizeof(buffer));
                                }
                                if (commitTime) {
                                    CommitBridgeData();
                                }
                                return 0;
                            };
                            EPollManager::INSTANCE.addFileDescriptor(dmxIn, f);
                            hasDMX = true;
                        } else {
                            std::string msg = "Could not open DMX input device " + device;
                            WarningHolder::AddWarning(WARNING_ID_INPUT, msg);
                            dmxInputWarnings.push_back(msg);
                        }
                    }
                }
            }
        }
    }
}

void BridgeReloadUDP() {
    ResetArtNetSocketFailure();
    // close the existing sockets
    BridgeShutdownUDP(true);

    bridgeDataReceived = false;
    hasUDP = false;
    bool hasArtNet = false;
    bool enabled = Bridge_Initialize_Internal(hasArtNet);
    bool disableFakeBridges = getSettingInt("DisableFakeNetworkBridges");
    if (bridgeSock > 0) {
        if (enabled) {
            std::function<bool(int)> f = [](int i) {
                return Bridge_ReceiveE131Data();
            };
            EPollManager::INSTANCE.addFileDescriptor(bridgeSock, f);
        } else if (!disableFakeBridges) {
            std::function<bool(int)> f = [](int i) {
                return AddWarningForProtocol(i, "E1.31");
            };
            EPollManager::INSTANCE.addFileDescriptor(bridgeSock, f);
        }
    }
    if (ddpSock > 0) {
        if (enabled) {
            std::function<bool(int)> f = [](int i) {
                return Bridge_ReceiveDDPData();
            };
            EPollManager::INSTANCE.addFileDescriptor(ddpSock, f);
        } else if (!disableFakeBridges) {
            std::function<bool(int)> f = [](int i) {
                return AddWarningForProtocol(i, "DDP");
            };
            EPollManager::INSTANCE.addFileDescriptor(ddpSock, f);
        }
    }
    if (enabled && hasArtNet) {
        // Registering the handlers is what puts the socket in the epoll set -
        // see UpdateArtNetInputRegistration().  Registered even when the
        // socket couldn't be opened just now: that function keeps retrying,
        // and picks the socket up if the output thread opens it first.
        ArtNetOpcodeHandlers[0x5000] = Bridge_StoreArtNetData;  // ArtOutput
        ArtNetOpcodeHandlers[0x5200] = Bridge_HandleArtNetSync; // ArtSync
        ArtNetOpcodeHandlers[0x2000] = Bridge_HandleArtNetPoll; // ArtPoll
    }
    UpdateArtNetInputRegistration();
}
void BridgeShutdownUDP(bool reloading) {
    removeMulticastGroups();
    {
        // DMX inputs live in DMXInputs, so the whole vector is UDP entries.
        std::lock_guard<std::mutex> lg(universesStructureLock);
        InputUniverses.clear();
        InputUniverseCount = 0;
    }

    // close the existing sockets
    if (bridgeSock >= 0) {
        EPollManager::INSTANCE.removeFileDescriptor(bridgeSock);
        close(bridgeSock);
        bridgeSock = -1;
    }
    if (ddpSock >= 0) {
        EPollManager::INSTANCE.removeFileDescriptor(ddpSock);
        close(ddpSock);
        ddpSock = -1;
    }
    // Give back the bridge's own handlers and let the shared registration
    // re-evaluate, rather than pulling the descriptor out from under
    // everyone: a plugin may still want ArtNet delivered across a reload.
    // Done whether or not there is a socket: the handlers are registered
    // while one is still being waited for.  All three go before the one
    // re-evaluation, which would otherwise try to open the port for the
    // bridge handlers still left.
    ArtNetOpcodeHandlers.erase(0x5000);
    ArtNetOpcodeHandlers.erase(0x5200);
    ArtNetOpcodeHandlers.erase(0x2000);
    UpdateArtNetInputRegistration();
    if (!reloading && artnetSock >= 0) {
        // don't close the artNet socket if we are reloading
        // as outputs or inputs may still be using it
        if (artnetSocketAsInput) {
            EPollManager::INSTANCE.removeFileDescriptor(artnetSock);
            artnetSocketAsInput = false;
        }
        close(artnetSock);
        artnetSock = -1;
    }
}
void Bridge_Shutdown(void) {
    std::vector<std::shared_ptr<UniverseEntry>> oldDMX;
    {
        std::lock_guard<std::mutex> lg(universesStructureLock);
        oldDMX.swap(DMXInputs);
    }
    for (auto& entry : oldDMX) {
        // close the serial port
        EPollManager::INSTANCE.removeFileDescriptor(entry->inFile);
        SerialClose(entry->inFile);
    }
    oldDMX.clear();
    hasDMX = false;
    BridgeShutdownUDP(false);
    unregisterSettingsListener("DisableFakeNetworkBridges", "DisableFakeNetworkBridges");
    unregisterSettingsListener("BridgeSourcePriority", "BridgeSourcePriority");
    std::string udpInFile = FPP_DIR_CONFIG("/ci-universes.json");
    FileMonitor::INSTANCE.RemoveFile("ci-universes.json", udpInFile);
    std::string dmxInFile = FPP_DIR_CONFIG("/ci-dmx.json");
    FileMonitor::INSTANCE.RemoveFile("ci-dmx.json", dmxInFile);

    ArtNetOpcodeHandlers.clear();
    if (artnetInputRetryRunning) {
        artnetInputRetryRunning = false;
        Timers::INSTANCE.stopPeriodicTimer(ARTNET_INPUT_RETRY_TIMER);
    }
}

void Bridge_Initialize(std::map<int, std::function<bool(int)>>& callbacks) {
    registerSettingsListener("DisableFakeNetworkBridges", "DisableFakeNetworkBridges", [](const std::string& s) {
        // reload the bridges when the setting changes
        BridgeReloadUDP();
    });
    sourcePriorityEnabled.store(getSettingInt("BridgeSourcePriority") != 0,
                                std::memory_order_relaxed);
    registerSettingsListener("BridgeSourcePriority", "BridgeSourcePriority", [](const std::string& s) {
        bool enabled = !s.empty() && s != "0";
        sourcePriorityEnabled.store(enabled, std::memory_order_relaxed);
        // Clear per-universe source state so the next packet establishes a
        // fresh active source under the new setting.
        for (int i = 0; i < InputUniverseCount; i++) {
            InputUniverses[i].activeSourceValid = false;
            InputUniverses[i].activeSourcePriority = 0;
            InputUniverses[i].activeSourceLastTime = 0;
        }
    });

    std::string udpInFile = FPP_DIR_CONFIG("/ci-universes.json");
    FileMonitor::INSTANCE.AddFile("ci-universes.json", udpInFile,
                                  []() {
                                      BridgeReloadUDP();
                                  })
        .TriggerFileChanged("ci-universes.json", udpInFile);

    std::string dmxInFile = FPP_DIR_CONFIG("/ci-dmx.json");
    FileMonitor::INSTANCE.AddFile("ci-dmx.json", dmxInFile,
                                  []() {
                                      BridgeReloadDMXInputs();
                                  })
        .TriggerFileChanged("ci-dmx.json", dmxInFile);
}

bool HasBridgeData() {
    return bridgeDataReceived.load(std::memory_order_relaxed);
}
