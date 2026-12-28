#pragma once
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

#include <set>
#include <atomic>
#include "fpp-json-fwd.h"
#include <condition_variable>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../SysSocket.h"
#include <netinet/in.h>

#include "ChannelOutput.h"

typedef void CURLM;

#define MULTICAST_MESSAGES_KEY 0x00000001
#define ANY_MESSAGES_KEY 0x00000002
#define ARTNET_MESSAGES_KEY 0x00000003

#define LATE_MESSAGES_START 0xFFFFFFF0
#define E131_SYNC_KEY 0xFFFFFFFC
#define ARTNET_SYNC_KEY 0xFFFFFFFD
#define LATE_MULTICAST_MESSAGES_KEY 0xFFFFFFFE
#define BROADCAST_MESSAGES_KEY 0xFFFFFFFF

class SendSocketInfo;

class UDPOutputMessages {
public:
    UDPOutputMessages();
    ~UDPOutputMessages();

    void ForceSocket(unsigned int key, int socket, bool preventClose = false);
    int GetSocket(unsigned int key);

    std::vector<struct mmsghdr>& GetMessages(unsigned int key);
    std::vector<struct mmsghdr>& operator[](unsigned int key) { return GetMessages(key); }

private:
    std::map<unsigned int, std::vector<struct mmsghdr>> messages;
    std::map<unsigned int, std::shared_ptr<SendSocketInfo>> sendSockets;
    // While set, every key an output asks for is noted here (once), so
    // UDPOutput knows which destinations each output's packets go to.
    std::vector<unsigned int>* recordKeys = nullptr;

    void clearMessages();
    void clearSockets();

    friend class UDPOutput;
};

class UDPOutputData {
public:
    UDPOutputData(const Json::Value& config);
    virtual ~UDPOutputData();

    virtual bool IsPingable() = 0;
    virtual bool Monitor() const { return monitor; }
    virtual void PrepareData(unsigned char* channelData, UDPOutputMessages& msgs) = 0;
    virtual void PostPrepareData(unsigned char* channelData, UDPOutputMessages& msgs) {}

    virtual void DumpConfig() = 0;

    // min is the first channel, 0-based; max is one past the last (every
    // protocol works it out as startChannel + count - 1 from the 1-based
    // startChannel).  UDPOutput converts it for ChannelOutput's inclusive max.
    virtual void GetRequiredChannelRange(int& min, int& max) {
        min = startChannel - 1;
        max = startChannel + channelCount - 1;
    }

    virtual void StartingOutput() {}
    virtual void StoppingOutput() {}

    virtual const std::string& GetOutputTypeString() const;

    // The messages last prepared are being sent.  A frame can be prepared
    // more than once before it goes out (its data changed in between), and
    // only the last preparation is sent, so a protocol sequence number
    // assigned in PrepareData() is committed here: advanced as it was
    // assigned, the discarded preparation skipped one on the wire.
    virtual void FrameSent() {}

    static in_addr_t toInetAddr(const std::string& ip, bool& valid);
    static in_addr_t toInetAddr(const std::string& ip, std::atomic<bool>& valid) {
        bool v = false;
        in_addr_t a = toInetAddr(ip, v);
        valid = v;
        return a;
    }

    // toInetAddr() for this output's own address.  One that can't be used
    // switches the output off, with a warning.
    in_addr_t resolveAddress();

    std::string description;
    bool active;
    int startChannel;
    int channelCount;
    int type;
    std::string ipAddress;
    // Flipped by the ping thread (SetHostValid) while the output thread reads
    // it in PrepData().
    std::atomic<bool> valid;
    bool monitor;

    // per-destination pacing override in Mbps; -1 means "use the global rate".
    // 0 means this controller is explicitly unpaced (line rate).  A mix of a
    // gigabit FPP instance and a 30Mbps-class ESP32 controller can each get an
    // appropriate cap instead of one global setting for all of them.
    int pacingRateMbps = -1;

    // Set while StartingOutput() is owed its StoppingOutput().  valid can change
    // at runtime (a failed ping clears it), so it cannot say which outputs were
    // started; UDPOutput pairs the two calls through this instead.
    bool started = false;

    // Cleared by SaveFrame() and set, before FrameSent(), as the frame goes
    // out.  While it is false the saved frame is not what the controller
    // shows, so NeedToOutputFrame() can't leave out what matches it.
    bool savedFrameSent = true;

