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

#include "AES67Manager.h"
#include "GStreamerOut.h"
#include "PipeWireGraphConfig.h"

#ifdef HAS_AES67_GSTREAMER

#include <gst/gst.h>

#if __has_include(<samplerate.h>)
#include <samplerate.h>
#define FPP_HAVE_SAMPLERATE 1
#endif

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
// Only for PhcIndexForInterface(): finding a NIC's hardware PTP clock is a
// Linux ethtool query. Without it (macOS) every interface reports no PHC and the
// clock falls back to CLOCK_REALTIME, as it does on Linux for software-only NICs.
#if __has_include(<linux/ethtool.h>)
#define FPP_AES67_HAS_ETHTOOL
#include <linux/ethtool.h>
#include <linux/sockios.h>
#endif
#include <net/if.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <poll.h>
#include <sys/syscall.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <sstream>

#include "common.h"
#include "log.h"
#include "mediaoutput.h"
#include "settings.h"
#include "../SysSocket.h"

extern std::atomic_int runMainFPPDLoop;

// ──────────────────────────────────────────────────────────────────────────────
// AES67 namespace helpers
// ──────────────────────────────────────────────────────────────────────────────
namespace AES67 {

const char* GetSDPChannelNames(int channels) {
    switch (channels) {
        case 1:  return "M";
        case 2:  return "FL, FR";
        case 4:  return "FL, FR, RL, RR";
        case 6:  return "FL, FR, FC, LFE, RL, RR";
        case 8:  return "FL, FR, FC, LFE, RL, RR, SL, SR";
        default: return "";
    }
}

} // namespace AES67

// ──────────────────────────────────────────────────────────────────────────────
// Singleton instance
// ──────────────────────────────────────────────────────────────────────────────
static AES67Manager s_aes67Manager;
AES67Manager& AES67Manager::INSTANCE = s_aes67Manager;

// Set a send pipeline's master volume element (see SetMasterVolume()).
static void SetPipelineMasterVolume(GstElement* pipeline, int volume) {
    GstElement* vol = gst_bin_get_by_name(GST_BIN(pipeline), "mastervol");
    if (vol) {
        g_object_set(vol, "volume", masterVolumeGain(volume), nullptr);
        gst_object_unref(vol);
    }
}

AES67Manager::AES67Manager() {
    m_configPath = getFPPMediaDir("/config/pipewire-aes67-instances.json");
}

AES67Manager::~AES67Manager() {
    Shutdown();
}

// ──────────────────────────────────────────────────────────────────────────────
// Lifecycle
// ──────────────────────────────────────────────────────────────────────────────
bool AES67Manager::Init() {
    if (m_initialized.load()) {
        return true;
    }

    // AES67 uses pipewiresrc/pipewiresink which require the full PipeWire graph.
    // Only proceed when MediaBackend is "pipewire" (the advanced PipeWire mode).
    // - ALSA / no backend: PipeWire daemon is not running; gst_parse_launch with
    //   pipewiresrc crashes in gst_value_deserialize (NULL deref at addr 0x4).
    // - pipewire-simple: the graph lacks the node connections needed for audio
    //   format negotiation, causing the state change to block indefinitely.
    std::string mediaBackend = toLowerCopy(getSetting("MediaBackend"));
    if (!isPipeWireBackend() || mediaBackend != "pipewire") {
        LogDebug(VB_MEDIAOUT, "AES67Manager: MediaBackend='%s' (need 'pipewire'), skipping AES67 init\n",
                 mediaBackend.c_str());
        return true;
    }

    // Check if the config file exists
    if (!FileExists(m_configPath)) {
        LogDebug(VB_MEDIAOUT, "AES67Manager: No config file at %s, skipping init\n",
                 m_configPath.c_str());
        return true;  // not an error — just no AES67 configured
    }

    // Shared with the playback path and the video managers so gst_init()
    // happens exactly once, under one lock, whichever subsystem gets here
    // first.
    GStreamerOutput::EnsureGStreamerInit();

    // Set PipeWire env vars so pipewiresrc/pipewiresink can find the FPP PipeWire runtime
    setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire-fpp", 0);
    setenv("XDG_RUNTIME_DIR", "/run/pipewire-fpp", 0);
    setenv("PULSE_RUNTIME_PATH", "/run/pipewire-fpp/pulse", 0);

    m_initialized.store(true);
    LogInfo(VB_MEDIAOUT, "AES67Manager: Initialized\n");
    return true;
}

void AES67Manager::Shutdown() {
    if (!m_initialized.load()) {
        return;
    }

    LogInfo(VB_MEDIAOUT, "AES67Manager: Shutting down\n");

    // Nothing may apply from here on, including a watchdog rebuild that is
    // already scheduled: ApplyConfig() would re-Init() and bring back the
    // pipelines this is about to tear down.
    m_stopping.store(true);
    m_applyGeneration++;
    m_initialized.store(false);

    // Join any in-flight watchdog rebuild thread FIRST, before touching
    // m_sapAnnounceThread/m_sapRecvThread.  The rebuild thread internally
    // calls ApplyConfig(), which itself joins those two threads -- joining
    // them here concurrently with the rebuild thread would be a double
    // join on the same std::thread object (undefined behavior).  Taken out
    // under m_rebuildMutex: the watchdog thread assigns it.
    std::thread rebuild;
    {
        std::lock_guard<std::mutex> rl(m_rebuildMutex);
        rebuild = std::move(m_rebuildThread);
    }
    if (rebuild.joinable()) {
        rebuild.join();
    }

    // Only now take the apply lock -- m_rebuildThread calls ApplyConfig(),
    // so holding this across the join above would deadlock.  Taking it here
    // still blocks until any in-flight ApplyConfig() (e.g. from a command
    // thread) has finished, so we never tear down threads it is mid-rebuild.
    std::lock_guard<std::mutex> applyLock(m_applyMutex);

    // Stop SAP threads
    StopWorkerThreads();

    StopAllPipelines();
    ShutdownPTP();
    ReleaseMediaClock();

    m_active.store(false);
    LogInfo(VB_MEDIAOUT, "AES67Manager: Shutdown complete\n");
}

// ──────────────────────────────────────────────────────────────────────────────
// Config loading — reads pipewire-aes67-instances.json
// ──────────────────────────────────────────────────────────────────────────────
// Accessors -- see m_configMutex.  Each copies out under the lock so callers
// never hold a reference into a vector or string LoadConfig() may reallocate.
AES67Config AES67Manager::GetConfigSnapshot() {
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config;
}

bool AES67Manager::IsPtpEnabled() {
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config.ptpEnabled;
}

int AES67Manager::GetPtpDomain() {
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config.ptpDomain;
}

std::string AES67Manager::GetPtpInterface() {
    std::lock_guard<std::mutex> lock(m_configMutex);
    return m_config.ptpInterface;
}

// cfg80211 drivers expose phy80211, older wext drivers expose wireless/
static bool IsWirelessInterface(const std::string& iface) {
    std::string base = "/sys/class/net/" + iface;
    return access((base + "/wireless").c_str(), F_OK) == 0 ||
           access((base + "/phy80211").c_str(), F_OK) == 0;
}

// A blank ptpInterface used to be offered by the web page as "(Default)", but
// nothing downstream can act on it: ptp4l is exec'd with -i "" and exits
// immediately, and GetInterfaceIP("") returns whichever address getifaddrs
// hands back first -- on a Wi-Fi equipped Pi often wlan0, which cannot hold a
// PTP lock.  The page no longer offers the blank, but configs written by
// older builds still carry one, so resolve it to a wired interface that has
// an IPv4 address, preferring eth0.
static std::string FirstWiredInterface() {
    struct ifaddrs* addrs = nullptr;
    if (getifaddrs(&addrs) != 0) {
        return "eth0";
    }

    std::string first;
    for (struct ifaddrs* ifa = addrs; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        std::string name = ifa->ifa_name;
        if (name == "lo" || IsWirelessInterface(name)) continue;
        if (name == "eth0") {
            first = name;
            break;
        }
        if (first.empty()) first = name;
    }
    freeifaddrs(addrs);
    return first.empty() ? "eth0" : first;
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

// A top-level setting of the wrong JSON type ("ptpEnabled": "yes") threw from
// LoadConfig() to std::terminate, at startup and again on every restart.  Such
// a setting is reported and left at its default.
template <typename T>
static T ConfigField(const Json::Value& root, const char* key, const T& def, T (Json::Value::*as)() const) {
    try {
        return (root.get(key, Json::Value(def)).*as)();
    } catch (const std::exception& e) {
        WarningHolder::InvalidConfigEntry("pipewire-aes67-instances.json",
                                          std::string(key) + ": " + e.what());
        return def;
    }
}

bool AES67Manager::LoadConfig() {
    Json::Value root;
    if (!LoadJsonFromFile(m_configPath, root, JsonRoot::Object)) {
        LogWarn(VB_MEDIAOUT, "AES67Manager: Failed to load config from %s\n",
                m_configPath.c_str());
        return false;
    }

    // Parse into a local config and publish it in one locked swap at the end.
    // Filling m_config in place would let a status query on another thread
    // observe a half-built instance list, or iterate the vector while
    // push_back() reallocates it.
    // Every fallback below is the member's own default rather than a literal.
    // Spelling them out twice does not stay in step: nativeSourceRate and
    // sourceBufferCopy were changed to false in the struct and kept a literal
    // true here, so this function -- which always runs -- quietly put them
    // back.  The shipped behaviour was then the opposite of both the struct
    // and the commit message that changed it.
    AES67Config cfg;
    static const AES67Config kDefault;
    cfg.ptpEnabled = ConfigField(root, "ptpEnabled", kDefault.ptpEnabled, &Json::Value::asBool);
    cfg.ptpInterface = ConfigField(root, "ptpInterface", kDefault.ptpInterface, &Json::Value::asString);
    if (cfg.ptpInterface.empty()) {
        cfg.ptpInterface = FirstWiredInterface();
        LogInfo(VB_MEDIAOUT, "AES67Manager: no PTP interface configured, using %s\n",
                cfg.ptpInterface.c_str());
    }
    cfg.ptpDomain = ConfigField(root, "ptpDomain", kDefault.ptpDomain, &Json::Value::asInt);
    cfg.ptpRole = ConfigField(root, "ptpRole", kDefault.ptpRole, &Json::Value::asString);
    cfg.ptpLockWaitMs = ConfigField(root, "ptpLockWaitMs", kDefault.ptpLockWaitMs, &Json::Value::asInt);
    // The wait runs inside ApplyConfig(), which holds the apply lock and, at
    // boot, fppd's startup; Shutdown() has to wait it out too.  Anything past
    // half a minute is not a wait for lock any more.
    static constexpr int MAX_PTP_LOCK_WAIT_MS = 30000;
    if (cfg.ptpLockWaitMs < 0 || cfg.ptpLockWaitMs > MAX_PTP_LOCK_WAIT_MS) {
        int clamped = cfg.ptpLockWaitMs < 0 ? 0 : MAX_PTP_LOCK_WAIT_MS;
        LogWarn(VB_MEDIAOUT, "AES67Manager: ptpLockWaitMs %d out of range, using %d\n",
                cfg.ptpLockWaitMs, clamped);
        cfg.ptpLockWaitMs = clamped;
    }
    cfg.ptpMediaClock = ConfigField(root, "ptpMediaClock", kDefault.ptpMediaClock, &Json::Value::asBool);
    cfg.sourcePacing = ConfigField(root, "sourcePacing", kDefault.sourcePacing, &Json::Value::asBool);
    cfg.sinkPacing = ConfigField(root, "sinkPacing", kDefault.sinkPacing, &Json::Value::asBool);
    cfg.sinkPacingMs = ConfigField(root, "sinkPacingMs", kDefault.sinkPacingMs, &Json::Value::asInt);
    cfg.driftResample = ConfigField(root, "driftResample", kDefault.driftResample, &Json::Value::asBool);
    cfg.pipelineStats = ConfigField(root, "pipelineStats", kDefault.pipelineStats, &Json::Value::asBool);
    cfg.nativeSourceRate =
        ConfigField(root, "nativeSourceRate", kDefault.nativeSourceRate, &Json::Value::asBool);
    cfg.sourceBufferCopy =
        ConfigField(root, "sourceBufferCopy", kDefault.sourceBufferCopy, &Json::Value::asBool);
    cfg.sourceMinBuffers =
        ConfigField(root, "sourceMinBuffers", kDefault.sourceMinBuffers, &Json::Value::asInt);
    cfg.splitClockDomains =
        ConfigField(root, "splitClockDomains", kDefault.splitClockDomains, &Json::Value::asBool);
    cfg.targetLeadMs = ConfigField(root, "targetLeadMs", kDefault.targetLeadMs, &Json::Value::asInt);
    cfg.sourceSilenceFloor =
        ConfigField(root, "sourceSilenceFloor", kDefault.sourceSilenceFloor, &Json::Value::asBool);
    cfg.sourcePtpGroup =
        ConfigField(root, "sourcePtpGroup", kDefault.sourcePtpGroup, &Json::Value::asBool);
    cfg.sourcePtpGroupName =
        ConfigField(root, "sourcePtpGroupName", kDefault.sourcePtpGroupName, &Json::Value::asString);
    cfg.sourceAsync = ConfigField(root, "sourceAsync", kDefault.sourceAsync, &Json::Value::asBool);
    cfg.rateMatch = ConfigField(root, "rateMatch", kDefault.rateMatch, &Json::Value::asBool);
    cfg.rateMatchToleranceNs =
        (guint64)ConfigField(root, "rateMatchToleranceNs",
                             (Json::UInt64)kDefault.rateMatchToleranceNs, &Json::Value::asUInt64);
    cfg.adaptiveResample = ConfigField(root, "adaptiveResample", false, &Json::Value::asBool);
    cfg.requireGroupSource =
        ConfigField(root, "requireGroupSource", kDefault.requireGroupSource, &Json::Value::asBool);

    // A domain outside 0-127 is not representable in the PTP header; an
    // unknown role would silently fall through to the "auto" branch below,
    // so normalise both here where we can tell the user about it.
    if (cfg.ptpDomain < 0 || cfg.ptpDomain > 127) {
        LogWarn(VB_MEDIAOUT, "AES67Manager: Invalid PTP domain %d, using %d\n",
                cfg.ptpDomain, AES67::DEFAULT_PTP_DOMAIN);
        cfg.ptpDomain = AES67::DEFAULT_PTP_DOMAIN;
    }
    if (cfg.ptpRole != "auto" && cfg.ptpRole != "follower" &&
        cfg.ptpRole != "master") {
        LogWarn(VB_MEDIAOUT, "AES67Manager: Unknown PTP role '%s', using 'auto'\n",
                cfg.ptpRole.c_str());
        cfg.ptpRole = "auto";
    }

    if (root.isMember("instances") && root["instances"].isArray()) {
        for (const auto& instJson : root["instances"]) {
            AES67Instance inst;
            // A value of the wrong JSON type threw from here to
            // std::terminate, at startup; skip such an instance instead.
            try {
            inst.id = instJson.get("id", 0).asInt();
            inst.name = instJson.get("name", "AES67").asString();
            inst.enabled = instJson.get("enabled", true).asBool();
            inst.mode = instJson.get("mode", "send").asString();
            inst.multicastIP = instJson.get("multicastIP", AES67::DEFAULT_MULTICAST_IP).asString();
            inst.port = instJson.get("port", AES67::DEFAULT_PORT).asInt();
            inst.channels = instJson.get("channels", AES67::DEFAULT_CHANNELS).asInt();
            inst.interface = instJson.get("interface", "").asString();
            inst.sessionName = instJson.get("sessionName", inst.name).asString();
            inst.latency = instJson.get("latency", AES67::DEFAULT_LATENCY_MS).asInt();
            inst.sapEnabled = instJson.get("sapEnabled", true).asBool();
            inst.ptime = instJson.get("ptime", AES67::DEFAULT_PTIME_MS).asInt();
            } catch (const std::exception& e) {
                WarningHolder::InvalidConfigEntry("pipewire-aes67-instances.json", e.what());
                continue;
            }

            // Validate ptime
            if (!AES67::IsValidPtime(inst.ptime)) {
                inst.ptime = AES67::DEFAULT_PTIME_MS;
            }

            if (inst.channels > AES67::MAX_SUPPORTED_CHANNELS) {
                LogWarn(VB_MEDIAOUT,
                        "AES67Manager: instance '%s' asks for %d channels, but the "
                        "audio graph only carries %d -- the stream would not start "
                        "at all. Using %d.\n",
                        inst.name.c_str(), inst.channels,
                        AES67::MAX_SUPPORTED_CHANNELS, AES67::MAX_SUPPORTED_CHANNELS);
                inst.channels = AES67::MAX_SUPPORTED_CHANNELS;
            }

            // ...then against the channel count.  These are independent
            // dropdowns in the UI with no interlock, and most of their
            // combinations describe a packet that cannot be sent: 4ms of L24
            // is 2304 bytes at 4 channels and 4608 at 8, against a 1440-byte
            // limit.  Left alone the payloader quietly splits each one, so
            // the receiver gets several short packets per ptime instead of
            // the single one a=ptime promises.  Clamping is better than
            // failing -- the stream stays up and stays legal -- but it is a
            // config error, so say so at a level the user will see.
            int maxPtime = AES67::MaxPtimeForChannels(inst.channels);
            if (inst.ptime > maxPtime) {
                LogWarn(VB_MEDIAOUT,
                        "AES67Manager: instance '%s' asks for %dms ptime at %d channels, "
                        "which is %d bytes of L24 -- over the %d-byte packet limit. "
                        "Using %dms instead.\n",
                        inst.name.c_str(), inst.ptime, inst.channels,
                        AES67::L24PayloadBytes(inst.ptime, inst.channels),
                        AES67::MAX_RTP_PACKET_BYTES, maxPtime);
                inst.ptime = maxPtime;
            }

            if (!IsPipelineSafeHost(inst.multicastIP) || !IsPipelineSafeInterface(inst.interface)) {
                LogErr(VB_MEDIAOUT, "AES67Manager: instance '%s' has an invalid address or interface, skipping it\n",
                       inst.name.c_str());
                WarningHolder::AddWarningTimeout(300, AES67::WARNING_ID_PIPELINE, "AES67: stream '" + inst.name +
                                                              "' has an invalid address or interface and was not started");
                continue;
            }

            cfg.instances.push_back(inst);
        }
    }

    // These flags are not independent, and a partial set fails quietly in ways
    // that look like a different bug entirely.  A tester enabling only
    // splitClockDomains and sourceSilenceFloor reported a stream bursting a
    // whole PipeWire quantum at a time (23 packets back-to-back every 23.22ms)
    // -- the payload, sequence and timestamps were all perfect, so nothing
    // pointed at the config.  Say so at load rather than let the measurement
    // be blamed.
    if (cfg.sourceSilenceFloor && !cfg.driftResample) {
        LogWarn(VB_MEDIAOUT,
                "AES67Manager: sourceSilenceFloor is set but driftResample is not, "
                "so it does nothing -- the gap fill runs inside the drift probe. "
                "Set driftResample too.\n");
    }
    if (cfg.splitClockDomains && !cfg.ptpMediaClock) {
        LogWarn(VB_MEDIAOUT,
                "AES67Manager: splitClockDomains is set but ptpMediaClock is not. "
                "Without a PTP media clock there is nothing to split, so the whole "
                "block is skipped -- no PTP anchor and no lead servo. "
                "ptpMediaClock defaults on, so something has turned it off.\n");
    }
    if (cfg.splitClockDomains && !cfg.ptpEnabled) {
        LogWarn(VB_MEDIAOUT,
                "AES67Manager: splitClockDomains is set but PTP is disabled, so the "
                "media clock falls back to an undisciplined system clock and the RTP "
                "timestamps mean nothing to a receiver.\n");
    }
    if (cfg.splitClockDomains && !cfg.sinkPacing) {
        LogWarn(VB_MEDIAOUT,
                "AES67Manager: splitClockDomains is set but sinkPacing is not. "
                "The sink will transmit a whole quantum at once instead of pacing "
                "it, so receivers see bursts rather than one packet per ptime. "
                "Set sinkPacing too.\n");
    }
#ifdef FPP_HAVE_SAMPLERATE
    // The rate trim (pitch) and driftResample correct the same drift, and the
    // send pipeline can't be built with both.  driftResample is the one that
    // works (see AES67Config::adaptiveResample), so keep it.
    if (cfg.adaptiveResample && cfg.driftResample) {
        LogWarn(VB_MEDIAOUT,
                "AES67Manager: adaptiveResample and driftResample are both set; "
                "driftResample already corrects the rate, so adaptiveResample is ignored\n");
        cfg.adaptiveResample = false;
    }
#endif

    LogInfo(VB_MEDIAOUT, "AES67Manager: Loaded config with %d instances, PTP=%s interface=%s domain=%d role=%s\n",
            (int)cfg.instances.size(),
            cfg.ptpEnabled ? "enabled" : "disabled",
            cfg.ptpInterface.c_str(),
            cfg.ptpDomain,
            cfg.ptpRole.c_str());

    {
        std::lock_guard<std::mutex> lock(m_configMutex);
        m_config = std::move(cfg);
    }
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// ApplyConfig — called from PHP API and boot sequence
// ──────────────────────────────────────────────────────────────────────────────
// Retract the pipeline warnings for the kinds of stream that are no longer
// failing.  CreateSendPipeline()/CreateRecvPipeline() raise these, and nothing
// used to take them back: a warning with no timeout stays in the banner until
// fppd restarts, so a user who fixed the cause (usually routing a group to the
// sender) and re-applied successfully was still told the stream had failed.
// Called from every path that ends with no failing pipeline of that kind --
// including the ones that end with no pipelines at all.
static void ClearAES67PipelineWarnings(bool clearSend, bool clearRecv) {
    if (clearSend) {
        WarningHolder::RemoveWarning(AES67::WARNING_ID_PIPELINE, AES67::WARNING_SEND_FAILED);
    }
    if (clearRecv) {
        WarningHolder::RemoveWarning(AES67::WARNING_ID_PIPELINE, AES67::WARNING_RECV_FAILED);
    }
}

// Retract the "PTP could not start" warnings.  Mirrors
// ClearAES67PipelineWarnings() above, and exists for the same reason: these
// have no timeout either, so the only thing that ever takes one back is a call
// like this one.  Without it a user who installed linuxptp, freed the
// interface or fixed the config path was still told PTP could not start, for
// as long as fppd stayed up.
//
// Called once ptp4l is confirmed running, and again on the way down -- a
// daemon that is not running cannot be failing to start, and InitPTP() raises
// whichever of these still applies on the next attempt.
static void ClearAES67PtpStartWarnings() {
    WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_NOT_INSTALLED);
    WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_CONF_WRITE);
    WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_SPAWN_FAILED);
    WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_START_FAILED);
}

bool AES67Manager::ApplyConfig() {
    // Serialize against concurrent ApplyConfig()/Shutdown()/Cleanup() calls -
    // see m_applyMutex.  Without this, two callers can both get past the SAP
    // thread joins below and both reach the std::thread assignments at the
    // end, where assigning over a joinable thread calls std::terminate().
    std::lock_guard<std::mutex> applyLock(m_applyMutex);
    return ApplyConfigLocked();
}

bool AES67Manager::ApplyConfigLocked() {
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

    // Stop existing pipelines and SAP threads.  ptp4l is left for now: it is
    // only restarted below if the new config changes what it runs with.
    StopWorkerThreads();
    StopAllPipelines();
    // Re-resolved below against the new config: the PTP interface (and so the
    // PHC backing the media clock) may have changed.
    ReleaseMediaClock();

    if (!FileExists(m_configPath)) {
        LogInfo(VB_MEDIAOUT, "AES67Manager: No config file, nothing to apply\n");
        ShutdownPTP();
        ClearAES67PipelineWarnings(true, true);
        m_active.store(false);
        return true;
    }

    if (!LoadConfig()) {
        ShutdownPTP();
        return false;
    }

    // Count enabled instances
    int enabledCount = 0;
    for (const auto& inst : m_config.instances) {
        if (inst.enabled) enabledCount++;
    }

    if (enabledCount == 0) {
        LogInfo(VB_MEDIAOUT, "AES67Manager: No enabled instances\n");
        ShutdownPTP();
        ClearAES67PipelineWarnings(true, true);
        m_active.store(false);
        return true;
    }

    // Initialize PTP if enabled.  A rebuild -- one stream's error, a watchdog
    // pass, an Apply that changed only the streams -- keeps a running ptp4l
    // whose settings are unchanged: restarting it takes every receiver in the
    // domain off the clock, all of them when this box is the grandmaster.
    if (m_config.ptpEnabled) {
        PtpParams wanted{ m_config.ptpInterface, m_config.ptpDomain, m_config.ptpRole };
        if (m_ptpInitialized && IsPtp4lRunning() && wanted == m_ptpStartedWith) {
            LogInfo(VB_MEDIAOUT, "AES67Manager: PTP settings unchanged, keeping ptp4l (PID %d)\n",
                    (int)m_ptp4lPid);
            AnchorToPtpLock();
        } else {
            ShutdownPTP();
            if (!InitPTP()) {
                LogWarn(VB_MEDIAOUT, "AES67Manager: PTP init failed, continuing without PTP clock\n");
            }
        }
    } else {
        ShutdownPTP();
    }

    // Create pipelines for each enabled instance
    bool anySend = false;
    bool anyRecv = false;
    bool anySAP = false;
    bool sendFailed = false;
    bool recvFailed = false;
    int failedStarts = 0;
    // Senders held idle because nothing feeds them -- published to
    // m_deferredSenders below, once the whole pass has run.
    std::map<int, std::string> deferred;

    for (const auto& inst : m_config.instances) {
        // Starting a stream can block for many seconds; Shutdown() takes down
        // those already running.
        if (IsStopping()) {
            return false;
        }
        if (!inst.enabled) continue;

        bool wantSend = (inst.mode == "send" || inst.mode == "both");
        bool wantRecv = (inst.mode == "receive" || inst.mode == "both");

        if (wantSend) {
            // Nothing feeds this sender, so starting it would cost 30 seconds
            // of blocked apply and end in FAILURE.  Hold it instead -- see
            // AES67Config::requireGroupSource.
            const std::string nodeName = SafeNodeName(inst.name) + "_send";
            if (m_config.requireGroupSource && !PipeWireGraphFeedsNode(nodeName)) {
                LogInfo(VB_MEDIAOUT,
                        "AES67 send [%d] '%s': nothing in the audio graph feeds %s, "
                        "holding the stream idle. Add it to an Audio Output Group "
                        "and apply that config to start it.\n",
                        inst.id, inst.name.c_str(), nodeName.c_str());
                deferred[inst.id] =
                    "Waiting for audio — not a member of any enabled Audio Output Group";
            } else if (CreateSendPipeline(inst)) {
                anySend = true;
            } else {
                sendFailed = true;
                failedStarts++;
            }
        }

        if (wantRecv) {
            if (CreateRecvPipeline(inst)) {
                anyRecv = true;
            } else {
                recvFailed = true;
                failedStarts++;
            }
        }

        if (inst.sapEnabled) {
            anySAP = true;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_pipelineMutex);
        m_deferredSenders = std::move(deferred);
        m_failedStarts = failedStarts;
    }

    // Every enabled pipeline of that kind started, so whatever raised the
    // warning last time has been dealt with.  Note this runs after the create
    // calls that raise it, so a still-failing kind keeps its warning.  A held
    // sender does not count as a failure -- nothing was attempted, and there
    // is nothing wrong with the stream itself.
    ClearAES67PipelineWarnings(!sendFailed, !recvFailed);

    // Start the drift control loop if anything is sending on the PTP clock
    if (anySend && m_config.ptpMediaClock && m_config.adaptiveResample) {
        m_driftRunning.store(true);
        m_driftThread = std::thread(&AES67Manager::DriftControlLoop, this);
    }

    // Start SAP announcer if any send instances have SAP enabled
    if (anySAP && anySend) {
        m_sapAnnounceRunning.store(true);
        m_sapAnnounceThread = std::thread(&AES67Manager::SAPAnnounceLoop, this);
        LogInfo(VB_MEDIAOUT, "AES67Manager: SAP announcer started\n");
    }

    // Start SAP receiver if any receive instances or SAP enabled
    if (anySAP) {
        m_sapRecvRunning.store(true);
        m_sapRecvThread = std::thread(&AES67Manager::SAPReceiveLoop, this);
        LogInfo(VB_MEDIAOUT, "AES67Manager: SAP receiver started\n");
    }

    // The pipelines are anchored now, so this is where the step detector's
    // reference belongs -- taking it here rather than at its first check means
    // a clock that steps in the next 30 seconds is caught on that check
    // instead of the one after it.
    ResetPtpStepReference();

    m_watchdogRunning.store(true);
    m_watchdogThread = std::thread(&AES67Manager::WatchdogLoop, this);

    m_active.store(true);
    LogInfo(VB_MEDIAOUT, "AES67Manager: Applied config — %d send, %d receive pipelines\n",
            (int)m_sendPipelines.size(), (int)m_recvPipelines.size());
    return true;
}

// Stops and joins the drift, SAP and watchdog threads.  Caller holds
// m_applyMutex.  Never call it from one of those threads.
void AES67Manager::StopWorkerThreads() {
    m_sapAnnounceRunning.store(false);
    m_sapRecvRunning.store(false);
    m_driftRunning.store(false);
    m_watchdogRunning.store(false);
    if (m_driftThread.joinable()) {
        m_driftThread.join();
    }
    if (m_sapAnnounceThread.joinable()) {
        m_sapAnnounceThread.join();
    }
    if (m_sapRecvThread.joinable()) {
        m_sapRecvThread.join();
    }
    if (m_watchdogThread.joinable()) {
        m_watchdogThread.join();
    }
}

// Pipeline recovery, ptp4l supervision, the PTP step detector and the
// no-lock warning review, every SAP_ANNOUNCE_INTERVAL_S.  This used to run
// inside the SAP announcer, which only exists when something sends with SAP
// on: a receive-only box, or one with SAP turned off, got none of it -- a
// dead pipeline or ptp4l stayed dead and the no-lock warning never cleared.
void AES67Manager::WatchdogLoop() {
    while (m_watchdogRunning.load()) {
        for (int i = 0; i < AES67::SAP_ANNOUNCE_INTERVAL_S && m_watchdogRunning.load(); i++) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (!m_watchdogRunning.load()) {
            break;
        }
        // Evaluate both before deciding: PollPipelinesWatchdog() also drains
        // each pipeline's bus, so short-circuiting past it would leave errors
        // unread until the next pass.
        const bool ptpStepped = CheckPtpWatchdog();
        if (PollPipelinesWatchdog() || ptpStepped) {
            // ApplyConfig() joins this thread, so the rebuild runs on its own
            // thread once this one has stopped.
            LogWarn(VB_MEDIAOUT, "AES67 watchdog: rebuild needed, scheduling ApplyConfig\n");
            m_watchdogRunning.store(false);
            ScheduleRebuild();
            break;
        }
    }
}

