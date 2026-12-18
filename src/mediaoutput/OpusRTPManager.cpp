/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2025 by the Falcon Player Developers.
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
#include "fpphttp.h" // drogon/HTTP helpers used here; no longer pulled transitively (see fpphttp_types.h)

#include "Warnings.h" // WarningHolder -- needed directly for NOPCH builds

#include "OpusRTPManager.h"
#include "GStreamerOut.h"
#include "PipeWireGraphConfig.h"

#ifdef HAS_OPUS_RTP_GSTREAMER

#include <gst/gst.h>

#include <arpa/inet.h>
#include <cctype>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>

#include "common.h"
#include "log.h"
#include "mediaoutput.h"
#include "settings.h"

// ──────────────────────────────────────────────────────────────────────────────
// Singleton instance
// ──────────────────────────────────────────────────────────────────────────────
static OpusRTPManager s_opusRTPManager;
OpusRTPManager& OpusRTPManager::INSTANCE = s_opusRTPManager;

// Set a send pipeline's master volume element (see SetMasterVolume()).
static void SetPipelineMasterVolume(GstElement* pipeline, int volume) {
    GstElement* vol = gst_bin_get_by_name(GST_BIN(pipeline), "mastervol");
    if (vol) {
        g_object_set(vol, "volume", masterVolumeGain(volume), nullptr);
        gst_object_unref(vol);
    }
}

OpusRTPManager::OpusRTPManager() {
    m_configPath = getFPPMediaDir("/config/pipewire-opus-rtp-instances.json");
}

OpusRTPManager::~OpusRTPManager() {
    Shutdown();
}

// ──────────────────────────────────────────────────────────────────────────────
// Lifecycle
// ──────────────────────────────────────────────────────────────────────────────
bool OpusRTPManager::Init() {
    if (m_initialized.load()) {
        return true;
    }

    // Opus RTP uses pipewiresrc/pipewiresink which require the full PipeWire graph.
    // Only proceed when MediaBackend is "pipewire" (the advanced PipeWire mode).
    // - ALSA / no backend: PipeWire daemon is not running; gst_parse_launch with
    //   pipewiresrc crashes in gst_value_deserialize.
    // - pipewire-simple: the graph lacks the node connections needed for audio
    //   format negotiation, causing the state change to block indefinitely.
    std::string mediaBackend = toLowerCopy(getSetting("MediaBackend"));
    if (!isPipeWireBackend() || mediaBackend != "pipewire") {
        LogDebug(VB_MEDIAOUT, "OpusRTPManager: MediaBackend='%s' (need 'pipewire'), skipping init\n",
                 mediaBackend.c_str());
        return true;
    }

    if (!FileExists(m_configPath)) {
        LogDebug(VB_MEDIAOUT, "OpusRTPManager: No config file at %s, skipping init\n",
                 m_configPath.c_str());
        return true;
    }

    // Shared with the playback path and the video managers so gst_init()
    // happens exactly once, under one lock, whichever subsystem gets here
    // first.
    GStreamerOutput::EnsureGStreamerInit();

    // Set PipeWire env vars
    setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire-fpp", 0);
    setenv("XDG_RUNTIME_DIR", "/run/pipewire-fpp", 0);
    setenv("PULSE_RUNTIME_PATH", "/run/pipewire-fpp/pulse", 0);

    m_initialized.store(true);
    LogInfo(VB_MEDIAOUT, "OpusRTPManager: Initialized\n");
    return true;
}

void OpusRTPManager::Shutdown() {
    if (!m_initialized.load()) {
        return;
    }

    LogInfo(VB_MEDIAOUT, "OpusRTPManager: Shutting down\n");

    // Nothing may apply from here on, including a watchdog rebuild that is
    // already scheduled: ApplyConfig() would re-Init() and bring back the
    // pipelines this is about to tear down.
    m_stopping.store(true);
    m_applyGeneration++;
    m_initialized.store(false);

    // Join the rebuild thread BEFORE taking m_applyMutex: that thread calls
    // ApplyConfig(), which itself takes the lock -- holding it across the
    // join would deadlock.  Taken out under m_rebuildMutex: the watchdog
    // thread assigns it.
    std::thread rebuild;
    {
        std::lock_guard<std::mutex> rl(m_rebuildMutex);
        rebuild = std::move(m_rebuildThread);
    }
    if (rebuild.joinable()) {
        rebuild.join();
    }

    // Only now take the apply lock -- it blocks until any in-flight
    // ApplyConfig() (e.g. from a command thread) has finished.
    std::lock_guard<std::mutex> applyLock(m_applyMutex);

    m_watchdogRunning.store(false);
    if (m_watchdogThread.joinable()) {
        m_watchdogThread.join();
    }

    StopAllPipelines();

    m_active.store(false);
    LogInfo(VB_MEDIAOUT, "OpusRTPManager: Shutdown complete\n");
}

// ──────────────────────────────────────────────────────────────────────────────
// Config loading
// ──────────────────────────────────────────────────────────────────────────────
OpusRTPConfig OpusRTPManager::GetConfigSnapshot() {
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config;
}


