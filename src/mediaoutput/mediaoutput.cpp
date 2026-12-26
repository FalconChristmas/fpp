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

#include "Warnings.h" // WarningHolder -- needed directly for NOPCH builds
#include "Timers.h"   // periodic audio-device presence monitor

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <cstdio> // popen/pclose for the amixer control probe
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "MultiSync.h"
#include "common.h"
#include "log.h"
#include "mediaoutput.h"
#include "commands/Commands.h"

#include "Plugins.h"
#include "Sequence.h"
#include "AES67Manager.h"
#include "GStreamerOut.h"
#include "OpusRTPManager.h"
#include "PipeWireOutputStream.h"
#include "StreamSlotManager.h"
#include "VideoDisplay.h"
#include "VideoOutputManager.h"
#include "mediadetails.h"
#include "settings.h"
#include "../config.h"
#ifdef PLATFORM_OSX
#include "../MacOSApp.h"
#endif

/////////////////////////////////////////////////////////////////////////////
MediaOutputBase* mediaOutput = 0;
float masterMediaPosition = 0.0;
std::mutex mediaOutputLock;
std::mutex drmMasterLock;

static bool firstOutCreate = true;

// The last media a remote closed, when, and where the master was in it.  A SYNC
// packet that was already in flight when the media stopped (or when the master
// moved on to the next item) reaches us after the close; taken at face value it
// would reopen the file just closed -- or close the media that just started to
// make room for it.  See UpdateMasterMediaPosition().
static std::mutex lastClosedMediaLock;
static std::string lastClosedMediaName;
static uint64_t lastClosedMediaMS = 0;
static float lastClosedMediaPos = 0.0f;
// How long after a close a SYNC that still points at the end of that media is
// treated as stale.  Packets arrive every ~1s at most; a repeat of the same
// item restarts at the beginning, which this does not match.
static const uint64_t STALE_SYNC_WINDOW_MS = 1500;
static const float STALE_SYNC_SLACK_SEC = 1.0f;

// AudioOutput is persisted as a stable ALSA card ID string (e.g. "S3",
// "bcm2835ALSA"); setupAudio() in boot/FPPINIT_Audio.cpp migrates legacy numeric
// values on boot. Resolve it to the current card number for amixer. Read
// defensively: an all-numeric value is treated as a legacy card index, otherwise
// it is matched against /proc/asound/cards by ID. Mirrors getAlsaCardNumForId()
// in boot/FPPINIT_Audio.cpp (fppd and fppinit are separate binaries and cannot
// share the static helper).
std::string GetEffectiveAudioOutput() {
    std::string selected = getSetting("AudioOutput");
    TrimWhiteSpace(selected);
    Json::Value eff;
    if (FileExists("/run/fppd/audio-output.json") &&
        LoadJsonFromFile("/run/fppd/audio-output.json", eff, JsonRoot::Object) &&
        eff.get("selected", "").asString() == selected) {
        std::string effective = eff.get("effective", "").asString();
        if (!effective.empty()) {
            return effective;
        }
    }
    return selected;
}

static int resolveAudioOutputCardNum() {
    std::string id = GetEffectiveAudioOutput();
    TrimWhiteSpace(id);
    if (id.empty()) {
        return 0;
    }
    if (id.find_first_not_of("0123456789") == std::string::npos) {
        try {
            return std::stoi(id);
        } catch (...) {
            return 0;
        }
    }
    std::istringstream iss(GetFileContents("/proc/asound/cards"));
    std::string line;
    while (std::getline(iss, line)) {
        auto b = line.find('[');
        auto e = line.find(']');
        if (b != std::string::npos && e != std::string::npos && e > b) {
            std::string cid = line.substr(b + 1, e - b - 1);
            TrimWhiteSpace(cid);
            if (cid == id) {
                std::string num = line.substr(0, b);
                TrimWhiteSpace(num);
                try {
                    return std::stoi(num);
                } catch (...) {}
            }
        }
    }
    return 0; // selected card not present -> default to card 0
}

#ifndef PLATFORM_OSX
// Warning ID for "configured audio output card is missing". Kept distinct so
// the warning can be added/removed idempotently as the card comes and goes.
static constexpr int AUDIO_CARD_MISSING_WARNING_ID = 58;

// Is the given stable ALSA card ID currently listed in /proc/asound/cards?
static bool alsaCardIdPresent(const std::string& id) {
    std::istringstream iss(GetFileContents("/proc/asound/cards"));
    std::string line;
    while (std::getline(iss, line)) {
        auto b = line.find('[');
        auto e = line.find(']');
        if (b != std::string::npos && e != std::string::npos && e > b) {
            std::string cid = line.substr(b + 1, e - b - 1);
            TrimWhiteSpace(cid);
            if (cid == id) {
                return true;
            }
        }
    }
    return false;
}

// Periodically verify the configured audio output card is still present. USB
// sound cards can be unplugged (or drop off the bus) while fppd is running; when
// that happens PipeWire/ALSA fall back to the default device and audio silently
// plays somewhere unexpected -- and, historically, PipeWire's ALSA layer would
// also spam syslog retrying the dead device. Surface a UI warning so the user
// knows, and clear it automatically once the card returns.
//
// Only named cards (stable IDs like "S3", "ICUSBAUDIO7D") are monitored: an
// empty or all-numeric setting means the default/legacy card index, which we
// can't meaningfully test for presence by ID. A short debounce avoids flapping
// on transient enumeration gaps.
static void CheckAudioOutputCardPresence() {
    static int missCount = 0;
    static bool warningActive = false;
    // RemoveWarning() matches the exact text, and the text names the card, so
    // keep what was added rather than retyping it at the removal sites.
    static std::string warningText;

    std::string id = getSetting("AudioOutput");
    TrimWhiteSpace(id);
    if (id.empty() || id.find_first_not_of("0123456789") == std::string::npos) {
        // Nothing monitorable by ID; make sure any stale warning is cleared.
        if (warningActive) {
            WarningHolder::RemoveWarning(AUDIO_CARD_MISSING_WARNING_ID, warningText);
            warningActive = false;
        }
        missCount = 0;
        return;
    }

    if (alsaCardIdPresent(id)) {
        missCount = 0;
        if (warningActive) {
            LogInfo(VB_MEDIAOUT, "Audio output card '%s' is present again; clearing warning.\n", id.c_str());
            WarningHolder::RemoveWarning(AUDIO_CARD_MISSING_WARNING_ID, warningText);
            warningActive = false;
        }
        return;
    }

    // Absent. Require two consecutive misses (~20s) before warning to ride out
    // brief re-enumeration during resume/hotplug.
    if (missCount < 2) {
        ++missCount;
        return;
    }
    if (!warningActive) {
        LogWarn(VB_MEDIAOUT, "Configured audio output card '%s' is no longer present.\n", id.c_str());
        warningText = "Audio output card '" + id + "' is not present - it may have been unplugged. "
                      "Audio will fall back to the default output device until it is reconnected.";
        WarningHolder::AddWarning(AUDIO_CARD_MISSING_WARNING_ID, warningText,
                                  "pipewire-audio.php", "Audio Settings");
        warningActive = true;
    }
}
#endif

// Starts idle: status defaults to MEDIAOUTPUTSTATUS_IDLE (0).
MediaOutputStatus mediaOutputStatus;

/*
 *
 */
void InitMediaOutput(void) {
#ifndef PLATFORM_OSX
    int vol = getSettingInt("volume", -1);
    if (vol < 0) {
        vol = 70;
    }
    setVolume(vol);

    // Watch for the configured audio output card disappearing at runtime
    // (e.g. a USB sound card unplugged mid-show) and surface a UI warning.
    Timers::INSTANCE.addPeriodicTimer("AudioCardPresence", 10000, []() {
        CheckAudioOutputCardPresence();
    });
#endif
#ifdef HAS_GSTREAMER
    GStreamerOutput::PreloadAsync();
    PipeWireOutputStream::SetKeepOpen(getSettingInt("PipeWireKeepOutputOpen") != 0);
    registerSettingsListener("PipeWireOutputStream", "PipeWireKeepOutputOpen", [](const std::string& value) {
        PipeWireOutputStream::SetKeepOpen(!value.empty() && value != "0");
    });
#endif
}