void AES67Manager::ScheduleRebuild() {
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
        // Brief delay to let the SAP announce thread finish exiting and
        // become joinable.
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

void AES67Manager::Cleanup() {
    LogInfo(VB_MEDIAOUT, "AES67Manager: Cleanup\n");

    std::lock_guard<std::mutex> applyLock(m_applyMutex);
    // A watchdog rebuild already scheduled must not bring back what this
    // tears down.
    m_applyGeneration++;

    StopWorkerThreads();
    StopAllPipelines();
    ShutdownPTP();
    ReleaseMediaClock();

    // Nothing is running any more, so a "failed to start" warning describes a
    // stream that no longer exists.
    ClearAES67PipelineWarnings(true, true);

    m_active.store(false);
}

// ──────────────────────────────────────────────────────────────────────────────
// PTP clock management — uses ptp4l (linuxptp) as an IEEE 1588 PTP daemon
//
// GStreamer's gst-ptp-helper is a PTP *client only* — it listens for PTP
// Announce/Sync messages but never originates them.  For AES67, FPP must
// participate in PTP as either grandmaster or follower (via BMCA).
//
// We launch ptp4l as a managed subprocess with an AES67-appropriate config:
//   - Configurable domain (default 0), two-step, announce every 2s, 8 syncs/sec
//   - Hardware timestamping when available (/dev/ptp0)
//   - BMCA priority driven by the "ptpRole" setting -- see AES67Config
//   - DSCP EF (46) on PTP event/general messages -- see AES67::PTP_DSCP
//
// phc2sys is deliberately not launched -- see the note in InitPTP().  The
// pipeline reads PTP time directly rather than via the system clock.
// ──────────────────────────────────────────────────────────────────────────────

// Absolute path so we do not depend on whatever PATH systemd handed fppd --
// the ptp4l presence check below is absolute for the same reason.
static const char* PMC_BINARY = "/usr/sbin/pmc";
static const char* PTP4L_BINARY = "/usr/sbin/ptp4l";

// Does this ptp4l understand the given config key?
//
// linuxptp 4.0 renamed slaveOnly to clientOnly (and masterOnly to serverOnly)
// and kept the old spellings as deprecated aliases, which 4.2 announces on
// every start: "option slaveOnly is deprecated, please use clientOnly
// instead".  Neither spelling is safe to hard-code.  An unknown key is a hard
// config-parse failure -- ptp4l exits before it does anything at all -- so
// writing clientOnly takes PTP down entirely on a pre-4.0 install, while
// writing slaveOnly is fine today but relies on an alias that has already
// been announced as going away.
//
// Asking is better than either.  ptp4l parses its config file before it looks
// at anything else, so a config carrying nothing but the key under test, run
// with no -i, answers the question without starting PTP, touching the network
// or opening a clock.  Measured on linuxptp 4.2:
//
//   clientOnly       -> "no interface specified"                       (255)
//   notARealOption   -> "unknown option notARealOption at line 2 ..."  (254)
//
// The exit codes differ too, but the message is the part that is actually
// documented behaviour, so that is what this reads.  Anything unexpected --
// no output at all, ptp4l missing, popen failing -- is treated as "not
// supported", which falls back to the spelling that works on every release
// shipped so far rather than the one that only works on new ones.
static bool Ptp4lSupportsOption(const std::string& option) {
    struct PipeCloser {
        void operator()(FILE* f) const { if (f) pclose(f); }
    };
    const std::string probePath = "/tmp/fpp-ptp4l-probe.conf";
    {
        std::ofstream probe(probePath);
        if (!probe.is_open()) {
            return false;
        }
        probe << "[global]\n" << option << "\t\t1\n";
    }
    std::string cmd = std::string(PTP4L_BINARY) + " -f " + probePath + " 2>&1";
    std::string output;
    {
        std::unique_ptr<FILE, PipeCloser> pipe(popen(cmd.c_str(), "r"));
        if (pipe) {
            char buffer[256];
            while (fgets(buffer, sizeof(buffer), pipe.get()) != nullptr) {
                output += buffer;
            }
        }
    }
    unlink(probePath.c_str());

    if (output.empty()) {
        return false;
    }
    return output.find("unknown option") == std::string::npos;
}

// The spelling of the follower-role key this ptp4l accepts.  Probed once: the
// binary does not change under a running fppd, and InitPTP() writes the config
// up to three times per start.
static const char* Ptp4lClientOnlyKey() {
    static const char* key =
        Ptp4lSupportsOption("clientOnly") ? "clientOnly" : "slaveOnly";
    return key;
}

// Whether this ptp4l takes ptp_minor_version (linuxptp 4.0 and later).
//
// Those releases send PTP v2.1 (minorVersionPTP = 1) by default, and some
// MACs only hardware-timestamp a received event message whose version byte is
// exactly v2.0.  The Pi 5's Ethernet is one: between two Pi 5s, both on
// linuxptp 4.2 with hardware timestamping, the follower logs "received SYNC
// without timestamp" and the leader "received DELAY_REQ without timestamp"
// for as long as they run, and the follower sits in UNCALIBRATED.  Both
// speaking v2.0 locks within seconds.  A Pi 5 following other gear never
// shows it, because AES67 equipment is IEEE 1588-2008 and sends v2.0.
//
// v2.0 is also what AES67 itself specifies, and a v2.1 node accepts it, so
// FPP sends v2.0 everywhere.  Older linuxptp sends v2.0 already and rejects
// the key (see Ptp4lSupportsOption()), so it is written only where it exists.
static bool Ptp4lHasMinorVersionOption() {
    static const bool has = Ptp4lSupportsOption("ptp_minor_version");
    return has;
}

bool AES67Manager::WritePtpConf(const std::string& path, bool hwTimestamping, bool includeDscp) {
    std::ofstream conf(path);
    if (!conf.is_open()) {
        LogErr(VB_MEDIAOUT, "AES67Manager: Cannot write PTP config to %s\n", path.c_str());
        WarningHolder::AddWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_CONF_WRITE);
        return false;
    }

    // BMCA behaviour.  "auto" deliberately runs at a worse priority1 than the
    // 128 that professional gear ships with: a tie on priority is broken by
    // clock identity (lowest MAC wins), which is how an FPP box ends up
    // grandmastering a Q-SYS or Yamaha domain it should have been following.
    int priority1 = AES67::PTP_PRIORITY_AUTO;
    bool slaveOnly = false;
    if (m_config.ptpRole == "master") {
        priority1 = AES67::PTP_PRIORITY_PREFER_MASTER;
    } else if (m_config.ptpRole == "follower") {
        slaveOnly = true;
    }

    // AES67 media profile: announce every 2s, sync 8/sec, delay req 1/sec.
    conf << "[global]\n"
         << "domainNumber\t\t" << m_config.ptpDomain << "\n"
         << "twoStepFlag\t\t1\n"
         << Ptp4lClientOnlyKey() << "\t\t" << (slaveOnly ? 1 : 0) << "\n"
         << "priority1\t\t" << priority1 << "\n"
         << "priority2\t\t128\n"
         << "clockClass\t\t248\n"
         << "clockAccuracy\t\t0xFE\n"
         << "offsetScaledLogVariance\t0xFFFF\n"
         << "logAnnounceInterval\t1\n"     // 1 announce/2s — matches announceReceiptTimeout cadence
         << "logSyncInterval\t\t-3\n"      // 8/sec (AES67 recommends -3)
         << "logMinDelayReqInterval\t0\n"
         << "announceReceiptTimeout\t3\n"
         << "syncReceiptTimeout\t0\n"
         // Step rather than slew a large offset.  linuxptp defaults
         // step_threshold to 0, meaning it only ever steps on the very first
         // correction (first_step_threshold, 20us) and slews everything after.
         // Initial lock is therefore fine -- a follower does converge on real
         // hardware -- but a grandmaster changeover or a GM time jump after
         // that leaves a large offset to be slewed out at the servo's frequency
         // limit, which takes hours for anything past a second.  The published
         // AES67 profile sets this for the same reason ("converge faster when
         // time jumps").  Harmless as grandmaster, where there is nothing to
         // step towards.
         << "step_threshold\t\t1\n"
         << "transportSpecific\t0x0\n"
         << "network_transport\tUDPv4\n"
         << "delay_mechanism\t\tE2E\n"
         << "time_stamping\t\t" << (hwTimestamping ? "hardware" : "software") << "\n";

    if (Ptp4lHasMinorVersionOption()) {
        conf << "ptp_minor_version\t0\n";
    }

    // Without a PHC, ptp4l's clock is CLOCK_REALTIME, and as a follower it
    // steps the system clock to the grandmaster's time.  That is chrony's
    // clock, and the grandmaster's time is often not wall time: a Q-SYS Core
    // distributes an arbitrary epoch near 0, so a K32-Max on a USB NIC went
    // to January 1970 every few minutes and back each time chrony stepped it
    // forward.  phc2sys was dropped for the same reason (see InitPTP()).
    // free_running keeps ptp4l in the domain -- it still answers, still
    // elects, still grandmasters when alone -- but it never adjusts the
    // clock, so a follower's streams are timed from NTP rather than locked
    // to the grandmaster.  RaisePtpFreeRunningWarning() says so.
    if (!hwTimestamping) {
        conf << "free_running\t\t1\n";
    }

    if (includeDscp) {
        conf << "dscp_event\t\t" << AES67::PTP_DSCP << "\n"   // EF (46) -- Sync/Delay_Req
             << "dscp_general\t\t" << AES67::PTP_DSCP << "\n"; // EF (46) -- Announce/Follow_Up/etc.
    }
    conf << "# AES67 uses L2 multicast on 224.0.1.129/224.0.0.107\n";
    conf.close();
    return true;
}

// A pidfd for our own child, or -1 with errno set (ESRCH: already gone;
// ENOSYS: kernel or platform without pidfds, where callers fall back to
// the PID).
static int OpenPidfd(pid_t pid) {
#if defined(__linux__) && defined(SYS_pidfd_open)
    return (int)syscall(SYS_pidfd_open, pid, 0);  // close-on-exec by default
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

// Whether the child is alive.  A pidfd becomes readable when its process
// exits.  Without one, the PID has to belong to a process with the
// expected name: a dead child's PID may already be someone else's.
static bool ChildAlive(pid_t pid, int pidfd, const char* name) {
#if defined(__linux__)
    if (pidfd >= 0) {
        struct pollfd pfd = { pidfd, POLLIN, 0 };
        return poll(&pfd, 1, 0) == 0;
    }
#endif
    if (pid <= 0 || kill(pid, 0) != 0) {
        return false;
    }
    std::ifstream f("/proc/" + std::to_string((int)pid) + "/comm");
    if (!f.is_open()) {
        return true;  // no procfs (macOS): the signal probe is all there is
    }
    std::string comm;
    std::getline(f, comm);
    return comm == name;
}

static void SignalChild(pid_t pid, int pidfd, int sig, const char* name) {
#if defined(__linux__) && defined(SYS_pidfd_send_signal)
    if (pidfd >= 0) {
        syscall(SYS_pidfd_send_signal, pidfd, sig, nullptr, 0);
        return;
    }
#endif
    if (ChildAlive(pid, -1, name)) {
        kill(pid, sig);
    }
}

void AES67Manager::ForgetPtp4l() {
    std::lock_guard<std::mutex> lock(m_ptp4lProcMutex);
    if (m_ptp4lPidfd >= 0) {
        close(m_ptp4lPidfd);
        m_ptp4lPidfd = -1;
    }
    m_ptp4lPid = -1;
}

bool AES67Manager::StartPtp4l(bool hwTimestamping, bool includeDscp) {
    if (!WritePtpConf(m_ptpConfPath, hwTimestamping, includeDscp)) {
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        LogErr(VB_MEDIAOUT, "AES67Manager: fork() failed for ptp4l: %s\n", FPPstrerror(errno));
        WarningHolder::AddWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_SPAWN_FAILED);
        return false;
    }
    if (pid == 0) {
        // Child process — exec ptp4l (-m: log to stderr)
        execlp("ptp4l", "ptp4l",
               "-i", m_config.ptpInterface.c_str(),
               "-f", m_ptpConfPath.c_str(),
               "-m",
               nullptr);
        // If exec fails
        _exit(127);
    }
    int pidfd = OpenPidfd(pid);
    bool gone = pidfd < 0 && errno == ESRCH;
    {
        std::lock_guard<std::mutex> lock(m_ptp4lProcMutex);
        m_ptp4lPid = pid;
        m_ptp4lPidfd = pidfd;
    }
    if (gone) {
        // Exited and was reaped before we could even look.
        ForgetPtp4l();
        return false;
    }

    // Give ptp4l a moment to start, then check it did not exit immediately
    // (bad config key, no hardware timestamping, interface down, ...).
    usleep(500000);  // 500ms
    if (!IsPtp4lRunning()) {
        ForgetPtp4l();
        return false;
    }

    m_ptpHwTimestamping.store(hwTimestamping);
    LogInfo(VB_MEDIAOUT, "AES67Manager: ptp4l started (PID %d) on %s — %s timestamping%s, domain %d, role %s\n",
            (int)m_ptp4lPid, m_config.ptpInterface.c_str(),
            hwTimestamping ? "hardware" : "software",
            includeDscp ? "" : ", DSCP disabled",
            m_config.ptpDomain, m_config.ptpRole.c_str());
    return true;
}

bool AES67Manager::InitPTP() {
    if (m_ptpInitialized) {
        return true;
    }

    // Check if ptp4l binary exists
    if (!FileExists(PTP4L_BINARY)) {
        LogErr(VB_MEDIAOUT, "AES67Manager: ptp4l not found — install linuxptp package\n");
        WarningHolder::AddWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_NOT_INSTALLED);
        return false;
    }

    m_ptpConfPath = "/tmp/fpp-ptp4l.conf";

    LogInfo(VB_MEDIAOUT, "AES67Manager: Starting ptp4l on %s (AES67 profile, domain %d, role %s)\n",
            m_config.ptpInterface.c_str(), m_config.ptpDomain, m_config.ptpRole.c_str());

    // Start attempts, most capable first.  The last one drops the DSCP keys:
    // they are only understood by linuxptp >= 2.0, and an unknown key is a
    // hard config-parse failure, which would otherwise take PTP down entirely
    // on an older install rather than just losing the QoS marking.
    if (!StartPtp4l(true, true)) {
        LogErr(VB_MEDIAOUT, "AES67Manager: ptp4l exited immediately — "
               "check hardware timestamping support on %s\n",
               m_config.ptpInterface.c_str());
        LogInfo(VB_MEDIAOUT, "AES67Manager: Retrying ptp4l with software timestamping\n");

        if (!StartPtp4l(false, true)) {
            LogInfo(VB_MEDIAOUT, "AES67Manager: Retrying ptp4l without DSCP marking "
                    "(linuxptp may predate dscp_event/dscp_general)\n");

            if (!StartPtp4l(false, false)) {
                LogErr(VB_MEDIAOUT, "AES67Manager: ptp4l failed to start\n");
                WarningHolder::AddWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_START_FAILED);
                ForgetPtp4l();
                return false;
            }
        }
    }

    // ptp4l is up, so none of the four "PTP could not start" warnings describes
    // anything current any more -- including one raised by an earlier attempt
    // on this same call, since the cascade above retries with weaker options.
    ClearAES67PtpStartWarnings();

    // phc2sys is deliberately NOT started.
    //
    // Its only job was to copy PTP time onto the system clock, and nothing
    // needs that any more: the media clock reads the PTP time source directly
    // (the PHC with hardware timestamping, CLOCK_REALTIME with software), so
    // the pipeline no longer depends on the system clock tracking PTP.
    //
    // Running it is actively harmful against real grandmasters.  PTP's
    // timescale is whatever the grandmaster distributes, and Dante/Brooklyn
    // devices commonly distribute an arbitrary epoch rather than wall time --
    // one measured at ~4411 seconds, i.e. time since the device booted.
    // "phc2sys -a -r" faithfully slaved CLOCK_REALTIME to that and dragged the
    // Pi's clock back to 1970 (reported on issue #2848), taking the scheduler,
    // logs and anything else on wall time with it.
    //
    // A box that wants PTP-disciplined system time should run phc2sys from
    // systemd with an offset appropriate to its grandmaster; that is a
    // deliberate site decision, not something an audio stream should impose.

    // Passive reader for the grandmaster's IP address -- see
    // PtpAnnounceListenLoop().  Started only once ptp4l is up, so it lives
    // exactly as long as the domain membership it is reporting on.
    if (!m_ptpAnnounceThread.joinable()) {
        m_ptpAnnounceRunning.store(true);
        m_ptpAnnounceThread = std::thread(&AES67Manager::PtpAnnounceListenLoop, this);
    }

    AnchorToPtpLock();
    m_ptpStartedWith = PtpParams{ m_config.ptpInterface, m_config.ptpDomain, m_config.ptpRole };

    m_ptpInitialized = true;
    LogInfo(VB_MEDIAOUT, "AES67Manager: PTP initialized — ptp4l PID %d on %s\n",
            (int)m_ptp4lPid, m_config.ptpInterface.c_str());
    return true;
}

void AES67Manager::AnchorToPtpLock() {
    // Do not let anything anchor to the clock until it has stopped moving.
    //
    // ptp4l being alive is not the same as the clock being right: as a
    // follower the PHC free-runs until BMCA picks a grandmaster and the first
    // measurement steps it, which on #2848 was 6.81 hours later than the value
    // four streams had already anchored to.  See AES67::PTP_LOCK_OFFSET_NS.
    //
    // Timing out is not fatal -- the streams start anyway, because a box with
    // no grandmaster on the domain yet should still come up and play -- but it
    // does mean the anchors are provisional, so say so, and leave the step
    // detector in CheckPtpWatchdog() to rebuild them when the clock does lock.
    bool locked = false;
    if (m_config.ptpLockWaitMs > 0) {
        locked = WaitForPtpLock(m_config.ptpLockWaitMs);
        if (IsStopping()) {
            return;
        }
        if (!locked) {
            LogWarn(VB_MEDIAOUT,
                    "AES67Manager: PTP did not settle within %dms (state %s) — "
                    "starting anyway; the RTP timelines will be re-anchored if "
                    "the clock steps once it locks\n",
                    m_config.ptpLockWaitMs, GetPtp4lState().c_str());
            RaisePtpNoLockWarning();
        } else {
            ClearPtpNoLockWarning();
        }
    } else {
        LogInfo(VB_MEDIAOUT,
                "AES67Manager: ptpLockWaitMs is 0 — not waiting for PTP to "
                "lock before anchoring the RTP timelines\n");
    }
    // With ptpMediaClock off nothing is anchored to PTP at all, so there is
    // no anchor for a late lock to invalidate and the question does not apply.
    m_ptpLockedAtStart.store(locked || !m_config.ptpMediaClock);

    ReviewPtpFreeRunningWarning();
}

// SIGTERM then SIGKILL, polling until the process is really gone.
//
// fppd installs SIGCHLD with SA_NOCLDWAIT (see fppd.cpp), so children are
// reaped by init and waitpid() here fails with ECHILD immediately -- it never
// actually waited.  That let ApplyConfig() launch a replacement ptp4l while
// the old one still held /var/run/ptp4l and the PTP ports, leaving two
// daemons briefly running BMCA against each other on one interface.
//
// Signals go through the pidfd where there is one: under SA_NOCLDWAIT a
// child that already died has given up its PID, and kill(pid) -- SIGKILL
// included -- would land on whatever process took it.
static void StopChildProcess(pid_t& pid, int& pidfd, const char* name) {
    auto forget = [&]() {
        if (pidfd >= 0) {
            close(pidfd);
            pidfd = -1;
        }
        pid = -1;
    };
    if (pid <= 0) {
        forget();
        return;
    }
    if (!ChildAlive(pid, pidfd, name)) {
        LogInfo(VB_MEDIAOUT, "AES67Manager: %s (PID %d) had already exited\n", name, (int)pid);
        forget();
        return;
    }
    LogInfo(VB_MEDIAOUT, "AES67Manager: Stopping %s (PID %d)\n", name, (int)pid);
    SignalChild(pid, pidfd, SIGTERM, name);

    // Up to ~3s for a clean exit, then insist.
    for (int i = 0; i < 60; i++) {
        // Harmless no-op under SA_NOCLDWAIT; reaps the child if a future
        // change turns that off.
        int status = 0;
        waitpid(pid, &status, WNOHANG);
        if (!ChildAlive(pid, pidfd, name)) {
            forget();
            return;
        }
        usleep(50000);
    }

    LogWarn(VB_MEDIAOUT, "AES67Manager: %s (PID %d) did not exit, sending SIGKILL\n",
            name, (int)pid);
    SignalChild(pid, pidfd, SIGKILL, name);
    for (int i = 0; i < 20; i++) {
        int status = 0;
        waitpid(pid, &status, WNOHANG);
        if (!ChildAlive(pid, pidfd, name)) {
            break;
        }
        usleep(50000);
    }
    forget();
}

void AES67Manager::ShutdownPTP() {
    m_ptpAnnounceRunning.store(false);
    if (m_ptpAnnounceThread.joinable()) {
        m_ptpAnnounceThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_ptpAnnounceMutex);
        m_ptpAnnounceSources.clear();
    }

    StopChildProcess(m_phc2sysPid, m_phc2sysPidfd, "phc2sys");
    {
        // out of the members first, so a reader never polls the pidfd as it
        // is closed; the wait for the child is made without the lock
        pid_t pid;
        int pidfd;
        {
            std::lock_guard<std::mutex> lock(m_ptp4lProcMutex);
            pid = m_ptp4lPid;
            pidfd = m_ptp4lPidfd;
            m_ptp4lPid = -1;
            m_ptp4lPidfd = -1;
        }
        StopChildProcess(pid, pidfd, "ptp4l");
    }
    m_ptpHwTimestamping.store(false);

    if (!m_ptpConfPath.empty()) {
        unlink(m_ptpConfPath.c_str());
        m_ptpConfPath.clear();
    }
    m_ptpInitialized = false;
    m_ptpLockedAtStart.store(false);

    // Nothing is anchored to PTP any more, so a banner saying the anchors are
    // provisional describes streams that no longer exist.  InitPTP() raises it
    // again if the next start still cannot reach a lock -- and likewise for the
    // start failures, which cannot be true of a daemon we have just stopped.
    ClearPtpNoLockWarning();
    ClearAES67PtpStartWarnings();
    WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_FREE_RUNNING);

    {
        std::lock_guard<std::mutex> lock(m_ptpStepMutex);
        m_ptpMonotonicDeltaValid = false;
    }

    std::lock_guard<std::mutex> lock(m_ptpCacheMutex);
    m_ptpCache = PtpQueryCache();
}

bool AES67Manager::IsPtp4lRunning() const {
    // SA_NOCLDWAIT means a dead ptp4l leaves no zombie holding its slot, so
    // the PID can be recycled by an unrelated process; see ChildAlive().
    std::lock_guard<std::mutex> lock(m_ptp4lProcMutex);
    return m_ptp4lPid > 0 && ChildAlive(m_ptp4lPid, m_ptp4lPidfd, "ptp4l");
}

// Runs a `pmc` management query against ptp4l's UDS socket and returns the
// raw text output, or an empty string if ptp4l isn't running / pmc fails.
static std::string RunPmcQuery(const std::string& tlv, int domain) {
    struct PipeCloser {
        void operator()(FILE* f) const {
            // pclose() returns -1 under fppd's SA_NOCLDWAIT (init already
            // reaped the child); the output has been read by then, so the
            // status is of no use to us either way.
            if (f) pclose(f);
        }
    };
    // ptp4l silently drops a management message whose domainNumber does not
    // match its own -- even over the UDS socket -- so -d is not optional once
    // the domain is configurable.
    std::string cmd = std::string(PMC_BINARY) + " -u -b 0 -d " +
                      std::to_string(domain) + " '" + tlv + "' 2>/dev/null";
    std::unique_ptr<FILE, PipeCloser> pipe(popen(cmd.c_str(), "r"));
    if (!pipe) {
        return "";
    }
    std::string output;
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe.get()) != nullptr) {
        output += buffer;
    }
    return output;
}

// Reformats a pmc clockIdentity like "aabbcc.fffe.ddeeff" into the dashed
// EUI-64 form used elsewhere in this file ("AA-BB-CC-FF-FE-DD-EE-FF").
static std::string FormatPmcClockId(const std::string& raw) {
    std::string hex;
    for (char c : raw) {
        if (c != '.') hex += c;
    }
    if (hex.length() != 16) {
        return raw;
    }
    std::string dashed;
    for (size_t i = 0; i < hex.length(); i += 2) {
        if (i) dashed += '-';
        dashed += (char)toupper((unsigned char)hex[i]);
        dashed += (char)toupper((unsigned char)hex[i + 1]);
    }
    return dashed;
}

// True if a ptp4l portState string means "this node is the domain master".
// PRE_MASTER is deliberately excluded -- it is a transitional state on the
// way to MASTER, not a settled BMCA outcome.
static bool IsGrandmasterPortState(const std::string& portState) {
    return portState == "MASTER" || portState == "GRAND_MASTER";
}

// Runs both management queries at most once per PTP_QUERY_CACHE_MS and keeps
// the parsed results.  /aes67/status is HTTP-facing and the SAP thread polls
// once a second while BMCA settles; without this each of those forks a pmc.
void AES67Manager::RefreshPtpCache(bool force) {
    std::lock_guard<std::mutex> lock(m_ptpCacheMutex);

    auto now = std::chrono::steady_clock::now();
    if (!force && m_ptpCache.valid) {
        auto age = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_ptpCache.when);
        if (age.count() < AES67::PTP_QUERY_CACHE_MS) {
            return;
        }
    }

    PtpQueryCache fresh;
    fresh.when = now;

    if (!IsPtp4lRunning()) {
        fresh.valid = true;
        fresh.portState = "not running";
        m_ptpCache = fresh;
        return;
    }

    // Grandmaster / offset
    int domain = GetPtpDomain();
    std::string output = RunPmcQuery("GET TIME_STATUS_NP", domain);
    std::istringstream iss(output);
    std::string line;
    while (std::getline(iss, line)) {
        std::istringstream ls(line);
        std::string key;
        ls >> key;
        if (key == "gmPresent") {
            std::string val;
            ls >> val;
            fresh.gmPresent = (val == "true");
            fresh.gmPresentValid = (val == "true" || val == "false");
            // Only ever raise validity here.  gmIdentity sets it too, and a
            // malformed gmPresent must not retract what another field has
            // already established -- pmc happens to print gmPresent first
            // today, which is the only reason a plain assignment has not
            // bitten anyone.
            if (fresh.gmPresentValid) {
                fresh.valid = true;
            }
        } else if (key == "gmIdentity") {
            std::string val;
            ls >> val;
            if (!val.empty()) {
                fresh.gmIdentity = FormatPmcClockId(val);
                fresh.valid = true;
            }
        } else if (key == "master_offset") {
            std::string val;
            ls >> val;
            try {
                size_t consumed = 0;
                fresh.offsetNs = std::stoll(val, &consumed);
                fresh.offsetValid = (consumed == val.size());
            } catch (...) {
                fresh.offsetValid = false;
            }
        }
    }

    // Port state
    std::string portOutput = RunPmcQuery("GET PORT_DATA_SET", domain);
    std::istringstream pss(portOutput);
    while (std::getline(pss, line)) {
        std::istringstream ls(line);
        std::string key;
        ls >> key;
        if (key == "portState") {
            std::string val;
            ls >> val;
            if (!val.empty()) {
                fresh.portState = val;
                break;
            }
        }
    }
    if (fresh.portState.empty()) {
        fresh.portState = "running (state unknown)";
    }

    m_ptpCache = fresh;
}

std::string AES67Manager::GetPtp4lState() {
    RefreshPtpCache();
    std::lock_guard<std::mutex> lock(m_ptpCacheMutex);
    return m_ptpCache.portState;
}

// Is the PTP clock one that will not step under the RTP anchors?  See
// AES67::PTP_LOCK_OFFSET_NS for what went wrong without asking this and why
// the offset -- not the port state -- is the signal.
//
// Two callers: WaitForPtpLock() spins on it before the anchors are built, and
// ReviewPtpNoLockWarning() asks it again afterwards, so that a clock which
// settles late is noticed rather than left described by a warning nobody
// retracts.  One definition, so the two cannot disagree about what "settled"
// means.
//
// Three outcomes count as settled:
//
//   MASTER / GRAND_MASTER -- we won the BMCA, so the PHC *is* the domain's
//       time and there is nothing for ptp4l to step it towards.  Returns as
//       soon as the election is decided rather than burning the whole cap,
//       which matters because declaring yourself master takes announceReceipt-
//       Timeout x the announce interval (3 x 2s here) of listening first.
//
//   SLAVE with a small offset from master -- ptp4l has measured against the
//       grandmaster and the correction it needed has already been applied.
//       Both halves have to be evidence rather than a default: a gmPresent
//       that actually read "true" and a master_offset that actually parsed.
//       A missing or malformed management field leaves the offset at zero,
//       which is indistinguishable from a perfect lock -- and zero is exactly
//       what #2848 settled on before the clock stepped 6.81 hours.
//
//   LISTENING with no grandmaster on the domain, once the cap has run out --
//       there is nothing to be stepped towards, so the free-running PHC is as
//       settled as it is going to get.  "No grandmaster" means gmPresent was
//       read and said false; a management query that failed outright says
//       nothing about the domain and is not an answer.  This one is only
//       tested at the deadline: during the wait "no announce seen" and "no
//       announce yet" look identical, and returning on it early would defeat
//       the whole point on a follower whose grandmaster had not spoken yet.
//       It matters because a box that is about to become grandmaster spends
//       announceReceiptTimeout x the announce interval -- 3 x 2s here --
//       listening first, so a solo FPP would otherwise time out and cry wolf
//       on every single boot.  Measured on a Pi 5 with nothing else on the
//       domain: LISTENING throughout, gmPresent false throughout, and
//       "assuming the grand master role" at t=7.46s -- well past the cap.
//       UNCALIBRATED or a wide SLAVE offset at the deadline is the opposite
//       case: a grandmaster is there and we have not caught up with it yet,
//       which is exactly when the caller should worry.
//
// Everything else is not settled, and the caller decides what to do about it.
// The third outcome is returned as its own value rather than folded into
// "settled" precisely because of the deadline caveat above: only a caller that
// knows it has waited long enough may accept it.
AES67Manager::PtpSettleState AES67Manager::PtpSettledNow(std::string* portStateOut,
                                                         int64_t* offsetNsOut) {
    // force: the whole point is the live answer, and the cache is a second
    // deep -- four polls of the same stale reading would just burn the cap.
    RefreshPtpCache(true);
    std::string portState;
    int64_t offsetNs = 0;
    bool gmPresent = false;
    bool gmPresentValid = false;
    bool offsetValid = false;
    {
        std::lock_guard<std::mutex> lock(m_ptpCacheMutex);
        portState = m_ptpCache.portState;
        offsetNs = m_ptpCache.offsetNs;
        gmPresent = m_ptpCache.gmPresent;
        gmPresentValid = m_ptpCache.gmPresentValid;
        offsetValid = m_ptpCache.offsetValid;
    }
    if (portStateOut) {
        *portStateOut = portState;
    }
    if (offsetNsOut) {
        *offsetNsOut = offsetNs;
    }

    if (IsGrandmasterPortState(portState)) {
        return PtpSettleState::Grandmaster;
    }
    // free_running: whatever ptp4l measures, it never applies, so there is
    // nothing to wait for and nothing that will step the clock later.
    if (PtpFreeRunning()) {
        return PtpSettleState::FreeRunning;
    }
    // Missing/malformed management data is not a zero offset. Compare
    // signed bounds directly so INT64_MIN cannot overflow on negation.
    if (portState == "SLAVE" && gmPresentValid && gmPresent && offsetValid &&
        offsetNs > -AES67::PTP_LOCK_OFFSET_NS &&
        offsetNs < AES67::PTP_LOCK_OFFSET_NS) {
        return PtpSettleState::SlaveLocked;
    }
    if (portState == "LISTENING" && gmPresentValid && !gmPresent) {
        return PtpSettleState::NoGrandmasterYet;
    }
    return PtpSettleState::NotSettled;
}

// m_stopping alone comes too late for an apply from the API: Shutdown() runs
// after the HTTP server has gone, and that waits for its requests to finish.
bool AES67Manager::IsStopping() const {
    return m_stopping.load() || runMainFPPDLoop.load() <= 0;
}