// Values that go into a gst_parse_launch() description unquoted.  Anything
// outside these characters is refused at load: a space or '!' in a
// destination address re-parses as extra pipeline elements (a udpsrc feeding
// a filesink is a root file write), and no real address or interface name
// needs them.
static bool IsPipelineSafeHost(const std::string& host) {
    if (host.empty() || host.size() > 253) {
        return false;
    }
    for (unsigned char c : host) {
        if (!std::isalnum(c) && c != '.' && c != '-' && c != ':') {
            return false;
        }
    }
    return true;
}
static bool IsPipelineSafeInterface(const std::string& iface) {
    if (iface.size() > 15) {  // IFNAMSIZ - 1
        return false;
    }
    for (unsigned char c : iface) {
        if (!std::isalnum(c) && c != '.' && c != '-' && c != '_' && c != '@') {
            return false;
        }
    }
    return true;
}

// The pipeline-start warnings.  Kept as constants because RemoveWarning()
// matches the exact text: an apply where every stream of a kind started
// retracts that kind's warning, and an apply with nothing to run or Cleanup()
// retracts both -- before this, nothing ever did, and the banner outlived the
// fix until fppd restarted.
static const char* const OPUS_WARNING_SEND_FAILED = "Opus RTP: audio send stream failed to start";
static const char* const OPUS_WARNING_RECV_FAILED = "Opus RTP: audio receive stream failed to start";
// Raised when an apply can't read the config, so nothing runs; the next apply
// (any outcome) or Cleanup() retracts it.
static const char* const OPUS_WARNING_CONFIG_UNREADABLE = "Opus RTP: pipewire-opus-rtp-instances.json could not be read, so no stream is running";
static void ClearOpusPipelineWarnings(bool send, bool recv) {
    if (send) {
        WarningHolder::RemoveWarning(44, OPUS_WARNING_SEND_FAILED);
    }
    if (recv) {
        WarningHolder::RemoveWarning(44, OPUS_WARNING_RECV_FAILED);
    }
}

bool OpusRTPManager::LoadConfig() {
    Json::Value root;
    if (!LoadJsonFromFile(m_configPath, root, JsonRoot::Object)) {
        LogWarn(VB_MEDIAOUT, "OpusRTPManager: Failed to load config from %s\n",
                m_configPath.c_str());
        return false;
    }

    // Parse into a local config and publish it in one locked swap at the end.
    // Filling m_config in place would let a status query on another thread
    // iterate the vector while push_back() reallocates it.
    OpusRTPConfig cfg;
    static const OpusRTPConfig kDefault;
    // Values of the wrong JSON type threw from here to std::terminate; such
    // a field is left at its default, such an instance skipped.
    try {
        cfg.requireGroupSource =
            root.get("requireGroupSource", kDefault.requireGroupSource).asBool();
    } catch (const std::exception& e) {
        WarningHolder::InvalidConfigEntry("pipewire-opus-rtp-instances.json", e.what());
    }

    if (root.isMember("instances") && root["instances"].isArray()) {
        for (const auto& instJson : root["instances"]) {
            OpusRTPInstance inst;
            try {
            inst.id = instJson.get("id", 0).asInt();
            inst.name = instJson.get("name", "Opus RTP").asString();
            inst.enabled = instJson.get("enabled", true).asBool();
            inst.mode = instJson.get("mode", "send").asString();
            inst.destIP = instJson.get("destIP", OpusRTP::DEFAULT_DEST_IP).asString();
            inst.port = instJson.get("port", OpusRTP::DEFAULT_PORT).asInt();
            inst.channels = instJson.get("channels", OpusRTP::DEFAULT_CHANNELS).asInt();
            inst.interface = instJson.get("interface", "").asString();
            inst.latency = instJson.get("latency", OpusRTP::DEFAULT_LATENCY_MS).asInt();
            inst.bitrate = instJson.get("bitrate", OpusRTP::DEFAULT_BITRATE).asInt();
            inst.dtx = instJson.get("dtx", false).asBool();
            inst.fec = instJson.get("fec", true).asBool();
            inst.packetLoss = instJson.get("packetLoss", OpusRTP::DEFAULT_PACKET_LOSS).asInt();
            } catch (const std::exception& e) {
                WarningHolder::InvalidConfigEntry("pipewire-opus-rtp-instances.json", e.what());
                continue;
            }

            if (!OpusRTP::IsValidBitrate(inst.bitrate)) {
                inst.bitrate = OpusRTP::DEFAULT_BITRATE;
            }

            if (!IsPipelineSafeHost(inst.destIP) || !IsPipelineSafeInterface(inst.interface)) {
                LogErr(VB_MEDIAOUT, "OpusRTPManager: instance '%s' has an invalid address or interface, skipping it\n",
                       inst.name.c_str());
                WarningHolder::AddWarningTimeout(300, 44, "Opus RTP: stream '" + inst.name +
                                                              "' has an invalid address or interface and was not started");
                continue;
            }

            cfg.instances.push_back(inst);
        }
    }

    LogInfo(VB_MEDIAOUT, "OpusRTPManager: Loaded config with %d instances\n",
            (int)cfg.instances.size());

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        m_config = std::move(cfg);
    }
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// ApplyConfig
// ──────────────────────────────────────────────────────────────────────────────
bool OpusRTPManager::ApplyConfig() {
    // Serialize against concurrent ApplyConfig()/Shutdown()/Cleanup() calls -
    // see m_applyMutex.  Without this, two callers can both get past the
    // watchdog join below and both reach the std::thread assignment at the
    // end, where assigning over a joinable thread calls std::terminate().
    std::lock_guard<std::mutex> applyLock(m_applyMutex);
    return ApplyConfigLocked();
}