/*
 *
 */
void ShutdownPreparedMediaOutput();

void CleanupMediaOutput(void) {
    CloseMediaOutput();
    ShutdownPreparedMediaOutput();
#ifdef HAS_GSTREAMER
    PipeWireOutputStream::ShutdownAll();
#endif
#ifdef HAS_VIDEO_DISPLAY
    VideoDisplay::ShutdownAll();
#endif
}

void PrewarmMediaOutput(int holdMs) {
#ifdef HAS_GSTREAMER
    PipeWireOutputStream::Prewarm(1, holdMs);
    // The playlist may open with a video; slot 1's overlay and RTP members
    // (if it has any) are built and waiting.
    VideoOutputManager::Instance().Prewarm(1, holdMs);
#endif
}

// The volume last asked for: what getVolume() reports, at once, while the
// worker below catches the mixers up.  Bumped with each request, and copied to
// s_volumeApplied once the worker has applied that request.
static std::atomic<int> volume{ 70 };
static std::atomic<uint64_t> s_volumeRequested{ 0 };
static std::atomic<uint64_t> s_volumeApplied{ 0 };
#ifndef PLATFORM_OSX
static int lastPipeWireVolume = -1;  // Last volume applied (volume worker only); -1 until the first, which always unmutes
int getVolume() {
    return volume;
}

// Read a command's stdout.  Local to the mixer handling below, which has to parse
// amixer's output; libfpp has no shared helper for this.
static std::string readCommandOutput(const std::string& cmd) {
    std::string out;
    FILE* f = popen(cmd.c_str(), "r");
    if (!f) {
        return out;
    }
    char buf[512];
    while (fgets(buf, sizeof(buf), f) != nullptr) {
        out += buf;
    }
    pclose(f);
    return out;
}

// A playback volume control, and whether amixer reports a dB scale for it.
struct PlaybackVolumeControl {
    std::string name;
    bool hasDbScale = false;
};

// The playback volume controls on a card, cached: enumerating them costs an
// amixer per control, and setVolume() is called repeatedly while a slider moves.
// Most FPP capes are bare I2S DACs and return an empty list, so this is normally
// one amixer at startup and nothing thereafter.
static const std::vector<PlaybackVolumeControl>& playbackVolumeControls(int card) {
    static std::mutex cacheLock;
    static std::map<int, std::vector<PlaybackVolumeControl>> cache;
    std::unique_lock<std::mutex> lk(cacheLock);
    auto it = cache.find(card);
    if (it != cache.end()) {
        return it->second;
    }
    std::vector<PlaybackVolumeControl> ctls;
    std::string list = readCommandOutput("amixer -c " + std::to_string(card) + " scontrols 2>/dev/null");
    std::istringstream iss(list);
    std::string line;
    while (std::getline(iss, line)) {
        // "Simple mixer control 'Main Digital',0"
        std::size_t b = line.find('\'');
        std::size_t e = line.rfind('\'');
        if (b == std::string::npos || e <= b) {
            continue;
        }
        std::string name = line.substr(b + 1, e - b - 1);
        // The name is interpolated into a shell command.  Control names are plain
        // text, so anything that could escape the quoting is a reason to skip it
        // rather than to quote harder.
        if (name.empty() || name.find_first_of("\"'`$\\") != std::string::npos) {
            continue;
        }
        // Only controls that actually carry a playback volume.  A card like a
        // PCM512x cape also exposes switches and tuning enums (Deemphasis, DSP
        // Program, Auto Mute, Overclock...) that must not be written.
        std::string info = readCommandOutput("amixer -c " + std::to_string(card) + " sget \"" +
                                             name + "\" 2>/dev/null");
        if (info.find("pvolume") != std::string::npos) {
            // A control with a dB scale prints its level as "[0.00dB]".
            ctls.push_back({ name, info.find("dB]") != std::string::npos });
        }
    }
    return cache.emplace(card, std::move(ctls)).first->second;
}

// Output sinks the master volume has to attenuate that are NOT FPP-owned.
//
// The master targets the terminal output sinks so it multiplies with the group
// and member volumes instead of fighting them, and finds them by prefix
// (fpp_alsa_*, aes67_*).  But a group member does not always target an FPP
// adapter: when WirePlumber already publishes a node for the card, the member
// targets that instead -- an HDMI output comes through as
// alsa_output.platform-<addr>.hdmi.hdmi-stereo.  Those match no prefix, so the
// master silently skipped them: on a group with one fpp_alsa_ member and one
// HDMI member, moving the master attenuated half the group and unbalanced it,
// and on an HDMI-only box the master did nothing at all.
//
// RestorePipeWireGroupVolumes() already has to know about exactly these nodes
// (it pins them to 100% because WirePlumber initialises them at ~40%), so read
// the same member list it does and hand the names to the master too.
//
// The AES67 and Opus RTP senders (aes67_*_send, opusrtp_*_send) are not
// here: their nodes are capture streams, so pactl set-sink-volume finds no
// such sink.  Their pipelines apply the master themselves (see
// AES67Manager::SetMasterVolume()).
//
// KEEP IN SYNC with restorePipeWireVolumes() in FPPINIT_Audio.cpp and
// RestorePipeWireGroupVolumes() in pipewire.php -- same file selection, same
// "not fpp_/aes67_" test.
static std::set<std::string> nonFppOutputSinkNames() {
    std::set<std::string> names;
    // Same default as settings.json: a missing key must not select the retired
    // ALSA backend, and Simple mode's groups live in a different file.
    std::string backend = toLowerCopy(getSetting("MediaBackend", "pipewire-simple"));
    // Named separately: FPP_DIR_CONFIG does not parenthesise its argument, so a
    // ternary passed straight in binds to the concatenation instead.
    const char* groupsFile = (backend == "pipewire-simple") ? "/pipewire-audio-groups-simple.json"
                                                            : "/pipewire-audio-groups.json";
    std::string path = FPP_DIR_CONFIG(groupsFile);
    Json::Value root;
    // Both files can hold values of the wrong JSON type (hand edits, API
    // writes); jsoncpp throws on those, and this runs at startup from
    // setVolume(), so a throw terminated fppd.  Take what can be read.
    try {
    if (FileExists(path) && LoadJsonFromFile(path, root, JsonRoot::Object) && root.isMember("groups")) {
        for (const auto& grp : root["groups"]) {
            if (!grp.get("enabled", false).asBool() || !grp.isMember("members")) {
                continue;
            }
            for (const auto& mbr : grp["members"]) {
                std::string t = mbr.get("nodeTarget", "").asString();
                if (t.empty() || startsWith(t, "fpp_") || startsWith(t, "aes67_")) {
                    continue; // already covered by the prefix match
                }
                // Interpolated into a shell command below.  WirePlumber node names
                // are plain identifiers; anything that could escape the quoting is a
                // reason to skip the node rather than to quote harder.
                if (t.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                        "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                        "0123456789_.-") != std::string::npos) {
                    LogWarn(VB_MEDIAOUT, "Skipping master volume for node with unexpected name: %s\n", t.c_str());
                    continue;
                }
                names.insert(t);
            }
        }
    }
    } catch (const std::exception& e) {
        WarningHolder::InvalidConfigEntry(groupsFile + 1, e.what());
    }

    return names;
}