// Block on PtpSettledNow() above until it says the clock has settled, or until
// the caller's patience runs out.  Returns true if it settled.
bool AES67Manager::WaitForPtpLock(int timeoutMs) {
    if (timeoutMs <= 0) {
        return false;
    }
    // Every answer here comes from pmc.  Without it the wait can only ever
    // time out, so spending the cap to find that out helps nobody -- say so
    // once and carry on.  (linuxptp ships both binaries, and InitPTP() has
    // already required ptp4l, so this is a broken install rather than an
    // ordinary one.)
    if (!FileExists(PMC_BINARY)) {
        LogWarn(VB_MEDIAOUT,
                "AES67Manager: %s is missing — cannot tell whether PTP has "
                "locked, so not waiting for it\n", PMC_BINARY);
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::milliseconds(timeoutMs);

    std::string reported;
    for (;;) {
        if (IsStopping()) {
            return false;
        }
        if (!IsPtp4lRunning()) {
            LogWarn(VB_MEDIAOUT,
                    "AES67Manager: ptp4l exited while waiting for it to lock\n");
            return false;
        }

        std::string portState;
        int64_t offsetNs = 0;
        const PtpSettleState settled = PtpSettledNow(&portState, &offsetNs);

        // One line per transition, not per poll: this runs four times a second
        // and the interesting thing is LISTENING -> UNCALIBRATED -> SLAVE.
        if (portState != reported) {
            reported = portState;
            LogInfo(VB_MEDIAOUT, "AES67Manager: waiting for PTP — %s\n",
                    portState.c_str());
        }

        const double waitedS = std::chrono::duration<double>(
                                   std::chrono::steady_clock::now() - start).count();

        if (settled == PtpSettleState::Grandmaster) {
            LogInfo(VB_MEDIAOUT,
                    "AES67Manager: PTP settled after %.1fs — this node is the "
                    "grandmaster, so the clock is already the domain's time\n",
                    waitedS);
            return true;
        }
        if (settled == PtpSettleState::SlaveLocked) {
            LogInfo(VB_MEDIAOUT,
                    "AES67Manager: PTP settled after %.1fs — SLAVE, offset "
                    "%+lldns\n", waitedS, (long long)offsetNs);
            return true;
        }
        if (settled == PtpSettleState::FreeRunning) {
            LogInfo(VB_MEDIAOUT,
                    "AES67Manager: PTP is free-running (software timestamping) — "
                    "it will not move the clock, so not waiting for a lock\n");
            return true;
        }

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            if (settled == PtpSettleState::NoGrandmasterYet) {
                LogInfo(VB_MEDIAOUT,
                        "AES67Manager: no PTP grandmaster on domain %d after "
                        "%.1fs — nothing to step this clock, carrying on\n",
                        GetPtpDomain(), waitedS);
                return true;
            }
            return false;
        }
        auto slice = std::chrono::milliseconds(AES67::PTP_LOCK_POLL_MS);
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now);
        std::this_thread::sleep_for(std::min(slice, left));
    }
}

// Queries the *actual* domain grandmaster via `pmc GET TIME_STATUS_NP` —
// this is the remote/upstream clock ptp4l has selected via BMCA, which may
// or may not be this node.  GetPTPClockId() (below) only ever returns this
// node's own identity and must not be used to report "who is the master".
bool AES67Manager::QueryPtp4lTimeStatus(bool& gmPresent, std::string& gmIdentity, int64_t& offsetNs,
                                        bool* offsetValid) {
    if (!IsPtp4lRunning()) {
        return false;
    }
    RefreshPtpCache();

    std::lock_guard<std::mutex> lock(m_ptpCacheMutex);
    if (!m_ptpCache.valid || m_ptpCache.gmIdentity.empty()) {
        return false;
    }
    gmPresent = m_ptpCache.gmPresent;
    gmIdentity = m_ptpCache.gmIdentity;
    offsetNs = m_ptpCache.offsetNs;
    if (offsetValid) {
        *offsetValid = m_ptpCache.offsetValid;
    }
    return true;
}

// The clock identity to advertise/report: the upstream grandmaster we follow,
// or our own identity when we hold the role.  Empty while ptp4l is still
// converging, so callers can avoid announcing a refclk that is about to
// change.
std::string AES67Manager::GetActiveGrandmasterId() {
    if (!IsPtpEnabled() || !IsPtp4lRunning()) {
        return "";
    }

    bool gmPresent = false;
    std::string gmId;
    int64_t offsetNs = 0;
    if (QueryPtp4lTimeStatus(gmPresent, gmId, offsetNs) && gmPresent && !gmId.empty()) {
        return gmId;
    }
    if (IsGrandmasterPortState(GetPtp4lState())) {
        // We won the BMCA -- we are the refclk.
        return GetPTPClockId();
    }
    return "";
}

// ──────────────────────────────────────────────────────────────────────────────
// PTP Announce listener — resolves a grandmaster identity to an IP address
//
// "Which box is the clock?" is the first question at a commissioning, and a
// clock identity does not answer it: it is an EUI-64 built from *a* MAC on the
// device, which need not be the interface carrying PTP and cannot be looked up
// in ARP.  Nothing in PTP management gives the address either -- TIME_STATUS_NP
// names the grandmaster by identity only.
//
// The address is therefore taken from where the Announce messages arrive from.
// This is a passive second reader on the group ptp4l is already joined to:
// SO_REUSEADDR (never SO_REUSEPORT, which would load-balance the flow away
// from ptp4l instead of duplicating it) means both sockets get every packet.
// ──────────────────────────────────────────────────────────────────────────────

// Parses one PTPv2 Announce and records the address it came from against the
// grandmaster it advertises.  Anything else on the group is ignored.
void AES67Manager::HandlePtpAnnounce(const uint8_t* data, size_t len,
                                     const std::string& senderAddr) {
    // PTPv2 common header is 34 bytes.  Within the Announce body:
    // originTimestamp(10) currentUtcOffset(2) reserved(1) priority1(1)
    // clockQuality(4) priority2(1) grandmasterIdentity(8) stepsRemoved(2).
    constexpr size_t PTP_HEADER_LEN = 34;
    constexpr size_t GM_ID_OFFSET   = PTP_HEADER_LEN + 19;  // 53
    constexpr size_t STEPS_OFFSET   = PTP_HEADER_LEN + 27;  // 61
    constexpr uint8_t MSG_ANNOUNCE  = 0x0B;

    if (len < STEPS_OFFSET + 2) {
        return;
    }
    if ((data[0] & 0x0F) != MSG_ANNOUNCE) {
        return;
    }
    if ((data[1] & 0x0F) != 2) {  // versionPTP
        return;
    }
    // Other domains share the multicast group; their grandmaster is not ours.
    if (data[4] != (uint8_t)GetPtpDomain()) {
        return;
    }

    char gmId[24];
    snprintf(gmId, sizeof(gmId), "%02X-%02X-%02X-%02X-%02X-%02X-%02X-%02X",
             data[GM_ID_OFFSET], data[GM_ID_OFFSET + 1], data[GM_ID_OFFSET + 2],
             data[GM_ID_OFFSET + 3], data[GM_ID_OFFSET + 4], data[GM_ID_OFFSET + 5],
             data[GM_ID_OFFSET + 6], data[GM_ID_OFFSET + 7]);

    uint16_t stepsRemoved = ((uint16_t)data[STEPS_OFFSET] << 8) | data[STEPS_OFFSET + 1];

    int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    std::lock_guard<std::mutex> lock(m_ptpAnnounceMutex);

    // A boundary clock relays the domain under the real grandmaster's
    // identity, so its address is the nearest master rather than the clock
    // itself.  Never let one overwrite an address heard direct from the
    // grandmaster -- that is the one the user is looking for.
    auto it = m_ptpAnnounceSources.find(gmId);
    if (it != m_ptpAnnounceSources.end() && it->second.direct && stepsRemoved > 0 &&
        (nowMs - it->second.lastSeenMs) < AES67::PTP_ANNOUNCE_STALE_MS) {
        return;
    }

    PtpAnnounceSource src;
    src.address = senderAddr;
    src.direct = (stepsRemoved == 0);
    src.lastSeenMs = nowMs;

    // Drop clocks that have stopped announcing.  A domain holds a handful of
    // masters at most, but BMCA churn would otherwise accumulate them for the
    // life of the process.
    for (auto i = m_ptpAnnounceSources.begin(); i != m_ptpAnnounceSources.end();) {
        if ((nowMs - i->second.lastSeenMs) > 10 * AES67::PTP_ANNOUNCE_STALE_MS) {
            i = m_ptpAnnounceSources.erase(i);
        } else {
            ++i;
        }
    }
    it = m_ptpAnnounceSources.find(gmId);  // the prune may have erased it
    if (it == m_ptpAnnounceSources.end() &&
        m_ptpAnnounceSources.size() >= AES67::MAX_PTP_ANNOUNCE_SOURCES) {
        auto oldest = std::min_element(m_ptpAnnounceSources.begin(), m_ptpAnnounceSources.end(),
                                       [](const auto& a, const auto& b) {
                                           return a.second.lastSeenMs < b.second.lastSeenMs;
                                       });
        m_ptpAnnounceSources.erase(oldest);
    }
    m_ptpAnnounceSources[gmId] = src;
}

bool AES67Manager::GetGrandmasterAddress(const std::string& gmId, std::string& address,
                                         bool& viaBoundary) {
    if (gmId.empty()) {
        return false;
    }

    int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    std::lock_guard<std::mutex> lock(m_ptpAnnounceMutex);
    auto it = m_ptpAnnounceSources.find(gmId);
    if (it == m_ptpAnnounceSources.end()) {
        return false;
    }
    // Stale means the clock we are reporting is no longer announcing from
    // there -- a changeover, or the listener socket having been shut out.
    if ((nowMs - it->second.lastSeenMs) > AES67::PTP_ANNOUNCE_STALE_MS) {
        return false;
    }
    address = it->second.address;
    viaBoundary = !it->second.direct;
    return true;
}

void AES67Manager::PtpAnnounceListenLoop() {
    LogInfo(VB_MEDIAOUT, "AES67 PTP announce listener thread started\n");

    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        LogWarn(VB_MEDIAOUT, "AES67 PTP announce: socket failed: %s\n", FPPstrerror(errno));
        return;
    }

    // SO_REUSEADDR only: ptp4l holds this port and multicast is delivered to
    // every socket bound to it.  SO_REUSEPORT would instead put us in a
    // load-balancing group with ptp4l and steal its Announce messages.
    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in bindAddr;
    memset(&bindAddr, 0, sizeof(bindAddr));
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_port = htons(AES67::PTP_GENERAL_PORT);
    bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
        // Not fatal to anything: PTP itself is ptp4l's socket, so all that is
        // lost here is the grandmaster's address in the status display.
        LogWarn(VB_MEDIAOUT, "AES67 PTP announce: bind to port %d failed (%s) — "
                "grandmaster address will not be shown\n",
                AES67::PTP_GENERAL_PORT, FPPstrerror(errno));
        close(sock);
        return;
    }

    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET, AES67::PTP_MCAST_ADDRESS, &mreq.imr_multiaddr);

    std::string iface = GetPtpInterface();
    if (!iface.empty()) {
        std::string ifIP = GetInterfaceIP(iface);
        inet_pton(AF_INET, ifIP.c_str(), &mreq.imr_interface);
    } else {
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    }

    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        LogWarn(VB_MEDIAOUT, "AES67 PTP announce: join %s failed: %s\n",
                AES67::PTP_MCAST_ADDRESS, FPPstrerror(errno));
        close(sock);
        return;
    }

    // Bounds how long ShutdownPTP() waits on the join.
    struct timeval tv;
    tv.tv_sec = 1;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    while (m_ptpAnnounceRunning.load()) {
        struct sockaddr_in senderAddr;
        socklen_t addrLen = sizeof(senderAddr);

        ssize_t n = recvfrom(sock, buf, sizeof(buf), 0,
                             (struct sockaddr*)&senderAddr, &addrLen);
        if (n <= 0) continue;  // timeout or error

        char senderIP[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &senderAddr.sin_addr, senderIP, sizeof(senderIP));

        HandlePtpAnnounce(buf, (size_t)n, senderIP);
    }

    setsockopt(sock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    close(sock);
    LogInfo(VB_MEDIAOUT, "AES67 PTP announce listener thread stopped\n");
}

std::string AES67Manager::GetPTPClockId() {
    // Derive EUI-64 clock ID from interface MAC address
    // Read /sys/class/net/<iface>/address → AA:BB:CC:DD:EE:FF
    // Insert FF:FE → AA-BB-CC-FF-FE-DD-EE-FF
    std::string macPath = "/sys/class/net/" + GetPtpInterface() + "/address";
    std::ifstream macFile(macPath);
    if (!macFile.is_open()) {
        LogWarn(VB_MEDIAOUT, "AES67Manager: Cannot read MAC from %s\n", macPath.c_str());
        return "00-00-00-FF-FE-00-00-00";
    }

    std::string mac;
    std::getline(macFile, mac);
    macFile.close();

    // Parse MAC: "aa:bb:cc:dd:ee:ff"
    unsigned int m[6] = {0};
    if (sscanf(mac.c_str(), "%x:%x:%x:%x:%x:%x",
               &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
        return "00-00-00-FF-FE-00-00-00";
    }

    // EUI-64: m0-m1-m2-FF-FE-m3-m4-m5
    char eui64[24];
    snprintf(eui64, sizeof(eui64), "%02X-%02X-%02X-FF-FE-%02X-%02X-%02X",
             m[0], m[1], m[2], m[3], m[4], m[5]);
    return std::string(eui64);
}

// ──────────────────────────────────────────────────────────────────────────────
// AES67 media clock
//
// AES67 requires the RTP timestamp to be the PTP media clock count, and the SDP
// we publish asserts exactly that with "a=mediaclk:direct=0".  Honouring it
// means the pipeline has to be driven by PTP time itself, not by GStreamer's
// default monotonic system clock.
//
// Which clock actually holds PTP time depends on how ptp4l is running, and it
// has to be right in BOTH roles:
//
//   hardware timestamping -- ptp4l's clock is the NIC's PHC.  As a follower it
//       disciplines the PHC to the grandmaster; as grandmaster it distributes
//       the PHC's own time.  Either way the PHC is the domain's time, so we
//       read the PHC.
//
//   software timestamping -- there is no PHC; ptp4l uses CLOCK_REALTIME as its
//       clock and runs free_running, so it never adjusts it (see
//       WritePtpConf()).  As grandmaster CLOCK_REALTIME is the domain's time.
//       As a follower it is not: the streams run on NTP time, unlocked from
//       the grandmaster, which is the price of not letting PTP set the
//       system clock.
//
// Note what we deliberately do NOT use:
//
//   CLOCK_TAI / GST_CLOCK_TYPE_TAI -- only correct while something is setting
//       the kernel TAI offset, which phc2sys does as a follower and not at all
//       as grandmaster.  Measured on a grandmaster box: adjtimex offset 0 and
//       CLOCK_TAI == CLOCK_REALTIME, i.e. silently not PTP time.
//
//   GstPtpClock (gst_ptp_init) -- would run gst-ptp-helper as a second PTP
//       client on the same domain alongside our ptp4l, adding a participant to
//       a network we just stopped FPP from disrupting.
// ──────────────────────────────────────────────────────────────────────────────

// Linux exposes a dynamic POSIX clock for an open /dev/ptpN fd.
#define FPP_FD_TO_CLOCKID(fd) ((clockid_t)((((unsigned int)~(fd)) << 3) | 3))

// Resolve the PHC backing an interface via ETHTOOL_GET_TS_INFO.  Returns -1
// when the NIC has no PHC (software timestamping), which is not an error.
static int PhcIndexForInterface(const std::string& iface) {
#ifndef FPP_AES67_HAS_ETHTOOL
    return -1;
#else
    if (iface.empty()) {
        return -1;
    }
    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        return -1;
    }
    struct ethtool_ts_info tsi;
    memset(&tsi, 0, sizeof(tsi));
    tsi.cmd = ETHTOOL_GET_TS_INFO;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface.c_str());
    ifr.ifr_data = (char*)&tsi;

    int idx = -1;
    if (ioctl(sock, SIOCETHTOOL, &ifr) == 0) {
        idx = tsi.phc_index;
    }
    close(sock);
    return idx;
#endif
}

// GstClock reading PTP time.  Subclasses GstSystemClock so that all of its
// wait/scheduling machinery keeps working -- only the time source changes,
// since GstSystemClock routes its waits through the virtual get_internal_time.
struct FppPtpClock {
    GstSystemClock parent;
    clockid_t clkid;   // PHC dynamic clockid, or CLOCK_REALTIME
    int phcFd;         // open /dev/ptpN, or -1 when using CLOCK_REALTIME
};
struct FppPtpClockClass {
    GstSystemClockClass parent_class;
};

G_DEFINE_TYPE(FppPtpClock, fpp_ptp_clock, GST_TYPE_SYSTEM_CLOCK)

static GstClockTime fpp_ptp_clock_get_internal_time(GstClock* clock) {
    FppPtpClock* self = (FppPtpClock*)clock;
    struct timespec ts;
    if (clock_gettime(self->clkid, &ts) != 0) {
        // Losing the clock mid-stream would wedge every waiting element, so
        // fall back rather than returning an error the caller cannot act on.
        clock_gettime(CLOCK_REALTIME, &ts);
    }
    return GST_TIMESPEC_TO_TIME(ts);
}

static void fpp_ptp_clock_finalize(GObject* object) {
    FppPtpClock* self = (FppPtpClock*)object;
    if (self->phcFd >= 0) {
        close(self->phcFd);
        self->phcFd = -1;
    }
    G_OBJECT_CLASS(fpp_ptp_clock_parent_class)->finalize(object);
}

static void fpp_ptp_clock_class_init(FppPtpClockClass* klass) {
    GST_CLOCK_CLASS(klass)->get_internal_time = fpp_ptp_clock_get_internal_time;
    G_OBJECT_CLASS(klass)->finalize = fpp_ptp_clock_finalize;
}

static void fpp_ptp_clock_init(FppPtpClock* self) {
    self->clkid = CLOCK_REALTIME;
    self->phcFd = -1;
}


// Opens the PTP time source and wraps it in a GstClock.  One clock is shared by
// every send pipeline: they must all carry the same media timeline, and a
// second clock object would mean a second set of rate estimates.
GstClock* AES67Manager::GetOrCreateMediaClock() {
    std::lock_guard<std::mutex> lock(m_ptpClockMutex);
    if (m_ptpClock) {
        return m_ptpClock;
    }
    if (!IsPtpEnabled()) {
        return nullptr;
    }

    FppPtpClock* clock = (FppPtpClock*)g_object_new(fpp_ptp_clock_get_type(),
                                                    "name", "fppaes67ptpclock", NULL);
    if (!clock) {
        return nullptr;
    }
    // A GstClock is born floating, and m_ptpClock is our own reference,
    // released in ReleaseMediaClock().  The pipelines it goes to only ref it
    // (gst_object_replace), so the counts balance today, but anything that
    // ref_sinks it would take our reference over and our unref would then
    // free a clock still in use.  Sink it here, as its owner.
    gst_object_ref_sink(clock);

    std::string iface = GetPtpInterface();
    // The PHC is the domain's time only while ptp4l disciplines it.  A NIC
    // that has one but rejected hardware timestamping leaves ptp4l on
    // software timestamping (CLOCK_REALTIME, left alone), and with ptp4l not
    // running at all CLOCK_REALTIME is at least NTP-steered -- a free-running
    // PHC is neither, and every box would drift on its own crystal.
    int phcIndex = m_ptpHwTimestamping.load() ? PhcIndexForInterface(iface) : -1;
    if (phcIndex < 0 && PhcIndexForInterface(iface) >= 0) {
        LogInfo(VB_MEDIAOUT, "AES67 media clock: %s has a PHC, but ptp4l is not running with "
                "hardware timestamping, so it is not disciplined\n", iface.c_str());
    }
    if (phcIndex >= 0) {
        std::string dev = "/dev/ptp" + std::to_string(phcIndex);
        int fd = open(dev.c_str(), O_RDONLY);
        if (fd >= 0) {
            clock->phcFd = fd;
            clock->clkid = FPP_FD_TO_CLOCKID(fd);
            // Prove it is readable before we hand it to a pipeline -- a PHC
            // that exists but will not answer would stall every element
            // waiting on it.
            struct timespec ts;
            if (clock_gettime(clock->clkid, &ts) == 0) {
                LogInfo(VB_MEDIAOUT, "AES67 media clock: using PHC %s (interface %s)\n",
                        dev.c_str(), iface.c_str());
                m_ptpClock = GST_CLOCK(clock);
                return m_ptpClock;
            }
            LogWarn(VB_MEDIAOUT, "AES67 media clock: %s is not readable (%s), "
                    "falling back to CLOCK_REALTIME\n", dev.c_str(), FPPstrerror(errno));
            close(fd);
            clock->phcFd = -1;
        } else {
            LogWarn(VB_MEDIAOUT, "AES67 media clock: cannot open %s (%s), "
                    "falling back to CLOCK_REALTIME\n", dev.c_str(), FPPstrerror(errno));
        }
    }

        // Software-timestamping path: ptp4l has no PHC and runs free_running on
    // CLOCK_REALTIME (see WritePtpConf()).  As grandmaster that is the
    // domain's time; as a follower it is NTP time, not the grandmaster's.
    clock->clkid = CLOCK_REALTIME;
    LogInfo(VB_MEDIAOUT, "AES67 media clock: using CLOCK_REALTIME "
            "(no disciplined PHC on %s — software timestamping)\n", iface.c_str());
    m_ptpClock = GST_CLOCK(clock);
    return m_ptpClock;
}