bool OpusRTPManager::ApplyConfigLocked() {
    if (m_stopping.load()) {
        return false;
    }
    // Any rebuild scheduled before this apply is now redundant.
    m_applyGeneration++;

    if (!m_initialized.load()) {
        if (!Init()) {
            return false;
        }
        // Init() may return true but skip initialization (e.g. wrong backend).
        // If m_initialized is still false, there's nothing to do.
        if (!m_initialized.load()) {
            return true;
        }
    }

    // Stop existing watchdog and pipelines
    m_watchdogRunning.store(false);
    // Guard against ApplyConfig() being re-entered from its own watchdog
    // thread (see WatchdogLoop()) -- joining the calling thread would
    // throw std::system_error ("Resource deadlock avoided"), which
    // propagates out of the thread function and crashes fppd via
    // std::terminate().  The watchdog's rebuild path already stops the
    // watchdog loop and hands off to a short-lived helper thread before
    // calling ApplyConfig(), but keep this check as a safety net for any
    // other re-entrant caller.
    if (m_watchdogThread.joinable() &&
        m_watchdogThread.get_id() != std::this_thread::get_id()) {
        m_watchdogThread.join();
    }
    StopAllPipelines();
    WarningHolder::RemoveWarning(44, OPUS_WARNING_CONFIG_UNREADABLE);

    if (!FileExists(m_configPath)) {
        LogInfo(VB_MEDIAOUT, "OpusRTPManager: No config file, nothing to apply\n");
        // No stream is meant to run, so none is failing to start.
        ClearOpusPipelineWarnings(true, true);
        m_active.store(false);
        return true;
    }

    if (!LoadConfig()) {
        // The old pipelines are stopped and none replaces them, so nothing
        // is failing to start: it is the config that is wrong, and that is
        // what the banner says instead.
        ClearOpusPipelineWarnings(true, true);
        WarningHolder::AddWarning(44, OPUS_WARNING_CONFIG_UNREADABLE);
        m_active.store(false);
        return false;
    }

    int enabledCount = 0;
    for (const auto& inst : m_config.instances) {
        if (inst.enabled) enabledCount++;
    }

    if (enabledCount == 0) {
        LogInfo(VB_MEDIAOUT, "OpusRTPManager: No enabled instances\n");
        ClearOpusPipelineWarnings(true, true);
        m_active.store(false);
        return true;
    }

    // Create pipelines for each enabled instance
    //
    // Senders held idle because nothing feeds them -- published to
    // m_deferredSenders below, once the whole pass has run.
    std::map<int, std::string> deferred;
    bool sendFailed = false;
    bool recvFailed = false;
    int failedStarts = 0;

    for (const auto& inst : m_config.instances) {
        if (!inst.enabled) continue;

        bool wantSend = (inst.mode == "send" || inst.mode == "both");
        bool wantRecv = (inst.mode == "receive" || inst.mode == "both");

        if (wantSend) {
            // Nothing feeds this sender, so starting it would cost 30 seconds
            // of blocked apply and end in FAILURE.  Hold it instead -- see
            // OpusRTPConfig::requireGroupSource.
            const std::string nodeName = SafeNodeName(inst.name) + "_send";
            if (m_config.requireGroupSource && !PipeWireGraphFeedsNode(nodeName)) {
                LogInfo(VB_MEDIAOUT,
                        "Opus RTP send [%d] '%s': nothing in the audio graph feeds %s, "
                        "holding the stream idle. Add it to an Audio Output Group "
                        "and apply that config to start it.\n",
                        inst.id, inst.name.c_str(), nodeName.c_str());
                deferred[inst.id] =
                    "Waiting for audio — not a member of any enabled Audio Output Group";
            } else if (!CreateSendPipeline(inst)) {
                sendFailed = true;
                failedStarts++;
            }
        }

        if (wantRecv && !CreateRecvPipeline(inst)) {
            recvFailed = true;
            failedStarts++;
        }
    }
    ClearOpusPipelineWarnings(!sendFailed, !recvFailed);

    {
        std::lock_guard<std::mutex> lock(m_pipelineMutex);
        m_deferredSenders = std::move(deferred);
        m_failedStarts = failedStarts;
    }

    // Start watchdog thread
    m_watchdogRunning.store(true);
    m_watchdogThread = std::thread(&OpusRTPManager::WatchdogLoop, this);

    m_active.store(true);
    LogInfo(VB_MEDIAOUT, "OpusRTPManager: Applied config -- %d send, %d receive pipelines\n",
            (int)m_sendPipelines.size(), (int)m_recvPipelines.size());
    return true;
}

void OpusRTPManager::ScheduleRebuild() {
    std::lock_guard<std::mutex> rl(m_rebuildMutex);
    if (m_stopping.load() || m_rebuildRunning.load()) {
        // Shutting down, or a rebuild is already on its way.  Never join a
        // running one here: its ApplyConfig() may be waiting to join the
        // watchdog thread that is calling this.
        return;
    }
    if (m_rebuildThread.joinable()) {
        m_rebuildThread.join();  // finished: returns at once
    }
    uint64_t generation = m_applyGeneration.load();
    m_rebuildRunning.store(true);
    m_rebuildThread = std::thread([this, generation]() {
        // Brief delay to let the watchdog thread finish exiting and become
        // joinable.
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        {
            std::lock_guard<std::mutex> applyLock(m_applyMutex);
            // Nothing to do if anything applied, cleaned up or shut down in
            // the meantime -- it either did this rebuild's work or undid it
            // on purpose.
            if (!m_stopping.load() && generation == m_applyGeneration.load()) {
                ApplyConfigLocked();
            }
        }
        m_rebuildRunning.store(false);
    });
}