    UDPOutputData(UDPOutputData const&) = delete;
    void operator=(UDPOutputData const& x) = delete;

protected:
    void SaveFrame(unsigned char* channelData, int len);
    bool NeedToOutputFrame(unsigned char* channelData, int startChannel, int savedIdx, int count);
    bool deDuplicate = false;
    int skippedFrames;
    unsigned char* lastData;
    // Bytes allocated in lastData, and bytes written by the last SaveFrame().
    // The buffer is grown when a frame needs more than lastDataSize; a range
    // beyond lastDataLen is never compared against older contents.
    int lastDataSize = 0;
    int lastDataLen = 0;
};

class UDPOutput : public ChannelOutput {
public:
    UDPOutput(unsigned int startChannel, unsigned int channelCount);
    virtual ~UDPOutput();

    virtual std::string GetOutputType() const override {
        return "UDPOutput";
    }
    virtual int Init(Json::Value config) override;
    virtual int Close(void) override;

    virtual void PrepData(unsigned char* channelData) override;
    virtual int SendData(unsigned char* channelData) override;

    virtual void DumpConfig(void) override;

    virtual void GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) override;

    void addOutput(UDPOutputData*);

    // Outputs another channel output plugin (GenericUDP) sends through this
    // one.  Registered by owner with a factory rather than as data: this
    // instance is replaced whenever co-universes.json reloads, and the new one
    // has to rebuild them.  Unregistering only retires the data - a worker may
    // still be sending from its buffers - and it is freed with this instance.
    static void RegisterExternalOutput(const void* owner, std::function<UDPOutputData*()> create);
    static void UnregisterExternalOutput(const void* owner);

    int createSocket(int port = 0, bool broadCast = false, bool multiCast = false);

    static UDPOutput* INSTANCE;

    void BackgroundOutputWork();

    virtual void StartingOutput() override;
    virtual void StoppingOutput() override;