void AES67Manager::ReleaseMediaClock() {
    std::lock_guard<std::mutex> lock(m_ptpClockMutex);
    if (m_ptpClock) {
        gst_object_unref(m_ptpClock);
        m_ptpClock = nullptr;
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline creation — Send
// ──────────────────────────────────────────────────────────────────────────────

// Source-gap instrumentation, deliberately independent of every config switch.
//
// The same measurement used to live inside DriftResampleProbe, which meant it
// only existed when ptpMediaClock and driftResample were both on -- and those
// are exactly the flags a diagnostic needs to turn off.  Testing whether the
// PTP pipeline clock is what drains the source pool was impossible for that
// reason: turning off the clock also turned off the instrument.
//
// Sits directly on pipewiresrc's src pad so it sees the source's own timeline
// before any conversion, and reports each PTS discontinuity against the buffer
// index it happened at.  The pool empties after (N-1) quanta of accumulated
// drift -- N with always-copy, which frees the slot a wrapped buffer would
// hold through the chain -- and from then on the source skips one graph cycle
// per rotation.  Both the onset and the spacing are read off these lines.

// Holds back the per-buffer gap lines past the first few; see
// AES67::GAP_LOG_IN_FULL.  Only ever touched from one pad's streaming thread.
struct GapLogLimit {
    guint64 heldBack = 0;
    double heldBackMs = 0.0;
    std::chrono::steady_clock::time_point since{};

    // Whether the n-th event (counting from 1) is logged in full.  If not, it
    // goes into the next summary.
    bool InFull(guint64 n, double ms) {
        if (n <= AES67::GAP_LOG_IN_FULL) {
            return true;
        }
        if (heldBack == 0) {
            since = std::chrono::steady_clock::now();
        }
        heldBack++;
        heldBackMs += ms;
        return false;
    }

    // Whether a summary is due (always, with force, if anything is held
    // back).  If it is, hands over the totals and starts again.
    bool Due(guint64& count, double& ms, double& seconds, bool force = false) {
        if (heldBack == 0) {
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (!force && now - since < std::chrono::milliseconds(AES67::GAP_LOG_SUMMARY_MS)) {
            return false;
        }
        count = heldBack;
        ms = heldBackMs;
        seconds = std::chrono::duration<double>(now - since).count();
        heldBack = 0;
        heldBackMs = 0.0;
        return true;
    }
};

// Appended to the last line logged in full, so the log says why they stop.
static const char* GapLogSuffix(guint64 n) {
    return n == AES67::GAP_LOG_IN_FULL ? ", further ones are summarised every 10 s" : "";
}

// Bytes in one sample of a raw audio format named as GStreamer spells it
// ("S16LE", "S24LE" packed in 3, "S24_32LE" in 4, "F32LE"...); 0 if unknown.
// gst-audio is not linked, and this is all the probe below needs of it.
static int RawSampleBytes(const char* format) {
    if (!format || !format[0] || !format[1]) {
        return 0;
    }
    if (strstr(format, "_32")) {
        return 4;
    }
    const int bits = atoi(format + 1);
    return (bits >= 8 && bits % 8 == 0 && bits <= 64) ? bits / 8 : 0;
}

struct SourceGapState {
    int instanceId = 0;
    int rate = AES67::AUDIO_RATE;
    GstClockTime lastPts = 0;
    guint64 lastDur = 0;
    bool have = false;
    guint64 seen = 0;
    guint64 gaps = 0;
    GapLogLimit gapLog;

    // The source's negotiated caps, as bytes per frame and frames per second,
    // so a buffer's duration can be worked out from what it holds.
    GstCaps* caps = nullptr;
    int bytesPerFrame = 0;
    int capsRate = 0;
};

static void LogSourceGapSummary(SourceGapState* st, bool force) {
    guint64 count = 0;
    double ms = 0.0;
    double seconds = 0.0;
    if (st->gapLog.Due(count, ms, seconds, force)) {
        LogInfo(VB_MEDIAOUT,
                "AES67 source [%d]: %llu more gaps (%.1f ms in all) in %.1f s, "
                "%llu so far\n",
                st->instanceId, (unsigned long long)count, ms, seconds,
                (unsigned long long)st->gaps);
    }
}

static void DestroySourceGapState(gpointer data) {
    auto* st = static_cast<SourceGapState*>(data);
    LogSourceGapSummary(st, true);
    if (st->caps) {
        gst_caps_unref(st->caps);
    }
    delete st;
}

static GstPadProbeReturn SourceGapProbe(GstPad* pad, GstPadProbeInfo* info,
                                        gpointer user) {
    auto* st = static_cast<SourceGapState*>(user);
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf) {
        return GST_PAD_PROBE_OK;
    }
    st->seen++;

    // How long this buffer's audio lasts, from what it holds and the rate it
    // was negotiated at.  GST_BUFFER_DURATION is not used because pipewiresrc
    // fills it in from the graph's clock rate rather than the stream's: with
    // the graph at 88.2 kHz and the stream at 48 kHz every 557-frame buffer
    // (11.6 ms, and its PTS step says so) carries a duration of 6.3 ms, which
    // read as a 5.3 ms gap on every buffer -- about 85 a second, with the
    // audio intact.
    GstCaps* cur = gst_pad_get_current_caps(pad);
    if (cur) {
        if (cur != st->caps) {
            if (st->caps) {
                gst_caps_unref(st->caps);
            }
            st->caps = cur;   // keeps the reference
            st->bytesPerFrame = 0;
            st->capsRate = 0;
            const GstStructure* cs = gst_caps_get_structure(cur, 0);
            gint channels = 0;
            gint rate = 0;
            if (cs && gst_structure_get_int(cs, "rate", &rate) &&
                gst_structure_get_int(cs, "channels", &channels) && rate > 0 && channels > 0) {
                const int sb = RawSampleBytes(gst_structure_get_string(cs, "format"));
                if (sb > 0) {
                    st->bytesPerFrame = sb * channels;
                    st->capsRate = rate;
                }
            }
        } else {
            gst_caps_unref(cur);
        }
    }
    const bool known = st->bytesPerFrame > 0 && st->capsRate > 0;
    const guint64 thisDur = known ? gst_util_uint64_scale(gst_buffer_get_size(buf) / st->bytesPerFrame,
                                                          GST_SECOND, st->capsRate)
                                  : (GST_BUFFER_DURATION_IS_VALID(buf) ? GST_BUFFER_DURATION(buf) : 0);
    const bool durKnown = known || GST_BUFFER_DURATION_IS_VALID(buf);

    if (GST_BUFFER_PTS_IS_VALID(buf)) {
        const GstClockTime pts = GST_BUFFER_PTS(buf);
        if (st->have && pts > st->lastPts) {
            const gint64 jump = (gint64)(pts - st->lastPts) - (gint64)st->lastDur;
            if (jump > (gint64)GST_MSECOND) {
                st->gaps++;
                const double ms = (double)jump / (double)GST_MSECOND;
                if (st->gapLog.InFull(st->gaps, ms)) {
                    LogInfo(VB_MEDIAOUT,
                            "AES67 source [%d]: gap %+.2f ms at buffer %llu "
                            "(gap #%llu%s)\n",
                            st->instanceId, ms,
                            (unsigned long long)st->seen,
                            (unsigned long long)st->gaps, GapLogSuffix(st->gaps));
                }
            }
        }
        LogSourceGapSummary(st, false);
        st->lastPts = pts;
        st->lastDur = thisDur;
        st->have = durKnown;
    }
    return GST_PAD_PROBE_OK;
}

#ifdef FPP_HAVE_SAMPLERATE
// ─────────────────────────────────────────────────────────────────────────────
// Media clock drift correction
//
// The audio is produced on the sound card's crystal and the RTP timeline runs
// on the NIC's PHC; on the reference hardware those differ by ~56ppm, which is
// 3.4ms per minute.  That empties any receiver's buffer, and it empties the
// sinkPacing queue, so it has to be corrected in the sender.
//
// Three GStreamer elements were tried first and all three are recorded as dead
// ends in AES67Config: "speed" and "pitch" accept a rate property and never
// apply it to a live stream, and "audiorate" reconciles per-buffer timestamp
// rounding rather than drift and then runs away.  libsamplerate is used
// instead because it is built for exactly this: src_process() takes a ratio per
// block, interpolates it across the block so there is no zipper, and keeps a
// fractional read pointer across calls.
//
// The control law deliberately leads with a direct measurement rather than a
// feedback loop, because every previous attempt here oscillated:
//
//   feedforward -- the card's true rate is (input frames / PHC seconds), which
//     is two crystals and therefore almost perfectly constant.  The ratio that
//     cancels it is just AUDIO_RATE / that.  This carries essentially all of
//     the correction and needs no gain.
//   feedback -- a small proportional term bleeds off accumulated offset, so a
//     startup transient or a rounding residue does not persist.  It is
//     deliberately weak; it is a trim, not the controller.
//
// The failure that killed audiorate is handled explicitly: on DISCONT the
// counters re-anchor rather than treating the gap as drift to be made up.
struct DriftResampleState {
    SRC_STATE* src = nullptr;
    int channels = 2;
    GstClock* clock = nullptr;
    int instanceId = 0;

    // Output timeline: monotonic, only re-anchored on a real discontinuity.
    bool anchored = false;
    GstClockTime anchorPts = 0;
    guint64 ptsFrames = 0;

    // Control counters: zeroed again once the pipeline is up to speed.  Keeping
    // these separate is the point -- a pipeline takes a moment to start
    // flowing, and counting that startup gap as drift makes the loop chase a
    // deficit it did not cause (measured: -188ms, which pinned the trim at the
    // clamp and ran the stream 2000ppm fast for minutes).
    bool warmed = false;
    GstClockTime ctlClock = 0;
    guint64 ctlIn = 0;
    guint64 ctlOut = 0;
    double ratio = 1.0;

    std::vector<float> out;
    guint64 buffers = 0;
    guint64 shortReads = 0;

    // Onset instrumentation for the periodic under-delivery.  The absorb path
    // below only reports gaps over 50ms, because that is the threshold that
    // matters to the control loop -- but that hides when a burst actually
    // starts, since the first gaps can be a single graph quantum.  Measuring
    // from the >50ms line put the onset at 275k-284k buffers across seven
    // runs; the 3% spread is most likely this bias, not the mechanism.  These
    // fields report every discontinuity against the buffer index it happened
    // at, which is what separates a fixed-count trigger from an accumulation.
    GstClockTime lastPts = 0;
    long lastFrames = 0;
    bool lastPtsValid = false;
    guint64 seen = 0;
    guint64 gapsSeen = 0;

    // Buffer index the last re-anchor happened at.
    guint64 lastResyncAt = 0;
    bool everResynced = false;

    // Frames of silence owed to the timeline, from a source gap not yet filled.
    // See AES67Config::sourceSilenceFloor.
    bool fillGaps = false;
    guint64 fillFrames = 0;
    guint64 fills = 0;

    GapLogLimit gapLog;
    GapLogLimit fillLog;

    // Rate estimate that survives a re-anchor.  The card's rate against PTP is
    // a property of two crystals: it does not change because a track did.  The
    // sliding window that measures it does get discarded at every re-anchor,
    // so without somewhere to keep the answer the loop has to re-learn a 54ppm
    // figure from scratch after every track boundary.
    double cardRateEst = 0.0;


    // Sliding window of (clock, input frames, output frames) used to measure
    // the card's rate.  A cumulative average was used here first and it is what
    // made the loop oscillate: it is itself an integrator, so with the phase
    // feedback -- which integrates too -- the loop had two in series.  It also
    // grew steadily less responsive as the run went on, which showed up as a
    // trim still crawling towards its answer 26 minutes in.
    struct Sample {
        GstClockTime t;
        guint64 in;
        guint64 out;
    };
    std::deque<Sample> window;
};

static void LogDriftGapSummaries(DriftResampleState* st, bool force) {
    guint64 count = 0;
    double ms = 0.0;
    double seconds = 0.0;
    if (st->gapLog.Due(count, ms, seconds, force)) {
        LogInfo(VB_MEDIAOUT,
                "AES67 drift [%d]: %llu more source gaps (%.1f ms in all) in "
                "%.1f s, %llu so far\n",
                st->instanceId, (unsigned long long)count, ms, seconds,
                (unsigned long long)st->gapsSeen);
    }
    if (st->fillLog.Due(count, ms, seconds, force)) {
        LogInfo(VB_MEDIAOUT,
                "AES67 drift [%d]: filled %llu more source gaps with %.1f ms of "
                "silence in %.1f s, %llu so far\n",
                st->instanceId, (unsigned long long)count, ms, seconds,
                (unsigned long long)st->fills);
    }
}

static void DestroyDriftResampleState(gpointer data) {
    auto* st = static_cast<DriftResampleState*>(data);
    LogDriftGapSummaries(st, true);
    if (st->src) {
        src_delete(st->src);
    }
    if (st->clock) {
        gst_object_unref(st->clock);
    }
    delete st;
}

static GstPadProbeReturn DriftResampleProbe(GstPad* pad, GstPadProbeInfo* info,
                                            gpointer user) {
    auto* st = static_cast<DriftResampleState*>(user);
    const bool fillGaps = st->fillGaps;
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf || !st->src || !st->clock) {
        return GST_PAD_PROBE_OK;
    }

    // A gap is not drift.  Re-anchor and let the resampler start clean, rather
    // than trying to make up time that was never ours to make up.
    if (GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DISCONT)) {
        // Worth logging: this resets the resampler and restarts the rate
        // estimate, and it was happening every few minutes with nothing in the
        // log to say so -- the only visible sign was the loop's own elapsed
        // counter starting over.
        LogInfo(VB_MEDIAOUT,
                "AES67 drift [%d]: source discontinuity, resetting\n",
                st->instanceId);
        src_reset(st->src);
        st->anchored = false;
    }

    GstMapInfo map;
    if (!gst_buffer_map(buf, &map, GST_MAP_READ)) {
        return GST_PAD_PROBE_OK;
    }
    const int ch = st->channels;
    const long inFrames = (long)(map.size / (sizeof(float) * ch));
    if (inFrames <= 0) {
        gst_buffer_unmap(buf, &map);
        return GST_PAD_PROBE_OK;
    }

    // Report source-side PTS discontinuities at full resolution, tagged with
    // the buffer index so the onset can be located exactly.  1ms is chosen to
    // sit far below one quantum (21.3ms at 48000, 23.2ms at 44100) while
    // staying above any rounding in the PTS arithmetic; every gap observed so
    // far has been an exact multiple of the quantum, most often 3x.
    st->seen++;
    if (GST_BUFFER_PTS_IS_VALID(buf)) {
        const GstClockTime pts = GST_BUFFER_PTS(buf);
        if (st->lastPtsValid && pts > st->lastPts) {
            const gint64 expected =
                (gint64)st->lastFrames * GST_SECOND / AES67::AUDIO_RATE;
            const gint64 jump = (gint64)(pts - st->lastPts) - expected;
            if (jump > (gint64)GST_MSECOND) {
                st->gapsSeen++;
                // Owe the timeline this much silence.  The RTP timestamp is a
                // sample count, so audio that never arrives puts the media
                // clock permanently behind PTP -- it cannot be corrected
                // later, because the samples are not late, they are absent.
                // Filling keeps the count aligned and keeps AES67 in step with
                // the local sound card, which already plays the same pause.
                // Capped so a pathological jump cannot ask for a huge
                // allocation; anything longer is a stream restart, not a gap.
                if (fillGaps) {
                    const gint64 f = gst_util_uint64_scale(
                        (guint64)jump, AES67::AUDIO_RATE, GST_SECOND);
                    st->fillFrames = (guint64)std::min<gint64>(
                        f, (gint64)AES67::AUDIO_RATE);   // <= 1 second
                }
                const double ms = (double)jump / (double)GST_MSECOND;
                if (st->gapLog.InFull(st->gapsSeen, ms)) {
                    LogInfo(VB_MEDIAOUT,
                            "AES67 drift [%d]: source gap %+.2f ms at buffer %llu "
                            "(gap #%llu%s)\n",
                            st->instanceId, ms,
                            (unsigned long long)st->seen,
                            (unsigned long long)st->gapsSeen,
                            GapLogSuffix(st->gapsSeen));
                }
            }
        }
        st->lastPts = pts;
        st->lastFrames = inFrames;
        st->lastPtsValid = true;
    }

    const GstClockTime now = gst_clock_get_time(st->clock);
    if (!st->anchored) {
        st->anchored = true;
        st->anchorPts = GST_BUFFER_PTS_IS_VALID(buf) ? GST_BUFFER_PTS(buf) : 0;
        st->ptsFrames = 0;
        st->warmed = false;
        st->ctlClock = now;
        st->ctlIn = 0;
        st->ctlOut = 0;
        st->ratio = 1.0;
    }

    // A PTP clock can step backwards, which happens when ptp4l first locks to
    // a grandmaster -- i.e. only when this device is a follower, never when it
    // is the grandmaster itself.  Without this the elapsed time pins at zero
    // until the clock catches back up to where it was, and for a large step
    // (a TAI/UTC correction is 37 seconds) the loop would sit idle that whole
    // time.  Re-anchoring costs nothing: the learned trim is kept, and only
    // the measurement window restarts.
    if (now < st->ctlClock) {
        LogInfo(VB_MEDIAOUT,
                "AES67 drift [%d]: clock stepped back, re-anchoring\n",
                st->instanceId);
        st->ctlClock = now;
        st->ctlIn = 0;
        st->ctlOut = 0;
        st->warmed = false;
        st->window.clear();
    }

    double elapsed =
        (now > st->ctlClock) ? (double)(now - st->ctlClock) / GST_SECOND : 0.0;

    // Start controlling from a steady state, not from the pipeline's first
    // gasp.  Everything before this is discarded rather than corrected.
    if (!st->warmed && elapsed > 5.0) {
        st->warmed = true;
        st->ctlClock = now;
        st->ctlIn = 0;
        st->ctlOut = 0;
        st->window.clear();
        elapsed = 0.0;
    }

    // A large offset is a gap, not drift, and chasing it is the exact mistake
    // that made audiorate unusable.  Absorb it instead: realign the output
    // timeline to PTP, restart the rate estimate, and keep the trim already
    // learned.  Measured before this was added: a ~200ms startup gap held the
    // trim at its clamp for minutes, audibly pitching the stream while it
    // clawed back time that was never lost to drift.
    constexpr double MAX_OFFSET_S = 0.05;
    bool resync = false;
    double err = st->warmed
                     ? (double)st->ctlOut - (double)AES67::AUDIO_RATE * elapsed
                     : 0.0;
    // Do not absorb a gap we are about to fill.  Absorbing re-anchors the
    // timeline to skip the hole; filling puts the missing samples back.  Doing
    // both means the loop re-anchors and then the fill pushes the timeline
    // again -- measured, 4 absorptions still fired alongside 8 successful fills
    // and the media clock stayed at -54.7 ppm.  Filling is the correct response
    // when it is available, so it wins.
    if (st->warmed && st->fillFrames == 0 &&
        std::fabs(err) > MAX_OFFSET_S * AES67::AUDIO_RATE) {
        LogInfo(VB_MEDIAOUT,
                "AES67 drift [%d]: %+.0f ms gap absorbed, re-anchoring "
                "at buffer %llu\n",
                st->instanceId, err * 1000.0 / AES67::AUDIO_RATE,
                (unsigned long long)st->seen);
        st->ctlClock = now;
        st->ctlIn = 0;
        st->ctlOut = 0;
        st->window.clear();
        if (GST_BUFFER_PTS_IS_VALID(buf)) {
            st->anchorPts = GST_BUFFER_PTS(buf);
        }
        st->ptsFrames = 0;
        elapsed = 0.0;
        err = 0.0;
        resync = true;
        // Re-warm rather than resume controlling straight away.  Re-anchoring
        // rewrites the output timeline, and the buffers right after it measure
        // that as a fresh offset -- so absorbing a gap and immediately
        // controlling again makes the loop re-trigger on itself.  Measured
        // under a 25s file on repeat it re-anchored three times in four
        // buffers, and a fixed buffer hold-off only paced the oscillation
        // rather than stopping it: the spacing histogram came back with 526
        // re-anchors at exactly the hold-off length.
        //
        // The warm-up path above already does the right thing -- it waits 5s,
        // discards what it saw meanwhile, and starts the measurement clean --
        // and the learned trim is deliberately kept across it, so rate
        // correction continues at the last good value while adaptation pauses.
        st->warmed = false;
        st->lastResyncAt = st->seen;
        st->everResynced = true;
    }

    // Hold the trim already learned rather than snapping back to 1.0 whenever
    // there is not yet enough data.  The rate being corrected is a property of
    // two crystals, so the last good value is always a better guess than "no
    // correction" -- and resetting it is what turned a burst of absorbed gaps
    // into a death spiral: trim collapsed to 0, the pacing queue then drained
    // for want of correction, the drain starved the source into more gaps, and
    // those gaps absorbed away every chance to re-learn the rate.  Measured:
    // 9 minutes of correct operation, then trim pinned at 0.0ppm with the send
    // rate falling from 250/s to 155/s and absorptions climbing past 3500.
    double target = st->ratio;
    double cardRate = 0.0;
    if (st->warmed) {
        constexpr double WINDOW_S = 60.0;
        st->window.push_back({now, st->ctlIn, st->ctlOut});
        while (st->window.size() > 1 &&
               (double)(now - st->window.front().t) / GST_SECOND > WINDOW_S) {
            st->window.pop_front();
        }

        const auto& a = st->window.front();
        const double span = (double)(now - a.t) / GST_SECOND;

        // Long enough to actually resolve the figure being measured.  54ppm
        // over 5 seconds is 270us, which sample quantisation and normal jitter
        // swamp -- measured, a 5s minimum left trim thrashing between +59, +29
        // and +22 ppm after every track boundary.  Over 30s the same drift is
        // 1.6ms and stands clear of the noise.
        // Two thresholds, because one cannot serve both jobs.  Updating a
        // settled estimate wants a long window: 54ppm over 5s is 270us, which
        // sample quantisation and jitter swamp, and a 5s minimum left trim
        // thrashing between +59, +29 and +22 ppm after every track boundary.
        // But bootstrapping wants a short one -- a re-anchor clears the window,
        // so if tracks change every 25s a 30s minimum is never reached at all
        // and the estimate stays unset forever.  Measured with only the long
        // threshold: trim sat at +0.0 ppm with no feedforward and the media
        // clock ran to -4442 ppm.
        const double MIN_ESTIMATE_S = (st->cardRateEst > 1000.0) ? 30.0 : 10.0;
        if (span > MIN_ESTIMATE_S) {
            // Feedforward over the window, not since the anchor.  The card's
            // rate against PTP is two crystals, so this is near-constant; the
            // window only keeps the estimate from being anchored to whatever
            // the first few seconds happened to look like.
            const double raw = (double)(st->ctlIn - a.in) / span;
            if (raw > 1000.0) {
                // Smooth into the persistent estimate rather than replacing it,
                // so one noisy window cannot move the trim far.
                st->cardRateEst = (st->cardRateEst > 1000.0)
                                      ? st->cardRateEst * 0.8 + raw * 0.2
                                      : raw;
            }
        }
        // Use the persistent estimate, which is still valid across the gap the
        // window just lost.  A track change disturbs phase, not rate.
        cardRate = st->cardRateEst;
    }

    if (cardRate > 1000.0) {
        const double ff = (double)AES67::AUDIO_RATE / cardRate;

        // Phase feedback: pull the accumulated offset back towards zero with a
        // first-order lag.  The plant is already an integrator (a rate error
        // accumulates into offset), so proportional is the right shape and a
        // second integrator here is what previously rang.  Clamping it well
        // below the feedforward guarantees it can trim but never take over.
        // Gain set by measurement, not by theory.  At 3000 the loop settled
        // with a standing 23ms offset it would not remove; 30000 drives it to
        // +/-0.05ms and holds there, with the trim still sitting on the
        // feedforward value.  Offset then decays with a ~33s time constant.
        constexpr double KP_PPM_PER_SEC = 30000.0;
        // 100ppm is 0.17 cents -- inaudible -- and well under the ~55ppm
        // feedforward, so this can trim but never take over.
        constexpr double MAX_FEEDBACK_PPM = 100.0;
        double fbPpm = -KP_PPM_PER_SEC * err / (double)AES67::AUDIO_RATE;
        fbPpm = std::clamp(fbPpm, -MAX_FEEDBACK_PPM, MAX_FEEDBACK_PPM);

        target = ff * (1.0 + fbPpm * 1e-6);
    }

    // Hard clamp, then slew limit.  The clamp is what refuses to act on a
    // wrong estimate rather than pitch-shift the audio chasing it, so it has to
    // sit above the largest rate error a real card can have.  300ppm was set
    // against hardware that needs 56ppm, and is too low for a fixed-clock cape:
    // an AM62x PCM5102A derives 88200 from 96 MHz / 1088, which is really
    // 88235.3 Hz -- +400ppm, measured as a +450ppm card rate.  Clamped at 300 the
    // trim pinned, the offset grew without bound (+9 ms in 38 s) until the 50 ms
    // absorb re-anchored it.  1200ppm is 2 cents, still inaudible, and still far
    // below anything that is not a bad estimate.
    constexpr double MAX_TRIM = 0.0012;   // +/-1200ppm
    constexpr double MAX_STEP = 0.000002; // 2ppm per buffer
    target = std::clamp(target, 1.0 - MAX_TRIM, 1.0 + MAX_TRIM);
    st->ratio = std::clamp(target, st->ratio - MAX_STEP, st->ratio + MAX_STEP);

    const size_t capacity = (size_t)(inFrames / st->ratio) + 32;
    if (st->out.size() < capacity * ch) {
        st->out.resize(capacity * ch);
    }

    SRC_DATA d;
    memset(&d, 0, sizeof(d));
    d.data_in = reinterpret_cast<const float*>(map.data);
    d.input_frames = inFrames;
    d.data_out = st->out.data();
    d.output_frames = (long)capacity;
    d.src_ratio = st->ratio;
    d.end_of_input = 0;

    const int rc = src_process(st->src, &d);
    gst_buffer_unmap(buf, &map);

    if (rc != 0 || d.output_frames_gen <= 0) {
        if (rc != 0) {
            LogWarn(VB_MEDIAOUT, "AES67 drift [%d]: src_process: %s\n",
                    st->instanceId, src_strerror(rc));
        }
        return GST_PAD_PROBE_OK;
    }
    if (d.input_frames_used < inFrames) {
        // Would mean silently discarding input, so it is counted rather than
        // ignored; the output buffer is sized so this should never happen.
        st->shortReads++;
    }

    // Any silence owed from a source gap goes ahead of this buffer's audio, so
    // the sample count downstream stays continuous across a track change.
    const size_t fill = (size_t)st->fillFrames;
    const size_t fillBytes = fill * ch * sizeof(float);
    const size_t bytes = (size_t)d.output_frames_gen * ch * sizeof(float);
    GstBuffer* out = gst_buffer_new_allocate(nullptr, fillBytes + bytes, nullptr);
    if (!out) {
        return GST_PAD_PROBE_OK;
    }
    if (fill) {
        gst_buffer_memset(out, 0, 0, fillBytes);
        st->fills++;
        const double ms = (double)fill * 1000.0 / (double)AES67::AUDIO_RATE;
        if (st->fillLog.InFull(st->fills, ms)) {
            LogInfo(VB_MEDIAOUT,
                    "AES67 drift [%d]: filled %.1f ms of source gap with silence%s\n",
                    st->instanceId, ms, GapLogSuffix(st->fills));
        }
        st->fillFrames = 0;
    }
    LogDriftGapSummaries(st, false);
    gst_buffer_fill(out, fillBytes, st->out.data(), bytes);

    // Timestamp from the output sample count, so the timeline downstream
    // advances at exactly AUDIO_RATE.  Producing AUDIO_RATE samples per PHC
    // second is what the loop above enforces, so media time tracks PTP.
    GST_BUFFER_PTS(out) =
        st->anchorPts + gst_util_uint64_scale(st->ptsFrames, GST_SECOND,
                                              AES67::AUDIO_RATE);
    GST_BUFFER_DURATION(out) = gst_util_uint64_scale(
        (guint64)d.output_frames_gen, GST_SECOND, AES67::AUDIO_RATE);
    if (resync || GST_BUFFER_FLAG_IS_SET(buf, GST_BUFFER_FLAG_DISCONT)) {
        GST_BUFFER_FLAG_SET(out, GST_BUFFER_FLAG_DISCONT);
    }

    st->ptsFrames += (guint64)fill + (guint64)d.output_frames_gen;
    // Count the filled silence as input as well as output.  It is synthetic
    // input standing in for audio that never arrived, so leaving it out of the
    // input side makes the loop measure a source that is slow by exactly the
    // gaps -- measured, cardRate read 47235/s (-15926 ppm) and the trim pinned
    // at its +300 ppm clamp with the offset growing 11.5 -> 22.9 ms, even
    // though the wire was correct at +1.2 ppm.  Counting it on both sides keeps
    // the rate estimate honest: after filling, the effective input really is
    // aligned to real time.
    st->ctlIn += (guint64)fill + (guint64)d.input_frames_used;
    st->ctlOut += (guint64)fill + (guint64)d.output_frames_gen;

    if ((++st->buffers % 2000) == 0) {
        LogInfo(VB_MEDIAOUT,
                "AES67 drift [%d]: trim %+.1f ppm, card %.1f/s (%+.1f ppm), offset %+.2f ms over %.0fs%s [buffer %llu, %llu gaps]\n",
                st->instanceId, (st->ratio - 1.0) * 1e6, cardRate,
                cardRate > 1000.0
                    ? (cardRate / (double)AES67::AUDIO_RATE - 1.0) * 1e6
                    : 0.0,
                // err as the controller saw it.  Recomputing here instead
                // reads one buffer high -- a whole graph quantum, 23.2ms on a
                // 1024/44100 graph -- which looked exactly like a stuck offset
                // the loop was failing to correct.
                err * 1000.0 / AES67::AUDIO_RATE,
                elapsed,
                st->shortReads ? " (SHORT READS)" : "",
                (unsigned long long)st->seen,
                (unsigned long long)st->gapsSeen);
    }

    gst_buffer_unref(buf);
    GST_PAD_PROBE_INFO_DATA(info) = out;
    return GST_PAD_PROBE_OK;
}
#endif // FPP_HAVE_SAMPLERATE


// Byte counters at both ends of the send pipeline.  See
// AES67Config::pipelineStats.
static int PipeWireGraphRate();

struct PipelineStatsState {
    int instanceId = 0;
    guint64 inBytes = 0;
    guint64 outBytes = 0;
    GstClockTime start = 0;
    GstClockTime lastLog = 0;
    guint64 inAtLast = 0;
    guint64 outAtLast = 0;
};

static void DestroyPipelineStatsState(gpointer data) {
    delete static_cast<PipelineStatsState*>(data);
}

static GstPadProbeReturn PipelineStatsIn(GstPad*, GstPadProbeInfo* info,
                                         gpointer user) {
    auto* st = static_cast<PipelineStatsState*>(user);
    GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!b) {
        return GST_PAD_PROBE_OK;
    }
    st->inBytes += gst_buffer_get_size(b);

    const GstClockTime now = gst_util_get_timestamp();
    if (st->start == 0) {
        st->start = now;
        st->lastLog = now;
        return GST_PAD_PROBE_OK;
    }
    if (now - st->lastLog < 30 * GST_SECOND) {
        return GST_PAD_PROBE_OK;
    }
    const double dt = (double)(now - st->lastLog) / GST_SECOND;
    LogInfo(VB_MEDIAOUT,
            "AES67 stats [%d]: pipewiresrc %.0f B/s, udpsink %.0f B/s, "
            "ratio %.3f, totals in %llu out %llu\n",
            st->instanceId, (double)(st->inBytes - st->inAtLast) / dt,
            (double)(st->outBytes - st->outAtLast) / dt,
            (st->inBytes > st->inAtLast)
                ? (double)(st->outBytes - st->outAtLast) /
                      (double)(st->inBytes - st->inAtLast)
                : 0.0,
            (unsigned long long)st->inBytes, (unsigned long long)st->outBytes);
    st->lastLog = now;
    st->inAtLast = st->inBytes;
    st->outAtLast = st->outBytes;
    return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn PipelineStatsOut(GstPad*, GstPadProbeInfo* info,
                                          gpointer user) {
    auto* st = static_cast<PipelineStatsState*>(user);
    GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info);
    if (b) {
        st->outBytes += gst_buffer_get_size(b);
    }
    return GST_PAD_PROBE_OK;
}