void OpusRTPManager::Cleanup() {
    LogInfo(VB_MEDIAOUT, "OpusRTPManager: Cleanup\n");

    std::lock_guard<std::mutex> applyLock(m_applyMutex);
    // Nothing runs after this, so no stream is failing to start.
    ClearOpusPipelineWarnings(true, true);
    WarningHolder::RemoveWarning(44, OPUS_WARNING_CONFIG_UNREADABLE);
    // A watchdog rebuild already scheduled must not bring back what this
    // tears down.
    m_applyGeneration++;

    m_watchdogRunning.store(false);
    if (m_watchdogThread.joinable()) {
        m_watchdogThread.join();
    }

    StopAllPipelines();
    m_active.store(false);
}

// ──────────────────────────────────────────────────────────────────────────────
// Helpers
// ──────────────────────────────────────────────────────────────────────────────
bool OpusRTPManager::IsMulticast(const std::string& ip) {
    struct in_addr addr;
    if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) {
        return false;
    }
    // Multicast range: 224.0.0.0 - 239.255.255.255
    uint32_t hostAddr = ntohl(addr.s_addr);
    return (hostAddr >= 0xE0000000 && hostAddr <= 0xEFFFFFFF);
}

std::string OpusRTPManager::SafeNodeName(const std::string& name) {
    std::string result = "opusrtp_";
    for (char c : name) {
        if (std::isalnum(c) || c == '_') {
            result += std::tolower(c);
        } else {
            result += '_';
        }
    }
    return result;
}