// Whether any AES67 or Opus RTP sender is configured.  Read from the config
// files, not the managers: the volume restore at startup can run before they
// have loaded theirs.  Usually neither file exists (feature not set up), so
// check first: LoadJsonFromFile() LogErr's a missing file.
static bool networkSendersConfigured() {
    for (const char* file : { "/pipewire-aes67-instances.json", "/pipewire-opus-rtp-instances.json" }) {
        const std::string path = FPP_DIR_CONFIG(file);
        Json::Value root;
        try {
            if (!FileExists(path) || !LoadJsonFromFile(path, root, JsonRoot::Object) || !root.isMember("instances")) {
                continue;
            }
            for (const auto& inst : root["instances"]) {
                std::string mode = inst.get("mode", "send").asString();
                if (inst.get("enabled", true).asBool() && (mode == "send" || mode == "both")) {
                    return true;
                }
            }
        } catch (const std::exception& e) {
            WarningHolder::InvalidConfigEntry(file + 1, e.what());
        }
    }
    return false;
}

// Put the card's hardware playback path at unity, so PipeWire's software volume
// is the only thing attenuating.
//
// This replaces pinning the single control named by the AudioMixerDevice setting
// to 100%, which was wrong in two directions.  100% is not unity on a control
// whose range runs above 0 dB: a PCM512x cape's "Main Digital" spans 0..255 with
// 0 dB at 207 and +24 dB at 255, so selecting the one control on that card that
// genuinely is the volume -- the obvious choice -- pinned it 24 dB into clipping.
// And pinning only the selected control left any other volume control sitting
// wherever the driver happened to leave it.  The setting itself only ever picked
// the alphabetically first control anyway (amixer scontrols | head -1).
//
// bcm2835 keeps the old behaviour deliberately: its mixer reaches +4 dB and FPP
// wants that headroom available above the software stage.
//
// Whether to write 0dB or 100% is decided from the control's own description,
// not from amixer's exit status: fppd sets SA_NOCLDWAIT, so system() cannot
// collect the child and returns -1 even when amixer succeeded.  Falling back on
// that "failure" wrote 100% straight after 0dB, which put a PCM512x's Digital
// control back at +24 dB on every volume change.
static void pinCardPlaybackToUnity(int card, bool useMax) {
    for (const PlaybackVolumeControl& ctl : playbackVolumeControls(card)) {
        // No dB scale: 100% is the top of a plain range.
        const char* level = (useMax || !ctl.hasDbScale) ? "100%" : "0dB";
        const std::string cmd = "amixer -c " + std::to_string(card) + " sset \"" + ctl.name + "\" " +
                                level + " >/dev/null 2>&1";
        system(cmd.c_str());
    }
}
#else
int getVolume() {
    // The device's own level (the user can change it outside fppd), except
    // while a change is still on its way to it: a caller that sets the
    // volume and reads it straight back, or steps it twice in a row, must
    // see the level it asked for, not the one the worker hasn't replaced yet.
    if (s_volumeApplied.load() != s_volumeRequested.load()) {
        return volume;
    }
    return MacOSGetVolume();
}
#endif

static void applyVolume(int vol) {
    // Only the amixer command below still uses this; the pactl commands are
    // built as std::strings because their length depends on the user's config.
    char buffer[1024];

    if (vol < 0)
        vol = 0;
    else if (vol > 100)
        vol = 100;

    std::string mixerDevice = getSetting("AudioMixerDevice");
    int audioOutput = resolveAudioOutputCardNum();
    std::string audio0Type = getSetting("AudioCard0Type");
    // Same default as settings.json: a missing key must not select the retired
    // ALSA path.
    std::string mediaBackend = toLowerCopy(getSetting("MediaBackend", "pipewire-simple"));

    bool usePipeWireBackend = (mediaBackend == "pipewire" || mediaBackend == "pipewire-simple");

#ifndef PLATFORM_OSX
    float fvol = vol;

    // === Hardware mixer ===
    // PipeWire mode: put the card's playback controls at unity so the software
    // volume further down is the sole attenuator.  The 0 dB choice, the bcm2835
    // exception, and why only pvolume controls are touched all live in
    // pinCardPlaybackToUnity().  Many capes are bare I2S DACs with no playback
    // mixer at all, so the control list is empty and nothing is shelled out --
    // and nothing is lost, because the software volume is what actually
    // attenuates, verified at the ALSA boundary through a loopback card (a sink
    // node at 50% delivers 0.125 amplitude with no mixer involved).
    //
    // The ALSA branch below is legacy.  "alsa" is no longer offered as a
    // MediaBackend and FPPINIT migrates a stored one to pipewire-simple at boot,
    // so it is unreachable in a supported configuration; it is kept as a
    // fallback, and given the same taper as the PipeWire path so that the same
    // number would still mean the same loudness if it ever did run.
    if (usePipeWireBackend) {
        bool useMax = false;
#ifdef PLATFORM_PI
        useMax = (audioOutput == 0 && audio0Type == "bcm2");
#endif
        pinCardPlaybackToUnity(audioOutput, useMax);
    } else if (mixerDevice.empty()) {
        LogDebug(VB_MEDIAOUT, "No ALSA mixer control for card %d; skipping hardware volume\n",
                 audioOutput);
    } else if (mixerDevice.find('\'') != std::string::npos) {
        // The name is interpolated inside single quotes in the amixer command
        // below -- the only character that can break out of that context. A
        // quote can only get here via a hand-edited setting (real control
        // names never contain one), so skip hardware volume exactly like a
        // missing control is skipped above.
        LogDebug(VB_MEDIAOUT, "ALSA mixer control name contains a quote; skipping hardware volume\n");
    } else {
        // Follow the same taper as the PipeWire path, where pactl's percentage
        // is PulseAudio's cubic (perceptual) scale -- the same FPP volume should
        // not mean a different loudness just because the backend changed.  Only
        // the taper can be matched, not the absolute level: amixer's percentage
        // is of the control's own raw range, and cards routinely describe that
        // range uselessly (a USB DAC measured here spans 0.00 to -0.12 dB across
        // all 31 of its steps), so there is no portable dB to aim at.
        const float v = vol / 100.0f;
        fvol = 100.0f * v * v * v;
#ifdef PLATFORM_PI
        if (audioOutput == 0 && audio0Type == "bcm2") {
            fvol /= 2;
            fvol += 50;
        }
#endif
        snprintf(buffer, sizeof(buffer), "amixer set -c %d '%s' -- %.2f%% >/dev/null 2>&1",
                 audioOutput, mixerDevice.c_str(), fvol);
        LogDebug(VB_SETTING, "Volume change: %d \n", vol);
        LogDebug(VB_MEDIAOUT, "Setting ALSA hardware volume: %s \n", buffer);
        system(buffer);
    }

    // === PipeWire software volume ===
    // Use pactl (PulseAudio compat layer) to set the sink volume.  This is
    // the same mechanism used by the per-output-group volume controls in the
    // PHP UI (which are known to work).  It avoids the fragile pw-cli node-ID
    // lookup and correctly respects PIPEWIRE_RUNTIME_DIR / XDG_RUNTIME_DIR
    // rather than PIPEWIRE_REMOTE.
    //
    // The master targets the CARD sinks (fpp_alsa_*), not PipeWireSinkName.
    // PipeWireSinkName points at the primary output group, which is also the
    // node the group volume control and RestorePipeWireGroupVolumes() write --
    // so master and that group's slider were one knob, and whoever wrote last
    // won.  At boot that is always fppd (the volume restore runs in fppinit,
    // before fppd starts), which silently discarded whatever the user had set
    // on the group.  A group left above the master therefore came back quieter
    // after every reboot.  The card sinks sit downstream of every group, so
    // master, group and member volumes now multiply rather than overwrite.
    //
    // Volume 0 is expressed as a real 0% so the sink goes silent without
    // needing a separate mute call; any non-zero restore includes an explicit
    // unmute in case a prior 0% left the sink muted.
    if (usePipeWireBackend) {
        const bool shouldMute = (vol == 0);
        std::string pwPrefix = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp "
                               "XDG_RUNTIME_DIR=/run/pipewire-fpp "
                               "PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse ";

        // Every FPP card sink, plus the WirePlumber-managed nodes group members
        // target directly (an HDMI output, say), which match no FPP prefix and
        // were being skipped.  The network senders are not sinks and take the
        // master in their own pipelines (below).
        // Those are appended by name rather than folded into the grep: they may
        // legitimately be absent from the graph right now (an unplugged card
        // whose stored nodeTarget is still in the config), and pactl shrugging
        // at a name it does not know is exactly what the volume-restore path
        // already relies on.
        // Falls back to the default sink only when that leaves nothing at all
        // (no 95-fpp-alsa-sink.conf adapters, no member targets and no network
        // sender), which is the old behaviour and still better than attenuating
        // nothing.  Not with a sender: the default sink can be the group that
        // feeds it, and the sender would then be attenuated twice.
        // Deliberately no single quotes in here: the whole thing is embedded in
        // an sh -c '...' string, so an inner ' would close it early (awk
        // '{print $2}' silently truncated the command and left the volume
        // unset).  pactl's short listing is tab separated, so cut does the job.
        std::string extraSinks;
        for (const std::string& n : nonFppOutputSinkNames()) {
            extraSinks += " " + n;
        }
        std::string fallback = networkSendersConfigured() ? "" : "[ -z \"$S\" ] && [ -z \"$E\" ] && S=@DEFAULT_SINK@; ";
        std::string sinkList = "E=\"" + extraSinks + "\"; " +
                               "S=$(pactl list sinks short 2>/dev/null | cut -f2 | "
                               "grep -e ^fpp_alsa_); " +
                               fallback +
                               "S=\"$S $E\"; ";

        // Built as a string, not into the fixed buffer above: the member-target
        // names make the length depend on the user's config, and this command
        // silently losing its tail is precisely how the volume went unset before.
        std::string cmd;
        if (shouldMute) {
            // Set volume to 0% and explicitly mute for true silence.
            cmd = pwPrefix + " sh -c '" + sinkList +
                  "for s in $S; do pactl set-sink-volume $s 0%; pactl set-sink-mute $s 1; done' >/dev/null 2>&1";
            LogDebug(VB_MEDIAOUT, "Muting PipeWire output sinks: %s \n", cmd.c_str());
        } else if (lastPipeWireVolume <= 0) {
            // Unmute and set volume together, undoing a prior 0%.  Also the
            // first volume this process applies (-1): the mute is left on the
            // sink when an fppd that set 0 exits, and without this every later
            // fppd played into a muted card while reporting its volume.
            cmd = pwPrefix + " sh -c '" + sinkList +
                  "for s in $S; do pactl set-sink-mute $s 0; pactl set-sink-volume $s " +
                  std::to_string(vol) + "%; done' >/dev/null 2>&1";
            LogDebug(VB_MEDIAOUT, "Unmuting and setting PipeWire output sink volume: %s \n", cmd.c_str());
        } else {
            cmd = pwPrefix + " sh -c '" + sinkList +
                  "for s in $S; do pactl set-sink-volume $s " + std::to_string(vol) +
                  "%; done' >/dev/null 2>&1";
            LogDebug(VB_MEDIAOUT, "Setting PipeWire output sink volume: %s \n", cmd.c_str());
        }
        system(cmd.c_str());

        lastPipeWireVolume = vol;

        // The AES67 and Opus RTP senders: capture streams, which the sink pass
        // above cannot reach.
#ifdef HAS_AES67_GSTREAMER
        AES67Manager::INSTANCE.SetMasterVolume(vol);
#endif
#ifdef HAS_OPUS_RTP_GSTREAMER
        OpusRTPManager::INSTANCE.SetMasterVolume(vol);
#endif
    }
#else
    MacOSSetVolume(vol);
#endif

    std::unique_lock<std::mutex> lock(mediaOutputLock);
    // In PipeWire mode, volume is controlled via pactl on the sink (above).
    // Don't also set the GStreamer volume element or we get double attenuation.
    // The GStreamer volume element is still used for per-track volumeAdjust
    // (dB offset).  In ALSA mode, propagate to GStreamer as before.
#ifdef PLATFORM_OSX
    // MacOSSetVolume() set the output device's volume above; the element
    // too would attenuate twice.
    (void)usePipeWireBackend;
#else
    if (mediaOutput && !usePipeWireBackend)
        mediaOutput->SetVolume(vol);
#endif
}