private:
    int SendMessages(unsigned int key, SendSocketInfo* socketInfo, std::vector<struct mmsghdr>& sendmsgs);
    struct sockaddr_in localAddress;
    std::string outInterface;
    bool needsBroadcast = false;
    bool hasArtNet = false;
    // between StartingOutput() and StoppingOutput(); output thread only
    bool outputRunning = false;
    // tags this output's CurlManager requests so the destructor can cancel them
    const std::string curlOwner = "UDPOutput-" + std::to_string((uintptr_t)this);
    bool interfaceUp;
    // the "Invalid interface" banner InitNetwork() raised, while it is up;
    // InitNetwork() takes it down when the address arrives, Close() otherwise
    std::string interfaceWarning;

    // rebuildSockets: the address changed; drop the sockets made on the old one
    bool InitNetwork(bool rebuildSockets = false);
    std::shared_ptr<SendSocketInfo> findOrCreateSocket(unsigned int key, int sc = 1);

    // Reachability is a property of the controller, not of each universe sent
    // to it: one PingHost per address, shared by every output sending there,
    // so a controller that stops answering takes all its universes out of the
    // frame, and it is pinged once rather than once per universe.
    struct PingHost;
    std::map<std::string, std::shared_ptr<PingHost>> pingHosts;
    // Guards pingHosts, pingsStarted and pingsStopped.  Init() fills the map,
    // and outputs attached later (GenericUDP's, from the thread loading the
    // other outputs) add to and take from it while the output thread and the
    // network callback ping through it.  Taken after socketMutex when both are
    // held, and never with a PingHost's lock held.
    std::mutex pingHostsLock;
    // Init() has started the pings: outputs attached after that are pinged as
    // they attach.
    bool pingsStarted = false;
    // Adds a pingable output to its controller's PingHost, creating the host
    // if it is new (returned, so the caller can ping it).  pingHostsLock held.
    std::shared_ptr<PingHost> addPingTarget(UDPOutputData* o);
    // Takes an output back off its controller's host, and stops pinging a
    // controller left with no outputs.  pingHostsLock held.
    void removePingTarget(UDPOutputData* o);
    void OnPingResult(const std::shared_ptr<PingHost>& host, int ms);
    void SetHostValid(PingHost& host, bool valid);

    std::mutex socketMutex;
    UDPOutputMessages messages;
    bool enabled;

    std::list<UDPOutputData*> outputs;

    static std::mutex externalLock;
    static std::map<const void*, std::function<UDPOutputData*()>> externalFactories;
    std::map<const void*, UDPOutputData*> externalOutputs;
    void attachExternalOutput(const void* owner, UDPOutputData* d);
    static UDPOutputData* createExternalOutput(const void* owner, const std::function<UDPOutputData*()>& create);

    int networkCallbackId;

    void PingControllers(bool failedOnly);
    // Takes this output's periodic pings back out of the PingManager (their
    // callbacks capture this) and its "unreachable" warnings down. Close()
    // does it; the destructor does it for an output deleted without Close(),
    // as the loader deletes one whose Init() failed. Once only: after
    // Close(), a replacement output may hold pings for the same hosts.
    void StopPinging();
    bool pingsStopped = false;
    // controllers that have not answered yet; Init() waits on it
    std::atomic_int failedCount;
    std::string HexToIP(unsigned int hex);

    void CheckLocalDrops();

    // A WorkItem owns a copy of the mmsghdr list and a reference on the socket
    // info so a worker that outlives its frame (stuck send to a dead controller)
    // cannot hit freed memory when PrepData rebuilds the message vectors or
    // an address change drops the sockets.  Note the copy is shallow: the iovecs
    // still point at per-output buffers, so a late send may transmit the
    // *current* frame's bytes - acceptable, and no worse than it ever was.
    // generation identifies which frame queued it.
    class WorkItem {
    public:
        WorkItem(unsigned int i, std::shared_ptr<SendSocketInfo> si, const std::vector<struct mmsghdr>& m, unsigned int g) :
            id(i),
            socketInfo(si),
            msgs(m),
            generation(g) {}
        unsigned int id;
        std::shared_ptr<SendSocketInfo> socketInfo;
        std::vector<struct mmsghdr> msgs;
        unsigned int generation;
    };

    std::mutex workMutex;
    std::condition_variable workSignal;
    std::list<WorkItem> workQueue;
    // Keys a worker is sending to right now (under workMutex). With the keys
    // still queued, these are the destinations whose packet buffers a worker
    // may be reading, which PrepData() must not rewrite.
    std::multiset<unsigned int> sendingKeys;
    // The destination keys each output's packets went to when it was last
    // prepared, and the outputs PrepData() left alone this frame (both under
    // socketMutex).
    std::map<UDPOutputData*, std::vector<unsigned int>> outputKeys;
    std::set<UDPOutputData*> skippedOutputs;
    std::atomic_int doneWorkCount;
    // Only added to while running (by SendData()); they exit when the
    // destructor clears runWorkThreads, and it joins them.
    std::vector<std::thread> workThreads;
    std::atomic_uint workGeneration;
    volatile bool runWorkThreads;
    bool useThreadedOutput;
    bool blockingOutput;

    // fq/SO_MAX_PACING_RATE based pacing; when active the kernel clocks packets
    // out at pacingRate per socket and the SIOCOUTQ drain waits are skipped
    // Set by Init(), or later by the network callback once a port has fq;
    // read by the frame thread, so pacingRate and pacingDrainRate are set first
    std::atomic_bool pacingEnabled{ false };
    unsigned int pacingRate = 0; // bytes per second (global default)
    // what Init() read: the global rate in Mbps (0 = Disabled), and whether it
    // or any per-destination override asks for pacing
    int pacingMbpsConfig = 0;
    bool pacingWanted = false;
    void InstallFQIfMissing(const std::string& dev);
    // destinations sent Art-Net from the ArtNet port on sockets of their own
    // (type 3, CreateArtNetSendSocket); built in Init(), read-only after
    std::set<unsigned int> artnetPortKeys;
    int createSocketFor(unsigned int key, bool* fallback = nullptr);
    int setupSendSocket(int sendSocket, int port, bool broadCast, bool multiCast);
    bool EnablePacing();

    // rate (bytes/sec) used only for the pre-sync drain-sleep estimate; the
    // smallest positive rate among the global rate and all per-destination
    // overrides, so a mixed set sleeps long enough for the slowest queue and we
    // never divide by a zero global rate when only overrides are paced.
    unsigned int pacingDrainRate = 0;

    // per-destination-IP pacing rate in bytes/sec, built in Init() from the
    // per-output pacingRate overrides.  A destination not present here uses the
    // global pacingRate; a value of ~0U means the controller was explicitly set
    // to unpaced.  The socket is shared per destination IP, so when several
    // outputs target the same controller with differing overrides the most
    // conservative (lowest) rate wins.
    std::map<in_addr_t, unsigned int> perDestPacingRate;

    // local drop diagnostics; the check runs on a short-lived thread since
    // reading qdisc stats forks tc, which is too slow for the frame path
    int statCheckCounter = 0;
    std::atomic_bool statCheckRunning{ false };
    std::thread statCheckThread;
    bool statBaselineValid = false;
    bool dropWarningActive = false;
    uint64_t lastSndbufErrors = 0;
    uint64_t lastTxDropped = 0;
    uint64_t lastQdiscDropped = 0;
};