std::string OpusRTPManager::GetInterfaceIP(const std::string& iface) {
    struct ifaddrs* addrs = nullptr;
    std::string result = "0.0.0.0";

    if (getifaddrs(&addrs) != 0) {
        return result;
    }

    for (struct ifaddrs* ifa = addrs; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (iface.empty() || iface == ifa->ifa_name) {
            if (std::string(ifa->ifa_name) == "lo") continue;
            struct sockaddr_in* addr = (struct sockaddr_in*)ifa->ifa_addr;
            char buf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &addr->sin_addr, buf, sizeof(buf));
            result = buf;
            if (!iface.empty()) break;
        }
    }

    freeifaddrs(addrs);
    return result;
}

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline creation -- Send
// ──────────────────────────────────────────────────────────────────────────────
bool OpusRTPManager::CreateSendPipeline(const OpusRTPInstance& inst) {
    std::string nodeName = SafeNodeName(inst.name) + "_send";
    bool multicast = IsMulticast(inst.destIP);

    // Pipeline:
    //   pipewiresrc stream-properties="props,node.name=<node>,node.autoconnect=false"
    //   ! queue ! audioconvert ! audioresample ! audioconvert ! audiorate
    //   ! audio/x-raw,rate=48000,channels=N
    //   ! opusenc bitrate=<bps> dtx=<bool> inband-fec=<bool> packet-loss-percentage=<int>
    //   ! rtpopuspay pt=96
    //   ! udpsink host=<ip> port=<port> qos-dscp=34 [multicast options]
    //
    // The resampler is not optional, and audiorate is not a substitute for it:
    // audiorate only inserts/drops samples to patch timestamp gaps, it cannot
    // change the rate ("audiorate0 can't handle caps rate=48000").  Opus needs
    // 48 kHz, and the PipeWire graph does not necessarily run there -- it
    // follows the output card and sits at 44100 by default -- so without a
    // resampler this chain has nothing in it that can bridge the two.  See the
    // matching note in AES67Manager::CreateSendPipeline(): the failure mode
    // when the rates do not line up is that negotiation never completes and
    // set_state() blocks, not a clean error.  The split around audioresample
    // mirrors what was measured to work there; it costs nothing when the graph
    // already runs at 48000, where the resampler passes through.

    std::ostringstream oss;
    oss << "pipewiresrc name=pwsrc min-buffers=" << PIPEWIRESRC_MIN_BUFFERS
        << " do-timestamp=true "
        << "! queue max-size-buffers=0 max-size-bytes=0 max-size-time=200000000 leaky=downstream "
        << "! audioconvert "
        << "! audioresample "
        << "! audioconvert "
        // The master volume (see SetMasterVolume()).
        << "! volume name=mastervol volume=" << masterVolumeGain(getVolume()) << " "
        << "! audiorate "
        << "! audio/x-raw,rate=" << OpusRTP::AUDIO_RATE
        << ",channels=" << inst.channels << " "
        << "! opusenc bitrate=" << inst.bitrate
        << " frame-size=20"
        << " dtx=" << (inst.dtx ? "true" : "false")
        << " inband-fec=" << (inst.fec ? "true" : "false")
        << " packet-loss-percentage=" << inst.packetLoss << " "
        << "! rtpopuspay pt=" << OpusRTP::RTP_PAYLOAD_TYPE << " "
        << "! udpsink name=usink host=" << inst.destIP
        << " port=" << inst.port
        << " qos-dscp=" << OpusRTP::AUDIO_DSCP
        << " sync=false";

    if (multicast) {
        oss << " ttl-mc=" << OpusRTP::MULTICAST_TTL
            << " auto-multicast=true";
        if (!inst.interface.empty()) {
            oss << " multicast-iface=" << inst.interface;
        }
    }

    std::string pipelineStr = oss.str();
    LogInfo(VB_MEDIAOUT, "Opus RTP send pipeline [%d] %s: %s\n",
            inst.id, inst.name.c_str(), pipelineStr.c_str());

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
    if (error) {
        LogErr(VB_MEDIAOUT, "Opus RTP send pipeline error [%d]: %s\n",
               inst.id, error->message);
        g_error_free(error);
        // gst_parse_launch() can return a non-null (partial) pipeline even
        // when it also reports an error -- release it so we don't leak.
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return false;
    }

    // Set stream-properties post-launch — inline GstStructure values
    // containing '/' (e.g. node.latency=960/48000) crash gst_value_deserialize.
    GstElement* pwsrc = gst_bin_get_by_name(GST_BIN(pipeline), "pwsrc");
    if (pwsrc) {
        GstStructure* props = gst_structure_new("props",
            "node.name", G_TYPE_STRING, nodeName.c_str(),
            "node.autoconnect", G_TYPE_BOOLEAN, FALSE,
            "node.latency", G_TYPE_STRING, "960/48000",
            NULL);
        g_object_set(pwsrc, "stream-properties", props, NULL);
        gst_structure_free(props);
        gst_object_unref(pwsrc);
    }

    // On the system clock, not pipewiresrc's GstPipeWireClock, which stops
    // advancing for a follower stream once the graph's real driver takes it
    // over; pipewiresrc waits on it before every buffer, and the sender went
    // quiet after its first packets.  Same as RTSPOutputManager's audio bridge.
    GstClock* sysClock = gst_system_clock_obtain();
    gst_pipeline_use_clock(GST_PIPELINE(pipeline), sysClock);
    gst_object_unref(sysClock);

    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));

    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        LogErr(VB_MEDIAOUT, "Opus RTP send pipeline [%d] failed to start\n", inst.id);
        WarningHolder::AddWarning(44, OPUS_WARNING_SEND_FAILED);
        // Drop back to NULL before unreffing -- elements may already hold
        // READY/PAUSED resources (sockets, threads, PipeWire connections)
        // that gst_object_unref() alone will not release.
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipeline);
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(m_pipelineMutex);
        // If a pipeline already exists for this instance id (e.g. two
        // ApplyConfig() runs interleaved), stop it properly instead of
        // erasing the map entry directly -- a raw erase() would destroy
        // the OpusRTPPipeline (dropping its GstElement* refs) without ever
        // calling gst_element_set_state(NULL), leaking a still-PLAYING
        // pipeline (refs, threads, sockets).
        auto node = m_sendPipelines.extract(inst.id);
        if (!node.empty()) {
            // StopPipeline() can block on a GStreamer state change to
            // PipeWire -- release the lock while it runs, matching the
            // no-block-while-locked policy used elsewhere in this file
            // (see StopAllPipelines()).
            lock.unlock();
            StopPipeline(node.mapped());
            lock.lock();
        }
        auto [it, ok] = m_sendPipelines.try_emplace(inst.id);
        it->second.instanceId = inst.id;
        it->second.isSend = true;
        it->second.pipeline = pipeline;
        it->second.bus = bus;
        it->second.running = true;
        // The gain in the description is the one when it was built; a change
        // since then went to the pipelines already in this map, not this one.
        SetPipelineMasterVolume(pipeline, getVolume());
    }

    LogInfo(VB_MEDIAOUT, "Opus RTP send pipeline [%d] %s started -> %s:%d (%dch, %d kbps%s)\n",
            inst.id, inst.name.c_str(), inst.destIP.c_str(), inst.port,
            inst.channels, inst.bitrate / 1000,
            multicast ? ", multicast" : ", unicast");
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline creation -- Receive
// ──────────────────────────────────────────────────────────────────────────────
bool OpusRTPManager::CreateRecvPipeline(const OpusRTPInstance& inst) {
    std::string nodeName = SafeNodeName(inst.name) + "_recv";
    bool multicast = IsMulticast(inst.destIP);

    // Pipeline:
    //   udpsrc [multicast-group=<ip>] port=<port> [auto-multicast=true] [multicast-iface=<iface>]
    //   ! application/x-rtp,media=audio,encoding-name=OPUS,payload=96
    //   ! rtpjitterbuffer latency=<ms>
    //   ! rtpopusdepay
    //   ! opusdec
    //   ! audioconvert
    //   ! pipewiresink stream-properties="props,media.class=Audio/Source,node.name=<node>"

    std::ostringstream oss;
    oss << "udpsrc";

    if (multicast) {
        oss << " multicast-group=" << inst.destIP;
    }

    oss << " port=" << inst.port;

    if (multicast) {
        oss << " auto-multicast=true";
        if (!inst.interface.empty()) {
            oss << " multicast-iface=" << inst.interface;
        }
    }

    oss << " ! application/x-rtp,media=audio,encoding-name=OPUS"
        << ",payload=" << OpusRTP::RTP_PAYLOAD_TYPE << " "
        << "! rtpjitterbuffer latency=" << inst.latency << " "
        << "! rtpopusdepay "
        << "! opusdec plc=true "
        << "! audioconvert "
        << "! audio/x-raw,rate=" << OpusRTP::AUDIO_RATE << ",format=F32LE "
        << "! pipewiresink name=pwsink";

    std::string pipelineStr = oss.str();
    LogInfo(VB_MEDIAOUT, "Opus RTP recv pipeline [%d] %s: %s\n",
            inst.id, inst.name.c_str(), pipelineStr.c_str());

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
    if (error) {
        LogErr(VB_MEDIAOUT, "Opus RTP recv pipeline error [%d]: %s\n",
               inst.id, error->message);
        g_error_free(error);
        // gst_parse_launch() can return a non-null (partial) pipeline even
        // when it also reports an error -- release it so we don't leak.
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return false;
    }

    // Set stream-properties post-launch — gst_parse_launch cannot
    // deserialize GstStructure values containing '/' (e.g. Audio/Source)
    // which crashes gst_value_deserialize.
    std::string recvNodeDesc = SafeNodeName(inst.name) + "_recv";
    GstElement* pwsink = gst_bin_get_by_name(GST_BIN(pipeline), "pwsink");
    if (pwsink) {
        GstStructure* props = gst_structure_new("props",
            "media.class", G_TYPE_STRING, "Audio/Source",
            "node.name", G_TYPE_STRING, nodeName.c_str(),
            "node.description", G_TYPE_STRING, recvNodeDesc.c_str(),
            NULL);
        g_object_set(pwsink, "stream-properties", props, NULL);
        gst_structure_free(props);
        gst_object_unref(pwsink);
    }

    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));

    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        LogErr(VB_MEDIAOUT, "Opus RTP recv pipeline [%d] failed to start\n", inst.id);
        WarningHolder::AddWarning(44, OPUS_WARNING_RECV_FAILED);
        // Drop back to NULL before unreffing -- elements may already hold
        // READY/PAUSED resources (sockets, threads, PipeWire connections)
        // that gst_object_unref() alone will not release.
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipeline);
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(m_pipelineMutex);
        // See CreateSendPipeline() for why we stop any existing pipeline
        // for this id instead of erasing the map entry directly.
        auto node = m_recvPipelines.extract(inst.id);
        if (!node.empty()) {
            lock.unlock();
            StopPipeline(node.mapped());
            lock.lock();
        }
        auto [it, ok] = m_recvPipelines.try_emplace(inst.id);
        it->second.instanceId = inst.id;
        it->second.isSend = false;
        it->second.pipeline = pipeline;
        it->second.bus = bus;
        it->second.running = true;
    }

    LogInfo(VB_MEDIAOUT, "Opus RTP recv pipeline [%d] %s started <- %s:%d (%dch, %dms latency)\n",
            inst.id, inst.name.c_str(), inst.destIP.c_str(), inst.port,
            inst.channels, inst.latency);
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline management
// ──────────────────────────────────────────────────────────────────────────────
void OpusRTPManager::StopPipeline(OpusRTPPipeline& p) {
    if (p.pipeline) {
        gst_element_set_state(p.pipeline, GST_STATE_NULL);

        // Remove the buffer-drop probe installed by FlushSendPipelines()
        // (if any) and release our ref on the pad it was installed on.
        // Without this, the probe stays registered on the pad with
        // &p.dropCounter as userdata -- a dangling pointer once this
        // OpusRTPPipeline is erased from its owning map -- and the pad
        // ref taken in FlushSendPipelines() leaks.
        if (p.probeId != 0 && p.probePad) {
            gst_pad_remove_probe(p.probePad, p.probeId);
            p.probeId = 0;
        }
        if (p.probePad) {
            gst_object_unref(p.probePad);
            p.probePad = nullptr;
        }

        if (p.bus) {
            gst_object_unref(p.bus);
            p.bus = nullptr;
        }
        gst_object_unref(p.pipeline);
        p.pipeline = nullptr;
        p.running = false;
    }
}