bool AES67Manager::CreateSendPipeline(const AES67Instance& inst) {
    std::string nodeName = SafeNodeName(inst.name) + "_send";
    std::string sourceIP = GetInterfaceIP(inst.interface);

    // Calculate ptime in nanoseconds for rtpL24pay
    int64_t ptimeNs = (int64_t)inst.ptime * 1000000LL;

    // Build pipeline string
    // pipewiresrc registers itself as a PipeWire node with the expected name
    // so that the audio group's filter-chain output (which has
    // node.target=<nodeName>) can connect to it.  We do NOT use
    // target-object because this node is the DESTINATION, not the source.
    //
    // Pipeline:
    //   pipewiresrc stream-properties="props,node.name=<node>"
    //   ! audioconvert ! audioresample ! audioconvert
    //   ! audio/x-raw,format=S24BE,rate=48000,channels=N
    //   ! rtpL24pay pt=96 min-ptime=<ns> max-ptime=<ns>
    //   ! application/x-rtp,clock-rate=48000
    //   ! udpsink host=<multicast> port=<port> multicast-iface=<iface> ttl-mc=4 auto-multicast=true sync=true
    //
    // The resampler is not optional.  AES67 mandates 48 kHz on the wire, and the
    // PipeWire graph no longer runs there: since the graph clock started
    // following the output card it sits at whatever that card is configured for,
    // 44100 by default.  pipewiresrc cannot satisfy a caps filter that asks for
    // a different rate AND a format PipeWire does not carry natively (S24BE, the
    // big-endian packing L24 needs) -- it does not fail, it simply never
    // negotiates, so set_state() blocks and eventually returns FAILURE, which is
    // the "AES67: audio send stream failed to start" warning.
    //
    // Measured against the live 44100 graph:
    //   audioconvert ! S24BE@48000                            hangs
    //   audioconvert ! S24BE@44100                             works (no rate change)
    //   audioresample ! audioconvert ! S24BE@48000            hangs
    //   audioconvert ! audioresample ! audioconvert ! S24BE@48000   works
    //
    // So the conversion has to be split: reach a format the resampler is happy
    // to work in, resample, and only then pack to S24BE.  This costs nothing
    // when the graph already runs at 48000, where the resampler passes through.

    std::ostringstream oss;
    // Media clock -- see GetOrCreateMediaClock().  Everything below that makes
    // the RTP timestamps mean something depends on having it.
    GstClock* ptpClock = m_config.ptpMediaClock ? GetOrCreateMediaClock() : nullptr;
    // Correcting the rate only means anything when the timeline it is being
    // corrected against is PTP.
    const bool driftControl = (ptpClock != nullptr) && m_config.adaptiveResample;
    const bool sinkPacing = m_config.sinkPacing;

    // Caps above stereo must name the channel layout or nothing negotiates --
    // see ChannelMaskFor().  Emitted into both caps filters below.
    const guint64 mask = AES67::ChannelMaskFor(inst.channels);
    const std::string chanMask =
        mask ? (",channel-mask=(bitmask)0x" + [&] {
                    char b[32];
                    snprintf(b, sizeof(b), "%llx", (unsigned long long)mask);
                    return std::string(b);
                }())
             : std::string();
    const bool rateMatch = m_config.rateMatch;
#ifdef FPP_HAVE_SAMPLERATE
    const bool driftResample = m_config.driftResample && (ptpClock != nullptr);
    // sourceSilenceFloor is applied by DriftResampleProbe, and that probe is
    // only installed when driftResample is on -- so the flag on its own does
    // nothing.  Say so rather than accepting it into silence: a set flag that
    // no-ops reads as a fault in the sender when someone tests against real
    // receiver hardware.
    if (m_config.sourceSilenceFloor && !driftResample) {
        LogWarn(VB_MEDIAOUT,
                "AES67 send [%d]: sourceSilenceFloor is set but has no effect "
                "without driftResample%s -- source gaps will not be filled\n",
                inst.id, ptpClock ? "" : " and a PTP clock");
    }
#else
    const bool driftResample = false;
    if (m_config.driftResample) {
        LogWarn(VB_MEDIAOUT,
                "AES67 send [%d]: driftResample requested but this build has "
                "no libsamplerate\n", inst.id);
    }
    if (m_config.sourceSilenceFloor) {
        LogWarn(VB_MEDIAOUT,
                "AES67 send [%d]: sourceSilenceFloor requested but this build "
                "has no libsamplerate -- source gaps will not be filled\n",
                inst.id);
    }
#endif
    if (!m_config.ptpMediaClock) {
        LogInfo(VB_MEDIAOUT, "AES67 send [%d]: PTP media clock disabled by config\n", inst.id);
    }

    // Ask PipeWire for the graph's own rate.  Without this the AES67 rate
    // propagates all the way up and PipeWire resamples for this node alone,
    // which is what degrades after ~11 minutes.  See
    // AES67Config::nativeSourceRate.  audioresample below then does the
    // conversion, which is what it is there for.
    const int graphRate = m_config.nativeSourceRate ? PipeWireGraphRate() : 0;

    // Multichannel needs the graph clocked at 48kHz.  Above stereo, PipeWire
    // resampling every quantum into the 48kHz AES67 node delays buffer
    // delivery enough that they reach udpsink already past their PTS, and
    // sync=true cannot pace what is already late -- it sends back-to-back to
    // catch up.  Measured at 8 channels on a 44.1kHz graph: 74% of packets
    // back-to-back even with always-copy on; at 48kHz, clean, with jitter
    // inside the 1ms AES67 recommends.  Stereo is unaffected either way.
    //
    // The graph rate follows the selected playback card's achieved rate (see
    // FPPINIT_Audio), so this is not always the AudioFormat setting alone.
    if (inst.channels > AES67::MULTICHANNEL_NEEDS_BUFFER_COPY) {
        const int actualRate = PipeWireGraphRate();
        if (actualRate > 0 && actualRate != AES67::AUDIO_RATE) {
            LogWarn(VB_MEDIAOUT,
                    "AES67 send [%d]: %d channels on a %dHz graph clock. "
                    "Above stereo this paces badly -- the graph has to be %dHz. "
                    "Set AudioFormat to 48kHz and use a playback card that runs "
                    "at 48kHz, or keep this stream at 2 channels.\n",
                    inst.id, inst.channels, actualRate, AES67::AUDIO_RATE);
        }
    }
    if (graphRate > 0 && graphRate != AES67::AUDIO_RATE) {
        LogInfo(VB_MEDIAOUT,
                "AES67 send [%d]: taking source at graph rate %d, converting "
                "to %d in the pipeline\n",
                inst.id, graphRate, AES67::AUDIO_RATE);
    }

    oss << "pipewiresrc name=pwsrc"
        << " min-buffers=" << m_config.sourceMinBuffers
        << " always-copy="
        << ((m_config.sourceBufferCopy ||
             inst.channels > AES67::MULTICHANNEL_NEEDS_BUFFER_COPY)
                ? "true" : "false")
        << " "
        << ((graphRate > 0 && graphRate != AES67::AUDIO_RATE)
                ? ("! audio/x-raw,rate=" + std::to_string(graphRate) + " ")
                : "")
        << "! audioconvert "
        << "! audioresample "
        << "! audioconvert "
        // The master volume (see SetMasterVolume()).  Passes buffers through
        // untouched at 100%.
        << "! volume name=mastervol volume=" << masterVolumeGain(getVolume()) << " "
        // Rate trim for the drift control loop.  Sits in the float domain
        // because that is all this element accepts, and ahead of the S24BE
        // conversion and the packet split so both still see a clean stream.
        // Pin the format AND channel count across the rate trim.  "speed"
        // advertises channels [1, MAX] and nothing downstream forces a count
        // until the S24BE capsfilter, so negotiation happily settles on mono
        // and audioconvert quietly upmixes back to stereo afterwards: correct
        // packet sizes, correct timestamps, valid SDP, and a mono stream.
        // Nothing at the packet level catches it -- it showed up as a mono
        // feed in the PipeWire graph.
        << (driftControl
                ? ("! audio/x-raw,format=F32LE,channels=" + std::to_string(inst.channels) +
                   " ! pitch name=drift "
                   "! audio/x-raw,format=F32LE,channels=" + std::to_string(inst.channels) + " ")
                : "")
        // Tap point for drift correction.  identity does nothing itself; the
        // resampling happens in a pad probe on its src pad, in the float
        // domain and before the audio is cut into packets, so every packet
        // downstream is still exactly one ptime long.
        << (driftResample
                ? ("! audio/x-raw,format=F32LE,rate=" +
                   std::to_string(AES67::AUDIO_RATE) + ",channels=" +
                   std::to_string(inst.channels) + chanMask +
                   " ! identity name=driftpoint ")
                : "")
        << "! audioconvert "
        << "! audio/x-raw,format=S24BE,rate=" << AES67::AUDIO_RATE
        << ",channels=" << inst.channels << chanMask << " "
        // Re-block the audio into exactly one packet per buffer, on a timeline
        // aligned to sample boundaries.  pipewiresrc hands us whatever the graph
        // quantum produced, with timestamps that do not land on packet
        // boundaries -- and the payloader then has to choose between following
        // those timestamps (RTP increments wobble +/-1 sample, audibly
        // distorted) or counting samples itself (increments exact, but the
        // timeline drifts away from PTP on every dropped buffer, measured at
        // -180ms).  Splitting first removes the choice: buffers are exactly
        // ptime long and correctly timestamped, so the payloader can follow the
        // running time (= PTP time) and still step exactly one packet each time.
        // Reconcile the card's sample count with PTP time before the audio is
        // cut into packets, so the payloader sees a timeline that already
        // advances at the PTP rate.  See AES67Config::rateMatch.
        << (rateMatch ? "! audiorate name=ratematch " : "")
        // Also required by sinkPacing, and for a second reason: the payloader
        // stamps every packet it emits from one input buffer with that
        // buffer's timestamp, so a whole quantum's worth of packets come out
        // sharing a PTS.  udpsink then has nothing to pace against and sends
        // them together -- sync=true on its own leaves the burst untouched
        // (measured: 5.8 packets per 23.22ms, identical to sync=false).
        // Splitting first gives each packet its own send time.
        << ((ptpClock || sinkPacing)
                ? ("! audiobuffersplit output-buffer-duration=" +
                   std::to_string(inst.ptime) + "/1000 ") : "")
        << "! rtpL24pay name=pay pt=" << AES67::RTP_PAYLOAD_TYPE
        // Explicit, not GStreamer's 1400 default: the payloader silently
        // splits a payload larger than this, which would contradict the
        // min-ptime=max-ptime pair right below.  ParseConfig has already
        // clamped ptime so one packet fits.
        << " mtu=" << AES67::MAX_RTP_PACKET_BYTES
        << " min-ptime=" << ptimeNs
        << " max-ptime=" << ptimeNs
        // timestamp-offset=0 anchors the RTP timeline to PTP (see the media
        // clock note below).  perfect-rtptime stays TRUE -- deriving each
        // packet's timestamp from the buffer running time instead made the
        // increments wobble by +/-1 sample (191/193/194 rather than a clean
        // 192), and a receiver that places samples by RTP timestamp has to
        // absorb that wobble on every single packet.  With it true the
        // payloader counts samples, so the timeline is anchored to PTP at
        // start and then advances exactly one packet at a time.
        // perfect-rtptime=false: follow the (now exactly aligned) running time
        // so the RTP timeline stays anchored to PTP instead of free-running
        // off a sample counter.  See the audiobuffersplit note above.
        // With splitClockDomains the pipeline is no longer on PTP, so running
        // time is not PTP and perfect-rtptime=false would unanchor the RTP
        // timeline entirely (measured: -36,135,744 ms of presentation error).
        // perfect-rtptime=true makes the payloader count samples instead, and
        // driftResample already guarantees exactly 48000 of them per PTP
        // second -- so the counter runs at PTP rate whatever clock the pipeline
        // uses.  The remaining job is anchoring its start via timestamp-offset,
        // which is why the absolute lead is still wrong here.
        << (ptpClock
                ? (m_config.splitClockDomains
                       ? " timestamp-offset=0 perfect-rtptime=true"
                       : " timestamp-offset=0 perfect-rtptime=false")
                : "")
        << " "
        << "! application/x-rtp,clock-rate=" << AES67::AUDIO_RATE << " "
        // A queue here is what makes sink pacing safe: it runs the sink on its
        // own thread, so the sink blocking until a packet's send time cannot
        // push back into the live pipewiresrc.  Non-leaky on purpose -- in
        // steady state it drains exactly as fast as it fills, and dropping a
        // packet to keep up would defeat the point.  See sinkPacing.
        // Bounded by time only.  A buffer-count cap is a ptime trap: 64 buffers
        // is 256ms at 4ms ptime but only 64ms at 1ms, and the queue has to hold
        // the sink latency plus a whole graph quantum's burst -- about 61
        // buffers at 1ms.  That put the cap right on top of normal steady
        // state, the queue ran permanently full, and the backpressure silenced
        // the stream entirely on a Yamaha MRX7-D at 1ms ptime (reported on
        // #2848: "queue 64 buffers / 64ms" repeating, with no audio).
        << (sinkPacing ? "! queue name=sinkq max-size-bytes=0 "
                         "max-size-buffers=0 max-size-time=200000000 " : "")
        << "! udpsink name=usink host=" << inst.multicastIP
        << " port=" << inst.port
        << " ttl-mc=" << AES67::AUDIO_RTP_TTL
        << " qos-dscp=" << AES67::AUDIO_DSCP
        << " auto-multicast=true sync=" << (sinkPacing ? "true" : "false");

    if (!inst.interface.empty()) {
        oss << " multicast-iface=" << inst.interface;
    }

    std::string pipelineStr = oss.str();
    LogInfo(VB_MEDIAOUT, "AES67 send pipeline [%d] %s: %s\n",
            inst.id, inst.name.c_str(), pipelineStr.c_str());

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
    if (error) {
        LogErr(VB_MEDIAOUT, "AES67 send pipeline error [%d]: %s\n",
               inst.id, error->message);
        g_error_free(error);
        // gst_parse_launch() can return a non-null (partial) pipeline even
        // when it also reports an error -- release it so we don't leak.
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return false;
    }

    // Set stream-properties post-launch — inline GstStructure values in
    // gst_parse_launch can crash gst_value_deserialize on some platforms.
    GstElement* pwsrc = gst_bin_get_by_name(GST_BIN(pipeline), "pwsrc");
    if (pwsrc) {
        // Ask PipeWire for a quantum no larger than one RTP packet.
        //
        // This is what makes the stream evenly paced.  At the stock 1024-sample
        // quantum pipewiresrc hands us ~21ms of audio at once and the packets
        // for it leave back-to-back in microseconds, then nothing for 21ms --
        // which is far outside the receive window of a Dante/AES67 receiver.
        //
        // Pacing it at the sink instead (udpsink sync=true) does not work here:
        // buffers arrive with a PTS already one quantum in the past, so the
        // sink blocks, backpressure reaches the live pipewiresrc, and it drops
        // audio rather than stalling.  Measured during playback that cost ~36%
        // of the stream.  Fixing the cadence at the source has no such failure
        // mode -- and it cuts sender latency, which the receiver has to absorb
        // as link offset.
        //
        // PipeWire clamps this to its min-quantum, and the graph quantum is the
        // smallest any node asks for, so this does raise CPU for the whole
        // graph.  That is the trade for a stream that is actually usable.
        std::string nodeLatency = std::to_string(inst.ptime * AES67::AUDIO_RATE / 1000) +
                                  "/" + std::to_string(AES67::AUDIO_RATE);
        GstStructure* props = gst_structure_new("props",
            "node.name", G_TYPE_STRING, nodeName.c_str(),
            "node.autoconnect", G_TYPE_BOOLEAN, FALSE,
            // Keep this node scheduled even when nothing is feeding it, so the
            // AES67 side sees one continuous stream -- silence when idle, audio
            // when a track is playing -- instead of a hole at every transition.
            //
            // Idle already works: with no media at all the stream still runs at
            // 100% delivery with no gaps, because PipeWire hands us silence.
            // The hole appears only at the moment fppd_stream_1 disconnects and
            // the graph relinks, when this node is briefly unscheduled: measured
            // as a +232 ms PTS jump at every track change.  That matters because
            // the RTP timestamp is a sample count, so samples that never arrive
            // put the media clock permanently behind PTP -- measured at
            // -6078 ppm under a 25s file on repeat, which is AES67 running ahead
            // of the local sound card by ~180 ms per track and accumulating.
            //
            // Upstream sets the same property on module-rtp-sink's stream for
            // the same reason (pipewire-aes67.conf).
            "node.always-process", G_TYPE_BOOLEAN, TRUE,
            NULL);
        if (m_config.sourcePacing) {
            gst_structure_set(props, "node.latency", G_TYPE_STRING, nodeLatency.c_str(), NULL);
        } else {
            LogInfo(VB_MEDIAOUT, "AES67 send [%d]: source pacing disabled by config\n", inst.id);
        }
        // Schedule this node from PTP rather than the card.  See
        // AES67Config::sourcePtpGroup.  This has to go in *this* structure --
        // g_object_set replaces the property wholesale, so setting it in the
        // gst_parse_launch string is silently discarded here.
        if (m_config.sourcePtpGroup) {
            gst_structure_set(props, "node.group", G_TYPE_STRING,
                              m_config.sourcePtpGroupName.c_str(), NULL);
            // node.group alone stalls: joining the PTP group puts this node in
            // its own driver domain, and the link back to the card-driven graph
            // then has nothing to bridge it -- measured, delivery went to zero
            // within two minutes.  node.async is the mechanism PipeWire 1.2
            // added for exactly that link: output ports write to the
            // (cycle+1)&1 async buffer slot and input ports read (cycle&1), so
            // the two ends need not be in the same cycle.  Costs one quantum of
            // latency and needs at least two buffers negotiated on the link.
            if (m_config.sourceAsync) {
                gst_structure_set(props, "node.async", G_TYPE_BOOLEAN, TRUE, NULL);
            }
            LogInfo(VB_MEDIAOUT,
                    "AES67 send [%d]: source node joining PTP driver group %s%s\n",
                    inst.id, m_config.sourcePtpGroupName.c_str(),
                    m_config.sourceAsync ? " (async)" : "");
        }
        g_object_set(pwsrc, "stream-properties", props, NULL);
        gst_structure_free(props);
        gst_object_unref(pwsrc);
    }

    // Put the pipeline on PTP time, and line the RTP timeline up with it.
    //
    // "a=mediaclk:direct=0" in our SDP asserts that the RTP timestamp IS the
    // media clock count on the reference clock, with zero offset.  Three things
    // have to be true together for that to hold:
    //
    //   1. the pipeline clock is PTP time            (use_clock below)
    //   2. base time is zero, so a buffer's running time IS absolute PTP time
    //      rather than time-since-this-pipeline-started
    //   3. the payloader adds no offset of its own    (timestamp-offset=0)
    //
    // rtpL24pay computes RTP ts = timestamp-offset + running_time * 48000 / 1e9,
    // so with (2) and (3) that is exactly PTP nanoseconds scaled to 48 kHz
    // samples and wrapped at 2^32 -- which is what a receiver reconstructs from
    // its own PTP time.  Previously the offset was random and the running time
    // was relative to pipeline start, so the mapping was wrong by an arbitrary
    // amount up to 2^32 samples (~24 hours) and no conformant receiver could
    // place the audio.
    //
    // Setting the start time to NONE stops GStreamer recalculating base time on
    // every PAUSED->PLAYING.  That is what keeps one continuous media timeline
    // across track changes and flushes: RTP timestamps stay tied to wall-clock
    // PTP instead of jumping whenever the pipeline is disturbed, which is how a
    // Dante/AES67 receiver expects a transmitter to behave.
    // splitClockDomains: leave the pipeline on the graph's own clock and use
    // PTP only where it is actually required.  Putting the whole pipeline on
    // PTP is what drains the source ring: pipewiresrc pulls on pipeline time
    // while PipeWire fills at the sound card's rate, so at ~54ppm the ring
    // empties after (min-buffers - 1) quanta and the source then skips a graph
    // cycle per rotation forever.  Measured both ways, min-buffers=8:
    //
    //   pipeline on PTP     gap burst at buffer 145407 (~56 min)
    //   pipeline on graph   no burst in 74 min (~190000 buffers)
    //
    // driftResample keeps its own reference to ptpClock, so the output is still
    // converted to exactly 48000 samples per PTP second and its PTS are still
    // anchored to PTP -- the RTP timestamps stay conformant either way.  What
    // this does give up is sink pacing against PTP, since udpsink syncs to the
    // pipeline clock; that is the ts-offset servo's job.
    if (ptpClock && !m_config.splitClockDomains) {
        gst_pipeline_use_clock(GST_PIPELINE(pipeline), ptpClock);
        gst_element_set_start_time(pipeline, GST_CLOCK_TIME_NONE);
        gst_element_set_base_time(pipeline, 0);
    } else if (ptpClock) {
        // Deliberately do NOT pin start time or force base time to 0 here.
        // Those exist so running time equals PTP time on the stock path, where
        // the pipeline clock *is* PTP.  Carrying them over when the pipeline is
        // on the graph clock is what made the sink burst: base time 0 makes
        // running time equal raw clock time, which the source's PTS never match,
        // so udpsink judges every buffer already overdue and flushes the lot --
        // measured, 83% of packets back-to-back in bursts of one graph quantum.
        // With normal base-time handling the sink can pace again, and RTP
        // timestamps no longer depend on running time anyway now that
        // perfect-rtptime counts samples.
        LogInfo(VB_MEDIAOUT,
                "AES67 send [%d]: split clock domains -- pipeline on the graph "
                "clock, PTP for the media clock and RTP timestamps\n", inst.id);
    }

    // splitClockDomains: anchor the RTP timeline to PTP, then hold the lead.
    //
    // The anchor sets where the timeline starts; the servo keeps it there.
    // Both are needed.  perfect-rtptime makes the payloader count samples, so
    // the RTP timestamp no longer derives from the PTS and the sinkPacing PTS
    // shift no longer produces the transmit lead -- the offset below does.
    // It must be set before PLAYING: rtpL24pay latches its base on the segment,
    // and setting it from a probe on the first buffer was measured to do
    // nothing at all.
    //
    // That makes it provisional.  It is taken when the pipeline is built, and
    // the first audio reaches the sink whenever the graph first feeds this node
    // -- 100 ms later on a Pi, a second or more when a group links it late.
    // Every packet then carries an RTP time that much earlier than it should,
    // and the servo below could only ever answer that by moving transmission
    // earlier, past the point where the audio has arrived at all: from then on
    // udpsink sent each buffer the moment it arrived, a quantum at a time, and
    // the lead it measured (its own projection) still read +3 ms while the
    // wire was tens of ms late.  So the servo's probe re-anchors the timeline
    // on the first packet that actually reaches the sink, by shifting the RTP
    // timestamp it carries -- and every one after it by the same amount.
    //
    // On its own that anchor does not hold.  Every source discontinuity makes
    // the drift loop re-anchor its PTS timeline to absorb the gap ("-231 ms gap
    // absorbed"), while the RTP sample counter does not move with it, so the
    // fixed relationship the anchor established is broken and the lead steps.
    // Measured across a night of media restarts it ratcheted one way only,
    // +23.2 -> +30.6 -> +34.1 -> +40.6 -> +44.5 ms, roughly 4-7ms per restart,
    // never recovering, with the pacing degrading alongside it.  An open-loop
    // servo cannot fix that by construction: it corrects the clock difference
    // it is told about, not the error it actually produces.
    //
    // So the servo measures the lead and drives it to targetLeadMs.  For each
    // outgoing packet it reads the RTP timestamp straight out of the header
    // (bytes 4-7; no gstreamer-rtp dependency for four bytes), works out when
    // the sink will actually transmit it, projects that onto the sample rate,
    // and compares.  The subtraction is done in guint32 so the RTP wrap at
    // 2^32 handles itself.
    if (ptpClock && m_config.splitClockDomains) {
        GstElement* payEl = gst_bin_get_by_name(GST_BIN(pipeline), "pay");
        if (payEl) {
            const GstClockTime target = gst_clock_get_time(ptpClock) +
                                        (GstClockTime)m_config.sinkPacingMs * GST_MSECOND;
            const guint32 base = (guint32)gst_util_uint64_scale(
                target, AES67::AUDIO_RATE, GST_SECOND);
            g_object_set(payEl, "timestamp-offset", base, NULL);
            LogInfo(VB_MEDIAOUT,
                    "AES67 send [%d]: RTP timeline anchored to PTP "
                    "(timestamp-offset %u, holding %dms lead)\n",
                    inst.id, base, m_config.targetLeadMs);
            gst_object_unref(payEl);
        }

        // No reference to the sink here: the probe sits on the sink's own pad
        // and pads only drop their probes when their element is disposed, so a
        // ref held by the probe kept the sink -- and with it this struct, the
        // PTP clock and its /dev/ptp fd -- alive forever after the pipeline was
        // freed, one more on every rebuild.  The probe reads the sink off the
        // pad instead.
        struct LeadServo {
            GstClock* ptp;
            GstClock* pipe;
            gint64 targetNs;
            guint64 tick;
            int instanceId;
            bool logged;
            gint64 latency;   // sink render delay; -1 until queried
            gint64 anchorNs;  // RTP time ahead of PTP at the first packet
            bool anchored;    // rtpShift taken from the first packet
            guint32 rtpShift; // added to every RTP timestamp from then on
            // Set once the struct is filled in, just before the probe is
            // installed: the probe's first read pairs with it. The pad's own
            // lock orders the hand-off, but inside GStreamer where
            // ThreadSanitizer can't see it.
            std::atomic<bool> published{false};
        };
        GstElement* sinkEl = gst_bin_get_by_name(GST_BIN(pipeline), "usink");
        GstPad* sinkPad = sinkEl ? gst_element_get_static_pad(sinkEl, "sink") : nullptr;
        if (sinkPad) {
            auto* sv = new LeadServo{ GST_CLOCK(gst_object_ref(ptpClock)),
                                      gst_pipeline_get_pipeline_clock(GST_PIPELINE(pipeline)),
                                      (gint64)m_config.targetLeadMs * GST_MSECOND,
                                      0, inst.id, false, -1,
                                      (gint64)m_config.sinkPacingMs * GST_MSECOND,
                                      false, 0 };
            sv->published.store(true, std::memory_order_release);
            gst_pad_add_probe(
                sinkPad, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad* pad, GstPadProbeInfo* info, gpointer user) -> GstPadProbeReturn {
                    auto* v = static_cast<LeadServo*>(user);
                    (void)v->published.load(std::memory_order_acquire);
                    // Valid for the call: the pad's element is the one running it.
                    GstElement* sink = GST_ELEMENT(GST_OBJECT_PARENT(pad));
                    if (!sink) {
                        return GST_PAD_PROBE_OK;
                    }
                    GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info);
                    if (!b) {
                        return GST_PAD_PROBE_OK;
                    }
                    // Anchor the RTP timeline where the build-time anchor would
                    // have put it had the first audio arrived at once -- see
                    // above.  The payloader counts samples from there, so one
                    // fixed shift keeps every later timestamp contiguous.
                    if (!v->anchored || v->rtpShift != 0) {
                        b = gst_buffer_make_writable(b);
                        GST_PAD_PROBE_INFO_DATA(info) = b;
                        GstMapInfo wm;
                        if (gst_buffer_map(b, &wm, GST_MAP_READWRITE)) {
                            if (wm.size >= 12) {
                                guint32 ts = ((guint32)wm.data[4] << 24) |
                                             ((guint32)wm.data[5] << 16) |
                                             ((guint32)wm.data[6] << 8) | wm.data[7];
                                if (!v->anchored) {
                                    v->anchored = true;
                                    const guint32 want = (guint32)gst_util_uint64_scale(
                                        gst_clock_get_time(v->ptp) + (GstClockTime)v->anchorNs,
                                        AES67::AUDIO_RATE, GST_SECOND);
                                    v->rtpShift = want - ts;
                                    LogInfo(VB_MEDIAOUT,
                                            "AES67 send [%d]: RTP timeline re-anchored at the "
                                            "first packet (%+.1f ms from the build-time anchor)\n",
                                            v->instanceId,
                                            (double)(gint32)v->rtpShift * 1000.0 / AES67::AUDIO_RATE);
                                }
                                ts += v->rtpShift;
                                wm.data[4] = (guint8)(ts >> 24);
                                wm.data[5] = (guint8)(ts >> 16);
                                wm.data[6] = (guint8)(ts >> 8);
                                wm.data[7] = (guint8)ts;
                            }
                            gst_buffer_unmap(b, &wm);
                        }
                    }
                    // ~1Hz at any ptime; the correction is tens of microseconds
                    // and does not need to be finer.
                    if ((++v->tick % 250) != 0 || !GST_BUFFER_PTS_IS_VALID(b)) {
                        return GST_PAD_PROBE_OK;
                    }
                    GstMapInfo m;
                    if (!gst_buffer_map(b, &m, GST_MAP_READ)) {
                        return GST_PAD_PROBE_OK;
                    }
                    if (m.size < 12) {
                        gst_buffer_unmap(b, &m);
                        return GST_PAD_PROBE_OK;
                    }
                    const guint32 rtpTs = ((guint32)m.data[4] << 24) |
                                          ((guint32)m.data[5] << 16) |
                                          ((guint32)m.data[6] << 8) | m.data[7];
                    gst_buffer_unmap(b, &m);

                    // A sink renders at PTS + base + latency + ts-offset.  The
                    // latency term is not optional: leaving it out biases every
                    // measurement by exactly the pipeline latency, and the servo
                    // then drives the real lead that far past target -- measured,
                    // it ran a 20ms target down to -4.10ms, which is the
                    // receiver-discards-everything failure.
                    if (v->latency < 0) {
                        GstQuery* lq = gst_query_new_latency();
                        if (gst_element_query(sink, lq)) {
                            gboolean live = FALSE;
                            GstClockTime minL = 0, maxL = 0;
                            gst_query_parse_latency(lq, &live, &minL, &maxL);
                            v->latency = GST_CLOCK_TIME_IS_VALID(minL) ? (gint64)minL : 0;
                        }
                        gst_query_unref(lq);
                        if (v->latency < 0) {
                            v->latency = 0;
                        }
                    }
                    gint64 tsOff = 0;
                    g_object_get(sink, "ts-offset", &tsOff, NULL);
                    const GstClockTime baseT = gst_element_get_base_time(sink);
                    const GstClockTime pipeNow = gst_clock_get_time(v->pipe);
                    const GstClockTime ptpNow = gst_clock_get_time(v->ptp);
                    // When the sink will put this packet on the wire, expressed
                    // in PTP time so it is comparable with the RTP timestamp.
                    // A buffer whose render time has already passed is sent as it
                    // arrives, now, so that is when it goes out.
                    const gint64 txPipe = (gint64)GST_BUFFER_PTS(b) + (gint64)baseT +
                                          v->latency + tsOff;
                    const bool late = txPipe < (gint64)pipeNow;
                    const gint64 txPtp = (gint64)ptpNow +
                                         (late ? 0 : txPipe - (gint64)pipeNow);
                    if (txPtp <= 0) {
                        return GST_PAD_PROBE_OK;
                    }
                    const guint32 txRtp = (guint32)gst_util_uint64_scale(
                        (guint64)txPtp, AES67::AUDIO_RATE, GST_SECOND);
                    const gint64 leadNs = (gint64)(gint32)(rtpTs - txRtp) *
                                          GST_SECOND / AES67::AUDIO_RATE;

                    // Delaying transmission (larger ts-offset) reduces the lead.
                    //
                    // Step for a large error, slew for a small one -- the same
                    // split linuxptp makes with step_threshold, and for the same
                    // reason.  Every source discontinuity re-anchors the drift
                    // loop's PTS timeline while the RTP sample counter stays
                    // put, so the lead takes a step; slew-only cannot survive
                    // that if the steps arrive faster than the slew rate.
                    // Measured with a 25s file on repeat (a restart every ~25s
                    // against a 200us/s slew, i.e. 12ms/min of authority): the
                    // lead ran away to +3614 ms in sawtooth cycles, each ending
                    // in under-delivery and a watchdog rebuild.  Stepping puts
                    // it back at the moment of the disturbance, which is the
                    // right moment -- the transmission timeline is already
                    // discontinuous there.
                    const gint64 err = leadNs - v->targetNs;
                    const gint64 kStepThreshold = 5 * GST_MSECOND;
                    const gint64 kSlew = 200 * GST_USECOND;
                    gint64 corr;
                    if (err > kStepThreshold || err < -kStepThreshold) {
                        corr = err;
                    } else {
                        corr = err / 4;
                        if (corr > kSlew) corr = kSlew;
                        if (corr < -kSlew) corr = -kSlew;
                    }
                    // Transmitting earlier cannot help a packet that is already
                    // late; it only moves every later one into the past too.
                    if (late && corr < 0) {
                        corr = 0;
                    }
                    if (corr != 0) {
                        g_object_set(sink, "ts-offset", tsOff + corr, NULL);
                    }
                    // Diagnostic: the servo drove the lead to -56ms once and
                    // took 50 minutes to recover, which no combination of its
                    // own gains explains.  Log what it actually sees so the
                    // measurement can be checked against aes67_verify rather
                    // than reasoned about.
                    if ((v->tick % 15000) == 0) {
                        LogInfo(VB_MEDIAOUT,
                                "AES67 send [%d]: servo lead %+.2f ms err %+.2f "
                                "corr %+.3f ms ts-offset %+.2f ms%s%s\n",
                                v->instanceId,
                                (double)leadNs / GST_MSECOND,
                                (double)err / GST_MSECOND,
                                (double)corr / GST_MSECOND,
                                (double)(tsOff + corr) / GST_MSECOND,
                                (err > kStepThreshold || err < -kStepThreshold)
                                    ? " STEP" : "",
                                late ? " LATE" : "");
                    }
                    if (!v->logged) {
                        v->logged = true;
                        LogInfo(VB_MEDIAOUT,
                                "AES67 send [%d]: lead servo active "
                                "(lead %.2f ms, target %.0f ms, sink latency "
                                "%.1f ms)\n",
                                v->instanceId, (double)leadNs / GST_MSECOND,
                                (double)v->targetNs / GST_MSECOND,
                                (double)v->latency / GST_MSECOND);
                    }
                    return GST_PAD_PROBE_OK;
                },
                sv,
                [](gpointer user) {
                    auto* v = static_cast<LeadServo*>(user);
                    if (v->ptp) gst_object_unref(v->ptp);
                    if (v->pipe) gst_object_unref(v->pipe);
                    delete v;
                });
            gst_object_unref(sinkPad);
        }
        if (sinkEl) {
            gst_object_unref(sinkEl);
        }
    }

    if (m_config.pipelineStats) {
        GstElement* src = gst_bin_get_by_name(GST_BIN(pipeline), "pwsrc");
        GstElement* snk = gst_bin_get_by_name(GST_BIN(pipeline), "usink");
        GstPad* sp = src ? gst_element_get_static_pad(src, "src") : nullptr;
        GstPad* kp = snk ? gst_element_get_static_pad(snk, "sink") : nullptr;
        if (sp && kp) {
            auto* ps = new PipelineStatsState();
            ps->instanceId = inst.id;
            gst_pad_add_probe(kp, GST_PAD_PROBE_TYPE_BUFFER, PipelineStatsOut,
                              ps, nullptr);
            gst_pad_add_probe(sp, GST_PAD_PROBE_TYPE_BUFFER, PipelineStatsIn,
                              ps, DestroyPipelineStatsState);
            LogInfo(VB_MEDIAOUT, "AES67 send [%d]: pipeline stats on\n",
                    inst.id);
        }
        if (sp) gst_object_unref(sp);
        if (kp) gst_object_unref(kp);
        if (src) gst_object_unref(src);
        if (snk) gst_object_unref(snk);
    }

    // Raise the packet-pacing thread to SCHED_FIFO.  GStreamer creates this
    // thread itself and offers no way to set its scheduling, so we take the
    // one opportunity we have to run code on it: a probe fires on the
    // streaming thread, so the first buffer through can elevate the thread
    // that carried it.  The probe removes itself immediately afterwards and
    // costs nothing for the rest of the stream.
    //
    // This is not a splitClockDomains refinement -- an unpaced tail is worse
    // in every mode -- so it is unconditional.  EPERM is expected and
    // survivable: fppd.service sets LimitRTPRIO, but a hand-started fppd or
    // a container without CAP_SYS_NICE will not have it, and the stream is
    // still conformant without it, just with a wider tail.
    //
    // The thread is GStreamer's, from a pool it shares with every pipeline,
    // so it has to be handed back as it was: left at SCHED_FIFO, each rebuild
    // (config apply, watchdog, PTP step, bus error) put one more pool thread
    // at FIFO 80 that later media decode or video pipelines could land on,
    // above the channel output thread (RT 10).  The task that runs the thread
    // gets a leave callback that drops it back to SCHED_OTHER when the task
    // stops.
    {
        GstElement* snk = gst_bin_get_by_name(GST_BIN(pipeline), "usink");
        GstPad* kp = snk ? gst_element_get_static_pad(snk, "sink") : nullptr;
        if (kp) {
            gst_pad_add_probe(
                kp, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad* pad, GstPadProbeInfo*, gpointer user) -> GstPadProbeReturn {
                    const int id = GPOINTER_TO_INT(user);
                    // The task whose thread carried this buffer: the nearest
                    // pad upstream that runs one (sinkq's, with sink pacing).
                    GstTask* task = nullptr;
                    GstPad* up = gst_pad_get_peer(pad);
                    for (int hop = 0; up && !task && hop < 16; hop++) {
                        GST_OBJECT_LOCK(up);
                        if (GST_PAD_TASK(up)) {
                            task = GST_TASK(gst_object_ref(GST_PAD_TASK(up)));
                        }
                        GST_OBJECT_UNLOCK(up);
                        if (task) {
                            break;
                        }
                        GstElement* el = gst_pad_get_parent_element(up);
                        gst_object_unref(up);
                        up = nullptr;
                        GstPad* in = el ? gst_element_get_static_pad(el, "sink") : nullptr;
                        if (el) gst_object_unref(el);
                        if (in) {
                            up = gst_pad_get_peer(in);
                            gst_object_unref(in);
                        }
                    }
                    if (up) gst_object_unref(up);
                    if (!task) {
                        // Without a task to hand it back through, don't raise it.
                        LogWarn(VB_MEDIAOUT, "AES67 send [%d]: pacing thread not raised: "
                                             "could not find its streaming task\n", id);
                        return GST_PAD_PROBE_REMOVE;
                    }
                    gst_task_set_leave_callback(task, [](GstTask*, GThread*, gpointer) {
                        struct sched_param param = {};
                        pthread_setschedparam(pthread_self(), SCHED_OTHER, &param);
                    }, nullptr, nullptr);
                    gst_object_unref(task);
                    if (SetThreadRealtimePriority(AES67::SINK_RT_PRIORITY)) {
                        LogInfo(VB_MEDIAOUT,
                                "AES67 send [%d]: pacing thread raised to "
                                "SCHED_FIFO %d\n", id, AES67::SINK_RT_PRIORITY);
                    } else {
                        LogWarn(VB_MEDIAOUT,
                                "AES67 send [%d]: could not raise pacing thread to "
                                "SCHED_FIFO %d (%s); packets will occasionally "
                                "transmit up to a ptime late\n",
                                id, AES67::SINK_RT_PRIORITY, strerror(errno));
                    }
                    return GST_PAD_PROBE_REMOVE;
                },
                GINT_TO_POINTER(inst.id), nullptr);
            gst_object_unref(kp);
        }
        if (snk) gst_object_unref(snk);
    }

    // Always on: see SourceGapProbe.  Costs one comparison per buffer and is
    // silent unless the source actually skips a cycle.
    {
        GstElement* pw = gst_bin_get_by_name(GST_BIN(pipeline), "pwsrc");
        GstPad* pwpad = pw ? gst_element_get_static_pad(pw, "src") : nullptr;
        if (pwpad) {
            auto* gs = new SourceGapState();
            gs->instanceId = inst.id;
            gst_pad_add_probe(pwpad, GST_PAD_PROBE_TYPE_BUFFER, SourceGapProbe,
                              gs, DestroySourceGapState);
            gst_object_unref(pwpad);
        }
        if (pw) gst_object_unref(pw);
    }

#ifdef FPP_HAVE_SAMPLERATE
    if (driftResample) {
        GstElement* dp = gst_bin_get_by_name(GST_BIN(pipeline), "driftpoint");
        GstPad* dpad = dp ? gst_element_get_static_pad(dp, "src") : nullptr;
        int err = 0;
        auto* st = new DriftResampleState();
        st->channels = inst.channels;
        st->instanceId = inst.id;
        st->clock = GST_CLOCK(gst_object_ref(ptpClock));
        // SINC_FASTEST is bandlimited and far above what a 56ppm correction
        // needs; the cost is a few percent of one core on a Pi.
        st->src = src_new(SRC_SINC_FASTEST, inst.channels, &err);
        st->fillGaps = m_config.sourceSilenceFloor;

        if (dpad && st->src) {
            gst_pad_add_probe(dpad, GST_PAD_PROBE_TYPE_BUFFER,
                              DriftResampleProbe, st,
                              DestroyDriftResampleState);
            LogInfo(VB_MEDIAOUT,
                    "AES67 send [%d]: drift correction on (libsamplerate)\n",
                    inst.id);
        } else {
            LogWarn(VB_MEDIAOUT,
                    "AES67 send [%d]: drift correction unavailable (%s)\n",
                    inst.id, st->src ? "no driftpoint pad" : src_strerror(err));
            DestroyDriftResampleState(st);
        }
        if (dpad) {
            gst_object_unref(dpad);
        }
        if (dp) {
            gst_object_unref(dp);
        }
    }