double masterVolumeGain(int volume) {
    const double v = std::clamp(volume, 0, 100) / 100.0;
    return v * v * v;
}

// setVolume() shells out several times (pactl for every sink, amixer), and is
// called from the main loop (the command socket, once per step of the UI's
// volume slider), from API threads and from presets.  A slow or wedged
// PipeWire stalled whichever of those asked.  Requests now only record the
// target; one worker thread applies the latest, so a burst of slider steps
// costs one round of shell-outs, not one per step.
//
// The lock and the condition variable are leaked, not file-statics: the
// worker waits on them for the life of the process, and an exit() from
// startup (the command socket or the HTTP server failing, after
// InitMediaOutput() has started the worker) ran their destructors.  glibc's
// pthread_cond_destroy() waits for the blocked worker, so fppd never exited
// and systemd never restarted it.
static std::mutex& s_volumeWorkerLock = *new std::mutex();
static std::condition_variable& s_volumeWorkerWake = *new std::condition_variable();
static int s_volumeTarget = -1; // -1: nothing pending
static uint64_t s_volumeTargetRequest = 0;
static bool s_volumeWorkerStarted = false;

void setVolume(int vol) {
    vol = std::clamp(vol, 0, 100);
    std::lock_guard<std::mutex> lock(s_volumeWorkerLock);
    volume = vol;
    s_volumeTarget = vol;
    s_volumeTargetRequest = ++s_volumeRequested;
    if (!s_volumeWorkerStarted) {
        s_volumeWorkerStarted = true;
        // Detached: it only ever waits for the next request, on a lock and
        // condition variable that are never destroyed (see above).
        std::thread([]() {
            SetThreadName("FPP-Volume");
            std::unique_lock<std::mutex> lock(s_volumeWorkerLock);
            while (true) {
                s_volumeWorkerWake.wait(lock, []() { return s_volumeTarget >= 0; });
                int v = s_volumeTarget;
                uint64_t request = s_volumeTargetRequest;
                s_volumeTarget = -1;
                lock.unlock();
                applyVolume(v);
                s_volumeApplied = request;
                lock.lock();
            }
        }).detach();
    }
    s_volumeWorkerWake.notify_one();
}

static std::set<std::string> AUDIO_EXTS = {
    "mp3", "ogg", "m4a", "m4p", "wav", "au", "wma", "flac", "aac",
    "MP3", "OGG", "M4A", "M4P", "WAV", "AU", "WMA", "FLAC", "AAC"
};
static std::map<std::string, std::string> VIDEO_EXTS = {
    { "mp4", "mp4" }, { "MP4", "mp4" }, { "avi", "avi" }, { "AVI", "avi" }, { "mov", "mov" }, { "MOV", "mov" }, { "mkv", "mkv" }, { "MKV", "mkv" }, { "mpg", "mpg" }, { "MPG", "mpg" }, { "mpeg", "mpeg" }, { "MPEG", "mpeg" }
};

// Case-insensitive: the tables list only the all-lower and all-upper
// spellings (VIDEO_EXTS' are also the names GetVideoFilenameForMedia()
// probes for), and a folder ripped as "Song.Mp3" must still count as media.
bool IsExtensionVideo(const std::string& ext) {
    return VIDEO_EXTS.find(toLowerCopy(ext)) != VIDEO_EXTS.end();
}
bool IsExtensionAudio(const std::string& ext) {
    return AUDIO_EXTS.find(toLowerCopy(ext)) != AUDIO_EXTS.end();
}