void OpusRTPManager::StopAllPipelines() {
    std::map<int, OpusRTPPipeline> sendCopy, recvCopy;
    {
        std::lock_guard<std::mutex> lock(m_pipelineMutex);
        sendCopy.swap(m_sendPipelines);
        recvCopy.swap(m_recvPipelines);
        // Nothing is configured to be running any more, so no sender is
        // waiting for a source either.  ApplyConfig() refills this after its
        // create pass; every other caller is a teardown.
        m_deferredSenders.clear();
    }

    for (auto& [id, p] : sendCopy) {
        LogDebug(VB_MEDIAOUT, "OpusRTPManager: Stopping send pipeline [%d]\n", id);
        StopPipeline(p);
    }

    for (auto& [id, p] : recvCopy) {
        LogDebug(VB_MEDIAOUT, "OpusRTPManager: Stopping recv pipeline [%d]\n", id);
        StopPipeline(p);
    }
}

// Pad probe callback: drops buffers while dropCounter > 0
static GstPadProbeReturn OpusDropBufferProbe(GstPad* pad, GstPadProbeInfo* info, gpointer userData) {
    std::atomic<int>* counter = static_cast<std::atomic<int>*>(userData);
    if (!(info->type & GST_PAD_PROBE_TYPE_BUFFER))
        return GST_PAD_PROBE_OK;
    if (*counter <= 0)
        return GST_PAD_PROBE_OK;
    (*counter)--;
    return GST_PAD_PROBE_DROP;
}

void OpusRTPManager::SetMasterVolume(int volume) {
    std::lock_guard<std::mutex> lock(m_pipelineMutex);
    for (auto& kv : m_sendPipelines) {
        if (kv.second.pipeline) {
            SetPipelineMasterVolume(kv.second.pipeline, volume);
        }
    }
}