#endif

    if (rateMatch) {
        GstElement* rm = gst_bin_get_by_name(GST_BIN(pipeline), "ratematch");
        if (rm) {
            // skip-to-first is mandatory here, not a tuning choice.  With the
            // PTP media clock the base time is 0, so a buffer's timestamp is
            // absolute PTP nanoseconds -- roughly 1.8e18 at present.  Without
            // this audiorate treats that as a gap starting at zero and fills
            // it with silence: measured "in 1081, added 343632000" within a
            // minute, i.e. it was manufacturing hours of silence.
            g_object_set(rm,
                         "tolerance", m_config.rateMatchToleranceNs,
                         "skip-to-first", TRUE,
                         NULL);
            gst_object_unref(rm);
            LogInfo(VB_MEDIAOUT,
                    "AES67 send [%d]: rate matching on, tolerance %lluns\n",
                    inst.id,
                    (unsigned long long)m_config.rateMatchToleranceNs);
        }
    }

    if (sinkPacing) {
        // Hold each packet back so it is still in the future when the sink
        // gets it.  Without the delay every buffer arrives past its running
        // time, udpsink renders each one immediately, and the burst is
        // unchanged -- pacing that never waits is not pacing.
        //
        // This has to be ts-offset on the sink rather than
        // gst_pipeline_set_latency(): the pipeline latency is recomputed from
        // a LATENCY query when the pipeline goes to PLAYING, so a value set
        // beforehand is replaced by the automatic one.  That is what made an
        // earlier attempt pace for the first few seconds and then burst for
        // the rest of the run.  ts-offset is applied per-buffer and survives.
        // Shift the buffer timestamps forward rather than offsetting the sink.
        //
        // ts-offset delays only the transmission; the RTP timestamps stay
        // where they were, so every packet goes out after the playout deadline
        // it declares and a conformant receiver drops the lot -- measured at
        // -23.7ms with pacing on against +7.8ms without it, and reported on
        // #2848 as a Yamaha MRX7-D sitting subscribed, green and silent on a
        // stream carrying perfectly paced, valid stereo L24.
        //
        // Moving the PTS instead carries both with it: the payloader derives
        // the RTP timestamp from the shifted PTS, and the sink renders at that
        // same shifted time.  The lead over transmission therefore stays
        // whatever it was without pacing, whatever latency we choose, instead
        // of needing a correction factor fitted to one machine.
        // Held on the heap so the value can be corrected once the pipeline is
        // PLAYING and its real latency is known.  See the retune below.
        // Reused rather than reallocated per rebuild.  The watchdog rebuilds
        // the pipeline on sustained under-delivery, and a probe on the old
        // pipeline can still be in flight when the new one is built, so this
        // cell has to outlive both -- freeing it here would be a
        // use-after-free, and allocating a fresh one each time would leak on
        // every rebuild.  One cell per instance id, alive for the process.
        auto& slot = m_sinkPacingShift[inst.id];
        if (!slot) {
            slot = new std::atomic<GstClockTime>(0);
        }
        slot->store((GstClockTime)m_config.sinkPacingMs * GST_MSECOND,
                    std::memory_order_relaxed);
        auto* shiftCell = slot;

        GstElement* pay = gst_bin_get_by_name(GST_BIN(pipeline), "pay");
        GstPad* payPad = pay ? gst_element_get_static_pad(pay, "sink") : nullptr;
        if (payPad) {
            gst_pad_add_probe(
                payPad, GST_PAD_PROBE_TYPE_BUFFER,
                [](GstPad*, GstPadProbeInfo* info, gpointer user) {
                    GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info);
                    if (!b) {
                        return GST_PAD_PROBE_OK;
                    }
                    const GstClockTime shift =
                        static_cast<std::atomic<GstClockTime>*>(user)->load(
                            std::memory_order_relaxed);
                    b = gst_buffer_make_writable(b);
                    if (GST_BUFFER_PTS_IS_VALID(b)) {
                        GST_BUFFER_PTS(b) += shift;
                    }
                    if (GST_BUFFER_DTS_IS_VALID(b)) {
                        GST_BUFFER_DTS(b) += shift;
                    }
                    GST_PAD_PROBE_INFO_DATA(info) = b;
                    return GST_PAD_PROBE_OK;
                },
                (gpointer)shiftCell, nullptr);
            gst_object_unref(payPad);

            // Cancel the shift again at the sink.  The payloader has already
            // taken its RTP timestamp from the shifted PTS, so undoing it here
            // moves only the transmission time back, leaving the timestamp
            // ahead of the wire by the shift.
            //
            // This is what the earlier attempts each got wrong.  ts-offset
            // alone moved transmission but not the timestamp; shifting the PTS
            // alone moved both, so the lead did not change at all (-23.73ms
            // before, -23.73ms after -- identical, which is what gave it
            // away).  The -23.2ms is GStreamer's own latency compensation:
            // sinks render at PTS + pipeline latency, and the pipeline latency
            // here is one graph quantum.
            GstElement* usink2 = gst_bin_get_by_name(GST_BIN(pipeline), "usink");
            if (usink2) {
                g_object_set(usink2, "ts-offset",
                             -((gint64)m_config.sinkPacingMs * GST_MSECOND),
                             NULL);
                gst_object_unref(usink2);
            }
            LogInfo(VB_MEDIAOUT,
                    "AES67 send [%d]: sink pacing on, %dms timestamp lead\n",
                    inst.id, m_config.sinkPacingMs);
        } else {
            LogWarn(VB_MEDIAOUT,
                    "AES67 send [%d]: sink pacing on but payloader not found\n",
                    inst.id);
        }
        if (pay) {
            gst_object_unref(pay);
        }
    }

    // Store the bus for polling in the watchdog thread.
    // gst_bus_add_watch() requires a running GLib main loop which fppd does
    // not have — use gst_bus_pop() polling instead.
    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));

    // Start pipeline in PLAYING state OUTSIDE the mutex — this can block
    // waiting for PipeWire and must not hold m_pipelineMutex.
    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        LogErr(VB_MEDIAOUT, "AES67 send pipeline [%d] failed to start\n", inst.id);
        WarningHolder::AddWarning(AES67::WARNING_ID_PIPELINE, AES67::WARNING_SEND_FAILED);
        // Drop back to NULL before unreffing -- elements may already hold
        // READY/PAUSED resources (sockets, threads, PipeWire connections)
        // that gst_object_unref() alone will not release.
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(bus);
        gst_object_unref(pipeline);
        return false;
    }

    // The latency-derived retune happens in the watchdog, not here: at this
    // point set_state(PLAYING) has only been *requested*, the pipeline has not
    // prerolled, and the latency query returns 0 -- which silently left the
    // shift at its configured default, defeating the whole point.

    {
        std::unique_lock<std::mutex> lock(m_pipelineMutex);
        // If a pipeline already exists for this instance id (e.g. two
        // ApplyConfig() runs interleaved), stop it properly instead of
        // erasing the map entry directly -- a raw erase() would destroy
        // the AES67Pipeline (dropping its GstElement* refs) without ever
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
        it->second.channels = inst.channels;
        it->second.ptime = inst.ptime;
        it->second.isSend = true;
        it->second.pipeline = pipeline;
        it->second.bus = bus;
        it->second.running = true;
        // The gain in the description is the one when it was built; a change
        // since then went to the pipelines already in this map, not this one.
        SetPipelineMasterVolume(pipeline, getVolume());
    }

    LogInfo(VB_MEDIAOUT, "AES67 send pipeline [%d] %s started → %s:%d (%dch, %dms ptime)\n",
            inst.id, inst.name.c_str(), inst.multicastIP.c_str(), inst.port,
            inst.channels, inst.ptime);
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline creation — Receive
// ──────────────────────────────────────────────────────────────────────────────
bool AES67Manager::CreateRecvPipeline(const AES67Instance& inst) {
    std::string nodeName = SafeNodeName(inst.name) + "_recv";

    // Build pipeline:
    //   udpsrc multicast-group=<ip> port=<port> auto-multicast=true
    //   ! application/x-rtp,media=audio,clock-rate=48000,encoding-name=L24,channels=N,payload=96
    //   ! rtpjitterbuffer latency=<ms>
    //   ! rtpL24depay
    //   ! audioconvert
    //   ! audiobuffersplit output-buffer-duration=<PIPEWIRESINK_MIN_BLOCK_MS>
    //   ! pipewiresink target-object=<node>
    //     stream-properties="props,media.class=Audio/Source,node.name=<node>"

    std::ostringstream oss;
    oss << "udpsrc multicast-group=" << inst.multicastIP
        << " port=" << inst.port
        << " auto-multicast=true";

    if (!inst.interface.empty()) {
        oss << " multicast-iface=" << inst.interface;
    }

    oss << " ! application/x-rtp,media=audio,clock-rate=" << AES67::AUDIO_RATE
        << ",encoding-name=L24,channels=" << inst.channels
        << ",payload=" << AES67::RTP_PAYLOAD_TYPE << " "
        << "! rtpjitterbuffer latency=" << inst.latency << " "
        << "! rtpL24depay "
        << "! audioconvert "
        // Re-block the packets: one 1 ms packet per pipewiresink buffer
        // underruns the graph every cycle.  See PIPEWIRESINK_MIN_BLOCK_MS.
        << "! audiobuffersplit output-buffer-duration="
        << PIPEWIRESINK_MIN_BLOCK_MS << "/1000 "
        << "! pipewiresink name=pwsink";

    std::string pipelineStr = oss.str();
    LogInfo(VB_MEDIAOUT, "AES67 recv pipeline [%d] %s: %s\n",
            inst.id, inst.name.c_str(), pipelineStr.c_str());

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
    if (error) {
        LogErr(VB_MEDIAOUT, "AES67 recv pipeline error [%d]: %s\n",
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

    // Store the bus for polling in the watchdog thread (no GLib main loop).
    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));

    // Note: the receive path runs on GStreamer's default clock.  Only the send
    // path is driven by PTP time (see CreateSendPipeline).

    // Start pipeline OUTSIDE the mutex — GStreamer state changes can block
    // waiting for PipeWire.
    GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
    if (ret == GST_STATE_CHANGE_FAILURE) {
        LogErr(VB_MEDIAOUT, "AES67 recv pipeline [%d] failed to start\n", inst.id);
        WarningHolder::AddWarning(AES67::WARNING_ID_PIPELINE, AES67::WARNING_RECV_FAILED);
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
        it->second.channels = inst.channels;
        it->second.ptime = inst.ptime;
        it->second.isSend = false;
        it->second.pipeline = pipeline;
        it->second.bus = bus;
        it->second.running = true;
    }

    LogInfo(VB_MEDIAOUT, "AES67 recv pipeline [%d] %s started ← %s:%d (%dch, %dms latency)\n",
            inst.id, inst.name.c_str(), inst.multicastIP.c_str(), inst.port,
            inst.channels, inst.latency);
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline management
// ──────────────────────────────────────────────────────────────────────────────
void AES67Manager::StopPipeline(AES67Pipeline& p) {
    if (p.pipeline) {
        gst_element_set_state(p.pipeline, GST_STATE_NULL);

        // Remove the buffer-drop probe installed by FlushSendPipelines()
        // (if any) and release our ref on the pad it was installed on.
        // Without this, the probe stays registered on the pad with
        // &p.dropCounter as userdata -- a dangling pointer once this
        // AES67Pipeline is erased from its owning map -- and the pad ref
        // taken in FlushSendPipelines() leaks.
        if (p.probeId != 0 && p.probePad) {
            gst_pad_remove_probe(p.probePad, p.probeId);
            p.probeId = 0;
        }
        if (p.probePad) {
            gst_object_unref(p.probePad);
            p.probePad = nullptr;
        }

        // Release the bus ref we stored at pipeline creation
        if (p.bus) {
            gst_object_unref(p.bus);
            p.bus = nullptr;
        }
        gst_object_unref(p.pipeline);
        p.pipeline = nullptr;
        p.running = false;
    }
}

void AES67Manager::StopAllPipelines() {
    // Extract pipelines from the maps under the lock, then release the lock
    // before calling gst_element_set_state(NULL) — state changes can block
    // on PipeWire and must not hold m_pipelineMutex.
    std::map<int, AES67Pipeline> sendCopy, recvCopy;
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
        LogDebug(VB_MEDIAOUT, "AES67Manager: Stopping send pipeline [%d]\n", id);
        StopPipeline(p);
    }

    for (auto& [id, p] : recvCopy) {
        LogDebug(VB_MEDIAOUT, "AES67Manager: Stopping recv pipeline [%d]\n", id);
        StopPipeline(p);
    }
}

// Pad probe callback: drops buffers while dropCounter > 0, passes through otherwise.
// Installed once on pipewiresrc's src pad and stays active for the pipeline's lifetime.
static GstPadProbeReturn DropBufferProbe(GstPad* pad, GstPadProbeInfo* info, gpointer userData) {
    std::atomic<gint64>* remaining = static_cast<std::atomic<gint64>*>(userData);
    if (!(info->type & GST_PAD_PROBE_TYPE_BUFFER))
        return GST_PAD_PROBE_OK;
    if (remaining->load() <= 0)
        return GST_PAD_PROBE_OK;

    GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info);
    GstClockTime dur = b ? GST_BUFFER_DURATION(b) : GST_CLOCK_TIME_NONE;
    if (!GST_CLOCK_TIME_IS_VALID(dur)) {
        // Nothing to subtract, so stop rather than drop indefinitely.  Under-
        // dropping leaves a little stale audio; over-dropping is the bug this
        // whole change exists to fix.
        remaining->store(0);
        return GST_PAD_PROBE_DROP;
    }

    // Only drop a buffer that FITS in what is left, and stop otherwise.
    // Buffers are whole graph quanta, so testing "is there budget left" and
    // subtracting afterwards overshoots by up to a quantum every time: at the
    // 21.333ms quantum of a Pi 5 at 48kHz, a 50ms budget took three buffers
    // and cut 64.00ms.  A tester measured exactly that, and it put the gap
    // back over the sink queue's depth, which is the one thing this must not
    // do.  Stopping short instead is bounded by construction -- 42.67ms at
    // that quantum, 46.44ms at 44.1kHz -- and never exceeds what was asked.
    if ((GstClockTime)remaining->load() < dur) {
        remaining->store(0);
        return GST_PAD_PROBE_OK;
    }
    remaining->fetch_sub((gint64)dur);
    return GST_PAD_PROBE_DROP;
}

void AES67Manager::SetMasterVolume(int volume) {
    std::lock_guard<std::mutex> lock(m_pipelineMutex);
    for (auto& kv : m_sendPipelines) {
        if (kv.second.pipeline) {
            SetPipelineMasterVolume(kv.second.pipeline, volume);
        }
    }
}

void AES67Manager::FlushSendPipelines() {
    std::lock_guard<std::mutex> lock(m_pipelineMutex);
    for (auto& kv : m_sendPipelines) {
        AES67Pipeline& p = kv.second;
        if (!p.pipeline || !p.running)
            continue;

        // Drop SOURCE_FLUSH_MS of audio from pipewiresrc's src pad.  This
        // discards whatever was queued in GStreamer elements between the old
        // track stopping and the new one starting, without disrupting the
        // pipeline's event flow (no flush-start/stop, no state change).
        //
        // Three call sites in GStreamerOut fire at a single track change, so
        // restart the window rather than adding to it -- the old counter was
        // reset to 10 buffers by each one, and only stayed bounded because
        // the calls happened to land within one window.  Log just the first,
        // since three identical lines per transition made this look like
        // three separate events in the logs testers sent back.
        // Three call sites in GStreamerOut fire at a single track change.
        // Re-arming the budget on each one lets a later call land mid-sequence
        // and extend the drop: a tester saw transitions alternate between
        // three and four quanta (64.00ms and 85.33ms) for one 50ms request.
        // Ignore a call while a flush is still running, so one track change
        // discards one budget's worth however many code paths announce it.
        const gint64 target = (gint64)AES67::SOURCE_FLUSH_MS * GST_MSECOND;
        if (p.dropRemainingNs.load() > 0) {
            continue;   // already flushing; probe is installed
        }
        LogInfo(VB_MEDIAOUT,
                "AES67 send pipeline [%d]: discarding up to %dms of stale audio\n",
                p.instanceId, AES67::SOURCE_FLUSH_MS);
        p.dropRemainingNs.store(target);

        // Install the probe once; subsequent calls just reset the counter.
        if (p.probeId != 0)
            continue;

        // Find pipewiresrc's src pad and install the permanent probe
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
                p.probePad = srcpad;   // takes ownership of ref
                p.probeId = gst_pad_add_probe(
                    srcpad,
                    GST_PAD_PROBE_TYPE_BUFFER,
                    DropBufferProbe,
                    &p.dropRemainingNs,
                    nullptr);
            }
            gst_object_unref(srcElem);
        }
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// GStreamer bus callback
// ──────────────────────────────────────────────────────────────────────────────
// ──────────────────────────────────────────────────────────────────────────────
// Pipeline watchdog — polls bus messages and recovers crashed pipelines.
// Called from WatchdogLoop() (every SAP_ANNOUNCE_INTERVAL_S seconds).
// fppd does not run a GLib main loop, so gst_bus_add_watch() callbacks would
// never fire.  We poll the bus manually and promote any ERROR/WARNING messages.
// ──────────────────────────────────────────────────────────────────────────────
// Restart ptp4l/phc2sys if they have died.  Nothing else supervised them: a
// link flap, an OOM kill or a stray `killall ptp4l` left FPP silently running
// with no clock discipline at all, reporting "not running" forever.
//
// Called from WatchdogLoop() alongside the pipeline watchdog, so it shares
// that thread's cadence.  Note this means PTP is only supervised while the SAP
// announcer runs (i.e. there is at least one SAP-enabled send instance).

// Trims the send stream's sample rate so the media timeline advances at exactly
// PTP rate.  See AES67Config::adaptiveResample for why this is not optional.
//
// The loop is deliberately slow and gentle.  What it is correcting is a crystal
// offset -- constant, order 100ppm -- not a fast disturbance, so it samples
// every couple of seconds and moves in small steps.  Two terms:
//
//   rate    the media clock's measured advance per unit of PTP time.  Feeding
//           that straight back (speed *= measured ratio) nulls the offset in
//           rate, which is the bulk of the correction.
//   offset  a slow pull that burns off however much lag accumulated before the
//           rate term settled, so the stream ends up at the right rate AND back
//           at the latency it started from.
void AES67Manager::DriftControlLoop() {
    LogInfo(VB_MEDIAOUT, "AES67 drift control thread started\n");

    constexpr int SAMPLE_INTERVAL_S = 2;
    // The payloader's last-emitted RTP timestamp only advances when a burst of
    // packets goes out -- one graph quantum at a time -- so sampling it
    // asynchronously quantises the reading by ~21ms.  Over a 30s endpoint
    // measurement that is +/-750ppm of noise on a signal of ~100ppm, and the
    // loop simply hunts.  Fit a slope across the whole window instead, and make
    // the window long: noise falls with both the span and the sample count.
    constexpr int WINDOW_S = 120;          // measurement baseline
    // Actuate far more slowly than we sample.  The measurement is a 120s
    // window, so a correction takes ~60s to show up in it; correcting every 2s
    // means ~30 further corrections are applied before the first is visible,
    // and the loop oscillates (measured: trim swinging +140 to -377ppm, drift
    // swinging +236 to -99ppm).  Classic dead-time instability -- the cure is
    // to make the control interval comparable to the lag, not to lower the
    // gain until the ringing is slow.
    constexpr int ACTUATE_EVERY = 15;      // iterations, i.e. every 30s
    constexpr double KP_RATE = 0.3;        // fraction of the rate error to take per step
    constexpr double KP_OFFSET = 0.00002;  // per second of accumulated lag
    constexpr double MAX_TRIM = 0.0005;    // +/-500ppm, well beyond any crystal
    constexpr double MAX_STEP = 0.00002;   // +/-20ppm per iteration

    struct Sample {
        GstClockTime clock;
        double samples;    // cumulative RTP samples emitted
    };
    struct PipelineState {
        std::deque<Sample> window;
        double cumulative = 0.0;
        guint lastTs = 0;
        GstClockTime lastClock = 0;
        bool primed = false;
        double speed = 1.0;
        int sinceActuate = 0;
    };
    std::map<int, PipelineState> state;

    while (m_driftRunning.load()) {
        for (int i = 0; i < SAMPLE_INTERVAL_S * 10 && m_driftRunning.load(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!m_driftRunning.load()) {
            break;
        }

        std::unique_lock<std::mutex> lock(m_pipelineMutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            continue;
        }

        for (auto& [id, p] : m_sendPipelines) {
            if (!p.running || !p.pipeline) {
                continue;
            }
            GstElement* drift = gst_bin_get_by_name(GST_BIN(p.pipeline), "drift");
            GstElement* pay = gst_bin_get_by_name(GST_BIN(p.pipeline), "pay");
            if (!drift || !pay) {
                if (drift) gst_object_unref(drift);
                if (pay) gst_object_unref(pay);
                continue;
            }
            GstClock* clock = gst_element_get_clock(p.pipeline);
            if (!clock) {
                gst_object_unref(drift);
                gst_object_unref(pay);
                continue;
            }

            // Measure against the RTP timestamps we actually emitted.  These
            // step by exactly one packet, so the only error is a single sample
            // (21us) over the whole window -- unlike a position query, which
            // reports the last buffer the sink handled and therefore jitters by
            // a full graph quantum (+/-10ms measured).  That jitter is ~45x the
            // drift being corrected, and an earlier version of this loop spent
            // its life chasing it into the slew limit.
            guint ts = 0;
            g_object_get(pay, "timestamp", &ts, NULL);
            GstClockTime now = gst_clock_get_time(clock);
            gst_object_unref(clock);
            gst_object_unref(pay);

            PipelineState& st = state[id];
            if (!st.primed) {
                st.lastTs = ts;
                st.lastClock = now;
                st.primed = true;
                st.window.push_back({now, 0.0});
                gst_object_unref(drift);
                continue;
            }

            double emitted = (double)((guint32)(ts - st.lastTs));   // wraps correctly
            st.lastTs = ts;

            // Reject discontinuities rather than measuring them as drift.
            // Between tracks, and whenever FlushSendPipelines() drops buffers,
            // the stream simply stops for a while; the media timeline then
            // legitimately loses time against the wall clock, which is
            // indistinguishable from a very slow clock if taken at face value.
            // Measured with five track restarts in a window it reported
            // -7500ppm and nearly a second of "lag" -- all of it gaps.
            double expected = (double)(now - st.lastClock) / 1e9 * AES67::AUDIO_RATE;
            st.lastClock = now;
            if (expected > 0 && (emitted < expected * 0.9 || emitted > expected * 1.1)) {
                LogDebug(VB_MEDIAOUT,
                         "AES67 drift [%d]: stream discontinuity (%.0f of %.0f samples), "
                         "restarting measurement\n", id, emitted, expected);
                st.window.clear();
                st.cumulative = 0.0;
                st.window.push_back({now, 0.0});
                gst_object_unref(drift);
                continue;
            }

            st.cumulative += emitted;
            st.window.push_back({now, st.cumulative});
            while (st.window.size() > 2 &&
                   (now - st.window.front().clock) > (GstClockTime)WINDOW_S * GST_SECOND) {
                st.window.pop_front();
            }
            if (st.window.size() < 3) {
                gst_object_unref(drift);
                continue;
            }

            const Sample& a = st.window.front();
            const Sample& b = st.window.back();
            double dClockS = (double)(b.clock - a.clock) / 1e9;
            if (dClockS < (double)WINDOW_S * 0.5) {
                // Not enough baseline yet to measure anything at this precision.
                gst_object_unref(drift);
                continue;
            }

            // Least-squares slope of media seconds against PTP seconds across
            // the window.  Averaging down the per-sample quantisation is the
            // whole point; endpoints alone are far too noisy.
            double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (const Sample& w : st.window) {
                double x = (double)(w.clock - a.clock) / 1e9;
                double y = (w.samples - a.samples) / (double)AES67::AUDIO_RATE;
                n += 1; sx += x; sy += y; sxx += x * x; sxy += x * y;
            }
            double denom = n * sxx - sx * sx;
            if (denom <= 0) {
                gst_object_unref(drift);
                continue;
            }
            double ratio = (n * sxy - sx * sy) / denom;   // 1.0 = locked to PTP
            double lagS = dClockS - (b.samples - a.samples) / (double)AES67::AUDIO_RATE;

            // Sign: the "speed" element plays at `speed` x rate, so it emits
            // FEWER samples as speed rises -- media time advances as 1/speed.
            // Media running slow (ratio < 1) therefore needs speed to come
            // DOWN.  Getting this backwards drives the loop straight into the
            // clamp and makes the drift worse, which is exactly what the first
            // rewrite of this loop did (-111ppm became -770ppm at +500ppm trim).
            //
            // Rate term takes a fraction of the error so the loop settles
            // rather than ringing; offset term is tiny and only bleeds off
            // accumulated lag.
            // Keep accumulating the window every iteration, but only move the
            // trim once the previous move has had time to show up.
            if (++st.sinceActuate < ACTUATE_EVERY) {
                gst_object_unref(drift);
                continue;
            }
            st.sinceActuate = 0;

            double next = st.speed * (1.0 + KP_RATE * (ratio - 1.0)) * (1.0 - KP_OFFSET * lagS);
            if (next > st.speed + MAX_STEP) next = st.speed + MAX_STEP;
            if (next < st.speed - MAX_STEP) next = st.speed - MAX_STEP;
            if (next < 1.0 - MAX_TRIM) next = 1.0 - MAX_TRIM;
            if (next > 1.0 + MAX_TRIM) next = 1.0 + MAX_TRIM;

            if (fabs(next - st.speed) > 1e-9) {
                st.speed = next;
                // "pitch" (soundtouch) exposes the rate as "rate".  The
                // previous element, "speed", accepted its property and read it
                // back while doing nothing to a live source -- so verify any
                // replacement by watching the measured drift respond, never by
                // reading the property back.
                g_object_set(drift, "rate", (gfloat)st.speed, NULL);
            }

            LogDebug(VB_MEDIAOUT,
                     "AES67 drift [%d]: over %.0fs media/PTP %.7f (%+.1f ppm), lag %+.2f ms, trim %+.1f ppm\n",
                     id, dClockS, ratio, (ratio - 1.0) * 1e6, lagS * 1000.0,
                     (st.speed - 1.0) * 1e6);
            gst_object_unref(drift);
        }
    }
    LogInfo(VB_MEDIAOUT, "AES67 drift control thread stopped\n");
}

// PTP time minus CLOCK_MONOTONIC.  This is the quantity a send pipeline's RTP
// anchor depends on: the anchor is a PTP instant frozen at build time, and the
// pipeline that has to hit it runs on the graph clock, which is a system clock
// like this one.  When the two move apart by more than drift, the anchor is
// wrong by exactly that much.
bool AES67Manager::PtpMonotonicDelta(int64_t& deltaNs) {
    std::lock_guard<std::mutex> lock(m_ptpClockMutex);
    if (!m_ptpClock) {
        return false;
    }
    const GstClockTime ptpNow = gst_clock_get_time(m_ptpClock);
    if (!GST_CLOCK_TIME_IS_VALID(ptpNow)) {
        return false;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return false;
    }
    deltaNs = (int64_t)ptpNow - (int64_t)GST_TIMESPEC_TO_TIME(ts);
    return true;
}

void AES67Manager::ResetPtpStepReference() {
    int64_t delta = 0;
    const bool have = PtpMonotonicDelta(delta);
    std::lock_guard<std::mutex> lock(m_ptpStepMutex);
    m_ptpMonotonicDeltaNs = delta;
    m_ptpMonotonicDeltaValid = have;

    // Same sample, different job: this one is the fixed point
    // ReviewPtpNoLockWarning() measures total drift against, so it is taken
    // once here -- where the anchors it describes have just been built -- and
    // never re-taken while the warning stands.
    if (m_ptpNoLockWarned.load()) {
        m_ptpNoLockBaselineNs = delta;
        m_ptpNoLockBaselineValid = have;
    }
}

// True when the PTP clock has moved out from under the anchors since the last
// sample.  Re-samples either way, so what it measures is always one watchdog
// interval of movement rather than everything since the pipelines were built.
bool AES67Manager::PtpClockStepped() {
    int64_t delta = 0;
    if (!PtpMonotonicDelta(delta)) {
        // No PTP media clock, so nothing is anchored to PTP and there is
        // nothing for a step to invalidate.
        std::lock_guard<std::mutex> lock(m_ptpStepMutex);
        m_ptpMonotonicDeltaValid = false;
        return false;
    }

    std::lock_guard<std::mutex> lock(m_ptpStepMutex);
    const bool had = m_ptpMonotonicDeltaValid;
    const int64_t previous = m_ptpMonotonicDeltaNs;
    m_ptpMonotonicDeltaNs = delta;
    m_ptpMonotonicDeltaValid = true;
    if (!had) {
        return false;
    }
    const int64_t moved = delta - previous;
    const int64_t absMoved = moved < 0 ? -moved : moved;
    if (absMoved < AES67::PTP_STEP_DETECT_NS) {
        return false;
    }
    LogWarn(VB_MEDIAOUT,
            "AES67 watchdog: PTP clock stepped %+.3f s — the RTP timelines are "
            "anchored to where it used to be\n",
            (double)moved / 1e9);
    return true;
}

// The banner, the flag the watchdog gates on, and the baseline it measures
// against all describe one fact, so they are set and cleared in one place.
//
// The baseline is not taken here.  InitPTP() runs before any pipeline exists,
// so the media clock has not been opened yet and PtpMonotonicDelta() has
// nothing to read; ResetPtpStepReference() seeds it instead, at the point
// ApplyConfig() has finished anchoring everything, which is the moment the
// baseline is supposed to describe.
void AES67Manager::RaisePtpNoLockWarning() {
    {
        std::lock_guard<std::mutex> lock(m_ptpStepMutex);
        m_ptpNoLockBaselineValid = false;
    }
    m_ptpNoLockWarned.store(true);
    WarningHolder::AddWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_NO_LOCK);
}

void AES67Manager::ClearPtpNoLockWarning() {
    m_ptpNoLockWarned.store(false);
    {
        std::lock_guard<std::mutex> lock(m_ptpStepMutex);
        m_ptpNoLockBaselineValid = false;
    }
    WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_NO_LOCK);
}

bool AES67Manager::PtpFreeRunning() const {
    return !m_ptpHwTimestamping.load() && IsPtp4lRunning();
}

void AES67Manager::ReviewPtpFreeRunningWarning() {
    bool following = false;
    if (PtpFreeRunning()) {
        RefreshPtpCache();
        std::lock_guard<std::mutex> lock(m_ptpCacheMutex);
        following = m_ptpCache.gmPresentValid && m_ptpCache.gmPresent &&
                    !IsGrandmasterPortState(m_ptpCache.portState);
    }
    if (following) {
        // Three watchdog passes, so one slow pass does not drop it.
        WarningHolder::AddWarningTimeout(3 * AES67::SAP_ANNOUNCE_INTERVAL_S,
                                         AES67::WARNING_ID_PTP,
                                         AES67::WARNING_PTP_FREE_RUNNING);
    } else {
        WarningHolder::RemoveWarning(AES67::WARNING_ID_PTP, AES67::WARNING_PTP_FREE_RUNNING);
    }
}

// WARNING_PTP_NO_LOCK says the RTP timelines were anchored to a clock that had
// not settled yet.  That stops being true on its own: ptp4l commonly reaches
// SLAVE with a usable offset a few seconds after ptpLockWaitMs ran out.
// Nothing used to notice -- the warning has no timeout, ShutdownPTP() was the
// only thing that retracted it, and PtpClockStepped() below only asks for a
// rebuild on a jump of PTP_STEP_DETECT_NS or more *within one watchdog
// interval*.  A clock that settles by slewing moves far less than that per
// interval, so the banner and the "rebuilding when it does" badge outlived the
// problem all the way to the next fppd restart.  That is what the user sees on
// an ordinary boot where the grandmaster is simply slower to appear than the
// five-second cap allows.
//
// Settling is not on its own enough to retract it, though: the anchors are
// still where InitPTP() left them, so what matters is how far the clock has
// travelled since.  Measured against the baseline taken when the warning went
// up -- see m_ptpNoLockBaselineNs for why the step detector's own reference
// cannot answer this.
//
//   moved less than a step  -> the anchors turned out fine; retract.
//   moved a step or more    -> they did not; ask for the rebuild, which
//                              retracts the warning via ShutdownPTP().
//
// Returns true when the caller should rebuild.
bool AES67Manager::ReviewPtpNoLockWarning() {
    if (!m_ptpNoLockWarned.load()) {
        return false;
    }

    std::string portState;
    const PtpSettleState settled = PtpSettledNow(&portState);
    // NoGrandmasterYet counts as an answer here.  Unlike WaitForPtpLock(),
    // this runs at least a watchdog interval after the wait gave up, which is
    // long past the point where "no announce seen" and "no announce yet" stop
    // looking the same.
    if (settled == PtpSettleState::NotSettled) {
        return false;
    }

    int64_t delta = 0;
    const bool haveDelta = PtpMonotonicDelta(delta);
    int64_t baseline = 0;
    bool haveBaseline = false;
    {
        std::lock_guard<std::mutex> lock(m_ptpStepMutex);
        baseline = m_ptpNoLockBaselineNs;
        haveBaseline = m_ptpNoLockBaselineValid;
    }

    if (haveDelta && haveBaseline) {
        const int64_t moved = delta - baseline;
        const int64_t absMoved = moved < 0 ? -moved : moved;
        if (absMoved >= AES67::PTP_STEP_DETECT_NS) {
            LogWarn(VB_MEDIAOUT,
                    "AES67 watchdog: PTP has settled (%s) but moved %+.3f s "
                    "getting there — the RTP timelines are anchored to where it "
                    "used to be\n",
                    portState.c_str(), (double)moved / 1e9);
            return true;
        }
    }

    LogInfo(VB_MEDIAOUT,
            "AES67 watchdog: PTP has settled (%s) close to where the streams "
            "were anchored — clearing the provisional-anchor warning\n",
            portState.c_str());
    ClearPtpNoLockWarning();
    // The badge this drives promises a rebuild that is no longer coming.
    m_ptpLockedAtStart.store(true);
    return false;
}