std::string GetVideoFilenameForMedia(const std::string& filename, std::string& ext) {
    ext = "";
    std::string result("");
    std::size_t found = filename.find_last_of(".");
    std::string oext = filename.substr(found + 1);
    std::string lext = toLowerCopy(oext);
    std::string bfile = filename.substr(0, found + 1);
    std::string hbfile = bfile;
    std::string videoPath = FPP_DIR_VIDEO("/" + bfile);

    std::string hostname = getSetting("HostName");
    std::string hostVideoPath = "";
    if (hostname != "") {
        hostVideoPath = videoPath.substr(0, videoPath.length() - 1) + "-" + hostname + ".";
        hbfile = filename.substr(0, found) + "-" + hostname + ".";
    }

    if (IsExtensionVideo(lext)) {
        if (hostVideoPath != "" && FileExists(hostVideoPath + oext)) {
            ext = lext;
            result = hbfile + oext;
        } else if (hostVideoPath != "" && FileExists(hostVideoPath + lext)) {
            ext = lext;
            result = hbfile + lext;
        } else if (FileExists(videoPath + oext)) {
            ext = lext;
            result = bfile + oext;
        } else if (FileExists(videoPath + lext)) {
            ext = lext;
            result = bfile + lext;
        }
    } else if (IsExtensionAudio(lext)) {
        for (auto& n : VIDEO_EXTS) {
            if (FileExists(hostVideoPath + n.first)) {
                ext = n.second;
                result = hbfile + n.first;
                return result;
            } else if (FileExists(videoPath + n.first)) {
                ext = n.second;
                result = bfile + n.first;
                return result;
            }
        }
    }

    return result;
}
bool HasAudioForMedia(std::string& mediaFilename) {
    std::string fullMediaPath = mediaFilename;

    std::string hostname = getSetting("HostName");
    if (hostname != "") {
        std::size_t found = mediaFilename.find_last_of(".");
        std::string hostMediaPath;
        if (found != std::string::npos) {
            hostMediaPath = mediaFilename.substr(0, found) + "-" + hostname + mediaFilename.substr(found);
        } else {
            hostMediaPath = mediaFilename + "-" + hostname;
        }
        if (FileExists(hostMediaPath)) {
            mediaFilename = hostMediaPath;
            return true;
        }
        hostMediaPath = FPP_DIR_MUSIC("/" + hostMediaPath);
        if (FileExists(hostMediaPath)) {
            mediaFilename = hostMediaPath;
            return true;
        }
    }

    if (FileExists(mediaFilename)) {
        return true;
    }
    fullMediaPath = FPP_DIR_MUSIC("/" + mediaFilename);
    if (FileExists(fullMediaPath)) {
        mediaFilename = fullMediaPath;
        return true;
    }
    return false;
}
bool HasVideoForMedia(std::string& filename) {
    std::string ext;
    std::string fp = GetVideoFilenameForMedia(filename, ext);
    if (fp != "") {
        filename = fp;
    }
    return fp != "";
}

static bool IsHDMIOut(std::string& vOut) {
    if (vOut == "--HDMI--" || vOut == "--hdmi--" || vOut == "HDMI") {
        vOut = "HDMI-A-1";
    }
    if (vOut.starts_with("HDMI-") || vOut.starts_with("DSI-") || vOut.starts_with("Composite-")) {
        for (int x = 0; x < 4; x++) {
            std::string conn = "/sys/class/drm/card" + std::to_string(x) + "-" + vOut + "/status";
            if (FileExists(conn)) {
                std::string status = GetFileContents(conn);
                return !contains(status, "disconnected");
            }
        }
    }
    return false;
}

std::string ResolveVideoOutput(const std::string& requested) {
    std::string vOut = requested;
    if (vOut.empty() || vOut == "--Default--") {
        vOut = getSetting("VideoOutput");
    }
    if (vOut.empty()) {
#ifdef PLATFORM_OSX
        // No connectors on a Mac; the display is the video window, which exists
        // only in a GUI session (see MacOSApp.h).
        vOut = MacOSAppActive() ? "--HDMI--" : "--Disabled--";
#else
        if (FileExists("/sys/class/drm/card0-HDMI-A-1/status") || FileExists("/sys/class/drm/card1-HDMI-A-1/status")) {
            vOut = "--HDMI--";
        } else {
            vOut = "--Disabled--";
        }
#endif
    }
    return vOut;
}

MediaOutputBase* CreateMediaOutput(const std::string& mediaFilename, const std::string& vOut, int streamSlot) {
    std::string tmpFile(mediaFilename);
    std::size_t found = mediaFilename.find_last_of(".");
    if (found == std::string::npos) {
        LogDebug(VB_MEDIAOUT, "Unable to determine extension of media file %s\n",
                 mediaFilename.c_str());
        return nullptr;
    }
    std::string ext = toLowerCopy(mediaFilename.substr(found + 1));
    std::string vo = vOut;

    // Use per-slot status for multi-stream; slot 1 uses global for backward compat
    MediaOutputStatus* slotStatus = StreamSlotManager::Instance().GetStatus(streamSlot);
    slotStatus->output = "";

#ifdef HAS_GSTREAMER
    // GStreamer is the sole media player.  In PipeWire mode audio/video are
    // routed through the PipeWire stack; in Hardware Direct (ALSA) mode
    // GStreamer talks directly to ALSA for audio and uses kmssink for video.
    bool useGStreamer = true;

    if (useGStreamer && IsExtensionAudio(ext)) {
        LogDebug(VB_MEDIAOUT, "Using GStreamer for audio playback: %s (slot %d)\n", mediaFilename.c_str(), streamSlot);
        return new GStreamerOutput(mediaFilename, slotStatus, "--Disabled--", streamSlot);
    }
    if (useGStreamer && IsExtensionVideo(ext) && !IsHDMIOut(vo)) {
        // Video with PixelOverlay output — use GStreamer for both audio and video
        LogDebug(VB_MEDIAOUT, "Using GStreamer for video+overlay playback: %s (overlay=%s, slot %d)\n",
                mediaFilename.c_str(), vo.c_str(), streamSlot);
        return new GStreamerOutput(mediaFilename, slotStatus, vo, streamSlot);
    }
    if (useGStreamer && IsExtensionVideo(ext) && IsHDMIOut(vo)) {
        // Video to HDMI via GStreamer kmssink — audio through PipeWire
        LogDebug(VB_MEDIAOUT, "Using GStreamer for video+HDMI playback: %s (output=%s, slot %d)\n",
                mediaFilename.c_str(), vo.c_str(), streamSlot);
        slotStatus->output = vo;
        return new GStreamerOutput(mediaFilename, slotStatus, vo, streamSlot);
    }
#endif

    return nullptr;
}