void OpusRTPManager::FlushSendPipelines() {
    std::lock_guard<std::mutex> lock(m_pipelineMutex);
    for (auto& kv : m_sendPipelines) {
        OpusRTPPipeline& p = kv.second;
        if (!p.pipeline || !p.running)
            continue;

        constexpr int DROP_COUNT = 10;
        LogInfo(VB_MEDIAOUT, "Opus RTP send pipeline [%d]: dropping next %d buffers\n",
                p.instanceId, DROP_COUNT);

        p.dropCounter = DROP_COUNT;

        if (p.probeId != 0)
            continue;

        GstIterator* it = gst_bin_iterate_sources(GST_BIN(p.pipeline));
        GValue val = G_VALUE_INIT;
        GstElement* srcElem = nullptr;
        if (gst_iterator_next(it, &val) == GST_ITERATOR_OK) {
            srcElem = GST_ELEMENT(g_value_get_object(&val));
            gst_object_ref(srcElem);
            g_value_unset(&val);
        }
        gst_iterator_free(it);

        if (srcElem) {
            GstPad* srcpad = gst_element_get_static_pad(srcElem, "src");
            if (srcpad) {
                p.probePad = srcpad;
                p.probeId = gst_pad_add_probe(
                    srcpad,
                    GST_PAD_PROBE_TYPE_BUFFER,
                    OpusDropBufferProbe,
                    &p.dropCounter,
                    nullptr);
            }
            gst_object_unref(srcElem);
        }
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Watchdog
// ──────────────────────────────────────────────────────────────────────────────
void OpusRTPManager::WatchdogLoop() {
    constexpr int WATCHDOG_INTERVAL_S = 30;

    while (m_watchdogRunning.load()) {
        // Sleep in small increments so we can exit promptly
        for (int i = 0; i < WATCHDOG_INTERVAL_S * 10 && m_watchdogRunning.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        if (!m_watchdogRunning.load()) break;

        if (PollPipelinesWatchdog()) {
            // We cannot call ApplyConfig() directly from this thread:
            // ApplyConfig() joins m_watchdogThread -- which IS this thread
            // -- and std::thread::join() on the calling thread itself
            // throws std::system_error, which propagates out of this
            // thread function and terminates fppd (see AES67Manager's
            // SAPAnnounceLoop() for the same issue).  Instead, stop this
            // loop and hand off to a short-lived thread that calls
            // ApplyConfig() once we've exited.
            LogWarn(VB_MEDIAOUT, "OpusRTPManager: Watchdog detected failed pipelines, scheduling rebuild\n");
            m_watchdogRunning.store(false);
            // Track this as m_rebuildThread (rather than detaching) so
            // Shutdown() can join it before tearing anything else down -- a
            // detached thread could otherwise call ApplyConfig() and
            // resurrect pipelines after Shutdown() has already run, and a
            // detached thread racing Shutdown()'s own join of
            // m_watchdogThread is undefined behavior.
            ScheduleRebuild();
            break;
        }
    }
}

bool OpusRTPManager::PollPipelinesWatchdog() {
    bool needsRebuild = false;

    std::lock_guard<std::mutex> lock(m_pipelineMutex);

    auto checkPipelines = [this, &needsRebuild](std::map<int, OpusRTPPipeline>& pipelines, const char* direction) {
        for (auto& kv : pipelines) {
            OpusRTPPipeline& p = kv.second;
            if (!p.pipeline || !p.running) continue;

            // Drain bus messages
            if (p.bus) {
                GstMessage* msg;
                while ((msg = gst_bus_pop(p.bus)) != nullptr) {
                    switch (GST_MESSAGE_TYPE(msg)) {
                        case GST_MESSAGE_ERROR: {
                            GError* err = nullptr; gchar* dbg = nullptr;
                            gst_message_parse_error(msg, &err, &dbg);
                            LogErr(VB_MEDIAOUT,
                                   "Opus RTP %s pipeline [%d] bus error: %s\n",
                                   direction, p.instanceId, err->message);
                            g_error_free(err); g_free(dbg);
                            p.errorMessage = "GStreamer error";
                            break;
                        }
                        case GST_MESSAGE_WARNING: {
                            GError* err = nullptr; gchar* dbg = nullptr;
                            gst_message_parse_warning(msg, &err, &dbg);
                            LogWarn(VB_MEDIAOUT,
                                    "Opus RTP %s pipeline [%d] bus warning: %s\n",
                                    direction, p.instanceId, err->message);
                            g_error_free(err); g_free(dbg);
                            break;
                        }
                        default: break;
                    }
                    gst_message_unref(msg);
                }
            }

            // Check current pipeline state
            GstState curState = GST_STATE_NULL, pendingState = GST_STATE_VOID_PENDING;
            gst_element_get_state(p.pipeline, &curState, &pendingState, 0);

            if (curState != GST_STATE_PLAYING && pendingState != GST_STATE_PLAYING) {
                LogWarn(VB_MEDIAOUT,
                        "Opus RTP %s pipeline [%d] is in %s state -- flagging for rebuild\n",
                        direction, p.instanceId,
                        gst_element_state_get_name(curState));
                p.running = false;
                p.errorMessage = "Watchdog: not in PLAYING state";
                needsRebuild = true;
            } else if (p.isSend) {
                // Zombie detection for send pipelines: check udpsink byte count
                GstElement* usink = gst_bin_get_by_name(GST_BIN(p.pipeline), "usink");
                if (usink) {
                    guint64 bytesSent = 0;
                    g_object_get(usink, "bytes-served", &bytesSent, nullptr);
                    gst_object_unref(usink);

                    if (bytesSent == p.lastByteCount) {
                        p.stallCount++;
                        if (p.stallCount >= 2) {
                            LogWarn(VB_MEDIAOUT,
                                    "Opus RTP send pipeline [%d] stalled (no bytes for %d checks)\n",
                                    p.instanceId, p.stallCount);
                            p.running = false;
                            p.errorMessage = "Watchdog: send pipeline stalled";
                            needsRebuild = true;
                        }
                    } else {
                        p.stallCount = 0;
                    }
                    p.lastByteCount = bytesSent;
                }
            }
        }
    };

    checkPipelines(m_sendPipelines, "send");
    checkPipelines(m_recvPipelines, "recv");

    // A stream that failed to start is never stored, so nothing above sees
    // it.  The first retry is this pass; one that keeps failing waits 30s,
    // 60s, ... up to 8 minutes, and the count starts over after 10 quiet
    // minutes.
    if (m_failedStarts > 0) {
        const auto now = std::chrono::steady_clock::now();
        if (m_failedStartRebuilds > 0 && now - m_lastFailedStartRebuild > std::chrono::minutes(10)) {
            m_failedStartRebuilds = 0;
        }
        const auto wait = std::chrono::seconds(30) * (1 << std::min(std::max(m_failedStartRebuilds - 1, 0), 4));
        if (needsRebuild || m_failedStartRebuilds == 0 || now - m_lastFailedStartRebuild >= wait) {
            if (!needsRebuild) {
                m_failedStartRebuilds++;
                m_lastFailedStartRebuild = now;
            }
            needsRebuild = true;
            LogWarn(VB_MEDIAOUT, "Opus RTP watchdog: %d stream(s) failed to start, trying again\n",
                    m_failedStarts);
        }
    }

    return needsRebuild;
}

OpusRTPManager::Status OpusRTPManager::GetStatus() {
    Status status;

    // Snapshot the config BEFORE taking the pipeline lock and use the copy
    // from here on -- reading m_config directly would race LoadConfig()
    // reallocating the instance vector on another thread.  See m_configMutex.
    OpusRTPConfig config = GetConfigSnapshot();

    std::unique_lock<std::mutex> lock(m_pipelineMutex, std::try_to_lock);
    if (lock.owns_lock()) {
        for (const auto& [id, p] : m_sendPipelines) {
            Status::PipelineStatus ps;
            ps.instanceId = id;
            ps.mode = "send";
            ps.running = p.running;
            ps.error = p.errorMessage;

            for (const auto& inst : config.instances) {
                if (inst.id == id) {
                    ps.name = inst.name;
                    break;
                }
            }
            status.pipelines.push_back(ps);
        }

        for (const auto& [id, p] : m_recvPipelines) {
            Status::PipelineStatus ps;
            ps.instanceId = id;
            ps.mode = "receive";
            ps.running = p.running;
            ps.error = p.errorMessage;

            for (const auto& inst : config.instances) {
                if (inst.id == id) {
                    ps.name = inst.name;
                    break;
                }
            }
            status.pipelines.push_back(ps);
        }

        // Senders deliberately held idle.  Reported alongside the real
        // pipelines rather than omitted: a stream the user enabled and cannot
        // see anywhere reads as FPP having lost the config.
        for (const auto& [id, reason] : m_deferredSenders) {
            Status::PipelineStatus ps;
            ps.instanceId = id;
            ps.mode = "send";
            ps.running = false;
            ps.waitingForSource = true;
            ps.note = reason;

            for (const auto& inst : config.instances) {
                if (inst.id == id) {
                    ps.name = inst.name;
                    break;
                }
            }
            status.pipelines.push_back(ps);
        }
    } else {
        Status::PipelineStatus ps;
        ps.instanceId = -1;
        ps.name = "(status unavailable -- pipeline operation in progress)";
        ps.mode = "unknown";
        ps.running = false;
        status.pipelines.push_back(ps);
    }

    return status;
}

// ──────────────────────────────────────────────────────────────────────────────
// HTTP API
// ──────────────────────────────────────────────────────────────────────────────
HttpResponsePtr OpusRTPManager::render_GET(const HttpRequestPtr& req) {
    std::string url(req->path());

    if (url.find("/opusrtp/") == 0) {
        url = url.substr(9);
    } else if (url == "/opusrtp") {
        url = "status";
    }

    if (url == "status") {
        Status st = GetStatus();
        Json::Value result;

        Json::Value pipelines(Json::arrayValue);
        for (const auto& p : st.pipelines) {
            Json::Value pj;
            pj["instanceId"] = p.instanceId;
            pj["name"] = p.name;
            pj["mode"] = p.mode;
            pj["running"] = p.running;
            if (!p.error.empty()) {
                pj["error"] = p.error;
            }
            // Distinct from "error" on purpose: the UI renders a failure in
            // red and this as guidance, so collapsing the two would put a
            // brand new instance back in the alarming state this replaced.
            if (p.waitingForSource) {
                pj["waitingForSource"] = true;
            }
            if (!p.note.empty()) {
                pj["note"] = p.note;
            }
            pipelines.append(pj);
        }
        result["pipelines"] = pipelines;
        result["active"] = m_active.load();

        Json::StreamWriterBuilder wbuilder;
        wbuilder["indentation"] = "";
        std::string resultStr = Json::writeString(wbuilder, result);

        return makeStringResponse(resultStr, 200, "application/json");
    }

    return makeStringResponse("{\"error\":\"unknown endpoint\"}", 404, "application/json");
}

#endif // HAS_OPUS_RTP_GSTREAMER