bool AES67Manager::CheckPtpWatchdog() {
    if (!m_config.ptpEnabled) {
        return false;
    }
    if (!m_ptpInitialized) {
        // Its start at apply time or a restart below failed (interface down,
        // the port briefly held).  Everything after this used to return here,
        // so PTP stayed down until someone applied the config again.
        auto now = std::chrono::steady_clock::now();
        if (m_ptpRetryDelayS > 0 && now < m_ptpRetryAt) {
            return false;
        }
        m_ptpRetryDelayS = m_ptpRetryDelayS == 0 ? 30 : std::min(m_ptpRetryDelayS * 2, 300);
        m_ptpRetryAt = now + std::chrono::seconds(m_ptpRetryDelayS);
        LogInfo(VB_MEDIAOUT, "AES67 watchdog: PTP is not running, starting it\n");
        if (!InitPTP()) {
            LogWarn(VB_MEDIAOUT, "AES67 watchdog: PTP start failed, trying again in %ds\n", m_ptpRetryDelayS);
            return false;
        }
        m_ptpRetryDelayS = 0;
        // The streams were built without it (or against the ptp4l that died):
        // build them again on the clock that is disciplined now.
        LogInfo(VB_MEDIAOUT, "AES67 watchdog: PTP started, rebuilding the streams on it\n");
        return true;
    }

    if (!IsPtp4lRunning()) {
        LogWarn(VB_MEDIAOUT, "AES67 watchdog: ptp4l is gone — restarting PTP\n");
        // Tear down first: InitPTP() is a no-op while m_ptpInitialized is set,
        // and phc2sys must not be left pointed at a dead daemon.
        ShutdownPTP();
        if (InitPTP()) {
            LogInfo(VB_MEDIAOUT, "AES67 watchdog: ptp4l restarted\n");
        } else {
            // Retried on the next passes; see above.
            m_ptpRetryDelayS = 0;
            LogErr(VB_MEDIAOUT, "AES67 watchdog: ptp4l restart failed\n");
        }
        // A fresh ptp4l may have stepped the clock on its way back to lock, and
        // the reference we were holding describes the old one either way.
        ResetPtpStepReference();
        return false;
    }

    ReviewPtpFreeRunningWarning();

    // A clock that locks *after* the pipelines were built breaks them exactly
    // as the cold-boot race did (issue #2848): the grandmaster that boots
    // slower than the Pi, or a BMCA changeover to a device on a different
    // epoch.  rtpL24pay latches timestamp-offset on the segment, so there is
    // no re-anchoring in place -- the only fix is to build them again, which
    // is cheap and is what the under-delivery path already does 90 seconds
    // later.  This just gets there without waiting for the symptom.
    if (PtpClockStepped()) {
        return true;
    }

    // No step, but the clock may still have quietly settled since the streams
    // started -- in which case a warning is standing that nothing else will
    // ever take down.
    return ReviewPtpNoLockWarning();
}

bool AES67Manager::PollPipelinesWatchdog() {
    bool needsRebuild = false;

    {  // scope for pipeline mutex
    std::lock_guard<std::mutex> lock(m_pipelineMutex);

    auto checkPipelines = [this, &needsRebuild](std::map<int, AES67Pipeline>& pipelines, const char* direction) {
        for (auto& kv : pipelines) {
            AES67Pipeline& p = kv.second;
            if (!p.pipeline || !p.running) continue;

            // Drain bus messages (error, warning, state changes)
            if (p.bus) {
                GstMessage* msg;
                while ((msg = gst_bus_pop(p.bus)) != nullptr) {
                    switch (GST_MESSAGE_TYPE(msg)) {
                        case GST_MESSAGE_ERROR: {
                            GError* err = nullptr; gchar* dbg = nullptr;
                            gst_message_parse_error(msg, &err, &dbg);
                            LogErr(VB_MEDIAOUT,
                                   "AES67 %s pipeline [%d] bus error: %s\n",
                                   direction, p.instanceId, err->message);
                            p.errorMessage = std::string("GStreamer error: ") + err->message;
                            p.busError = true;
                            g_error_free(err); g_free(dbg);
                            break;
                        }
                        case GST_MESSAGE_WARNING: {
                            GError* err = nullptr; gchar* dbg = nullptr;
                            gst_message_parse_warning(msg, &err, &dbg);
                            LogWarn(VB_MEDIAOUT,
                                    "AES67 %s pipeline [%d] bus warning: %s\n",
                                    direction, p.instanceId, err->message);
                            g_error_free(err); g_free(dbg);
                            break;
                        }
                        default: break;
                    }
                    gst_message_unref(msg);
                }
            }

            // Already known dead; the bus-error backoff below decides when it
            // is rebuilt, and the stall checks would only bypass it.
            if (p.busError) continue;

            // Check current pipeline state
            GstState curState = GST_STATE_NULL, pendingState = GST_STATE_VOID_PENDING;
            gst_element_get_state(p.pipeline, &curState, &pendingState, 0 /* no blocking */);

            if (curState != GST_STATE_PLAYING && pendingState != GST_STATE_PLAYING) {
                // Don't attempt recovery while holding m_pipelineMutex —
                // gst_element_set_state can block on PipeWire indefinitely.
                // Just flag for a full rebuild instead.
                LogWarn(VB_MEDIAOUT,
                        "AES67 %s pipeline [%d] is in %s state — flagging for rebuild\n",
                        direction, p.instanceId,
                        gst_element_state_get_name(curState));
                p.running = false;
                p.errorMessage = "Watchdog: not in PLAYING state";
                needsRebuild = true;
            } else if (p.isSend) {
                // Zombie detection for send pipelines: check if udpsink
                // is actually pushing bytes.  pipewiresrc can lose its
                // PipeWire socket connection (e.g. PipeWire restart) while
                // GStreamer still reports PLAYING — producing no output.
                GstElement* usink = gst_bin_get_by_name(GST_BIN(p.pipeline), "usink");
                if (usink) {
                    guint64 bytesSent = 0;
                    g_object_get(usink, "bytes-served", &bytesSent, NULL);
                    gst_object_unref(usink);

                    // Retune the pacing shift once, when the pipeline has
                    // actually prerolled and can answer a latency query.  The
                    // presentation lead is (shift - latency), and latency is
                    // one graph quantum -- 21.3ms at 1024/48000 but 42.7ms at
                    // 2048.  A fixed 40ms shift is comfortably positive on the
                    // first and negative on the second, and negative means a
                    // conformant receiver discards every packet.
                    if (!p.pacingTuned) {
                        auto sit = m_sinkPacingShift.find(p.instanceId);
                        if (sit != m_sinkPacingShift.end() && sit->second) {
                            GstQuery* lq = gst_query_new_latency();
                            if (gst_element_query(p.pipeline, lq)) {
                                gboolean live = FALSE;
                                GstClockTime minL = 0, maxL = 0;
                                gst_query_parse_latency(lq, &live, &minL, &maxL);
                                if (GST_CLOCK_TIME_IS_VALID(minL) && minL > 0) {
                                    const GstClockTime want =
                                        minL + 16 * GST_MSECOND;
                                    const GstClockTime cur =
                                        sit->second->load(
                                            std::memory_order_relaxed);
                                    const GstClockTime shift =
                                        std::max(want, cur);
                                    if (shift != cur) {
                                        sit->second->store(
                                            shift, std::memory_order_relaxed);
                                        GstElement* us2 = gst_bin_get_by_name(
                                            GST_BIN(p.pipeline), "usink");
                                        if (us2) {
                                            g_object_set(us2, "ts-offset",
                                                         -(gint64)shift, NULL);
                                            gst_object_unref(us2);
                                        }
                                    }
                                    LogInfo(VB_MEDIAOUT,
                                            "AES67 send [%d]: pipeline latency %.1fms, timestamp lead %.1fms\n",
                                            p.instanceId,
                                            (double)minL / GST_MSECOND,
                                            (double)shift / GST_MSECOND);
                                    p.pacingTuned = true;
                                }
                            }
                            gst_query_unref(lq);
                        }
                    }

                    // Sink-pacing diagnostics.  The queue is the whole reason
                    // pacing can be done without starving the source, so its
                    // depth is what explains a stream that paces correctly for
                    // a minute and then reverts to bursting: empty means the
                    // sink is starved and every buffer arrives past its send
                    // time, full means backpressure has reached pipewiresrc and
                    // audio is being dropped there.  No element by this name
                    // exists unless sink pacing is on, so this costs nothing
                    // and needs no lock on the config.
                    // Whether the rate matcher is actually correcting is a
                    // readable fact here, not an inference -- which is the
                    // whole reason it was chosen over "speed" and "pitch".
                    // At ~56ppm this should climb by ~2.7 samples/s.
                    GstElement* rm = gst_bin_get_by_name(GST_BIN(p.pipeline),
                                                         "ratematch");
                    if (rm) {
                        guint64 added = 0, dropped = 0, in = 0, out = 0;
                        g_object_get(rm, "add", &added, "drop", &dropped,
                                     "in", &in, "out", &out, NULL);
                        gst_object_unref(rm);
                        LogInfo(VB_MEDIAOUT,
                                "AES67 send [%d] ratematch: in %llu out %llu, added %llu dropped %llu\n",
                                p.instanceId, (unsigned long long)in,
                                (unsigned long long)out,
                                (unsigned long long)added,
                                (unsigned long long)dropped);
                    }

                    GstElement* sinkq = gst_bin_get_by_name(GST_BIN(p.pipeline),
                                                            "sinkq");
                    if (sinkq) {
                        guint qBuffers = 0;
                        guint64 qTime = 0;
                        g_object_get(sinkq, "current-level-buffers", &qBuffers,
                                     "current-level-time", &qTime, NULL);
                        gst_object_unref(sinkq);
                        LogInfo(VB_MEDIAOUT,
                                "AES67 send [%d] pacing: queue %u buffers / %llums, +%llu bytes since last check\n",
                                p.instanceId, qBuffers,
                                (unsigned long long)(qTime / GST_MSECOND),
                                (unsigned long long)(bytesSent - p.lastByteCount));
                    }

                    // Compare throughput against what this instance should
                    // be emitting.  Payload is ptime worth of 24-bit frames,
                    // and at nominal that is AUDIO_RATE * 3 * channels bytes a
                    // second regardless of ptime.  bytes-served counts whole
                    // RTP packets, though, so each packet's 12-byte header is
                    // in it too: leaving that out had a healthy stream read
                    // 104% at 1ms ptime (101% at 4ms), and a stream delivering
                    // 94% of its audio read 98% and never tripped the check.
                    const auto nowT = std::chrono::steady_clock::now();
                    if (p.lastByteTime.time_since_epoch().count() != 0 &&
                        bytesSent > p.lastByteCount) {
                        const double secs =
                            std::chrono::duration<double>(nowT - p.lastByteTime)
                                .count();
                        constexpr double RTP_HEADER_BYTES = 12.0;
                        const double expected =
                            (double)AES67::AUDIO_RATE * 3.0 * p.channels +
                            (p.ptime > 0 ? RTP_HEADER_BYTES * 1000.0 / p.ptime : 0.0);
                        if (secs > 5.0 && expected > 0) {
                            const double got =
                                (double)(bytesSent - p.lastByteCount) / secs;
                            // 95%, not something looser: the degradation
                            // settles at 89-94% of nominal, so an 85% trigger
                            // sat below every case actually observed and would
                            // never have fired.  A healthy stream measures
                            // 100.0% consistently, so the margin is real, and
                            // three consecutive checks means ~90s of sustained
                            // under-delivery -- far longer than the brief dip a
                            // track change produces.
                            if (got < expected * 0.95) {
                                p.lowRateCount++;
                                LogWarn(VB_MEDIAOUT,
                                        "AES67 %s pipeline [%d] under-delivering: %.0f of %.0f B/s (%.0f%%), check %d\n",
                                        direction, p.instanceId, got, expected,
                                        100.0 * got / expected, p.lowRateCount);
                                if (p.lowRateCount >= 3) {
                                    p.running = false;
                                    p.errorMessage =
                                        "Watchdog: sustained under-delivery";
                                    needsRebuild = true;
                                }
                            } else {
                                p.lowRateCount = 0;
                            }
                        }
                    }
                    p.lastByteTime = nowT;

                    if (bytesSent == p.lastByteCount) {
                        p.stallCount++;
                        if (p.stallCount >= 2) {
                            LogWarn(VB_MEDIAOUT,
                                    "AES67 %s pipeline [%d] stalled (bytes-sent=%llu for %d checks) — scheduling rebuild\n",
                                    direction, p.instanceId, (unsigned long long)bytesSent, p.stallCount);
                            p.running = false;
                            p.errorMessage = "Watchdog: pipeline stalled";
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

    // An ERROR stops the pipeline's streaming for good, and a receive
    // pipeline has nothing else that would ever notice.  The first one
    // rebuilds at once; one that keeps coming back waits 30s, 60s, ... up to
    // 8 minutes between rebuilds, and the count starts over after 10 quiet
    // minutes.  A stream that failed to start at all is never stored, so
    // nothing above sees it; it is retried on the same backoff.
    {
        const auto now = std::chrono::steady_clock::now();
        std::vector<AES67Pipeline*> errored;
        for (auto* pipelines : { &m_sendPipelines, &m_recvPipelines }) {
            for (auto& kv : *pipelines) {
                if (kv.second.pipeline && kv.second.busError) {
                    errored.push_back(&kv.second);
                }
            }
        }
        if (m_errorRebuilds > 0 && now - m_lastErrorRebuild > std::chrono::minutes(10)) {
            m_errorRebuilds = 0;
        }
        if (!errored.empty() || m_failedStarts > 0) {
            const auto wait = std::chrono::seconds(30) * (1 << std::min(std::max(m_errorRebuilds - 1, 0), 4));
            if (needsRebuild || m_errorRebuilds == 0 || now - m_lastErrorRebuild >= wait) {
                if (!needsRebuild) {
                    m_errorRebuilds++;
                    m_lastErrorRebuild = now;
                }
                needsRebuild = true;
                for (AES67Pipeline* p : errored) {
                    p->running = false;
                }
                LogWarn(VB_MEDIAOUT, "AES67 watchdog: %d pipeline(s) stopped on a bus error, "
                        "%d failed to start\n",
                        (int)errored.size(), m_failedStarts);
            } else {
                LogWarn(VB_MEDIAOUT,
                        "AES67 watchdog: %d pipeline(s) stopped on a bus error, %d failed to start, "
                        "rebuilding in %llds (error rebuild %d)\n",
                        (int)errored.size(), m_failedStarts,
                        (long long)std::chrono::duration_cast<std::chrono::seconds>(
                            wait - (now - m_lastErrorRebuild)).count(),
                        m_errorRebuilds + 1);
            }
        }
    }

    // If any pipeline needs rebuilding, re-apply config.
    // ApplyConfig() tears down all pipelines and recreates them with fresh
    // PipeWire connections.
    if (needsRebuild) {
        LogWarn(VB_MEDIAOUT, "AES67 watchdog: triggering full pipeline rebuild\n");
    }
    }  // end pipeline mutex scope

    return needsRebuild;
}

// ──────────────────────────────────────────────────────────────────────────────
// Network helpers
// ──────────────────────────────────────────────────────────────────────────────
std::string AES67Manager::GetInterfaceIP(const std::string& iface) {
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
            if (!iface.empty()) break;  // found the specific interface
        }
    }

    freeifaddrs(addrs);
    return result;
}

std::string AES67Manager::SafeNodeName(const std::string& name) {
    std::string result = "aes67_";
    for (char c : name) {
        if (std::isalnum(c) || c == '_') {
            result += std::tolower(c);
        } else {
            result += '_';
        }
    }
    return result;
}

// ──────────────────────────────────────────────────────────────────────────────
// SAP Announcer — RFC 2974 compliant
// Replaces external fpp_aes67_sap Python daemon
// ──────────────────────────────────────────────────────────────────────────────
uint16_t AES67Manager::ComputeSAPHash(const std::string& sdp) {
    // RFC 2974 §6: the message id hash identifies "the precise version of this
    // announcement" and MUST change when the payload changes.  It is therefore
    // computed over the SDP text, not over the instance: an announcement whose
    // refclk we corrected but whose hash stayed put is discarded as a repeat by
    // a compliant receiver, which is how a stale ts-refclk survives forever.
    //
    // Session *identity* is carried by the SDP o= line (stable sess-id, rising
    // sess-version), so a changed hash reads as "this session was modified",
    // not as a second session.
    uint32_t hash = 2166136261u;
    for (char c : sdp) {
        hash ^= (uint32_t)(unsigned char)c;
        hash *= 16777619u;
    }
    return (uint16_t)(hash & 0xFFFF);
}

// Monotonic SDP o= version.  Seeded from the wall clock so it keeps rising
// across fppd restarts -- a receiver that has cached version N ignores a
// re-announcement numbered below it.
void AES67Manager::LoadSDPVersion() {
    if (m_sdpVersionPath.empty()) {
        m_sdpVersionPath = getFPPMediaDir("/config/.aes67-sdp-version");
    }
    std::ifstream f(m_sdpVersionPath);
    if (!f.is_open()) {
        return;
    }
    std::string key;
    uint64_t ver = 0;
    f >> key >> ver;
    if (!key.empty() && ver > 0) {
        m_sdpBodyKey = key;
        m_lastSdpVersion.store((uint32_t)ver, std::memory_order_relaxed);
    }
}

void AES67Manager::SaveSDPVersion() {
    if (m_sdpVersionPath.empty()) {
        return;
    }
    std::ofstream f(m_sdpVersionPath, std::ios::trunc);
    if (f.is_open()) {
        f << m_sdpBodyKey << " " << m_lastSdpVersion.load(std::memory_order_relaxed) << "\n";
    }
}

// Returns the version to stamp on this announcement.  Same body as last time =
// same version, so the SDP (and therefore the SAP msg id hash derived from it)
// is byte-identical and receivers see one continuing session rather than a new
// one per restart.
uint32_t AES67Manager::SDPVersionFor(const std::string& body) {
    if (m_sdpVersionPath.empty()) {
        LoadSDPVersion();
    }

    uint32_t h = 2166136261u;
    for (char c : body) {
        h ^= (uint32_t)(unsigned char)c;
        h *= 16777619u;
    }
    char keyBuf[16];
    snprintf(keyBuf, sizeof(keyBuf), "%08x", h);
    std::string key(keyBuf);

    if (key == m_sdpBodyKey) {
        uint32_t existing = m_lastSdpVersion.load(std::memory_order_relaxed);
        if (existing > 0) {
            return existing;
        }
    }

    uint32_t v = NextSDPVersion();
    m_sdpBodyKey = key;
    SaveSDPVersion();
    LogInfo(VB_MEDIAOUT, "AES67 SAP: announcement content changed, SDP version now %u\n", v);
    return v;
}

uint32_t AES67Manager::NextSDPVersion() {
    uint32_t candidate = (uint32_t)time(nullptr);
    uint32_t prev = m_lastSdpVersion.load(std::memory_order_relaxed);
    uint32_t next;
    do {
        next = (candidate > prev) ? candidate : prev + 1;
    } while (!m_lastSdpVersion.compare_exchange_weak(prev, next, std::memory_order_relaxed));
    return next;
}

std::string AES67Manager::BuildSDP(const AES67Instance& inst,
                                    const std::string& sourceIP,
                                    const std::string& ptpClockId,
                                    uint32_t sdpVersion) {
    // AES67-compliant SDP — unique session ID per device + stream.
    // Combine source IP, stream name, multicast IP, and port so that
    // different FPP boxes (or different streams on the same box) always
    // produce distinct o= lines.
    std::string key = sourceIP + ":" + inst.name + ":" +
                      inst.multicastIP + ":" + std::to_string(inst.port);
    // FNV-1a hash → deterministic, stable across restarts, unique per key
    uint32_t h = 2166136261u;
    for (char c : key) {
        h ^= (uint32_t)(unsigned char)c;
        h *= 16777619u;
    }
    int sessionId = (int)(h & 0x3FFFFFFFu);  // 30-bit positive value

    // o=<user> <sess-id> <sess-version> ...  RFC 4566: sess-id identifies the
    // session and must stay put for its lifetime; sess-version rises each time
    // the description is modified, which is how a receiver knows to re-read a
    // session it already has (e.g. after BMCA changed the ts-refclk).
    std::ostringstream sdp;
    sdp << "v=0\r\n"
        << "o=- " << sessionId << " " << sdpVersion << " IN IP4 " << sourceIP << "\r\n"
        << "s=" << inst.sessionName << "\r\n"
        << "c=IN IP4 " << inst.multicastIP << "/" << AES67::AUDIO_RTP_TTL << "\r\n"
        << "t=0 0\r\n"
        << "m=audio " << inst.port << " RTP/AVP " << AES67::RTP_PAYLOAD_TYPE << "\r\n"
        << "a=rtpmap:" << AES67::RTP_PAYLOAD_TYPE << " L24/"
        << AES67::AUDIO_RATE << "/" << inst.channels << "\r\n"
        << "a=sendonly\r\n"
        << "a=ptime:" << inst.ptime << "\r\n"
        << "a=ts-refclk:ptp=IEEE1588-2008:" << ptpClockId << ":0\r\n"
        << "a=mediaclk:direct=0\r\n";
    // NOTE: AES67 requires a=mediaclk:direct, and "direct=0" asserts that the
    // RTP timestamp is derived directly from the reference clock with zero
    // offset.  That is not yet true here -- the payloader's timestamps come
    // from the pipeline's monotonic clock with its own start offset, so the
    // rate is PTP-locked but the phase is arbitrary.  Making the assertion
    // true needs a GstPtpClock on the send pipeline plus an explicit
    // rtpL24pay timestamp-offset derived from PTP time.

    return sdp.str();
}

// Filename to offer for a downloaded .sdp.  Not SafeNodeName(): that prefixes
// "aes67_" for the PipeWire node namespace, and instance names usually already
// start with "AES67", which produced aes67_aes67_stream_1.sdp.
static std::string SDPFileName(const AES67Instance& inst) {
    std::string base;
    for (char c : inst.name) {
        if (std::isalnum((unsigned char)c) || c == '_' || c == '-') {
            base += (char)std::tolower((unsigned char)c);
        } else if (!base.empty() && base.back() != '_') {
            base += '_';
        }
    }
    while (!base.empty() && base.back() == '_') {
        base.pop_back();
    }
    if (base.empty()) {
        base = "aes67_" + std::to_string(inst.id);
    }
    return base + ".sdp";
}

std::string AES67Manager::ExportSDPFor(const AES67Instance& inst,
                                       const AES67Config& cfg) {
    // Same refclk rule as the announcer: advertise the domain's grandmaster,
    // not our own identity, and fall back to our own only when BMCA has not
    // settled or PTP is off.
    std::string gm = GetActiveGrandmasterId();
    std::string ptpClockId = gm.empty() ? GetPTPClockId() : gm;
    std::string sourceIP = GetInterfaceIP(inst.interface.empty() ?
                                          cfg.ptpInterface : inst.interface);

    // Reuse whatever version the announcer last stamped so an exported file
    // and the SAP announcement describe the same revision of the session.
    // Not SDPVersionFor(): that mints a new version and rewrites the version
    // file, and a GET must not renumber the sessions being announced.  With
    // SAP off, or before the first announcement, there is no version to match
    // and 1 will do -- sess-version only ever gets compared against an earlier
    // reading of the same session.
    uint32_t version = m_lastSdpVersion.load(std::memory_order_relaxed);
    if (version == 0) {
        version = 1;
    }
    return BuildSDP(inst, sourceIP, ptpClockId, version);
}

std::vector<uint8_t> AES67Manager::BuildSAPPacket(const std::string& sourceIP,
                                                   uint16_t msgIdHash,
                                                   const std::string& sdp,
                                                   bool isDeletion) {
    // RFC 2974 SAP packet:
    //   Byte 0: V=1 (bits 7-5), A=0 (bit 4), R=0 (bit 3), T=isDeletion (bit 2),
    //           E=0 (bit 1), C=0 (bit 0)
    //   Byte 1: Auth length = 0
    //   Bytes 2-3: Message ID hash (network byte order)
    //   Bytes 4-7: Originating source (IPv4)
    //   Payload type: "application/sdp\0"
    //   SDP data

    std::string payloadType = "application/sdp";

    uint8_t header0 = (AES67::SAP_VERSION << 5);  // V=1
    if (isDeletion) {
        header0 |= 0x04;  // T=1 (deletion)
    }

    // Parse source IP
    struct in_addr srcAddr;
    inet_pton(AF_INET, sourceIP.c_str(), &srcAddr);

    std::vector<uint8_t> packet;
    packet.push_back(header0);
    packet.push_back(0);  // auth length
    packet.push_back((msgIdHash >> 8) & 0xFF);
    packet.push_back(msgIdHash & 0xFF);

    // Source IP (4 bytes, network order)
    uint8_t* ipBytes = (uint8_t*)&srcAddr.s_addr;
    packet.push_back(ipBytes[0]);
    packet.push_back(ipBytes[1]);
    packet.push_back(ipBytes[2]);
    packet.push_back(ipBytes[3]);

    // Payload type string + NUL
    for (char c : payloadType) {
        packet.push_back((uint8_t)c);
    }
    packet.push_back(0);

    // SDP data
    for (char c : sdp) {
        packet.push_back((uint8_t)c);
    }

    return packet;
}

void AES67Manager::SAPAnnounceLoop() {
    LogInfo(VB_MEDIAOUT, "AES67 SAP announcer thread started\n");

    // Create UDP socket for SAP multicast
    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        LogErr(VB_MEDIAOUT, "AES67 SAP: Failed to create socket: %s\n", FPPstrerror(errno));
        return;
    }

    // Set TTL
    int ttl = AES67::SAP_TTL;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    // Set multicast interface if specified
    if (!m_config.ptpInterface.empty()) {
        std::string ifIP = GetInterfaceIP(m_config.ptpInterface);
        struct in_addr localAddr;
        inet_pton(AF_INET, ifIP.c_str(), &localAddr);
        setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &localAddr, sizeof(localAddr));
    }

    struct sockaddr_in sapAddr;
    memset(&sapAddr, 0, sizeof(sapAddr));
    sapAddr.sin_family = AF_INET;
    sapAddr.sin_port = htons(AES67::SAP_PORT);
    inet_pton(AF_INET, AES67::SAP_MCAST_ADDRESS, &sapAddr.sin_addr);

    // SDP's ts-refclk must identify the domain's actual grandmaster (RFC 7273),
    // not this node's own identity — otherwise a follower incorrectly
    // advertises itself as the clock source.  Fall back to our own derived
    // ID only if PTP is disabled or ptp4l hasn't selected a grandmaster yet.
    auto queryPtpClockId = [this]() -> std::string {
        std::string gm = GetActiveGrandmasterId();
        return gm.empty() ? GetPTPClockId() : gm;
    };

    // Build all SAP packets for send instances
    struct SAPEntry {
        uint16_t hash;
        std::vector<uint8_t> announcePacket;
        std::vector<uint8_t> deletePacket;
    };
    // Senders held idle because nothing feeds them are not on the wire, so
    // they must not be announced -- a receiver that subscribes to an announced
    // stream carrying no packets has no way to tell that from a broken sender.
    // Snapshotted here rather than read per announce: ApplyConfig() restarts
    // this thread whenever the set can change.
    std::set<int> heldSenders;
    {
        std::lock_guard<std::mutex> lock(m_pipelineMutex);
        for (const auto& [id, d] : m_deferredSenders) {
            heldSenders.insert(id);
        }
    }

    auto buildEntries = [this, &heldSenders](const std::string& ptpClockId) -> std::vector<SAPEntry> {
        std::vector<SAPEntry> result;

        // Version the announcement by what is in it.  Building the bodies with
        // a fixed placeholder version first gives a stable key to compare
        // against the last announcement -- see SDPVersionFor().
        std::string bodyKey;
        for (const auto& inst : m_config.instances) {
            if (!inst.enabled || !inst.sapEnabled) continue;
            if (inst.mode != "send" && inst.mode != "both") continue;
            if (heldSenders.count(inst.id)) continue;
            std::string sourceIP = GetInterfaceIP(inst.interface.empty() ?
                                                  m_config.ptpInterface : inst.interface);
            bodyKey += BuildSDP(inst, sourceIP, ptpClockId, 0);
        }
        uint32_t sdpVersion = SDPVersionFor(bodyKey);

        for (const auto& inst : m_config.instances) {
            if (!inst.enabled) continue;
            if (!inst.sapEnabled) continue;
            if (inst.mode != "send" && inst.mode != "both") continue;
            if (heldSenders.count(inst.id)) continue;

            std::string sourceIP = GetInterfaceIP(inst.interface.empty() ?
                                                  m_config.ptpInterface : inst.interface);
            std::string sdp = BuildSDP(inst, sourceIP, ptpClockId, sdpVersion);
            uint16_t hash = ComputeSAPHash(sdp);

            SAPEntry entry;
            entry.hash = hash;
            entry.announcePacket = BuildSAPPacket(sourceIP, hash, sdp, false);
            entry.deletePacket = BuildSAPPacket(sourceIP, hash, sdp, true);
            result.push_back(entry);
        }
        return result;
    };

    std::string ptpClockId = queryPtpClockId();
    std::vector<SAPEntry> entries = buildEntries(ptpClockId);

    if (entries.empty()) {
        LogWarn(VB_MEDIAOUT, "AES67 SAP: No SAP-enabled send instances — announcer has nothing to send\n");
    } else {
        LogInfo(VB_MEDIAOUT, "AES67 SAP: Announcing %d stream(s) to %s:%d every %ds\n",
                (int)entries.size(), AES67::SAP_MCAST_ADDRESS, AES67::SAP_PORT,
                AES67::SAP_ANNOUNCE_INTERVAL_S);
    }

    auto announceAll = [&]() {
        for (const auto& entry : entries) {
            ssize_t sent = sendto(sock, entry.announcePacket.data(), entry.announcePacket.size(), 0,
                                  (struct sockaddr*)&sapAddr, sizeof(sapAddr));
            if (sent < 0) {
                LogErr(VB_MEDIAOUT, "AES67 SAP: sendto failed: %s\n", FPPstrerror(errno));
            }
        }
    };

    // Rebuild and re-announce immediately when BMCA changes the refclk, rather
    // than letting a wrong ts-refclk stand for the rest of the announce cycle.
    auto refreshRefclk = [&]() -> bool {
        std::string current = queryPtpClockId();
        if (current == ptpClockId) {
            return false;
        }
        LogInfo(VB_MEDIAOUT, "AES67 SAP: PTP refclk changed (%s -> %s), rebuilding SDP\n",
                ptpClockId.c_str(), current.c_str());
        ptpClockId = current;
        // The rebuilt entries carry a new msg id hash (it is derived from the
        // SDP text).  We deliberately do NOT delete the old hash first: the
        // o= sess-id is unchanged, so a receiver reads this as a modification
        // of a session it already has, whereas a deletion could make it tear
        // the stream down for the moment before the new announcement lands.
        entries = buildEntries(ptpClockId);
        return true;
    };

    // Announce loop
    auto threadStart = std::chrono::steady_clock::now();
    while (m_sapAnnounceRunning.load()) {
        refreshRefclk();
        announceAll();

        // Sleep for SAP_ANNOUNCE_INTERVAL_S, checking shutdown flag every second.
        //
        // ptp4l needs several seconds after startup to finish BMCA and adopt an
        // upstream master; until then it reports itself as its own grandmaster.
        // Poll every second through that window so the corrected refclk goes out
        // within a second of the election settling instead of up to a full
        // announce interval later.  Results are cached (PTP_QUERY_CACHE_MS), so
        // this is one pmc query per second at worst, and only for a minute.
        for (int i = 0; i < AES67::SAP_ANNOUNCE_INTERVAL_S && m_sapAnnounceRunning.load(); i++) {
            std::this_thread::sleep_for(std::chrono::seconds(1));

            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now() - threadStart).count();
            if (elapsed < AES67::PTP_CONVERGENCE_WINDOW_S && m_sapAnnounceRunning.load()) {
                if (refreshRefclk()) {
                    announceAll();
                }
            }
        }

        // Pipeline recovery and PTP supervision run in WatchdogLoop(), which
        // doesn't depend on anything announcing.
    }

    // Send deletion packets on shutdown
    for (const auto& entry : entries) {
        sendto(sock, entry.deletePacket.data(), entry.deletePacket.size(), 0,
               (struct sockaddr*)&sapAddr, sizeof(sapAddr));
    }

    close(sock);
    LogInfo(VB_MEDIAOUT, "AES67 SAP announcer thread stopped (deletion packets sent)\n");
}

// ──────────────────────────────────────────────────────────────────────────────
// SAP Receiver — listens for remote AES67 announcements
// ──────────────────────────────────────────────────────────────────────────────
void AES67Manager::SAPReceiveLoop() {
    LogInfo(VB_MEDIAOUT, "AES67 SAP receiver thread started\n");

    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        LogErr(VB_MEDIAOUT, "AES67 SAP recv: Failed to create socket: %s\n", FPPstrerror(errno));
        return;
    }

    // Allow address reuse
    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    // Bind to SAP port
    struct sockaddr_in bindAddr;
    memset(&bindAddr, 0, sizeof(bindAddr));
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_port = htons(AES67::SAP_PORT);
    bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr*)&bindAddr, sizeof(bindAddr)) < 0) {
        LogErr(VB_MEDIAOUT, "AES67 SAP recv: bind failed: %s\n", FPPstrerror(errno));
        close(sock);
        return;
    }

    // Join SAP multicast group
    struct ip_mreq mreq;
    inet_pton(AF_INET, AES67::SAP_MCAST_ADDRESS, &mreq.imr_multiaddr);

    if (!m_config.ptpInterface.empty()) {
        std::string ifIP = GetInterfaceIP(m_config.ptpInterface);
        inet_pton(AF_INET, ifIP.c_str(), &mreq.imr_interface);
    } else {
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    }

    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        LogWarn(VB_MEDIAOUT, "AES67 SAP recv: join multicast failed: %s\n", FPPstrerror(errno));
    }

    // Set receive timeout so we can check the shutdown flag
    struct timeval tv;
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[4096];
    while (m_sapRecvRunning.load()) {
        struct sockaddr_in senderAddr;
        socklen_t addrLen = sizeof(senderAddr);

        ssize_t n = recvfrom(sock, buf, sizeof(buf), 0,
                             (struct sockaddr*)&senderAddr, &addrLen);
        if (n <= 0) continue;  // timeout or error

        char senderIP[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &senderAddr.sin_addr, senderIP, sizeof(senderIP));

        HandleSAPPacket(buf, (size_t)n, senderIP);
    }

    // Leave multicast group
    setsockopt(sock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    close(sock);
    LogInfo(VB_MEDIAOUT, "AES67 SAP receiver thread stopped\n");
}