namespace {
struct PreparedMedia {
    std::string file;
    std::string videoOut;
    MediaOutputBase* out = nullptr;
    bool building = false;
    uint64_t gen = 0;
};
std::mutex s_preparedLock;
std::condition_variable s_preparedDone;
std::map<int, PreparedMedia> s_prepared;
uint64_t s_preparedGen = 0;
// Threads building a prepare or deleting one never played, under
// s_preparedLock (s_preparedDone when it drops): fppd's shutdown waits for
// them, as a prepared video holds the display's lease until it is deleted.
int s_preparedThreads = 0;

void PreparedThreadDone() {
    std::lock_guard<std::mutex> lock(s_preparedLock);
    s_preparedThreads--;
    s_preparedDone.notify_all();
}
// How long a claim waits for a prepare still under way: about what building
// the output cold would take anyway.
constexpr int PREPARED_CLAIM_WAIT_MS = 2000;
// How long a prepare waits to be claimed before it is thrown away.  A
// playlist that stops discards its own, but a MultiSync remote can't tell
// the master's last Stop from the one between two tracks, and an unclaimed
// prepare holds a decoder and keeps the display up.  Prepares are made about
// 1.5 s before they are needed.
constexpr int PREPARED_EXPIRY_MS = 6000;
// How soon an expiry that found its prepare still building looks again.
constexpr int PREPARED_EXPIRY_RECHECK_MS = 1000;

// Off the caller's thread: deleting an output takes its pipeline down.
void DeleteUnplayed(MediaOutputBase* out) {
    if (out) {
        {
            std::lock_guard<std::mutex> lock(s_preparedLock);
            s_preparedThreads++;
        }
        std::thread([out]() {
            SetThreadName("FPP-MediaUnprep");
            delete out;
            PreparedThreadDone();
        }).detach();
    }
}

// Throw away slot's prepare `gen` if it is still unclaimed in `inMs`.  Each
// prepare has a timer of its own: a timer of the same name replaces the last
// (Timers::addTimer()), and one slot's prepare cancelled another's expiry.
// One still building then looks again a little later.
void SchedulePreparedExpiry(int streamSlot, uint64_t gen, int inMs) {
    std::string name = "PreparedMediaExpiry" + std::to_string(streamSlot) + "_" + std::to_string(gen);
    Timers::INSTANCE.addTimer(name, GetTimeMS() + inMs, [streamSlot, gen]() {
        MediaOutputBase* expired = nullptr;
        bool building = false;
        {
            std::lock_guard<std::mutex> lock(s_preparedLock);
            auto it = s_prepared.find(streamSlot);
            if (it == s_prepared.end() || it->second.gen != gen) {
                return;
            }
            building = it->second.building;
        }
        if (building) {
            SchedulePreparedExpiry(streamSlot, gen, PREPARED_EXPIRY_RECHECK_MS);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(s_preparedLock);
            auto it = s_prepared.find(streamSlot);
            if (it == s_prepared.end() || it->second.gen != gen || it->second.building) {
                return;
            }
            LogDebug(VB_MEDIAOUT, "Discarding %s prepared for slot %d: not played\n", it->second.file.c_str(), streamSlot);
            expired = it->second.out;
            s_prepared.erase(it);
        }
        DeleteUnplayed(expired);
    });
}
} // namespace

void PrepareMediaOutput(const std::string& mediaFilename, const std::string& videoOut, int streamSlot) {
#ifdef HAS_GSTREAMER
    std::string ext;
    std::size_t dot = mediaFilename.find_last_of(".");
    if (dot != std::string::npos) {
        ext = toLowerCopy(mediaFilename.substr(dot + 1));
    }
    std::string vo = videoOut;
    // A video to a display, or (on PipeWire) anything whose sound plays
    // through the slot's output stream, where the next track then carries on
    // the stream's timeline (PipeWireOutputStream::ContinueTimeline()).  What
    // can't be prepared after all, GStreamerOutput::Prepare() turns down.
    bool displayVideo = IsExtensionVideo(ext) && IsHDMIOut(vo);
    bool streamed = isPipeWireBackend() && (IsExtensionAudio(ext) || IsExtensionVideo(ext));
    if (!displayVideo && !streamed) {
        return;
    }
    MediaOutputBase* old = nullptr;
    uint64_t gen;
    {
        std::lock_guard<std::mutex> lock(s_preparedLock);
        PreparedMedia& p = s_prepared[streamSlot];
        if (p.file == mediaFilename && p.videoOut == videoOut && (p.out || p.building)) {
            return;
        }
        old = p.out;
        if (!p.file.empty() && (p.out || p.building)) {
            LogDebug(VB_MEDIAOUT, "Discarding %s prepared for slot %d: %s prepared instead\n",
                     p.file.c_str(), streamSlot, mediaFilename.c_str());
        }
        p = PreparedMedia{ mediaFilename, videoOut, nullptr, true, ++s_preparedGen };
        gen = p.gen;
    }
    DeleteUnplayed(old);
    LogDebug(VB_MEDIAOUT, "Preparing %s for slot %d\n", mediaFilename.c_str(), streamSlot);
    SchedulePreparedExpiry(streamSlot, gen, PREPARED_EXPIRY_MS);
    // What CreateMediaOutput() would build it with: sound alone for an audio file.
    std::string outVideoOut = displayVideo ? videoOut : (IsExtensionAudio(ext) ? std::string("--Disabled--") : videoOut);
    {
        std::lock_guard<std::mutex> lock(s_preparedLock);
        s_preparedThreads++;
    }
    std::thread([mediaFilename, outVideoOut, streamSlot, gen]() {
        SetThreadName("FPP-MediaPrep");
        // Not CreateMediaOutput(): that writes the slot's status, which is
        // the playing track's until this one starts.
        GStreamerOutput* out = new GStreamerOutput(mediaFilename, StreamSlotManager::Instance().GetStatus(streamSlot),
                                                   outVideoOut, streamSlot);
        bool ok = out->Prepare();
        {
            std::lock_guard<std::mutex> lock(s_preparedLock);
            auto it = s_prepared.find(streamSlot);
            if (it != s_prepared.end() && it->second.gen == gen) {
                it->second.building = false;
                if (ok) {
                    it->second.out = out;
                    out = nullptr;
                }
            }
            s_preparedDone.notify_all();
        }
        // Not prepared, or no longer wanted.
        delete out;
        PreparedThreadDone();
    }).detach();
#endif
}

MediaOutputBase* ClaimPreparedMediaOutput(const std::string& mediaFilename, const std::string& videoOut, int streamSlot) {
    MediaOutputBase* out = nullptr;
    MediaOutputBase* unwanted = nullptr;
    {
        std::unique_lock<std::mutex> lock(s_preparedLock);
        auto it = s_prepared.find(streamSlot);
        if (it == s_prepared.end()) {
            return nullptr;
        }
        if (it->second.file == mediaFilename && it->second.videoOut == videoOut) {
            uint64_t gen = it->second.gen;
            s_preparedDone.wait_for(lock, std::chrono::milliseconds(PREPARED_CLAIM_WAIT_MS), [&]() {
                auto cur = s_prepared.find(streamSlot);
                return cur == s_prepared.end() || cur->second.gen != gen || !cur->second.building;
            });
            it = s_prepared.find(streamSlot);
            if (it != s_prepared.end() && it->second.gen == gen) {
                out = it->second.out;
                s_prepared.erase(it);
            }
        } else {
            LogDebug(VB_MEDIAOUT, "Discarding %s prepared for slot %d: %s plays instead\n",
                     it->second.file.c_str(), streamSlot, mediaFilename.c_str());
            unwanted = it->second.out;
            s_prepared.erase(it);
        }
    }
    DeleteUnplayed(unwanted);
    if (out) {
        // What CreateMediaOutput() would have set: the display, for a video to it.
        std::string ext;
        std::size_t dot = mediaFilename.find_last_of(".");
        if (dot != std::string::npos) {
            ext = toLowerCopy(mediaFilename.substr(dot + 1));
        }
        std::string vo = videoOut;
        StreamSlotManager::Instance().GetStatus(streamSlot)->output =
            (IsExtensionVideo(ext) && IsHDMIOut(vo)) ? videoOut : std::string();
        LogDebug(VB_MEDIAOUT, "Using %s prepared for slot %d\n", mediaFilename.c_str(), streamSlot);
    }
    return out;
}

// fppd's shutdown: every prepare deleted here, and any still building or
// being deleted on its own thread waited for (bounded), so that nothing holds
// a display's lease once VideoDisplay::ShutdownAll() returns.
void ShutdownPreparedMediaOutput() {
    std::vector<MediaOutputBase*> unwanted;
    {
        std::lock_guard<std::mutex> lock(s_preparedLock);
        for (auto& [slot, p] : s_prepared) {
            unwanted.push_back(p.out);
        }
        s_prepared.clear();
    }
    for (MediaOutputBase* out : unwanted) {
        delete out;
    }
    std::unique_lock<std::mutex> lock(s_preparedLock);
    if (!s_preparedDone.wait_for(lock, std::chrono::seconds(15), [] { return s_preparedThreads == 0; })) {
        LogWarn(VB_MEDIAOUT, "%d prepared media still building or closing at shutdown\n", s_preparedThreads);
    }
}