void AES67Manager::HandleSAPPacket(const uint8_t* data, size_t len,
                                    const std::string& senderAddr) {
    // Minimum SAP header: 8 bytes (4 header + 4 source IP)
    if (len < 8) return;

    uint8_t header0 = data[0];
    int version = (header0 >> 5) & 0x07;
    bool isDeletion = (header0 & 0x04) != 0;
    // bool isIPv6 = (header0 & 0x10) != 0;  // A bit — we only handle IPv4

    if (version != AES67::SAP_VERSION) return;

    uint16_t msgIdHash = ((uint16_t)data[2] << 8) | data[3];

    // Skip auth data
    uint8_t authLen = data[1];
    size_t payloadStart = 8 + authLen * 4;
    if (payloadStart >= len) return;

    // Find end of payload type string (NUL terminated)
    size_t sdpStart = payloadStart;
    while (sdpStart < len && data[sdpStart] != 0) {
        sdpStart++;
    }
    sdpStart++;  // skip NUL
    if (sdpStart >= len) return;

    // Ignore our own announcements
    std::string ourIP = GetInterfaceIP(m_config.ptpInterface);
    if (senderAddr == ourIP) return;

    const auto key = std::make_pair(senderAddr, msgIdHash);
    if (isDeletion) {
        std::lock_guard<std::mutex> lock(m_discoveredMutex);
        auto it = m_discoveredStreams.find(key);
        if (it != m_discoveredStreams.end()) {
            LogInfo(VB_MEDIAOUT, "AES67 SAP: Stream deleted: %s\n",
                    it->second.sessionName.c_str());
            m_discoveredStreams.erase(it);
        }
        return;
    }

    // Parse SDP for stream info
    std::string sdp((const char*)data + sdpStart, len - sdpStart);
    auto clamp = [](std::string v) {
        if (v.size() > AES67::MAX_SAP_FIELD_LEN) {
            v.resize(AES67::MAX_SAP_FIELD_LEN);
        }
        return v;
    };

    SAPDiscoveredStream stream;
    stream.msgIdHash = msgIdHash;
    stream.originAddress = senderAddr;
    stream.lastSeenMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();

    // Parse SDP fields
    std::istringstream sdpStream(sdp);
    std::string line;
    while (std::getline(sdpStream, line)) {
        // Remove \r
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (line.substr(0, 2) == "s=") {
            stream.sessionName = clamp(line.substr(2));
        } else if (line.substr(0, 2) == "c=") {
            // c=IN IP4 239.69.0.1/255
            size_t ip4Pos = line.find("IP4 ");
            if (ip4Pos != std::string::npos) {
                std::string addr = line.substr(ip4Pos + 4);
                size_t slash = addr.find('/');
                if (slash != std::string::npos) addr = addr.substr(0, slash);
                stream.multicastIP = clamp(addr);
            }
        } else if (line.substr(0, 8) == "m=audio ") {
            // m=audio 5004 RTP/AVP 96
            int port = 0;
            if (sscanf(line.c_str(), "m=audio %d", &port) == 1) {
                stream.port = port;
            }
        } else if (line.substr(0, 11) == "a=rtpmap:96") {
            // a=rtpmap:96 L24/48000/2
            int ch = 2;
            if (sscanf(line.c_str(), "a=rtpmap:96 L24/%*d/%d", &ch) == 1) {
                stream.channels = ch;
            }
        } else if (line.substr(0, 8) == "a=ptime:") {
            stream.ptime = std::atoi(line.substr(8).c_str());
        } else if (line.rfind("a=ts-refclk:ptp=IEEE1588-", 0) == 0) {
            // a=ts-refclk:ptp=IEEE1588-2008:AA-BB-CC-FF-FE-DD-EE-FF:0
            // (The domain suffix is optional.)  This used to compare a 26-char
            // prefix against the 25-char literal, so it never matched and the
            // grandmaster of a discovered stream was never reported.
            size_t colon1 = line.find(':', 15);
            if (colon1 != std::string::npos) {
                size_t colon2 = line.find(':', colon1 + 1);
                std::string id = line.substr(colon1 + 1, colon2 == std::string::npos ? std::string::npos
                                                                                     : colon2 - colon1 - 1);
                while (!id.empty() && (id.back() == '\r' || id.back() == ' ')) {
                    id.pop_back();
                }
                stream.ptpClockId = clamp(id);
            }
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_discoveredMutex);
        bool isNew = (m_discoveredStreams.find(key) == m_discoveredStreams.end());
        if (isNew && m_discoveredStreams.size() >= AES67::MAX_SAP_DISCOVERED) {
            auto oldest = std::min_element(m_discoveredStreams.begin(), m_discoveredStreams.end(),
                                           [](const auto& a, const auto& b) {
                                               return a.second.lastSeenMs < b.second.lastSeenMs;
                                           });
            m_discoveredStreams.erase(oldest);
        }
        m_discoveredStreams[key] = stream;

        if (isNew) {
            LogInfo(VB_MEDIAOUT, "AES67 SAP: Discovered stream '%s' from %s → %s:%d (%dch)\n",
                    stream.sessionName.c_str(), senderAddr.c_str(),
                    stream.multicastIP.c_str(), stream.port, stream.channels);
        }

        // Prune stale entries.  A remote sender that stops announcing
        // without ever transmitting an explicit SAP deletion packet (e.g.
        // it crashes, loses power, or drops off the network) would
        // otherwise leave its stream in m_discoveredStreams forever.  Drop
        // anything not seen within ~10 announce intervals.
        uint64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        constexpr uint64_t staleThresholdMs =
            (uint64_t)AES67::SAP_ANNOUNCE_INTERVAL_S * 1000ULL * 10ULL;
        for (auto sit = m_discoveredStreams.begin(); sit != m_discoveredStreams.end(); ) {
            if (nowMs - sit->second.lastSeenMs > staleThresholdMs) {
                LogInfo(VB_MEDIAOUT, "AES67 SAP: Stream '%s' timed out (no announcement in %llus) — removing\n",
                        sit->second.sessionName.c_str(),
                        (unsigned long long)(staleThresholdMs / 1000));
                sit = m_discoveredStreams.erase(sit);
            } else {
                ++sit;
            }
        }
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// Status reporting — for PHP API
// ──────────────────────────────────────────────────────────────────────────────
// The rate the PipeWire graph is actually clocked at.  Mirrors the fallback in
// GStreamerOut.cpp's GetPipeWireGraphRate(), which is file-local there: the
// per-card file carries the rate the hardware really achieved and sorts after
// the defaults, so it wins wherever both exist.
static int PipeWireGraphRate() {
    static const char* confs[] = {
        "/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf",
        "/etc/pipewire/pipewire.conf.d/90-fpp.conf"
    };
    for (const char* conf : confs) {
        std::string contents = GetFileContents(conf);
        size_t p = contents.find("default.clock.rate");
        if (p == std::string::npos)
            continue;
        p = contents.find('=', p);
        if (p == std::string::npos)
            continue;
        int rate = atoi(contents.c_str() + p + 1);
        if (rate > 0)
            return rate;
    }
    return 0;
}

// The rate pipewiresrc negotiated with the graph for this pipeline, or 0 if it
// has not negotiated yet.  Read from the live pad rather than from any config
// file: per-card and per-group rates sit between the graph clock and what this
// stream is actually fed, so default.clock.rate can say 44100 while the stream
// is getting a clean 48000 (or the reverse).
static int NegotiatedSourceRate(GstElement* pipeline) {
    if (!pipeline) {
        return 0;
    }
    GstElement* pwsrc = gst_bin_get_by_name(GST_BIN(pipeline), "pwsrc");
    if (!pwsrc) {
        return 0;
    }
    int rate = 0;
    GstPad* pad = gst_element_get_static_pad(pwsrc, "src");
    if (pad) {
        GstCaps* caps = gst_pad_get_current_caps(pad);
        if (caps) {
            const GstStructure* st = gst_caps_get_structure(caps, 0);
            if (st) {
                gst_structure_get_int(st, "rate", &rate);
            }
            gst_caps_unref(caps);
        }
        gst_object_unref(pad);
    }
    gst_object_unref(pwsrc);
    return rate;
}

AES67Manager::Status AES67Manager::GetStatus() {
    Status status;

    // Snapshot the config BEFORE taking the pipeline lock, and use the copy
    // from here on.  Reading m_config directly would race LoadConfig(), which
    // reallocates the instance vector on another thread -- and taking the two
    // locks together would create an ordering to get wrong.  See m_configMutex.
    AES67Config config = GetConfigSnapshot();
    status.ptpEnabled = config.ptpEnabled;
    status.ptpDomain = config.ptpDomain;
    status.ptpRole = config.ptpRole;
    status.graphSampleRate = PipeWireGraphRate();

    // Pipeline status — use try_lock to avoid blocking HTTP handlers
    // indefinitely if another thread holds m_pipelineMutex during a
    // long GStreamer state change.
    {
        std::unique_lock<std::mutex> lock(m_pipelineMutex, std::try_to_lock);
        if (lock.owns_lock()) {
            for (const auto& [id, p] : m_sendPipelines) {
                Status::PipelineStatus ps;
                ps.instanceId = id;
                ps.mode = "send";
                ps.running = p.running;
                ps.error = p.errorMessage;
                ps.sourceRate = NegotiatedSourceRate(p.pipeline);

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
            // pipelines rather than omitted: a stream the user enabled and
            // cannot see anywhere reads as FPP having lost the config.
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
            // Could not acquire lock — return partial status
            Status::PipelineStatus ps;
            ps.instanceId = -1;
            ps.name = "(status unavailable — pipeline operation in progress)";
            ps.mode = "unknown";
            ps.running = false;
            status.pipelines.push_back(ps);
        }
    }
    // PTP status — query ptp4l for the actual selected grandmaster (may be a
    // remote/upstream clock) rather than assuming this node is the master.
    {
        bool gmPresent = false;
        std::string gmId;
        int64_t offsetNs = 0;
        bool offsetValid = false;

        status.ptpPortState = IsPtp4lRunning() ? GetPtp4lState() : "not running";
        status.ptpIsGrandmaster = IsGrandmasterPortState(status.ptpPortState);
        status.ptpLockedAtStart = m_ptpLockedAtStart.load();
        status.ptpFreeRunning = PtpFreeRunning();

        if (QueryPtp4lTimeStatus(gmPresent, gmId, offsetNs, &offsetValid) && gmPresent && !gmId.empty()) {
            // A free-running follower has a grandmaster but does not follow
            // it: its offset is how far apart the two clocks are, not a lock.
            // Nor is a grandmaster being known one: a follower that hears
            // Announce messages but cannot time Sync sits in UNCALIBRATED with
            // gmPresent true and an offset of 0 indefinitely.  Only a SLAVE
            // port with a measured offset is following anything.
            status.ptpSynced = !status.ptpFreeRunning && status.ptpPortState == "SLAVE" && offsetValid;
            status.ptpGrandmasterId = gmId;
            status.ptpOffsetNs = offsetValid ? offsetNs : 0;
            status.ptpOffsetValid = offsetValid;
            GetGrandmasterAddress(gmId, status.ptpGrandmasterAddress,
                                  status.ptpGrandmasterViaBoundary);
        } else if (status.ptpIsGrandmaster) {
            // We won the BMCA and ARE the domain grandmaster.  pmc reports
            // gmPresent=false in that case because there is no *remote* GM to
            // report -- which is not the same thing as "unsynced".  Being the
            // clock source is a legitimate AES67 configuration (FPP driving
            // the show clock), so report ourselves as the grandmaster with a
            // zero offset rather than showing the user a broken PTP status.
            status.ptpSynced = true;
            status.ptpGrandmasterId = GetPTPClockId();
            status.ptpOffsetNs = 0;
            status.ptpOffsetValid = true;
            // Taken from the interface rather than the Announce listener: we
            // are the one clock whose address is known without hearing it.
            status.ptpGrandmasterAddress = GetInterfaceIP(GetPtpInterface());
        } else {
            // ptp4l not running, or no grandmaster selected yet (e.g. still
            // in LISTENING/PRE_MASTER) — do not claim we're synced or report
            // our own identity as if it were the grandmaster.
            status.ptpSynced = false;
            status.ptpGrandmasterId = "";
            status.ptpOffsetNs = 0;
            status.ptpOffsetValid = false;
        }
    }

    // Discovered streams
    {
        std::lock_guard<std::mutex> lock(m_discoveredMutex);
        for (const auto& [key, stream] : m_discoveredStreams) {
            status.discoveredStreams.push_back(stream);
        }
    }

    return status;
}

// ──────────────────────────────────────────────────────────────────────────────
// Self-test — validates AES67 subsystem components (7.10)
// ──────────────────────────────────────────────────────────────────────────────
std::vector<AES67Manager::TestResult> AES67Manager::RunSelfTest() {
    // Snapshot once -- this runs on an HTTP/command thread and would otherwise
    // read m_config while ApplyConfig() reloads it.  See m_configMutex.
    AES67Config config = GetConfigSnapshot();
    std::vector<TestResult> results;

    // Test 1: GStreamer initialization
    {
        TestResult r;
        r.testName = "gstreamer_init";
        r.passed = gst_is_initialized();
        r.message = r.passed ? "GStreamer is initialized" : "GStreamer is NOT initialized";
        results.push_back(r);
    }

    // Test 2: Required GStreamer elements available
    {
        const char* requiredElements[] = {
            "rtpL24pay", "rtpL24depay", "rtpjitterbuffer",
            "udpsrc", "udpsink", "audioconvert", "audioresample",
            "pipewiresrc", "pipewiresink", nullptr
        };
        for (int i = 0; requiredElements[i]; i++) {
            TestResult r;
            r.testName = std::string("element_") + requiredElements[i];
            GstElementFactory* factory = gst_element_factory_find(requiredElements[i]);
            r.passed = (factory != nullptr);
            r.message = r.passed
                ? std::string(requiredElements[i]) + " element available"
                : std::string(requiredElements[i]) + " element NOT FOUND";
            if (factory) gst_object_unref(factory);
            results.push_back(r);
        }
    }

    // Test 3: PTP daemon (ptp4l)
    {
        TestResult r;
        r.testName = "ptp_initialized";
        r.passed = m_ptpInitialized;
        r.message = r.passed ? "PTP subsystem initialized" : "PTP subsystem not initialized";
        results.push_back(r);
    }
    {
        TestResult r;
        r.testName = "ptp4l_running";
        r.passed = IsPtp4lRunning();
        std::string state = GetPtp4lState();
        r.message = r.passed
            ? "ptp4l is running (PID " + std::to_string(m_ptp4lPid) + ") — " + state
            : "ptp4l is NOT running";
        results.push_back(r);
    }
    {
        TestResult r;
        r.testName = "ptp4l_binary";
        r.passed = FileExists(PTP4L_BINARY);
        r.message = r.passed ? "ptp4l binary found at /usr/sbin/ptp4l" : "ptp4l binary NOT found — install linuxptp package";
        results.push_back(r);
    }
    {
        // Without pmc every grandmaster query fails, and PTP silently reports
        // "not synced" no matter how well it is actually locked.
        TestResult r;
        r.testName = "pmc_binary";
        r.passed = FileExists(PMC_BINARY);
        r.message = r.passed
            ? std::string("pmc binary found at ") + PMC_BINARY
            : std::string("pmc binary NOT found at ") + PMC_BINARY +
              " — grandmaster status cannot be queried (install linuxptp)";
        results.push_back(r);
    }
    {
        // Surfaces the two settings behind "why did my Pi become the master?"
        // and "why does the Q-SYS core not see us?".
        TestResult r;
        r.testName = "ptp_grandmaster";
        std::string gm = GetActiveGrandmasterId();
        std::string state = IsPtp4lRunning() ? GetPtp4lState() : "not running";
        r.passed = !config.ptpEnabled || !gm.empty();
        if (!config.ptpEnabled) {
            r.message = "PTP is disabled — SDP advertises this node's own clock identity";
        } else if (gm.empty()) {
            r.message = "No grandmaster selected yet (port state " + state + ") — domain " +
                        std::to_string(config.ptpDomain) + ", role " + config.ptpRole;
        } else {
            std::string where;
            std::string gmAddr;
            bool viaBoundary = false;
            if (IsGrandmasterPortState(state)) {
                where = " at " + GetInterfaceIP(config.ptpInterface);
            } else if (GetGrandmasterAddress(gm, gmAddr, viaBoundary)) {
                where = (viaBoundary ? " via boundary clock " : " at ") + gmAddr;
            }
            r.message = "Grandmaster " + gm + where + " (port state " + state + ") — domain " +
                        std::to_string(config.ptpDomain) + ", role " + config.ptpRole +
                        (IsGrandmasterPortState(state) ? " — this node holds the role" : "");
        }
        results.push_back(r);
    }

    // Test 4: Config file
    {
        TestResult r;
        r.testName = "config_file";
        std::ifstream test(m_configPath);
        r.passed = test.good();
        r.message = r.passed
            ? "Config file found: " + m_configPath
            : "Config file missing: " + m_configPath;
        results.push_back(r);
    }

    // Test 5: Config loaded and has instances
    {
        TestResult r;
        r.testName = "config_instances";
        r.passed = !config.instances.empty();
        r.message = r.passed
            ? std::to_string(config.instances.size()) + " instance(s) configured"
            : "No instances configured";
        results.push_back(r);
    }

    // Test 6: Network interface availability
    {
        TestResult r;
        r.testName = "network_interface";
        std::string ip = GetInterfaceIP(config.ptpInterface);
        r.passed = !ip.empty();
        r.message = r.passed
            ? "Interface " + config.ptpInterface + " has IP: " + ip
            : "Interface " + config.ptpInterface + " not found or has no IP";
        results.push_back(r);
    }

    // Test 7: PTP clock ID derivation (EUI-64 from MAC)
    {
        TestResult r;
        r.testName = "ptp_clock_id";
        std::string clockId = GetPTPClockId();
        r.passed = !clockId.empty() && clockId.length() == 23; // XX-XX-XX-XX-XX-XX-XX-XX
        r.message = r.passed
            ? "PTP Clock ID: " + clockId
            : "Could not derive PTP Clock ID from MAC address";
        results.push_back(r);
    }

    // Test 8: Send pipeline status
    {
        std::lock_guard<std::mutex> lock(m_pipelineMutex);
        for (const auto& [id, p] : m_sendPipelines) {
            TestResult r;
            r.testName = "send_pipeline_" + std::to_string(id);
            r.passed = p.running;
            r.message = p.running
                ? "Send pipeline " + std::to_string(id) + " is running"
                : "Send pipeline " + std::to_string(id) + " is NOT running: " + p.errorMessage;
            results.push_back(r);
        }

        for (const auto& [id, p] : m_recvPipelines) {
            TestResult r;
            r.testName = "recv_pipeline_" + std::to_string(id);
            r.passed = p.running;
            r.message = p.running
                ? "Receive pipeline " + std::to_string(id) + " is running"
                : "Receive pipeline " + std::to_string(id) + " is NOT running: " + p.errorMessage;
            results.push_back(r);
        }

        // Held senders have no pipeline to report on, and a configured stream
        // that appears in no test at all reads as a lost config.  Passing:
        // this is the state FPP intends for a sender nothing feeds, not a
        // fault to chase.
        for (const auto& [id, reason] : m_deferredSenders) {
            TestResult r;
            r.testName = "send_pipeline_" + std::to_string(id);
            r.passed = true;
            r.message = "Send stream " + std::to_string(id) + " is idle: " + reason;
            results.push_back(r);
        }
    }

    // Test 9: SAP announcer running
    {
        // Nothing to announce is not a failure.  The announcer only runs when
        // a sender is actually on the wire, so a receive-only box -- or one
        // whose senders are all held idle waiting for an Audio Output Group --
        // correctly has no announcer thread, and reporting that as a failed
        // test sends the user looking for a fault that is not there.
        bool anySendRunning = false;
        {
            std::lock_guard<std::mutex> lock(m_pipelineMutex);
            anySendRunning = !m_sendPipelines.empty();
        }
        const bool running = m_sapAnnounceRunning.load();

        TestResult r;
        r.testName = "sap_announcer";
        r.passed = running || !anySendRunning;
        r.message = running
            ? "SAP announcer thread running"
            : (anySendRunning ? "SAP announcer thread not running"
                              : "No SAP announcer needed — no send stream is running");
        results.push_back(r);
    }

    // Test 10: SAP receiver running
    {
        TestResult r;
        r.testName = "sap_receiver";
        r.passed = m_sapRecvRunning.load();
        r.message = r.passed ? "SAP receiver thread running" : "SAP receiver thread not running";
        results.push_back(r);
    }

    // Test 11: Multicast socket test — try binding to SAP port (quick check)
    {
        TestResult r;
        r.testName = "multicast_capability";
        int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
        if (sock >= 0) {
            int reuse = 1;
            setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            struct sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = 0;  // any port
            addr.sin_addr.s_addr = INADDR_ANY;
            r.passed = (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) == 0);
            r.message = r.passed ? "UDP socket creation and bind OK" : "Failed to create/bind UDP socket";
            close(sock);
        } else {
            r.passed = false;
            r.message = "Failed to create UDP socket";
        }
        results.push_back(r);
    }

    // Test 12: SDP generation test — verify we can build a valid SDP
    {
        TestResult r;
        r.testName = "sdp_generation";
        if (!config.instances.empty()) {
            std::string sourceIP = GetInterfaceIP(config.ptpInterface);
            std::string clockId = GetPTPClockId();
            // Version 0: this is a rendering for the test output, not an
            // announcement, and must not advance the announced version.
            std::string sdp = BuildSDP(config.instances[0], sourceIP, clockId, 0);
            r.passed = !sdp.empty() && sdp.find("v=0") != std::string::npos
                       && sdp.find("ts-refclk") != std::string::npos
                       && sdp.find("mediaclk") != std::string::npos
                       && sdp.find("L24") != std::string::npos;
            r.message = r.passed
                ? "SDP generation OK (" + std::to_string(sdp.size()) + " bytes)"
                : "SDP generation failed or incomplete";
        } else {
            r.passed = false;
            r.message = "No instances configured — cannot test SDP generation";
        }
        results.push_back(r);
    }

    return results;
}

// ──────────────────────────────────────────────────────────────────────────────
// HTTP API endpoint — registered at /aes67
// ──────────────────────────────────────────────────────────────────────────────
HttpResponsePtr AES67Manager::render_GET(const HttpRequestPtr& req) {

    std::string url(req->path());

    // Strip leading /aes67/
    if (url.find("/aes67/") == 0) {
        url = url.substr(7);
    } else if (url == "/aes67") {
        url = "status";
    }

    if (url == "status") {
        Status st = GetStatus();
        Json::Value result;

        // Pipelines
        Json::Value pipelines(Json::arrayValue);
        for (const auto& p : st.pipelines) {
            Json::Value pj;
            pj["instanceId"] = p.instanceId;
            pj["name"] = p.name;
            pj["mode"] = p.mode;
            pj["running"] = p.running;
            if (p.sourceRate > 0) {
                pj["sourceRate"] = p.sourceRate;
            }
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

        // PTP
        Json::Value ptp;
        ptp["synced"] = st.ptpSynced;
        // null, not 0, when pmc gave nothing usable -- a zero here is the
        // same lie WaitForPtpLock() used to believe.  The UI already tests
        // `typeof offsetNs === 'number'` and falls back to an em dash.
        if (st.ptpOffsetValid) {
            ptp["offsetNs"] = (Json::Int64)st.ptpOffsetNs;
        } else {
            ptp["offsetNs"] = Json::Value::null;
        }
        ptp["grandmasterId"] = st.ptpGrandmasterId;
        ptp["grandmasterAddress"] = st.ptpGrandmasterAddress;
        ptp["grandmasterViaBoundary"] = st.ptpGrandmasterViaBoundary;
        ptp["portState"] = st.ptpPortState;
        ptp["isGrandmaster"] = st.ptpIsGrandmaster;
        ptp["lockedAtStart"] = st.ptpLockedAtStart;
        ptp["freeRunning"] = st.ptpFreeRunning;
        ptp["enabled"] = st.ptpEnabled;
        ptp["domain"] = st.ptpDomain;
        ptp["role"] = st.ptpRole;
        result["ptp"] = ptp;

        // Discovered streams
        Json::Value discovered(Json::arrayValue);
        for (const auto& s : st.discoveredStreams) {
            Json::Value sj;
            sj["sessionName"] = s.sessionName;
            sj["originAddress"] = s.originAddress;
            sj["multicastIP"] = s.multicastIP;
            sj["port"] = s.port;
            sj["channels"] = s.channels;
            sj["ptime"] = s.ptime;
            sj["ptpClockId"] = s.ptpClockId;
            discovered.append(sj);
        }
        result["discoveredStreams"] = discovered;

        result["graphSampleRate"] = st.graphSampleRate;
        result["active"] = m_active.load();

        Json::StreamWriterBuilder wbuilder;
        wbuilder["indentation"] = "";
        std::string resultStr = Json::writeString(wbuilder, result);

        return makeStringResponse(resultStr, 200, "application/json");
    }

    // SDP export.  SAP only reaches receivers on the same subnet with a tool
    // that speaks it; anything else -- Stream Monitor on a laptop, VLC, a
    // scope on another VLAN -- needs the session description handed to it as a
    // file.  "sdp" lists every send instance as JSON for the UI; "sdp/<id>"
    // returns one instance as a raw .sdp for curl and direct download.
    if (url == "sdp" || url.compare(0, 4, "sdp/") == 0) {
        AES67Config cfg = GetConfigSnapshot();
        bool single = (url != "sdp");
        int wantId = single ? atoi(url.substr(4).c_str()) : 0;

        Json::Value streams(Json::arrayValue);
        std::string singleSDP;
        std::string singleName;
        for (const auto& inst : cfg.instances) {
            // Only a sender has an SDP to publish; a receive-only instance is
            // described by whoever is transmitting to it.
            if (inst.mode != "send" && inst.mode != "both") {
                continue;
            }
            if (single && inst.id != wantId) {
                continue;
            }
            std::string sdp = ExportSDPFor(inst, cfg);
            if (single) {
                singleSDP = sdp;
                singleName = SDPFileName(inst);
                break;
            }
            Json::Value sj;
            sj["instanceId"] = inst.id;
            sj["name"] = inst.name;
            sj["sessionName"] = inst.sessionName;
            // Exported even while disabled or with SAP off -- that is exactly
            // when an external monitor is the only way to look at the stream
            // -- so say which it is and let the UI warn.
            sj["enabled"] = inst.enabled;
            sj["sapEnabled"] = inst.sapEnabled;
            sj["multicastIP"] = inst.multicastIP;
            sj["port"] = inst.port;
            sj["channels"] = inst.channels;
            sj["ptime"] = inst.ptime;
            sj["filename"] = SDPFileName(inst);
            sj["sdp"] = sdp;
            streams.append(sj);
        }

        if (single) {
            if (singleSDP.empty()) {
                return makeStringResponse("{\"error\":\"no such send instance\"}",
                                          404, "application/json");
            }
            auto resp = makeStringResponse(singleSDP, 200, "application/sdp");
            resp->addHeader("Content-Disposition",
                            "attachment; filename=\"" + singleName + "\"");
            return resp;
        }

        Json::Value result;
        result["streams"] = streams;
        Json::StreamWriterBuilder wbuilder;
        wbuilder["indentation"] = "";
        return makeStringResponse(Json::writeString(wbuilder, result), 200,
                                  "application/json");
    }

    if (url == "test") {
        auto tests = RunSelfTest();
        Json::Value result;
        Json::Value testArray(Json::arrayValue);
        int passed = 0, failed = 0;

        for (const auto& t : tests) {
            Json::Value tj;
            tj["test"] = t.testName;
            tj["passed"] = t.passed;
            tj["message"] = t.message;
            testArray.append(tj);
            if (t.passed) passed++; else failed++;
        }

        result["tests"] = testArray;
        result["summary"]["total"] = (int)tests.size();
        result["summary"]["passed"] = passed;
        result["summary"]["failed"] = failed;
        result["summary"]["allPassed"] = (failed == 0);

        Json::StreamWriterBuilder wbuilder;
        wbuilder["indentation"] = "  ";
        std::string resultStr = Json::writeString(wbuilder, result);

        return makeStringResponse(resultStr, 200, "application/json");
    }

    return makeStringResponse("{\"error\":\"unknown endpoint\"}", 404, "application/json");
}

#endif // HAS_AES67_GSTREAMER