void DiscardPreparedMediaOutput(int streamSlot) {
    std::vector<MediaOutputBase*> unwanted;
    {
        std::lock_guard<std::mutex> lock(s_preparedLock);
        for (auto it = s_prepared.begin(); it != s_prepared.end();) {
            if (streamSlot == 0 || it->first == streamSlot) {
                LogDebug(VB_MEDIAOUT, "Discarding %s prepared for slot %d\n", it->second.file.c_str(), it->first);
                unwanted.push_back(it->second.out);
                it = s_prepared.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (MediaOutputBase* out : unwanted) {
        DeleteUnplayed(out);
    }
}

static std::set<std::string> alreadyWarned;

// What a remote plays for the master's `filename`: the video of that name if
// there is one, else the file itself if it has sound; "" if neither.
static std::string RemoteMediaFor(const std::string& filename) {
    std::size_t found = filename.find_last_of(".");
    if (found == std::string::npos) {
        return "";
    }
    std::string ext = toLowerCopy(filename.substr(found + 1));
    std::string tmpFile = GetVideoFilenameForMedia(filename, ext);
    std::string audio = filename;  // HasAudioForMedia() may rewrite it to the file found
    if (tmpFile == "" && HasAudioForMedia(audio)) {
        tmpFile = audio;
    }
    return tmpFile;
}

void PrepareRemoteMediaOutput(const std::string& filename) {
    if (getFPPmode() != REMOTE_MODE) {
        return;
    }
    std::string tmpFile = RemoteMediaFor(filename);
    if (!tmpFile.empty()) {
        PrepareMediaOutput(tmpFile, ResolveVideoOutput("--Default--"), 1);
    }
}

/*
 *
 */
int OpenMediaOutput(const std::string& filename) {
    LogDebug(VB_MEDIAOUT, "OpenMediaOutput(%s)\n", filename.c_str());

    std::unique_lock<std::mutex> lock(mediaOutputLock);

    try {
        if (mediaOutput) {
            lock.unlock();
            CloseMediaOutput();
        }
        // Only unlock here if we didn't already unlock above -- unlocking an
        // already-unlocked mutex throws std::system_error, which was being
        // mis-caught below and reported as "Error starting media" any time a
        // previous mediaOutput existed (e.g. remote-mode UpdateMasterMediaPosition).
        if (lock.owns_lock()) {
            lock.unlock();
        }

        std::string tmpFile(filename);
        std::size_t found = tmpFile.find_last_of(".");
        if (found == std::string::npos) {
            LogDebug(VB_MEDIAOUT, "Unable to determine extension of media file %s\n",
                     tmpFile.c_str());
            return 0;
        }
        std::string ext = toLowerCopy(tmpFile.substr(found + 1));

        if (getFPPmode() == REMOTE_MODE) {
            tmpFile = RemoteMediaFor(tmpFile);

            if (tmpFile == "") {
                // For v1.0 MultiSync, we can't sync audio to audio, so check for
                // a video file if the master is playing an audio file
                // video doesn't exist, punt
                tmpFile = filename;
                if (alreadyWarned.find(tmpFile) == alreadyWarned.end()) {
                    // The names come from sync packets; a show has a few
                    // hundred at most, and a stream of made-up ones must not
                    // grow this for good.
                    if (alreadyWarned.size() >= 1000) {
                        alreadyWarned.clear();
                    }
                    alreadyWarned.emplace(tmpFile);
                    LogDebug(VB_MEDIAOUT, "No video found for remote playing of %s\n", filename.c_str());
                }
                return 0;
            } else {
                LogDebug(VB_MEDIAOUT,
                         "Player is playing %s audio, remote will try %s\n",
                         filename.c_str(), tmpFile.c_str());
            }
        }

        std::string vOut = ResolveVideoOutput("--Default--");
        LogDebug(VB_MEDIAOUT, "OpenMediaOutput: Creating media output for '%s' vOut='%s'\n", tmpFile.c_str(), vOut.c_str());
        // A remote may have it ready (the master's SYNC_PKT_PREPARE).  Only
        // a remote: elsewhere this is Play Media and the like, which must not
        // discard what a playlist prepared.
        MediaOutputBase* out = getFPPmode() == REMOTE_MODE ? ClaimPreparedMediaOutput(tmpFile, vOut, 1) : nullptr;
        if (!out) {
            out = CreateMediaOutput(tmpFile, vOut);
        }
        LogDebug(VB_MEDIAOUT, "OpenMediaOutput: CreateMediaOutput returned %p\n", out);
        if (!out) {
            LogErr(VB_MEDIAOUT, "No Media Output handler for %s\n", tmpFile.c_str());
            WarningHolder::AddWarningTimeout(60, 30, "No media output handler for " + tmpFile + " (unsupported file type?)");
            return 0;
        }

        // Install under a short lock, then run the plugin callbacks with the
        // lock RELEASED.  playlistCallback/mediaCallback execute arbitrary
        // plugin code inline — a native plugin that reaches anything taking
        // mediaOutputLock (setVolume, CloseMediaOutput) would self-deadlock,
        // and a script plugin would hold the lock for its entire fork/wait
        // run.  Same defect and fix as PlaylistEntryMedia::OpenMediaOutput.
        lock.lock();
        if (mediaOutput) {
            // Another thread opened media while we were creating ours; it
            // won the race.  Discard ours (teardown outside the lock).
            lock.unlock();
            LogWarn(VB_MEDIAOUT, "OpenMediaOutput: another media output was opened concurrently, discarding %s\n", tmpFile.c_str());
            delete out;
            return 0;
        }
        mediaOutput = out;
        lock.unlock();

        Json::Value root;
        root["currentEntry"]["type"] = "media";
        root["currentEntry"]["mediaFilename"] = out->m_mediaFilename;

        if (getFPPmode() == REMOTE_MODE && firstOutCreate) {
            firstOutCreate = false;
            // need to "fake" a playlist start as some plugins will not initialize
            // until a playlist is started, but remotes don't have playlists
            root["name"] = "FPP Remote";
            root["desc"] = "FPP Remote Mode";
            root["loop"] = false;
            root["repeat"] = false;
            root["random"] = false;
            root["size"] = 1;
            PluginManager::INSTANCE.playlistCallback(root, "start", "Main", 0);
        }
        MediaDetails::INSTANCE.ParseMedia(out->m_mediaFilename.c_str());
        PluginManager::INSTANCE.mediaCallback(root, MediaDetails::INSTANCE);

        if (multiSync->isMultiSyncEnabled()) {
            multiSync->SendMediaOpenPacket(out->m_mediaFilename);
        }
        return 1;
    } catch (const std::system_error& e) {
        LogErr(VB_MEDIAOUT, "System exception starting media for %s.  Code: %d   What: %s\n", filename.c_str(), e.code().value(), e.what());
        WarningHolder::AddWarningTimeout(60, 30, "Error starting media " + filename + ": " + e.what());
        return 0;
    }
}
bool MatchesRunningMediaFilename(const std::string& filename) {
    if (mediaOutput) {
        std::string tmpFile = filename;
        if (HasAudioForMedia(tmpFile)) {
            if (mediaOutput->m_mediaFilename == tmpFile || mediaOutput->m_mediaFilename == filename) {
                return true;
            }
        }
        tmpFile = filename;
        if (HasVideoForMedia(tmpFile)) {
            if (mediaOutput->m_mediaFilename == tmpFile || mediaOutput->m_mediaFilename == filename) {
                return true;
            }
        }
    }
    return false;
}

int StartMediaOutput(const std::string& filename, int msTime) {
    if (!MatchesRunningMediaFilename(filename)) {
        CloseMediaOutput();
    }

    if (mediaOutput && mediaOutput->IsPlaying()) {
        CloseMediaOutput();
    }
    if (!mediaOutput) {
        OpenMediaOutput(filename);
    }
    if (!mediaOutput) {
        return 0;
    }
    std::unique_lock<std::mutex> lock(mediaOutputLock);
    // Snapshot under the lock — the pre-flight checks above read the global
    // unlocked, and a concurrent CloseMediaOutput() may have nulled it.
    MediaOutputBase* out = mediaOutput;
    if (!out) {
        return 0;
    }
    if (multiSync->isMultiSyncEnabled()) {
        multiSync->SendMediaSyncStartPacket(out->m_mediaFilename);
    }

    // mediaOutputStatus is global and shared by every media output, and only
    // Process() ever writes the elapsed fields -- so until the new pipeline
    // reports its first position they still describe the *previous* item.  On a
    // synced remote that stale value is actively dangerous: the first sync
    // packet after a clip change hands AdjustSpeed() a ~15s "local position"
    // against a master position of ~1s, it reads that as 14s out of sync and
    // issues a flushing seek into a pipeline that has not even prerolled yet
    // (issue #2727).  Start every item from zero instead; AdjustSpeed()'s own
    // "not playing yet" guard then holds until a real position arrives.
    {
        std::lock_guard<std::mutex> lock(MediaOutputStatus::FieldsLock());
        mediaOutputStatus.mediaSeconds = 0.0;
        mediaOutputStatus.secondsElapsed = 0;
        mediaOutputStatus.subSecondsElapsed = 0;
        mediaOutputStatus.secondsRemaining = 0;
        mediaOutputStatus.subSecondsRemaining = 0;
    }

    LogDebug(VB_MEDIAOUT, "StartMediaOutput: Calling Start(%d) on mediaOutput=%p\n", msTime, out);
    if (!out->Start(msTime)) {
        LogErr(VB_MEDIAOUT, "Could not start media %s\n", out->m_mediaFilename.c_str());
        WarningHolder::AddWarningTimeout(60, 30, "Could not start media " + out->m_mediaFilename);
        mediaOutput = 0;
        lock.unlock();
        // Teardown (GStreamer state change + sleeps) never under the lock.
        delete out;
        return 0;
    }
    // MEDIA_STARTED preset commands run INLINE on this thread.  A preset
    // containing a volume command takes mediaOutputLock again (self-deadlock
    // on this non-recursive mutex); one containing a playlist command takes
    // m_playlistMutex under mediaOutputLock, the reverse of every other
    // thread's order (AB-BA).  Release before triggering.
    lock.unlock();
    std::map<std::string, std::string> keywords;
    keywords["MEDIA_NAME"] = filename;
    if (CommandManager::INSTANCE.HasPreset("MEDIA_STARTED")) {
        CommandManager::INSTANCE.TriggerPreset("MEDIA_STARTED", keywords);
    }

    return 1;
}
void CloseMediaOutput() {
    LogDebug(VB_MEDIAOUT, "CloseMediaOutput()\n");

    mediaOutputStatus.status = MEDIAOUTPUTSTATUS_IDLE;

    std::unique_lock<std::mutex> lock(mediaOutputLock);
    if (!mediaOutput) {
        return;
    }

    // Move the global pointer into a local and clear the global while still
    // holding the lock, then release the lock before the (potentially
    // ~400ms) Stop()/teardown. This ensures only one thread can ever "win"
    // the null-check above -- a second, concurrent caller (e.g. the
    // MultiSync thread racing the playlist thread in remote mode) will see
    // mediaOutput already null and return immediately, instead of both
    // threads operating on (and eventually deleting) the same object.
    MediaOutputBase* out = mediaOutput;
    mediaOutput = nullptr;
    lock.unlock();

    if (getFPPmode() == REMOTE_MODE) {
        std::unique_lock<std::mutex> closedLock(lastClosedMediaLock);
        lastClosedMediaName = out->m_mediaFilename;
        lastClosedMediaMS = GetTimeMS();
        lastClosedMediaPos = masterMediaPosition;
        masterMediaPosition = 0.0f; // the next media starts from its own syncs
    }

    if (out->IsPlaying()) {
        out->Stop();
    }

    if (multiSync->isMultiSyncEnabled()) {
        multiSync->SendMediaSyncStopPacket(out->m_mediaFilename);
    }

    std::map<std::string, std::string> keywords;
    keywords["MEDIA_NAME"] = out->m_mediaFilename;
    if (CommandManager::INSTANCE.HasPreset("MEDIA_STOPPED")) {
        CommandManager::INSTANCE.TriggerPreset("MEDIA_STOPPED", keywords);
    }

    delete out;

    Json::Value root;
    root["name"] = "FPP Remote";
    root["desc"] = "FPP Remote Mode";
    root["currentEntry"]["type"] = "media";
    root["currentEntry"]["mediaFilename"] = "";
    MediaDetails::INSTANCE.Clear();
    PluginManager::INSTANCE.mediaCallback(root, MediaDetails::INSTANCE);
}

static float mediaHeldAt = 0.0f; // guarded by mediaOutputLock

bool HoldMediaOutput(const std::string& filename, float seconds) {
    if (!MatchesRunningMediaFilename(filename)) {
        return false;
    }
    std::unique_lock<std::mutex> lock(mediaOutputLock);
    if (!mediaOutput) {
        return false;
    }
    if (mediaOutput->IsHeld()) {
        return true;
    }
    if (!mediaOutput->HoldAt(seconds)) {
        return false;
    }
    mediaHeldAt = seconds;
    masterMediaPosition = seconds;
    return true;
}

bool ReleaseMediaOutput(const std::string& filename, float seconds) {
    if (!IsMediaOutputHeld() || !MatchesRunningMediaFilename(filename)) {
        return false;
    }
    std::unique_lock<std::mutex> lock(mediaOutputLock);
    // A sync can be a little on already.  Anything further away isn't a resume.
    if (!mediaOutput || std::abs(seconds - mediaHeldAt) > 2.0f) {
        return false;
    }
    return mediaOutput->ReleaseHold();
}

bool IsMediaOutputHeld() {
    std::unique_lock<std::mutex> lock(mediaOutputLock);
    return mediaOutput && mediaOutput->IsHeld();
}

void UpdateMasterMediaPosition(const std::string& filename, float seconds) {
    if (getFPPmode() != REMOTE_MODE) {
        return;
    }

    if (MatchesRunningMediaFilename(filename)) {
        masterMediaPosition = seconds;
        std::unique_lock<std::mutex> lock(mediaOutputLock);
        if (!mediaOutput) {
            return;
        }
        mediaOutput->AdjustSpeed(seconds);
        return;
    } else {
        {
            // A SYNC for media we just closed, still positioned where the
            // master was when it stopped, is a straggler.  Joining mid-stream
            // on it would reopen stopped media or tear down what replaced it.
            std::unique_lock<std::mutex> closedLock(lastClosedMediaLock);
            // The output keeps the resolved path; a packet carries the name
            // the master played.
            std::string resolved = filename;
            bool sameFile = filename == lastClosedMediaName;
            if (!sameFile && HasAudioForMedia(resolved)) {
                sameFile = resolved == lastClosedMediaName;
            }
            if (!sameFile) {
                resolved = filename;
                if (HasVideoForMedia(resolved)) {
                    sameFile = resolved == lastClosedMediaName;
                }
            }
            if (sameFile && lastClosedMediaMS != 0 && lastClosedMediaPos > 0.0f &&
                (GetTimeMS() - lastClosedMediaMS) < STALE_SYNC_WINDOW_MS &&
                seconds >= lastClosedMediaPos - STALE_SYNC_SLACK_SEC) {
                LogDebug(VB_SYNC, "Ignoring stale sync for just-closed media %s (%.2f, stopped at %.2f)\n",
                         filename.c_str(), seconds, lastClosedMediaPos);
                return;
            }
        }
        OpenMediaOutput(filename);
        int msTime = (seconds > 0.0f) ? (int)(seconds * 1000.0f) : 0;
        StartMediaOutput(filename, msTime);
        masterMediaPosition = seconds;
        std::unique_lock<std::mutex> lock(mediaOutputLock);
        if (!mediaOutput) {
            return;
        }
        mediaOutput->AdjustSpeed(seconds);
        return;
    }
}
