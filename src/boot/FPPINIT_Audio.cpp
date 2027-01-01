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

#include <algorithm>
#include "fpp-json.h"
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "FPPINIT.h"

// Resolve ALSA card number to stable card ID (e.g., 3 -> "S3", 0 -> "ICUSBAUDIO7D")
// Reads /proc/asound/cards: " 3 [S3             ]: USB-Audio - ..."
// Falls back to the card number as string if not found.
// Read the USB product name for an ALSA card from sysfs (e.g. "USB Sound Device").
// Falls back to the ALSA card type name if sysfs is unavailable.
static std::string getAlsaCardProductName(int cardNum, const std::string& fallback) {
    std::string devicePath = "/sys/class/sound/card" + std::to_string(cardNum) + "/device";
    char resolved[PATH_MAX];
    if (realpath(devicePath.c_str(), resolved)) {
        // The ALSA device sysfs node points to a USB interface.
        // The USB product string is in the parent USB device node.
        std::string parentDir = resolved;
        auto pos = parentDir.rfind('/');
        if (pos != std::string::npos) {
            std::string productFile = parentDir.substr(0, pos) + "/product";
            std::string product = GetFileContents(productFile);
            TrimWhiteSpace(product);
            // It is written into PipeWire's SPA-JSON config as a quoted
            // string, and the device chose it: a '"' or '\\' would end the
            // string early, and a config PipeWire can't parse brings audio
            // down at every boot.
            std::string safe;
            for (unsigned char ch : product) {
                if (ch == '"' || ch == '\\') {
                    safe += '\'';
                } else if (ch >= 0x20 && ch != 0x7f) {
                    safe += (char)ch;
                }
            }
            TrimWhiteSpace(safe);
            if (!safe.empty()) {
                return safe;
            }
        }
    }
    return fallback;
}

// Written at boot by setupAudio(); see the comment where it is written.
static const char* const EFFECTIVE_AUDIO_OUTPUT_PATH = "/run/fppd/audio-output.json";

static std::string getAlsaCardId(int cardNum) {
    std::string cardsContent = GetFileContents("/proc/asound/cards");
    if (!cardsContent.empty()) {
        std::istringstream iss(cardsContent);
        std::string line;
        while (std::getline(iss, line)) {
            // Match: " 3 [S3             ]: ..."
            auto bracket = line.find('[');
            auto closeBracket = line.find(']');
            if (bracket != std::string::npos && closeBracket != std::string::npos && closeBracket > bracket) {
                std::string numStr = line.substr(0, bracket);
                TrimWhiteSpace(numStr);
                try {
                    int num = std::stoi(numStr);
                    if (num == cardNum) {
                        std::string cardId = line.substr(bracket + 1, closeBracket - bracket - 1);
                        TrimWhiteSpace(cardId);
                        if (!cardId.empty()) {
                            return cardId;
                        }
                    }
                } catch (...) {}
            }
        }
    }
    return std::to_string(cardNum);
}

// Inverse of getAlsaCardId: resolve a stable ALSA card ID (e.g. "S3",
// "bcm2835ALSA") to its current card number by scanning /proc/asound/cards.
// Returns -1 if no currently-present card matches that ID.
static int getAlsaCardNumForId(const std::string& cardId) {
    if (cardId.empty()) {
        return -1;
    }
    std::istringstream iss(GetFileContents("/proc/asound/cards"));
    std::string line;
    while (std::getline(iss, line)) {
        auto bracket = line.find('[');
        auto closeBracket = line.find(']');
        if (bracket != std::string::npos && closeBracket != std::string::npos && closeBracket > bracket) {
            std::string id = line.substr(bracket + 1, closeBracket - bracket - 1);
            TrimWhiteSpace(id);
            if (id == cardId) {
                std::string numStr = line.substr(0, bracket);
                TrimWhiteSpace(numStr);
                try {
                    return std::stoi(numStr);
                } catch (...) {}
            }
        }
    }
    return -1;
}

// Number of registered cards that aren't the synthetic snd-dummy. Reads
// /proc/asound/cards, which is pure kernel state -- unlike "aplay -l", it needs
// no /dev/snd node and so is visible the instant the card registers.
static int countRealAlsaCards() {
    int count = 0;
    std::istringstream iss(GetFileContents("/proc/asound/cards"));
    std::string line;
    while (std::getline(iss, line)) {
        auto bracket = line.find('[');
        auto closeBracket = line.find(']');
        if (bracket != std::string::npos && closeBracket != std::string::npos && closeBracket > bracket) {
            std::string id = line.substr(bracket + 1, closeBracket - bracket - 1);
            TrimWhiteSpace(id);
            if (id != "Dummy") {
                ++count;
            }
        }
    }
    return count;
}

// True if ALSA card <num> is a USB audio device.  snd-usb-audio, and only it,
// gives each card a /proc/asound/cardN/usbid entry.
static bool alsaCardIsUsb(int num) {
    return num >= 0 && FileExists("/proc/asound/card" + std::to_string(num) + "/usbid");
}

// True if the device tree declares a sound card -- i.e. this board is *expected*
// to have audio, whether or not the driver has bound yet. Used to decide whether
// "no cards yet" means "still coming" or "there is genuinely no audio here", so
// only the ambiguous case ever waits. A board with no sound node (a BeagleBone
// with no audio cape) costs one failed opendir.
static bool deviceTreeDeclaresSoundCard() {
    DIR* dp = opendir("/proc/device-tree");
    if (!dp) {
        return false;
    }
    bool found = false;
    struct dirent* ep = nullptr;
    while (!found && (ep = readdir(dp)) != nullptr) {
        std::string name = ep->d_name;
        // the node is "sound" or, when addressed, "sound@<unit>"
        if (name == "sound" || name.starts_with("sound@")) {
            // Some boards ship the node with status "disabled" (an audio cape
            // overlay flips it to "okay"). A disabled node can never bind, so
            // it must not count as "audio is expected". No status property
            // means enabled per the DT spec.
            std::string status = GetFileContents("/proc/device-tree/" + name + "/status");
            TrimWhiteSpace(status);
            found = status.empty() || status.starts_with("ok");
        }
    }
    closedir(dp);
    return found;
}

// True if a USB audio device is plugged in, whether or not snd-usb-audio has
// bound to it yet. A USB DAC has no device-tree node, so it needs its own check:
// the device appears in sysfs at enumeration, then udev autoloads snd-usb-audio,
// then the card registers -- and setupAudio can land in that gap.
//
// Read from sysfs rather than lsusb: only "lsusb -v" reports interface class, and
// it costs ~200ms on a BeagleBone (it walks and wakes every device) against a
// handful of open() calls here.
//
// bInterfaceClass 01 is USB Audio. Subclass 03 is MIDIStreaming, which yields a
// card with no playback device, so it can never satisfy the probe below -- skip
// it and don't wait on a MIDI controller.
static bool usbAudioDevicePresent() {
    DIR* dp = opendir("/sys/bus/usb/devices");
    if (!dp) {
        return false;
    }
    bool found = false;
    struct dirent* ep = nullptr;
    while (!found && (ep = readdir(dp)) != nullptr) {
        std::string dev = ep->d_name;
        if (dev == "." || dev == "..") {
            continue;
        }
        std::string base = "/sys/bus/usb/devices/" + dev;
        std::string cls = GetFileContents(base + "/bInterfaceClass");
        TrimWhiteSpace(cls);
        if (cls != "01") {
            continue;
        }
        std::string sub = GetFileContents(base + "/bInterfaceSubClass");
        TrimWhiteSpace(sub);
        if (sub != "03") {
            found = true;
        }
    }
    closedir(dp);
    return found;
}

// An ASoC card cannot bind until *every* component it references is present --
// the codec, the CPU DAI (e.g. McASP) and the machine driver (simple-audio-card).
// A cape EEPROM only names the codec, and the rest are device-tree platform
// devices whose drivers udev autoloads from their modalias. On a slow single-core
// board udev's coldplug can land tens of seconds into boot, long after we would
// have given up and taken snd-dummy -- measured ~35s after the codec on a
// BeagleBone, with the card arriving 10s behind snd-dummy.
//
// So do udev's job for the audio devices, early: modprobe the modalias of any
// still-unbound platform device whose compatible looks audio-related. Driving it
// off the kernel's own modalias means no module or SoC name is hardcoded, so this
// works for any cape/codec/CPU-DAI combination.
static void loadPendingSoundDrivers() {
    const std::string base = "/sys/bus/platform/devices";
    DIR* dp = opendir(base.c_str());
    if (!dp) {
        return;
    }
    struct dirent* ep = nullptr;
    while ((ep = readdir(dp)) != nullptr) {
        std::string dev = ep->d_name;
        if (dev == "." || dev == "..") {
            continue;
        }
        std::string path = base + "/" + dev;
        if (FileExists(path + "/driver")) {
            continue; // a driver is already bound
        }
        std::string modalias = GetFileContents(path + "/modalias");
        TrimWhiteSpace(modalias);
        // the modalias embeds the DT compatible, so it is also what we match on.
        // A quote would let the string escape the shell below; nothing the kernel
        // emits contains one, but refuse rather than trust that.
        if (modalias.empty() || modalias.find('\'') != std::string::npos) {
            continue;
        }
        std::string lower = modalias;
        std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
        if (!lower.contains("audio") && !lower.contains("sound") && !lower.contains("mcasp") && !lower.contains("i2s")) {
            continue;
        }
        printf("FPP - Loading sound driver for %s (%s)\n", dev.c_str(), modalias.c_str());
        exec("/sbin/modprobe '" + modalias + "' > /dev/null 2>&1");
    }
    closedir(dp);
}

// Load a PipeWire audio-groups config (pipewire-audio-groups[-simple].json).
// The UI writes these, but fppinit reads them at boot with no one to restart
// it, so every field the readers below touch is checked for the type they read
// it as: a file that fails is reported unusable, which each caller already
// treats as a missing or stale config (regenerate it, or skip it), instead of
// throwing out of fppinit on a wrong-typed value.
static bool loadAudioGroupsConfig(const std::string& path, Json::Value& root) {
    root = Json::Value();
    if (!FileExists(path) || !LoadJsonFromString(GetFileContents(path), root, JsonRoot::Object)) {
        return false;
    }
    auto fits = [](const Json::Value& o, const char* key, Json::ValueType t) {
        return !o.isMember(key) || o[key].isConvertibleTo(t);
    };
    const Json::Value& groups = root["groups"];
    if (!groups.isNull() && !groups.isArray()) {
        return false;
    }
    for (const auto& grp : groups) {
        if (!grp.isObject() || !fits(grp, "enabled", Json::booleanValue) || !fits(grp, "id", Json::intValue) ||
            !fits(grp, "volume", Json::intValue) || !fits(grp, "name", Json::stringValue)) {
            return false;
        }
        const Json::Value& members = grp["members"];
        if (!members.isNull() && !members.isArray()) {
            return false;
        }
        for (const auto& mbr : members) {
            if (!mbr.isObject() || !fits(mbr, "cardId", Json::stringValue) ||
                !fits(mbr, "nodeTarget", Json::stringValue) || !fits(mbr, "volume", Json::intValue)) {
                return false;
            }
        }
    }
    return true;
}

// Returns true if every ALSA card referenced by the PipeWire audio-groups JSON
// is currently present (by stable card ID, as listed in /proc/asound/cards).
// Used to decide whether the cached PipeWire group config is still valid for the
// current hardware without forking the (expensive) regeneration PHP. A removed
// or swapped card -> some referenced cardId is absent -> returns false so the
// regen runs and strips/re-resolves it. The regen resolves by stable card ID
// (not card number), so a card that's still present but renumbered keeps a valid
// config -- which is why presence-by-ID is a sufficient check.
static bool pipewireConfigCardsPresent(const std::string& jsonPath) {
    Json::Value root;
    if (!loadAudioGroupsConfig(jsonPath, root)) {
        return false;
    }
    std::vector<std::string> present;
    std::istringstream iss(GetFileContents("/proc/asound/cards"));
    std::string line;
    while (std::getline(iss, line)) {
        auto b = line.find('[');
        auto e = line.find(']');
        if (b != std::string::npos && e != std::string::npos && e > b) {
            std::string id = line.substr(b + 1, e - b - 1);
            TrimWhiteSpace(id);
            if (!id.empty()) {
                present.push_back(id);
            }
        }
    }
    for (const auto& grp : root["groups"]) {
        for (const auto& mbr : grp["members"]) {
            std::string cid = mbr.get("cardId", "").asString();
            if (!cid.empty() && std::find(present.begin(), present.end(), cid) == present.end()) {
                return false;
            }
        }
    }
    return true;
}

// Normalise an ALSA card ID for use in a PipeWire node name: lowercase, with
// every non-alphanumeric (and non-underscore) character replaced by '_'. Must
// match the convention used by the 95-fpp-alsa-sink.conf generation above and
// by GeneratePipeWireGroupsConfig() in pipewire.php.
static std::string normalizeCardIdForNode(const std::string& cardId) {
    std::string n = cardId;
    std::transform(n.begin(), n.end(), n.begin(), ::tolower);
    for (auto& ch : n) {
        if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') ch = '_';
    }
    return n;
}

// Returns the first output-group member whose cached nodeTarget is a WirePlumber
// name for a card FPP owns (ownedCids: normalised IDs of the cards the boot conf
// covers), or "" if there is none.
//
// Every such card has its WirePlumber device disabled by
// 50-fpp-suppress-alsa-dupes.conf, so that node never exists: the group conf
// built from it links its filter-chain to nothing and plays silently, with no
// error anywhere.  It gets there when the card was hot-plugged (WirePlumber's
// node was the only one when the group was applied) or the group predates the
// suppression rule.  The card-presence check cannot see it -- the card IS
// present -- so without this the cached conf is re-validated every boot.
static std::string pipewireConfigSuppressedTarget(const std::string& jsonPath,
                                                  const std::set<std::string>& ownedCids) {
    Json::Value root;
    if (!loadAudioGroupsConfig(jsonPath, root)) {
        return "";
    }
    for (const auto& grp : root["groups"]) {
        for (const auto& mbr : grp["members"]) {
            std::string cid = mbr.get("cardId", "").asString();
            std::string target = mbr.get("nodeTarget", "").asString();
            if (!cid.empty() && !target.empty() && !startsWith(target, "fpp_alsa_") &&
                ownedCids.count(normalizeCardIdForNode(cid))) {
                return target;
            }
        }
    }
    return "";
}

// Known multi-channel I2S cards whose drivers advertise a continuous channel
// range (e.g. "CHANNELS: [2 8]") that the non-USB range heuristic below would
// clamp to stereo, and whose live /proc hw_params may show a stale 2-channel
// negotiation left over from a previous config.  Returns the minimum channel
// count the card must be configured with, or 0 when no quirk applies.  Matched
// against the card's full `aplay -l` line (issue #2620).
// Mirrored in DetectAlsaCardMaxChannels() in www/api/controllers/pipewire.php.
static int quirkMinChannelsForCard(const std::string& aplayLine) {
    static const std::pair<const char*, int> quirks[] = {
        { "hifiberry_dac8x", 8 }, // HiFiBerry DAC8x / Raspiaudio 8xOUT: 4x stereo DACs on one I2S bus
    };
    std::string lineLc = aplayLine;
    std::transform(lineLc.begin(), lineLc.end(), lineLc.begin(), ::tolower);
    for (const auto& [needle, ch] : quirks) {
        if (lineLc.find(needle) != std::string::npos) {
            return ch;
        }
    }
    return 0;
}

// Return the single-group member cardId recorded in a Simple-mode groups JSON,
// or "" if the file is absent/empty/unparseable or has no member. Simple mode
// always has exactly one group with one member (the selected output card).
static std::string simpleConfigCardId(const std::string& jsonPath) {
    Json::Value root;
    if (!loadAudioGroupsConfig(jsonPath, root)) return "";
    const Json::Value& groups = root["groups"];
    if (!groups.isArray() || groups.empty()) return "";
    const Json::Value& members = groups[0]["members"];
    if (!members.isArray() || members.empty()) return "";
    return members[0].get("cardId", "").asString();
}

// Open the device in one PCM format and report the sample rate the driver
// actually settled on -- 0 if the format is unusable or the probe could not run.
//
// This has to be an open.  `aplay --dump-hw-params` reports the unrefined
// capability space and ignores both -f and -r, so a fixed-bit-clock I2S card
// (TI McASP driving a PCM5102A on a BeagleBone cape) lists "FORMAT: S16_LE
// S32_LE" and "RATE: [11025 44100]" while in fact only S16_LE reaches 44100:
// the bit clock is the constant, not the rate, so 32 bits/frame x 44100 ==
// 64 bits/frame x 22050.  Nothing in the advertised space shows that coupling.
//
// Feeding 8KB of zeros opens the device, negotiates, and exits in ~250ms.  The
// payload is silence, so nothing audible is emitted.
//
// Two different failures have to be told apart, and neither can be read off the
// banner: aplay prints "Playing raw data ..." from header() *before*
// set_params() negotiates anything, so it appears even for a format the card
// then rejects.  An unusable format exits non-zero ("Sample format non
// available"); a rate the driver refines to something else only warns
// ("rate is not accurate (requested = X, got = Y)") and still exits 0.  So:
// judge usability by exit status, and take the achieved rate from the warning.
// Keep in sync with PipeWireProbeFormatRate() in www/api/controllers/pipewire.php.
static constexpr char kProbeRcTag[] = "fpp-audio-probe-rc:";

static int achievedRateForFormat(const std::string& alsaPath, const std::string& pwFmt,
                                 int rate, int channels) {
    std::string alsaFmt;
    if (pwFmt == "S32LE") {
        alsaFmt = "S32_LE";
    } else if (pwFmt == "S24_32LE") {
        alsaFmt = "S24_LE";
    } else if (pwFmt == "S24LE") {
        alsaFmt = "S24_3LE";
    } else if (pwFmt == "S16LE") {
        alsaFmt = "S16_LE";
    } else {
        return 0;
    }
    if (rate <= 0) rate = 44100;
    if (channels <= 0) channels = 2;
    // $? after the pipeline is aplay's own status; echo it so the exit code
    // survives execAndReturn(), which only hands back stdout.
    std::string out = execAndReturn("head -c 8192 /dev/zero | timeout 2 /usr/bin/aplay -D " +
                                    alsaPath + " -t raw -f " + alsaFmt + " -r " +
                                    std::to_string(rate) + " -c " + std::to_string(channels) +
                                    " - 2>&1; echo \"" + kProbeRcTag + "$?\"");
    // Unverifiable (device busy, probe timed out, aplay missing, shell never ran).
    const size_t tagPos = out.rfind(kProbeRcTag);
    if (tagPos == std::string::npos) {
        return 0;
    }
    if (std::strtol(out.c_str() + tagPos + (sizeof(kProbeRcTag) - 1), nullptr, 10) != 0) {
        return 0;
    }
    std::smatch m;
    if (std::regex_search(out, m, std::regex(R"(not accurate \(requested = \d+Hz, got = (\d+)Hz\))"))) {
        try {
            return std::stoi(m[1].str());
        } catch (...) {
        }
    }
    return rate; // negotiated exactly what was asked for
}

// Widest first, so the first match in a FORMAT line is the best one. ALSA spells
// these with an underscore before LE, PipeWire without.
static const std::pair<const char*, const char*> kPcmFormatNames[] = {
    { "S32_LE", "S32LE" },
    { "S24_LE", "S24_32LE" }, // 24-bit in a 32-bit container
    { "S24_3LE", "S24LE" },   // packed 24-bit (3 bytes)
    { "S16_LE", "S16LE" },
};

// ALSA's spelling of a single PCM format -> PipeWire's. Anything unrecognised
// (an exotic or big-endian format) uses the legacy S16LE fallback.
static std::string pipewireFormatName(const std::string& alsaFmt) {
    for (const auto& [alsaName, pwName] : kPcmFormatNames) {
        if (alsaFmt == alsaName) {
            return pwName;
        }
    }
    return "S16LE";
}

// Pick the widest PCM format the card advertises that costs no sample rate
// relative to S16LE when the card supports it.
//
// The question is NOT "does this format hold the rate we asked for".  A card can
// be unable to deliver the requested rate in ANY format -- an AM62x PCM5102A cape
// clocks no lower than 88200, so a 44100 request is refined upward for S16_LE and
// S32_LE alike.  Treating any refinement as a rejection there throws away S32 for
// a card that pays nothing to provide it.  Meanwhile the AM335x cape refines
// S32_LE from 44100 down to 22050 while S16_LE holds 44100 exactly, and taking
// S32 there is what makes PipeWire fail adapter creation, abort context creation,
// exit, and get restarted by systemd every few seconds forever (issue #2811).
//
// Both are the same rule once the comparison is made against what the fallback
// actually achieves rather than against what we asked for: widen only when it is
// free.  Measured on both capes; see the achievedRateForFormat() probe.
static std::string bestFormatForRate(const std::string& fmtLine, const std::string& alsaPath,
                                     int rate, int channels) {
    // Nothing wider is even advertised -- skip the baseline probe entirely.
    bool anyWider = false;
    for (size_t i = 0; i + 1 < std::size(kPcmFormatNames); ++i) {
        anyWider |= fmtLine.find(kPcmFormatNames[i].first) != std::string::npos;
    }
    if (!anyWider) {
        return "S16LE";
    }
    const bool hasS16 = fmtLine.find("S16_LE") != std::string::npos;
    // The rate to beat when S16 is available. If that advertised baseline cannot
    // be established (device busy, probe timed out), decline to widen: a
    // needlessly narrow format costs only bit depth, a wrongly wide one costs all
    // audio. Cards that do not advertise S16 must use one of their real formats.
    const int baselineRate = hasS16
                                 ? achievedRateForFormat(alsaPath, "S16LE", rate, channels)
                                 : 0;
    if (hasS16 && baselineRate <= 0) {
        return "S16LE";
    }
    std::string advertisedFallback;
    // Stop before the last entry: S16LE is the fallback, already probed above.
    for (size_t i = 0; i + 1 < std::size(kPcmFormatNames); ++i) {
        const auto& [alsaName, pwName] = kPcmFormatNames[i];
        if (fmtLine.find(alsaName) == std::string::npos) {
            continue;
        }
        advertisedFallback = pwName;
        const int achievedRate = achievedRateForFormat(alsaPath, pwName, rate, channels);
        if ((!hasS16 && achievedRate > 0) ||
            (hasS16 && achievedRate >= baselineRate)) {
            return pwName;
        }
    }
    return hasS16 ? "S16LE" : advertisedFallback;
}

// Version of the rules the ALSA probe below applies when it derives an adapter
// from a card (format, rate, channels, headroom, quirks).
//
// 95-fpp-alsa-sink.conf lives in /etc and so survives every upgrade, and the
// "adapters already match present cards" fast path re-validates only which cards
// it names -- not how it described them.  Without a version, an install keeps a
// conf that FPP's own code would no longer generate, forever: fixing a probe rule
// only ever helps boxes flashed after the fix, never the ones already broken by
// it.  That is not hypothetical.  Generation 1 (untagged) could pick S32LE for a
// fixed-bit-clock I2S cape that only reaches S16LE at the target rate; PipeWire
// then failed adapter creation, aborted context creation and exited, and systemd
// restarted it every few seconds indefinitely -- thousands of restarts and no
// audio on a box that had already installed the fix (issue #2811).
//
// Bump this whenever the probe can produce a different conf for unchanged
// hardware.  Costs one extra probe on the first boot after the upgrade.
static constexpr int kAlsaSinkConfGeneration = 8;

static std::string alsaSinkConfGenerationTag() {
    return "# FPP ALSA sink adapters (generation " + std::to_string(kAlsaSinkConfGeneration) + ")";
}

// Marker recording the rate the AudioFormat setting asked for when the conf was
// written, so the boot-time cache check can tell that the setting has changed.
//
// It cannot read that back off default.clock.rate: since the graph clock started
// following the hardware, that field holds the rate the card *achieved*, which a
// fixed-bit-clock cape refines upward (an AM62x PCM5102A asks for 44100 and lands
// on 88200).  Comparing it against the configured rate therefore mismatched on
// every boot for exactly the capes that refine, forcing a full re-probe each time
// -- several seconds of aplay --dump-hw-params -- only to regenerate a
// byte-identical file.  Nor can audio.rate serve: the capture adapters emit a
// fixed 44100, so a plain search finds the wrong one on a card with a mic.
static std::string alsaSinkConfRateTag(int configuredRate) {
    return "# configured rate: " + std::to_string(configuredRate);
}

// Marker recording the AudioPeriodSize the conf was written with.
//
// Same job as alsaSinkConfRateTag(), for the same reason: perSize is consumed
// only where the adapters are written, so without a tag to compare, changing
// AudioPeriodSize left a conf that still declared the old api.alsa.period-size
// and every boot logged "already match present cards; skipping probe".  The
// setting read as applied in the UI while the graph never saw it.
//
// It cannot be read back off api.alsa.period-size: the capture adapters do not
// carry one, and a plain search would find whichever sink adapter came first
// rather than the value this boot would write.
static std::string alsaSinkConfPeriodSizeTag(int perSize) {
    return "# period size: " + std::to_string(perSize);
}

// Marker recording the cards the probe *considered*, which is not the same as
// the cards it ended up writing an adapter for.
//
// The validity check used to compare the adapters in the conf against the
// present candidate cards, but the probe drops a candidate whenever the device
// turns out to be unusable -- an IEC958-only HDMI card, or one that will not
// open.  Those cards are still present and still candidates on the next boot,
// so the two sets could never agree and the fast path was dead: a Pi with a
// connected display re-ran the whole ALSA probe, several seconds of aplay
// --dump-hw-params, on every single boot, and silently -- none of the three
// checks that print a reason was the one rejecting it.
//
// Comparing the candidate sets instead asks the question that actually matters:
// the hardware on offer is unchanged, so the probe would reach the same
// conclusions, skips included.  A card that was merely busy at probe time gets
// its skip cached too, which the no-sinks recovery at the end of runAudioSetup()
// already exists to catch, and a probe-rule change is what the generation tag
// above is for.
static std::string alsaSinkConfCardsTag(const std::set<std::string>& cids) {
    std::string tag = "# cards:";
    for (const auto& c : cids) {
        tag += " " + c;
    }
    return tag;
}

// api.alsa.headroom for a USB card, which is decided by whether the card can end
// up *following* someone else's clock.
//
// A USB card's oscillator is its own, unrelated to whatever drives the PipeWire
// graph, so when several sinks share one driver graph the followers need slack
// for the adaptive resampler to absorb the drift in -- without it the resampler
// hard-resyncs, which is audible as crackle and pitch wobble.  That is what
// kUsbHeadroomSharedGroup buys.
//
// A card that is the only sink in its group has nobody to follow: PipeWire makes
// it the graph driver (pw-top shows it as the one node with a non-zero quantum),
// so the graph clock *is* that card's oscillator and there is no drift to absorb.
// Every frame of headroom is then pure added output latency.
//
// Measured through fppd/GStreamer on a Pi 5 with a full-speed USB dongle at
// 44.1 kHz, reading the card's own queue depth from
// /proc/asound/cardN/pcm0p/sub0/status (the same figure GStreamerOut.cpp uses to
// correct reported position): 156 ms of delay at 4096, 109 ms at 2048, 86 ms at
// 1024 -- with zero xruns on the sink node through sustained playback under a
// fully loaded CPU at each value.  Below 1024 PipeWire's own minimum buffer fill
// dominates and further cuts stop paying: 512 saves only 13 ms more than 1024,
// and 256 only 3 ms beyond that, for a steadily thinner scheduling margin.  1024
// is that knee, and it is what a non-drifting card actually needs.
static constexpr int kUsbHeadroomSoleSink = 1024;
static constexpr int kUsbHeadroomSharedGroup = 4096;
static constexpr int kHeadroomNonUsb = 256;

// How many members the largest audio group containing each card has, keyed by
// stable ALSA card ID -- i.e. how many sinks that card may have to share a
// driver graph with.  Cards absent from the result are in no group at all: they
// still get an adapter, but nothing links to it, so they can only ever drive
// their own (idle) graph and count as sole sinks.
//
// Read straight from the groups JSON rather than from the live graph because
// this runs while 95-fpp-alsa-sink.conf is being written, before any of those
// nodes exist.  The file persists across reboots, so the answer is available at
// the point the decision has to be made.
static std::map<std::string, int> pipewireGroupSizeByCard(const std::string& jsonPath) {
    std::map<std::string, int> sizes;
    Json::Value root;
    if (!loadAudioGroupsConfig(jsonPath, root) || !root.isMember("groups")) {
        return sizes;
    }
    for (const auto& grp : root["groups"]) {
        // A disabled group is not built into the graph, so its members are not
        // sharing anything and must not be charged the follower's headroom.
        if (grp.isMember("enabled") && !grp["enabled"].asBool()) {
            continue;
        }
        const int count = static_cast<int>(grp["members"].size());
        for (const auto& mbr : grp["members"]) {
            const std::string cid = mbr.get("cardId", "").asString();
            if (cid.empty()) {
                continue;
            }
            if (count > sizes[cid]) {
                sizes[cid] = count;
            }
        }
    }
    return sizes;
}

// Marker recording which cards the conf charged the shared-group USB headroom.
//
// Group membership changes without the set of present cards changing -- adding a
// second card to a group in the UI is exactly that -- so the cards tag above
// cannot see it, and the fast path would keep serving a conf whose headroom no
// longer matches the graph.  Recording the decision itself makes the check able
// to notice.  Empty (the common single-card case) is a meaningful value, not a
// missing one, so the tag is always written.
static std::string alsaSinkConfUsbHeadroomTag(const std::set<std::string>& sharedCids) {
    std::string tag = "# usb shared-group cards:";
    for (const auto& c : sharedCids) {
        tag += " " + c;
    }
    return tag;
}

// Every context.objects entry PipeWire creates is mandatory by default: if one
// fails, the daemon aborts context creation and exits (234).  systemd then
// restarts it, and because fpp-pipewire.service sets StartLimitIntervalSec=0 it
// never gives up -- so one un-openable object crash-loops the whole media stack
// forever, taking audio, video routing, AES67, Opus RTP and RTSP with it.
//
// That is not hypothetical for the objects below.  They are backed by real
// hardware, which can be absent for reasons entirely outside FPP: a USB adapter
// unplugged between boots, a card another process already holds, or -- the case
// this was found on -- an HDMI monitor that is switched off, whose vc4 audio
// device is still registered in /proc/asound/cards but returns ENOTSUPP on open
// because the powered-down display supplies no ELD.  A show controller's HDMI
// monitor being off is the normal state, not a fault.
//
// nofail makes such a failure skip just that object: the node is not created,
// the reason is still logged, and everything else in the graph comes up.  The
// missing node is then visible on the Troubleshooting page rather than being
// inferred from a daemon that will not start.
static constexpr const char* kNoFailFlag = "flags = [ nofail ]";

// priority.session for the Simple-mode sink fppd plays to.  KEEP IN SYNC with
// FPPD_SINK_SESSION_PRIORITY in www/api/controllers/pipewire.php.
static constexpr int kFppdSinkSessionPriority = 2000;

// Build the contents of 97-fpp-audio-groups.conf for the Simple-mode synthetic
// group: a single 2-channel "Default" group whose one member is the selected
// sound card.  This reproduces, byte-for-byte for the simple case, what
// GeneratePipeWireGroupsConfig() in www/api/controllers/pipewire.php emits:
//
//   * an optional context.objects ALSA adapter — only when the card has no
//     boot-time fpp_alsa_* node from 95-fpp-alsa-sink.conf (the snd-dummy
//     fallback, which is detected after that conf was written),
//   * a per-member delay filter-chain (delay always present at 0s so the UI
//     can adjust it live during calibration — see $hasDelay = true in the PHP),
//   * a combine-stream group sink named fpp_group_default targeting the
//     filter-chain's virtual sink.
//
// Generating this here avoids forking PHP (apply_pipewire_simple_config /
// regenerate_pipewire_groups) on first boot, which costs ~10-30s of
// interpreter + common.php/pipewire.php startup on a single-core SBC.
static std::string buildSimplePipeWireGroupsConf(int card, const std::string& cId,
                                                 bool cardHasBootAdapter, int perSize,
                                                 int pipewireSampleRate) {
    const std::string cidNorm = normalizeCardIdForNode(cId);
    const std::string nodeName = "fpp_alsa_" + cidNorm; // adapter (boot-time 95 conf or custom below)
    const std::string fxNode = "fpp_fx_g1_" + cidNorm;  // filter-chain virtual sink
    const std::string fxOut = fxNode + "_out";

    std::ostringstream c;
    c << "# Auto-generated by FPP - PipeWire Audio Output Groups\n";
    c << "# Do not edit manually - managed via FPP UI\n\n";

    // No real sound card: the selection resolved to the synthetic snd-dummy.
    // Building the normal graph here (hw:Dummy adapter -> filter-chain ->
    // combine-stream) pins the dummy PCM open, and because the filter-chain's
    // playback link is not passive the sink never reaches idle, so PipeWire
    // cycles the graph at the quantum rate (~47 wakeups/s) forever -- measured
    // at 4% of a core on a single-core K8-PB that can never produce sound.
    //
    // fppd still needs *a* sink: media playback drives sequence position, and
    // with no sink at all pipewiresink fails with "no target node available"
    // and returns instantly instead of playing in real time, which would break
    // sequence timing on exactly these boards.  (WirePlumber ships
    // scripts/fallback-sink.lua for this, but it is not registered in any
    // profile, so no auto_null is ever created.)
    //
    // A null-audio-sink satisfies both: it consumes in real time so timing is
    // preserved, and it suspends when idle so the graph parks completely.
    // It must be wrapped in the `adapter` factory (as WirePlumber's own
    // fallback-sink does) -- created via spa-node-factory directly it gets no
    // usable ports and linking fails the same way as having no sink at all.
    if (cId == "Dummy") {
        c << "# No sound card detected - a null sink keeps media playback (and so\n";
        c << "# sequence timing) working while letting the graph park when idle.\n";
        c << "context.objects = [\n";
        c << "  { factory = adapter\n";
        c << "    args = {\n";
        c << "      factory.name = support.null-audio-sink\n";
        c << "      node.name = \"fpp_group_default\"\n";
        c << "      node.description = \"FPP Audio (no sound card)\"\n";
        c << "      media.class = \"Audio/Sink\"\n";
        c << "      audio.rate = " << pipewireSampleRate << "\n";
        c << "      audio.channels = 2\n";
        c << "      audio.position = [ FL FR ]\n";
        c << "      monitor.channel-volumes = true\n";
        c << "    }\n";
        c << "    " << kNoFailFlag << "\n";
        c << "  }\n";
        c << "]\n";
        return c.str();
    }

    if (!cardHasBootAdapter) {
        // No boot-time adapter exists for this card (snd-dummy: the dummy is
        // loaded after 95-fpp-alsa-sink.conf is generated, so it never gets a
        // node there). Create the adapter inline so the filter-chain/combine
        // playback has a real sink to target. Detect the best PCM format the
        // device advertises, using S16LE only when no PCM format is available.
        // Capture the advertised format list here, but defer choosing one until
        // alsaPath is resolved below: the rate-holding probe has to open the
        // device we will actually configure (hw: or sysdefault:), not a guess.
        std::string fmt = "S16LE";
        std::string fmtLine;
        std::string hwParams = execAndReturn("timeout 2 /usr/bin/aplay -D hw:" + cId +
                                                " --dump-hw-params /dev/zero 2>&1 | head -40");
        std::smatch fmtMatch;
        if (std::regex_search(hwParams, fmtMatch, std::regex(R"(FORMAT[^:]*:\s+(.+))"))) {
            fmtLine = fmtMatch[1].str();
        }
        // Some cards expose only IEC958_SUBFRAME_LE passthrough on raw hw: with
        // no standard PCM format (e.g. the Pi Zero W2 / Pi 3 vc4-hdmi card under
        // KMS). PipeWire's SPA ALSA plugin cannot open a passthrough-only hw:
        // device, so no sink is created and the fpp_group_default combine-stream
        // ends up with no target, making GStreamer fail with "Failed to connect".
        // sysdefault: routes through ALSA's dmix/plug layer (which downconverts
        // IEC958 to normal PCM), so use it whenever hw: lacks a PCM format but
        // sysdefault: provides one.
        std::string alsaPath = "hw:" + cId;
        bool hasPcmFmt = hwParams.find("S16_LE") != std::string::npos ||
                         hwParams.find("S24_LE") != std::string::npos ||
                         hwParams.find("S32_LE") != std::string::npos;
        if (!hasPcmFmt && hwParams.find("IEC958_SUBFRAME_LE") != std::string::npos) {
            std::string sysParams = execAndReturn("timeout 2 /usr/bin/aplay -D sysdefault:" + cId +
                                                    " --dump-hw-params /dev/zero 2>&1 | head -40");
            if (sysParams.find("S16_LE") != std::string::npos ||
                sysParams.find("S24_LE") != std::string::npos ||
                sysParams.find("S32_LE") != std::string::npos) {
                alsaPath = "sysdefault:" + cId;
            }
        }
        // Now that the target device is known, pick the widest advertised format
        // that can actually hold the configured rate on it.
        if (!fmtLine.empty()) {
            fmt = bestFormatForRate(fmtLine, alsaPath, pipewireSampleRate, 2);
        }
        const std::string desc = getAlsaCardProductName(card, cId) + " (" + cId + ")";
        c << "# Custom FPP ALSA adapter nodes\n";
        c << "# These provide sinks for cards with no WirePlumber node or needing extra channels\n";
        c << "context.objects = [\n";
        c << "  { factory = adapter\n";
        c << "    args = {\n";
        c << "      factory.name = api.alsa.pcm.sink\n";
        c << "      node.name = \"" << nodeName << "\"\n";
        c << "      node.description = \"" << desc << "\"\n";
        c << "      media.class = \"Audio/Sink\"\n";
        c << "      api.alsa.path = \"" << alsaPath << "\"\n";
        c << "      api.alsa.period-size = " << perSize << "\n";
        c << "      api.alsa.headroom = 256\n";
        c << "      audio.format = \"" << fmt << "\"\n";
        c << "      audio.rate = " << pipewireSampleRate << "\n";
        c << "      audio.channels = 2\n";
        c << "      audio.position = [ FL FR ]\n";
        c << "    }\n";
        c << "    " << kNoFailFlag << "\n";
        c << "  }\n";
        c << "]\n\n";
    }

    // Passive links let the graph reach idle so PipeWire can suspend the card.
    // A non-passive playback link keeps the ALSA sink running forever, so the
    // whole chain (combine -> filter-chain -> sink, plus any resampling) is
    // recomputed every quantum on a box that is playing nothing -- measured at
    // 4-5% of a core on single-core boards.  Marking these links passive means
    // only a real stream starts the graph.  Settable so it can be turned off if
    // a card misbehaves coming out of suspend.
    const bool passiveSinks = getRawSettingInt("PipeWirePassiveSinks", 1) != 0;
    c << "context.modules = [\n";
    // Delay filter-chain (0s) — always emitted, matching the PHP, so the
    // running graph has the fpp_fx_g1_* nodes the UI adjusts during calibration.
    c << "  # Filter chain (Delay) for: " << cId << " (Group 1)\n";
    c << "  { name = libpipewire-module-filter-chain\n";
    c << "    args = {\n";
    c << "      node.description = \"Delay: " << cId << "\"\n";
    c << "      filter.graph = {\n";
    c << "        nodes = [\n";
    c << "          { type = builtin label = delay name = delay_l config = { \"max-delay\" = 5 } control = { \"Delay (s)\" = 0 } }\n";
    c << "          { type = builtin label = delay name = delay_r config = { \"max-delay\" = 5 } control = { \"Delay (s)\" = 0 } }\n";
    c << "        ]\n";
    c << "        links = [\n";
    c << "        ]\n";
    c << "        inputs = [ \"delay_l:In\" \"delay_r:In\" ]\n";
    c << "        outputs = [ \"delay_l:Out\" \"delay_r:Out\" ]\n";
    c << "      }\n";
    c << "      capture.props = {\n";
    c << "        node.name = \"" << fxNode << "\"\n";
    c << "        media.class = Audio/Sink\n";
    c << "        audio.channels = 2\n";
    c << "        audio.position = [ FL FR ]\n";
    c << "      }\n";
    c << "      playback.props = {\n";
    c << "        node.name = \"" << fxOut << "\"\n";
    c << "        node.target = \"" << nodeName << "\"\n";
    if (passiveSinks) {
        c << "        node.passive = true\n";
    }
    c << "        stream.dont-remix = true\n";
    c << "        audio.channels = 2\n";
    c << "        audio.position = [ FL FR ]\n";
    c << "      }\n";
    c << "    }\n";
    c << "  }\n";
    // combine-stream group sink (the node fppd targets via PipeWireSinkName).
    c << "  { name = libpipewire-module-combine-stream\n";
    c << "    args = {\n";
    c << "      combine.mode = sink\n";
    c << "      node.name = \"fpp_group_default\"\n";
    c << "      node.description = \"Default\"\n";
    c << "      combine.latency-compensate = false\n";
    c << "      combine.props = {\n";
    c << "        audio.position = [ FL FR ]\n";
    // Outranks every other sink (WirePlumber's own ALSA nodes reach ~1000;
    // FPP's adapters carry none), so WirePlumber picks fppd's sink as the
    // default itself when it has no stored choice -- see
    // syncPipeWireDefaultSink().  A stored choice still wins (20000+).
    c << "        priority.session = " << kFppdSinkSessionPriority << "\n";
    c << "      }\n";
    c << "      stream.props = {\n";
    if (passiveSinks) {
        c << "        node.passive = true\n";
    }
    c << "        stream.dont-remix = true\n";
    c << "      }\n";
    c << "      stream.rules = [\n";
    c << "        { matches = [\n";
    c << "            { media.class = \"Audio/Sink\"\n";
    c << "              node.name = \"" << fxNode << "\"\n";
    c << "            }\n";
    c << "          ]\n";
    c << "          actions = {\n";
    c << "            create-stream = {\n";
    c << "              node.target = \"" << fxNode << "\"\n";
    c << "              combine.audio.position = [ FL FR ]\n";
    c << "              audio.position = [ FL FR ]\n";
    c << "            }\n";
    c << "          }\n";
    c << "        }\n";
    c << "      ]\n";
    c << "    }\n";
    c << "  }\n";
    c << "]\n";
    return c.str();
}

// Ensure the WirePlumber "block combine fallback" hook is installed. It is a
// static, hardware-independent script shipped in the repo under /opt/fpp/etc;
// copy it into WirePlumber's search paths if absent. Without it, combine-stream
// output nodes can get rogue links to the default sink (doubled audio). A fresh
// image does not yet have it in /etc + /usr/share, so the Simple-mode C++ path
// installs it here rather than forking the PHP just to bootstrap it.
// Returns true if the hook is present (or was just installed from the shipped
// copy), false only if the shipped source is missing (a broken checkout — the
// files are committed to the repo, so this normally can't happen) so the caller
// can fall back to the PHP apply path for the rest of the work.
static bool ensureWirePlumberLinkingHook() {
    const std::string luaSrc = "/opt/fpp/etc/wireplumber/scripts/linking/fpp-block-combine-fallback.lua";
    const std::string luaDst = "/usr/share/wireplumber/scripts/linking/fpp-block-combine-fallback.lua";
    const std::string confSrc = "/opt/fpp/etc/wireplumber/wireplumber.conf.d/60-fpp-block-combine-fallback.conf";
    const std::string confDst = "/etc/wireplumber/wireplumber.conf.d/60-fpp-block-combine-fallback.conf";
    if (!FileExists(luaSrc) || !FileExists(confSrc)) {
        return false; // shipped copies not present (pre-upgrade install) — let PHP handle it
    }
    if (!FileExists(luaDst)) {
        exec("/bin/mkdir -p /usr/share/wireplumber/scripts/linking");
        CopyFileContents(luaSrc, luaDst);
        chmod(luaDst.c_str(), 0644); // world-readable to match the PHP installer (WirePlumber may run non-root)
    }
    if (!FileExists(confDst)) {
        exec("/bin/mkdir -p /etc/wireplumber/wireplumber.conf.d");
        CopyFileContents(confSrc, confDst);
        chmod(confDst.c_str(), 0644);
    }
    return true;
}

// Bounded wait for FPP's sinks to exist in the graph. pactl against a graph that
// is up but has not finished loading its modules silently sets nothing, so the
// volume restore needs the nodes to be there first. Replaces a flat sleep on the
// paths that skip the regeneration: normally returns on the first poll, and it
// cannot outlast maxSeconds if the graph never comes up.
//
// Returns false on timeout, which is also the audio stack's failure signal: see
// the recovery block at the end of runAudioSetup().
static bool waitForPipeWireSinks(int maxSeconds) {
    const std::string cmd = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
                            "PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse "
                            "/usr/bin/pactl list short sinks 2>/dev/null";
    for (int i = 0; i < maxSeconds * 4; i++) {
        if (execAndReturn(cmd).find("fpp_") != std::string::npos) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return false;
}

static void setPipeWireSinkMute(const std::string& node, bool mute) {
    if (node.empty() || node.find('\'') != std::string::npos) {
        return;
    }
    exec("PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
         "PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse "
         "/usr/bin/pactl set-sink-mute '" +
         node + "' " + (mute ? "1" : "0") + " 2>/dev/null");
}

static void setPipeWireSinkVolume(const std::string& node, int volPct) {
    // Node names are generated by normalizeCardIdForNode() (alphanumerics and
    // underscore only), but nodeTarget comes straight out of the user's JSON --
    // refuse anything that could escape the single quotes rather than handing it
    // to a shell.
    if (node.empty() || node.find('\'') != std::string::npos) {
        return;
    }
    if (volPct < 0) volPct = 0;
    if (volPct > 200) volPct = 200;
    exec("PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
         "PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse "
         "/usr/bin/pactl set-sink-volume '" +
         node + "' " + std::to_string(volPct) + "% 2>/dev/null");
}

// Make the sink fppd plays to (PipeWireSinkName) the graph's default sink, so a
// client that names no target -- a plugin's player, anything speaking plain
// PulseAudio -- takes the same route as show audio (issue #3063).  The UI's
// applies already do this, but a boot never did: what WirePlumber remembered
// from the last apply stood, and with nothing remembered (a first boot, whose
// Simple config is generated here in C++) every FPP sink ties on priority and
// the first adapter wins -- card 0, whichever card AudioOutput selected.
//
// pactl rather than the metadata directly: pipewire-pulse refuses a sink that
// is not in the graph, so a name that never came up leaves the old default
// rather than pointing everything at nothing.
//
// It has to wait for WirePlumber.  The "default" metadata belongs to it, and
// pipewire and wireplumber start together: a set made as WirePlumber starts
// (the same second, measured on a Pi 3B+) is overwritten by its own pick and
// never reaches its state file, so the default fell back to card 0 within
// minutes of the log saying it was set.  WirePlumber publishing
// default.audio.sink is the sign its default-nodes logic is running.  A set
// made after that is stored (wireplumber/default-nodes) and restored by every
// later restart of the stack, so it holds without being re-run.
//
// KEEP IN SYNC with the pactl set-default-sink calls in
// www/api/controllers/pipewire.php, which choose the same sink.
static std::string pipeWireDefaultMetadata(const std::string& key) {
    return execAndReturn("PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
                         "timeout 2 /usr/bin/pw-metadata -n default 0 " + key + " 2>/dev/null");
}

static void syncPipeWireDefaultSink() {
    std::string target;
    getRawSetting("PipeWireSinkName", target);
    TrimWhiteSpace(target);
    // Node names FPP generates are slugged to [a-z0-9_]; refuse anything that
    // could escape the shell's quotes.
    if (target.empty() || target.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != std::string::npos) {
        return;
    }
    const std::string env = "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
                            "PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse ";

    int waited = 0;
    while (pipeWireDefaultMetadata("default.audio.sink").find("value:") == std::string::npos && waited < 40) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        ++waited;
    }
    if (waited >= 40) {
        printf("FPP - WirePlumber published no default sink within 10s; setting %s anyway\n", target.c_str());
    }

    // What WirePlumber stores, as well as what is in effect: an effective
    // default that matches only by WirePlumber's own pick is not stored, and
    // the next restart can pick differently.
    const std::string storedValue = "{\"name\":\"" + target + "\"}";
    auto isStored = [&]() {
        return pipeWireDefaultMetadata("default.configured.audio.sink").find(storedValue) != std::string::npos;
    };
    auto effective = [&]() {
        std::string s = execAndReturn(env + "/usr/bin/pactl get-default-sink 2>/dev/null");
        TrimWhiteSpace(s);
        return s;
    };
    std::string current = effective();
    if (current == target && isStored()) {
        return;
    }
    // "<id>\t<name>\t..." -- match the whole name, not a prefix of a longer one.
    const std::string sinks = execAndReturn(env + "/usr/bin/pactl list short sinks 2>/dev/null");
    if (sinks.find("\t" + target + "\t") == std::string::npos) {
        printf("FPP - PipeWire default sink left as '%s': %s is not in the graph\n", current.c_str(), target.c_str());
        return;
    }
    printf("FPP - PipeWire default sink: %s (was '%s')\n", target.c_str(), current.c_str());
    // Re-checked rather than trusted: WirePlumber can still be settling its
    // first pick when the metadata appears.
    for (int attempt = 0; attempt < 5; attempt++) {
        exec(env + "/usr/bin/pactl set-default-sink '" + target + "' 2>/dev/null");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (isStored() && effective() == target) {
            return;
        }
    }
    printf("FPP - PipeWire default sink did not hold at %s (now '%s')\n", target.c_str(), effective().c_str());
}

// A playback stream's level, as a linear gain set on the running node with
// pw-cli -- the stage pactl and the UI's faders drive (channelVolumes).  The
// generated config's channelmix.volume is not applied by PipeWire, and a
// stream node is no sink for pactl set-sink-volume.
// KEEP IN SYNC with pw_set_node_volume_linear() in pipewire.php.
static void setPipeWireNodeVolumeLinear(int nodeId, int volPct, int channels) {
    volPct = std::max(0, std::min(100, volPct));
    std::string vals;
    for (int i = 0; i < std::max(1, channels); i++) {
        char v[16];
        snprintf(v, sizeof(v), "%s%.4g", i ? ", " : "", volPct / 100.0);
        vals += v;
    }
    exec("PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
         "/usr/bin/pw-cli set-param " +
         std::to_string(nodeId) + " Props '{ channelVolumes: [ " + vals + " ] }' >/dev/null 2>&1");
}

// A node in the running graph, as the input group levels below look for it.
struct PipeWireStreamNode {
    int id = 0;
    int channels = 2;
    std::string name;
    std::string target;
};

// Every node in the running graph, from one pw-dump: its name, what it was
// told to connect to, and how many channels its volume has (from the
// channelVolumes it reports; stereo if it reports none).
// KEEP IN SYNC with pw_node_channel_count() in pipewire.php.
static std::vector<PipeWireStreamNode> pipeWireStreamNodes() {
    std::vector<PipeWireStreamNode> nodes;
    const std::string out = execAndReturn("PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp "
                                          "/usr/bin/pw-dump 2>/dev/null");
    Json::Value dump;
    if (out.find('[') == std::string::npos || !LoadJsonFromString(out, dump, JsonRoot::Array)) {
        return nodes;
    }
    auto str = [](const Json::Value& o, const char* key) {
        return o.isObject() && o[key].isString() ? o[key].asString() : std::string();
    };
    for (const auto& obj : dump) {
        if (str(obj, "type") != "PipeWire:Interface:Node" || !obj["id"].isIntegral() || !obj["info"].isObject()) {
            continue;
        }
        const Json::Value& info = obj["info"];
        PipeWireStreamNode n;
        n.id = obj["id"].asInt();
        n.name = str(info["props"], "node.name");
        n.target = str(info["props"], "node.target");
        if (n.target.empty()) {
            n.target = str(info["props"], "target.object");
        }
        const Json::Value& params = info["params"];
        if (params.isObject() && params["Props"].isArray()) {
            for (const auto& p : params["Props"]) {
                if (p.isObject() && p["channelVolumes"].isArray() && !p["channelVolumes"].empty()) {
                    n.channels = p["channelVolumes"].size();
                    break;
                }
            }
        }
        nodes.push_back(n);
    }
    return nodes;
}

// Whether a node is the stream that combine-stream `combine` made for `target`.
// KEEP IN SYNC with pw_is_combine_stream() in pipewire.php.
static bool isCombineStream(const std::string& name, const std::string& combine, const std::string& target) {
    // The whole name: "output.fpp_input_mix_..." is also how the streams of an
    // input group "Mix 2" begin.
    return name == combine || startsWith(name, combine + ".") || name == "output." + combine + "_" + target;
}

// The levels inside the input groups: each member's send into its bus (the
// playback half, output.<name>, of its loopback) and each routing path from a
// bus to an output group (the bus's combine-stream output to that group).
// They are rebuilt at full level on every start like the buses.  Every saved
// level is set, 100% included: WirePlumber restores a stream's last live level
// when it comes back, which need not be the saved one.  A muted member or path
// has no node -- the generated config leaves it out.
//
// KEEP IN SYNC with RestoreInputGroupSendAndPathLevels() in
// www/api/controllers/pipewire.php, and the node names with
// GeneratePipeWireInputGroupsConfig().
static void restoreInputGroupSendAndPathLevels(const Json::Value& inputGroups) {
    std::map<int, std::string> outputNodes;
    Json::Value og;
    if (loadAudioGroupsConfig(FPP_MEDIA_DIR + "/config/pipewire-audio-groups.json", og)) {
        for (const auto& grp : og["groups"]) {
            if (grp.isMember("id")) {
                outputNodes[grp["id"].asInt()] = "fpp_group_" + normalizeCardIdForNode(grp.get("name", "Group").asString());
            }
        }
    }
    // A level as the PHP's intval() reads it; anything that is not a number is 100.
    auto level = [](const Json::Value& o) {
        const Json::Value& v = o["volume"];
        return v.isNumeric() ? (int)std::max(0.0, std::min(100.0, v.asDouble())) : 100;
    };
    auto muted = [](const Json::Value& o) {
        return o["mute"].isConvertibleTo(Json::booleanValue) && o["mute"].asBool();
    };

    std::vector<PipeWireStreamNode> nodes;
    bool dumped = false;
    for (const auto& ig : inputGroups) {
        if (!ig.isObject() || !ig["enabled"].isConvertibleTo(Json::booleanValue) || !ig["enabled"].asBool() ||
            !ig["id"].isIntegral()) {
            continue;
        }
        if (!dumped) {
            nodes = pipeWireStreamNodes();
            dumped = true;
            if (nodes.empty()) {
                return;
            }
        }
        const int groupId = ig["id"].asInt();

        if (ig["members"].isArray()) {
            for (Json::ArrayIndex mi = 0; mi < ig["members"].size(); mi++) {
                const Json::Value& mbr = ig["members"][mi];
                if (!mbr.isObject() || muted(mbr)) {
                    continue;
                }
                // InputGroupMemberLoopbackName() in pipewire.php: the member's
                // own name, never its instance's, with the characters
                // PwConfSanitize() strips removed before it is slugged.
                std::string slug = mbr["type"].isString() && mbr["type"].asString() == "fppd_stream"
                                       ? (mbr["sourceId"].isString() ? mbr["sourceId"].asString() : "fppd_stream_1")
                                       : (mbr["name"].isString() ? mbr["name"].asString() : "Member " + std::to_string(mi));
                slug.erase(std::remove_if(slug.begin(), slug.end(), [](char c) {
                               const unsigned char u = static_cast<unsigned char>(c);
                               return u < 0x20 || u == 0x7f || c == '"' || c == '\\';
                           }),
                           slug.end());
                const std::string loopback = "fpp_loopback_ig" + std::to_string(groupId) + "_" + normalizeCardIdForNode(slug);
                std::vector<const PipeWireStreamNode*> found, fallback;
                for (const auto& n : nodes) {
                    if (n.name == "output." + loopback) {
                        found.push_back(&n);
                    } else if (n.name == loopback || n.name == "input." + loopback) {
                        fallback.push_back(&n);
                    }
                }
                for (const auto* n : found.empty() ? fallback : found) {
                    setPipeWireNodeVolumeLinear(n->id, level(mbr), n->channels);
                }
            }
        }

        // Every path the bus has (its outputs), at its saved level or the
        // generator's default of 100% when the routing matrix has none.
        if (ig["outputs"].isArray()) {
            const Json::Value& eq = ig["effects"].isObject() ? ig["effects"]["eq"] : Json::Value::nullSingleton();
            const bool hasEffects = eq.isObject() && eq["enabled"].isConvertibleTo(Json::booleanValue) &&
                                    eq["enabled"].asBool() && eq["bands"].isArray() && !eq["bands"].empty();
            const std::string route = hasEffects ? "fpp_route_ig_" + std::to_string(groupId)
                                                 : "fpp_input_" + normalizeCardIdForNode(ig["name"].isString() ? ig["name"].asString() : "");
            for (const auto& out : ig["outputs"]) {
                if (!out.isIntegral()) {
                    continue;
                }
                const std::string key = std::to_string(out.asInt());
                const Json::Value& path = ig["routing"].isObject() && ig["routing"][key].isObject()
                                              ? ig["routing"][key]
                                              : Json::Value::nullSingleton();
                auto target = outputNodes.find(out.asInt());
                if ((path.isObject() && muted(path)) || target == outputNodes.end()) {
                    continue;
                }
                for (const auto& n : nodes) {
                    if (n.target == target->second && isCombineStream(n.name, route, n.target)) {
                        setPipeWireNodeVolumeLinear(n.id, level(path), n.channels);
                    }
                }
            }
        }
    }
}

// Reapply the saved mix bus levels.  A mix bus is an input group's own
// combine-stream sink (fpp_input_<name>) -- the output of the mix, a stage of
// its own between the sources feeding it and the routing paths leaving it.
// PipeWire rebuilds those sinks at full volume on every start, so without this
// a bus fader lasts only until the next reboot.  The members' and routing
// paths' levels follow (restoreInputGroupSendAndPathLevels()).
//
// Advanced mode only: Simple mode has no input groups, and no file.
//
// KEEP IN SYNC with RestorePipeWireInputGroupVolumes() in
// www/api/controllers/pipewire.php.
static void restorePipeWireInputGroupVolumes() {
    const std::string inputGroupsJsonPath = FPP_MEDIA_DIR + "/config/pipewire-input-groups.json";
    if (!FileExists(inputGroupsJsonPath)) {
        return;
    }
    Json::Value root;
    if (!LoadJsonFromString(GetFileContents(inputGroupsJsonPath), root) || !root.isMember("inputGroups")) {
        return;
    }
    for (const auto& ig : root["inputGroups"]) {
        // Read at boot: an entry with a field of the wrong JSON type is skipped,
        // not thrown on (see loadAudioGroupsConfig()).
        auto fits = [&ig](const char* key, Json::ValueType t) {
            return !ig.isMember(key) || ig[key].isConvertibleTo(t);
        };
        if (!ig.isObject() || !fits("enabled", Json::booleanValue) || !fits("name", Json::stringValue) ||
            !fits("volume", Json::intValue) || !fits("mute", Json::booleanValue)) {
            continue;
        }
        if (!ig.get("enabled", false).asBool()) {
            continue;
        }
        std::string busNode = "fpp_input_" + normalizeCardIdForNode(ig.get("name", "Input Group").asString());
        setPipeWireSinkVolume(busNode, ig.get("volume", 100).asInt());
        setPipeWireSinkMute(busNode, ig.get("mute", false).asBool());
    }
    restoreInputGroupSendAndPathLevels(root["inputGroups"]);
}

// Reapply the user's configured group/member volumes after the PipeWire stack has
// been (re)started -- WirePlumber restores its own persisted state on every start,
// which is not necessarily what the FPP UI has configured.
//
// This is a direct C++ port of RestorePipeWireGroupVolumes() in
// www/api/controllers/pipewire.php, which remains the implementation used by the
// UI's interactive applies (where the interpreter is already warm). Forking it at
// boot cost php + common.php + the API controller plus sudo'd pactl calls --
// measured 6s uncontended and 12s under boot load on a single-core BBB -- to emit
// a handful of pactl calls, and all of it landed on the critical path to fppd, and
// therefore to the moment the web UI is actually usable. fppinit already runs as
// root, so the sudo hops go away too.
//
// KEEP IN SYNC with the PHP. The node-naming convention is shared with
// GeneratePipeWireGroupsConfig(); normalizeCardIdForNode() already mirrors its
// slugging rule, and this reuses it rather than re-deriving it.
static void restorePipeWireVolumes() {
    // Read the config that describes the graph actually running.  Simple mode's
    // groups live in pipewire-audio-groups-simple.json and its single group is
    // named "Default" (node fpp_group_default, what buildSimplePipeWireGroupsConf
    // emits); the advanced file is a different set of groups under different
    // names.  Reading the advanced one unconditionally -- which is what this did,
    // and what the PHP still did -- meant a Simple-mode box with a leftover
    // advanced config pactl'd node names that do not exist, so every restore was
    // a silent no-op and any volume stored for the running group was ignored.
    std::string mediaBackend = "pipewire-simple";
    getRawSetting("MediaBackend", mediaBackend);
    std::transform(mediaBackend.begin(), mediaBackend.end(), mediaBackend.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    const std::string groupsJsonPath = FPP_MEDIA_DIR + "/config/" +
                                       (mediaBackend == "pipewire-simple"
                                            ? "pipewire-audio-groups-simple.json"
                                            : "pipewire-audio-groups.json");
    Json::Value root;
    const bool haveGroups = loadAudioGroupsConfig(groupsJsonPath, root)
                            && root.isMember("groups");

    // The filter-chain/combine-stream nodes appear a moment after the daemon
    // itself, and pactl against a half-built graph silently sets nothing.
    if (!waitForPipeWireSinks(30)) {
        printf("FPP - Timed out waiting for PipeWire sinks; restoring volumes anyway\n");
    }

    // A missing or unreadable groups file is not a reason to skip the mix
    // buses: they live in their own file and their sinks come up just as loud.
    if (!haveGroups) {
        restorePipeWireInputGroupVolumes();
        return;
    }
    printf("FPP - Restoring PipeWire audio group volumes...\n");
    for (const auto& grp : root["groups"]) {
        if (!grp.get("enabled", false).asBool() || !grp.isMember("members") || grp["members"].empty()) {
            continue;
        }
        int groupId = grp.get("id", 0).asInt();
        setPipeWireSinkVolume("fpp_group_" + normalizeCardIdForNode(grp.get("name", "Group").asString()),
                              grp.get("volume", 100).asInt());
        for (const auto& mbr : grp["members"]) {
            std::string cardId = mbr.get("cardId", "").asString();
            if (cardId.empty()) {
                continue;
            }
            setPipeWireSinkVolume("fpp_fx_g" + std::to_string(groupId) + "_" + normalizeCardIdForNode(cardId),
                                  mbr.get("volume", 100).asInt());
            // A member targeting a WirePlumber-managed node (e.g. an HDMI output)
            // must have that node pinned to 100%: WirePlumber initialises them at
            // ~40%, which would silently attenuate everything the filter chain
            // delivers. FPP-owned nodes are already created at full volume.
            std::string nodeTarget = mbr.get("nodeTarget", "").asString();
            if (!nodeTarget.empty() && !startsWith(nodeTarget, "fpp_") && !startsWith(nodeTarget, "aes67_")) {
                setPipeWireSinkVolume(nodeTarget, 100);
            }
        }
    }

    restorePipeWireInputGroupVolumes();
}

// WirePlumber's ALSA monitor enumerates every card independently of the static
// fpp_alsa_* adapters PipeWire loads from 95-fpp-alsa-sink.conf, so a card FPP
// already owns ALSO gets a monitor-created node (alsa_output.<sysfs>.<profile>).
// Both want the same PCM, and the monitor's node -- backed by a real device
// object, unlike a bare context.objects adapter -- wins the default-sink
// election.  Every untargeted stream then lands on a node whose snd_pcm_open()
// returns EBUSY: the node goes to error and the stream neither starts nor ends,
// so the client blocks in poll() forever.  That is not a hypothetical -- it is
// how the flite IP announcement wedged a Type=oneshot boot service and held
// multi-user.target unreachable indefinitely.
//
// FPP declares both sink and source adapters for every present card, so the
// monitor has nothing left to contribute for these: disable its device outright.
// Keyed on the ALSA card short-name because api.alsa.card.name is populated by
// the time the monitor evaluates monitor.alsa.rules, whereas alsa.id /
// alsa.card_name are attached to the device only afterwards -- a rule keyed on
// those silently never matches (verified on hardware).
//
// Returns true if the file changed.  WirePlumber reads rules only at startup,
// so the caller must restart it for a change to take effect.
static bool ensureWirePlumberAlsaDupeSuppression(const std::set<std::string>& cardNames) {
    const std::string confPath = "/etc/wireplumber/wireplumber.conf.d/50-fpp-suppress-alsa-dupes.conf";
    if (cardNames.empty()) {
        // Nothing FPP owns statically (no usable card, or the PipeWire backend is
        // off): drop any stale rule rather than leaving cards suppressed with no
        // adapter to replace them.
        if (!FileExists(confPath)) {
            return false;
        }
        unlink(confPath.c_str());
        return true;
    }
    std::ostringstream out;
    out << "# Auto-generated by FPP - do not edit manually\n"
        << "# Suppresses WirePlumber's duplicate ALSA device for every card that already\n"
        << "# has a static fpp_alsa_* adapter in 95-fpp-alsa-sink.conf.  Two nodes on one\n"
        << "# PCM means the loser fails to open with EBUSY and hangs its clients forever.\n"
        << "monitor.alsa.rules = [\n";
    for (const auto& name : cardNames) {
        out << "  {\n"
            << "    matches = [ { api.alsa.card.name = \"" << name << "\" } ]\n"
            << "    actions = { update-props = { device.disabled = true } }\n"
            << "  }\n";
    }
    out << "]\n";
    const std::string conf = out.str();
    if (FileExists(confPath) && GetFileContents(confPath) == conf) {
        return false;
    }
    exec("/bin/mkdir -p /etc/wireplumber/wireplumber.conf.d");
    PutFileContents(confPath, conf);
    chmod(confPath.c_str(), 0644);
    return true;
}

// First-boot fast path for Simple PipeWire mode: synthesise the same audio
// config that apply_pipewire_simple_config (PHP) would, but entirely in C++ so
// no PHP interpreter is forked.  Writes the simple groups JSON, the
// 97-fpp-audio-groups.conf (both /etc dest and the media-dir cache so it
// survives reboot), removes the input-groups conf (simple mode has none), and
// sets PipeWireSinkName.  The caller restarts PipeWire once afterwards.
static void generateSimplePipeWireAudioConfig(int card, const std::string& cId,
                                              bool cardHasBootAdapter, int perSize,
                                              int pipewireSampleRate) {
    const std::string simpleGroupsJsonPath = FPP_MEDIA_DIR + "/config/pipewire-audio-groups-simple.json";
    const std::string videoSimpleJsonPath = FPP_MEDIA_DIR + "/config/pipewire-video-groups-simple.json";
    const std::string groupsConfCache = FPP_MEDIA_DIR + "/config/pipewire-audio-groups.conf";
    const std::string groupsConfDest = "/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf";
    const std::string igConfCache = FPP_MEDIA_DIR + "/config/pipewire-input-groups.conf";
    const std::string igConfDest = "/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf";

    printf("FPP - pipewire-simple: generating audio config in C++ (card %s)\n", cId.c_str());

    // Simple groups JSON — mirrors BuildSimpleAudioGroupsData() in pipewire.php.
    Json::Value root, group, member;
    group["id"] = 1;
    group["name"] = "Default";
    group["enabled"] = true;
    group["channels"] = 2;
    group["volume"] = 100;
    group["activeGroup"] = true;
    member["cardId"] = cId;
    member["channels"] = 2;
    member["delayMs"] = 0;
    member["volume"] = 100;
    group["members"] = Json::Value(Json::arrayValue);
    group["members"].append(member);
    root["groups"] = Json::Value(Json::arrayValue);
    root["groups"].append(group);
    PutFileContents(simpleGroupsJsonPath, SaveJsonToString(root));

    // 97-fpp-audio-groups.conf — write the /etc dest and the media-dir cache
    // identically so the boot-time skip-regen fast path (cache == dest) holds.
    std::string conf = buildSimplePipeWireGroupsConf(card, cId, cardHasBootAdapter, perSize, pipewireSampleRate);
    exec("/bin/mkdir -p /etc/pipewire/pipewire.conf.d");
    PutFileContents(groupsConfDest, conf);
    PutFileContents(groupsConfCache, conf);

    // Simple mode has no input groups — remove any leftover 96 conf + cache.
    if (FileExists(igConfDest)) unlink(igConfDest.c_str());
    if (FileExists(igConfCache)) unlink(igConfCache.c_str());

    // Route fppd at the group sink; clear stale advanced-mode per-slot names.
    setRawSetting("PipeWireSinkName", "fpp_group_default");
    for (int s = 2; s <= 5; s++) {
        setRawSetting("PipeWireSinkName_" + std::to_string(s), "");
    }

    // Record the (empty) simple video config so the UI/video path matches what
    // ApplyPipeWireVideoGroups would leave for an unconfigured VideoOutput.
    if (!FileExists(videoSimpleJsonPath)) {
        PutFileContents(videoSimpleJsonPath, "{\n    \"videoOutputGroups\": []\n}");
    }
}

// `recoveryPass` is set only by the self-heal at the very end of this function,
// which discards the cached audio config and re-runs the whole setup once when
// the stack it just started produced no sink at all.  It exists solely to bound
// that retry to one attempt.
static void runAudioSetup(bool recoveryPass) {
    if (!FileExists("/root/.libao")) {
        PutFileContents("/root/.libao", "dev=default");
    }
    std::string mediaBackend = "pipewire-simple";
    getRawSetting("MediaBackend", mediaBackend);
    std::string mediaBackendLower = mediaBackend;
    std::transform(mediaBackendLower.begin(), mediaBackendLower.end(), mediaBackendLower.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    // The ALSA ("Hardware Direct") backend has been retired -- FPP10 always uses
    // a PipeWire backend. Migrate any device still set to "alsa" to the default
    // pipewire-simple and persist it, so we never take the (being-removed) ALSA
    // path and every other MediaBackend reader sees the new value. Done here, the
    // earliest audio entry point, so the rest of setupAudio runs as PipeWire.
    if (mediaBackendLower == "alsa") {
        printf("FPP - MediaBackend 'alsa' is retired; migrating to 'pipewire-simple'\n");
        setRawSetting("MediaBackend", "pipewire-simple");
        mediaBackend = "pipewire-simple";
        mediaBackendLower = "pipewire-simple";
    }
    bool usePipeWireBackend = (mediaBackendLower == "pipewire" || mediaBackendLower == "pipewire-simple");
    bool runningInDocker = FileExists("/.dockerenv");
    const std::string audioEnvPath = "/run/fppd/fpp-audio.env";
    printf("FPP - Audio backend: %s\n", usePipeWireBackend ? "PipeWire" : "ALSA");

    // AudioOutput is persisted as a stable ALSA card ID string (e.g. "S3",
    // "bcm2835ALSA") rather than a card index, so a probe-order change (USB
    // add/remove, slow-probing cape, kernel update) doesn't repoint us at the
    // wrong device.
    //   - empty/unset  -> first present card (index 0), as before
    //   - all-digits   -> legacy index; used as-is and migrated to an ID below
    //   - otherwise    -> card ID; matched against /proc/asound/cards
    std::string audioOutputId;
    getRawSetting("AudioOutput", audioOutputId);
    TrimWhiteSpace(audioOutputId);
    bool legacyNumeric = !audioOutputId.empty() && audioOutputId.find_first_not_of("0123456789") == std::string::npos;

    // "Dummy" selects the synthetic snd-dummy card (a box that wants no real
    // audio). It only ever registers because we modprobe it, so waiting for it
    // below could never succeed -- load it now and every wait in this function
    // is already satisfied.
    if (audioOutputId == "Dummy" && getAlsaCardNumForId("Dummy") < 0) {
        printf("FPP - Audio device 'Dummy' selected; loading snd-dummy\n");
        modprobe("snd-dummy");
    }

    // A card selected by ID may not have registered yet: cape modules are
    // modprobed back at cape detect, but an ASoC card (e.g. the K32Max's
    // CapeAudio-pcm5102a) binds asynchronously and can land after we get here.
    // Wait for it before probing, otherwise the aplay snapshot below misses it,
    // snd-dummy gets loaded in its place, and the selection resolves to Dummy.
    // Only a selected-but-absent card waits, so a board with no selection (or
    // one whose card is already up) pays nothing.
    if (!audioOutputId.empty() && !legacyNumeric && getAlsaCardNumForId(audioOutputId) < 0) {
        printf("FPP - Waiting for audio device '%s' to register...\n", audioOutputId.c_str());
        int waited = 0;
        while (waited < 100 && getAlsaCardNumForId(audioOutputId) < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ++waited;
        }
        if (getAlsaCardNumForId(audioOutputId) < 0) {
            printf("FPP - Audio device '%s' did not appear after %d seconds\n", audioOutputId.c_str(), waited / 10);
        } else {
            printf("FPP - Audio device '%s' registered after %d.%d seconds\n", audioOutputId.c_str(), waited / 10, waited % 10);
        }
    }

    std::string aplay;
    std::vector<std::string> lines;
    // Keyed "card N", in card-number order: as plain strings "card 10" sorts
    // before "card 2", and the fallback below takes the first usable card.
    struct CardKeyLess {
        bool operator()(const std::string& a, const std::string& b) const {
            int na = atoi(a.c_str() + std::min<size_t>(5, a.size()));
            int nb = atoi(b.c_str() + std::min<size_t>(5, b.size()));
            return na != nb ? na < nb : a < b;
        }
    };
    std::map<std::string, std::string, CardKeyLess> cards;
    std::map<std::string, std::string, CardKeyLess> cardLines; // full aplay line per "card N"
    // Normalised card IDs that got an fpp_alsa_* sink node in 95-fpp-alsa-sink.conf
    // below; consulted by the Simple-mode C++ config generator to know whether a
    // card already has a boot-time adapter or needs a custom one inline.
    std::set<std::string> bootAdapterCids;
    // True once the Simple-mode config has been generated in C++ this run, so the
    // post-restart PHP regenerate/volume-restore dance can be skipped (the config
    // is already complete and self-contained).
    bool cppGeneratedSimpleConfig = false;
    std::map<std::string, bool> hdmiStatus;
    bool hasNonHDMI = false;
    // An onboard HDMI audio device: its aplay line names HDMI and it is not a
    // USB card.  Only the SoC's HDMI ports answer to the DRM connector status
    // read below; a USB adapter with HDMI in its name (a DisplayLink "USB3 to
    // HDMI", whose line is "card 0: HDMI [USB3 to HDMI]") is an ordinary sound
    // card.  Judged by its name alone it counted as no real card, so snd-dummy
    // was loaded, and with no display on the Pi's own port it was ruled a dead
    // HDMI output: the selection fell to Dummy and Simple mode played into
    // "FPP Audio (no sound card)", silently (issue #3159).
    auto lineHasHDMI = [](const std::string& l) {
        std::string lc = l;
        std::transform(lc.begin(), lc.end(), lc.begin(), ::tolower);
        if (lc.find("hdmi") == std::string::npos) {
            return false;
        }
        // "card N: ..."
        return !(l.starts_with("card ") && alsaCardIsUsb(atoi(l.c_str() + 5)));
    };
    // Snapshot the cards "aplay -l" can see. Wrapped so it can be re-run after
    // waiting for a late-binding card below.
    auto probeCards = [&]() {
        aplay = execAndReturn("/usr/bin/aplay -l 2>&1");
        lines = split(aplay, '\n');
        cards.clear();
        cardLines.clear();
        hasNonHDMI = false;
        for (auto& l : lines) {
            // "card 10: S3 [USB Audio Device], device 0: ..." -- the number is
            // as wide as it is.  Fixed offsets made card 10 "card 1" with no
            // id, overwriting card 1.
            size_t colon = l.find(':');
            if (l.starts_with("card ") && colon != std::string::npos && colon > 5) {
                std::string k = l.substr(0, colon);
                std::string v = colon + 2 <= l.size() ? l.substr(colon + 2) : "";
                v = v.substr(0, v.find(' '));
                cards[k] = v;
                cardLines[k] = l;
                // The synthetic snd-dummy is not real hardware; with an explicit
                // "Dummy" selection it is loaded before this probe runs and must
                // not defeat the no-real-soundcard fast paths below.
                hasNonHDMI |= !lineHasHDMI(l) && v != "Dummy";
            }
        }
    };
    probeCards();
    int hdmiIdx = 0;
    bool anyHDMIConnected = false;
    for (int x = 0; x < 4; x++) {
        std::string cstr = "/sys/class/drm/card" + std::to_string(x) + "-HDMI-A-1/status";
        if (FileExists(cstr)) {
            for (int p = 1; p < 5; p++) {
                std::string cstr = "/sys/class/drm/card" + std::to_string(x) + "-HDMI-A-" + std::to_string(p) + "/status";
                std::string c = GetFileContents(cstr);
                std::string k = "vc4hdmi" + std::to_string(hdmiIdx);
                bool conn = c.contains("connected") && !c.contains("disconnected");
                hdmiStatus[k] = conn;
                anyHDMIConnected |= conn;
                hdmiIdx++;
            }
        }
    }
    // True when the only audio device is the synthetic snd-dummy (no real,
    // non-HDMI sound card present) -- the common case on a BeagleBone with no
    // audio cape. Used later to skip the expensive PipeWire device-enumeration
    // and group-regeneration dance, which only matters for real/hot-pluggable
    // hardware.
    bool noRealSoundcard = (!hasNonHDMI || contains(aplay, "no soundcards"));
    // Loading snd-dummy is a one-way door: it takes the next free card number, so
    // a real card that binds a moment later lands behind it and the default
    // selection resolves to Dummy. Before committing, give hardware that is
    // physically here -- declared in the device tree, or a plugged-in USB audio
    // device -- a bounded chance to finish binding. Cape modules are modprobed
    // back in fppinit's cape detect (an earlier systemd unit) and an ASoC card
    // binds synchronously as its last component registers, so this is normally
    // already satisfied -- it only pays out when the driver is still being
    // autoloaded. Gated so a board with neither (a BeagleBone with no audio cape,
    // the common case) waits zero.
    // An explicit "Dummy" selection also skips this: the user asked for no real
    // audio, so there is nothing worth waiting on even if hardware is present.
    if (noRealSoundcard && audioOutputId != "Dummy" && countRealAlsaCards() == 0 && (deviceTreeDeclaresSoundCard() || usbAudioDevicePresent())) {
        printf("FPP - No soundcard yet, but audio hardware is present; waiting...\n");
        // Don't just wait on udev -- it may not have autoloaded the CPU DAI or
        // machine driver yet, and without them the card can never bind no matter
        // how long we sit here.
        loadPendingSoundDrivers();
        int waited = 0;
        while (waited < 50 && countRealAlsaCards() == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ++waited;
        }
        if (countRealAlsaCards() > 0) {
            // The card is registered in the kernel, but "aplay -l" reads
            // /dev/snd/controlC*, which udev creates a beat later (~115ms measured
            // on a BeagleBone). This is the one part udev genuinely owns, so settle
            // for it rather than re-probing into the gap.
            exec("/usr/bin/udevadm settle --timeout=5 > /dev/null 2>&1");
            printf("FPP - Soundcard registered after %d.%ds\n", waited / 10, waited % 10);
            probeCards();
            noRealSoundcard = (!hasNonHDMI || contains(aplay, "no soundcards"));
        } else {
            printf("FPP - No soundcard appeared after %d seconds\n", waited / 10);
        }
    }
    if (noRealSoundcard && getAlsaCardNumForId("Dummy") < 0) {
        printf("FPP - No Soundcard Detected, loading snd-dummy\n");
        modprobe("snd-dummy");
    }
    // Resolve the selected card ID (read above) to the current card number;
    // everything below continues to work with the numeric index.
    // True when the selected card ID names a device that isn't present, so we
    // are running this boot on a fallback card. The selection is the user's and
    // the absence may be transient (a card still probing, a USB device
    // unplugged for the evening), so a fallback must not be written back over
    // it -- doing so silently loses the selection across a reboot.
    bool selectedCardMissing = false;
    // True when this boot plays on some other card than the selection --
    // the selected card is missing, is HDMI with no display, or never
    // answered.  The fallback is used for this boot only and recorded in
    // EFFECTIVE_AUDIO_OUTPUT_PATH; AudioOutput keeps the user's choice.
    // Writing the fallback into AudioOutput lost that choice for good: a show
    // controller whose TV was off at boot came back on the headphone jack
    // every boot after, display or not.
    bool onFallback = false;
    int card = 0;
    if (audioOutputId.empty()) {
        card = 0;
    } else if (legacyNumeric) {
        card = std::stoi(audioOutputId);
    } else {
        card = getAlsaCardNumForId(audioOutputId);
        if (card < 0) {
            printf("FPP - Audio device '%s' not currently present; falling back to card 0 for this boot\n", audioOutputId.c_str());
            card = 0;
            selectedCardMissing = true;
            onFallback = true;
        }
    }
    std::string cstr = "card " + std::to_string(card);
    bool found = false;
    int count = 0;

    // Treat the selected card as unusable if it's any HDMI card (vc4hdmi OR
    // legacy bcm2835 HDMI) with no display connected. Playing to an
    // unconnected HDMI audio device panics the kernel on some Pis.
    auto cardIsDeadHDMI = [&](const std::string& k) {
        if (!lineHasHDMI(cardLines[k])) return false;
        if (cards[k].starts_with("vc4hdmi")) {
            // hdmiStatus is keyed by a synthesized connector index ("vc4hdmi0",
            // "vc4hdmi1" on dual-HDMI boards). Single-HDMI boards (e.g. Pi Zero
            // 2 W, Pi 3) register the card as plain "vc4hdmi", which never
            // matches an "NN" index key; the std::map read then yields false and
            // the card is wrongly declared "no HDMI connected" even when a
            // display is attached, causing setupAudio to permanently revert
            // AudioOutput back to card 0. When there is no per-port status for
            // this card, fall back to the any-HDMI-connected signal (same
            // semantics as the legacy bcm2835 HDMI branch below).
            auto it = hdmiStatus.find(cards[k]);
            if (it != hdmiStatus.end()) {
                return !it->second;
            }
            return !anyHDMIConnected;
        }
        // legacy bcm2835 HDMI shares the physical port; if any HDMI is
        // connected, assume this device may work, otherwise treat as dead.
        return !anyHDMIConnected;
    };

    if (cardIsDeadHDMI(cstr)) {
        // Walk cards in index order and pick the first non-HDMI, or HDMI with
        // display connected. Falls through to the snd-dummy case otherwise.
        int fallback = -1;
        for (const auto& [k, _] : cards) {
            if (!cardIsDeadHDMI(k)) {
                fallback = std::stoi(k.substr(5));
                break;
            }
        }
        if (fallback >= 0 && fallback != card) {
            printf("FPP - Audio device %d has no HDMI connected, using card %d (%s) for this boot\n",
                   card, fallback, cards["card " + std::to_string(fallback)].c_str());
            card = fallback;
        } else {
            card = cards.size();
            found = true;
        }
        onFallback = true;
    }
    while (!found && count < 50) {
        // A read: "cset numid=3" was the old probe, which wrote whatever
        // control 3 is on any card but the Pi's own (output routing there).
        std::string amixer = execAndReturn("/usr/bin/amixer -c " + std::to_string(card) + " info 2>&1");
        if (contains(amixer, "Invalid ")) {
            ++count;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        } else {
            found = true;
        }
    }
    if (!found) {
        // The probe below is an amixer control write, which a working card
        // can refuse; don't record card 0 over the selection on its word.
        printf("FPP - Could not find audio device %d, defaulting to device 0.\n", card);
        CopyFileContents("/opt/fpp/etc/asoundrc.plain", "/root/.asoundrc");
    } else {
        printf("FPP - Waited for %d seconds for audio device\n", (count / 5));
        // Persist the selection as the stable ALSA card ID. This migrates a
        // legacy numeric value and canonicalizes the stored ID so the next
        // boot matches by name regardless of probe order. Skipped when we're on
        // a fallback card: that would overwrite the user's choice with whatever
        // happened to be present (typically the synthetic Dummy).
        std::string canonicalId = onFallback ? "" : getAlsaCardId(card);
        if (!canonicalId.empty() && canonicalId != audioOutputId) {
            printf("FPP - Persisting selected audio device as ID '%s'\n", canonicalId.c_str());
            setRawSetting("AudioOutput", canonicalId);
        }
        // Point ALSA's default at the chosen card so root-context playback
        // (e.g. flite from fppinit) doesn't land on a dead HDMI device.
        std::string arc = GetFileContents("/opt/fpp/etc/asoundrc.plain");
        std::string cardLine = "card " + std::to_string(card);
        size_t pos = 0;
        while ((pos = arc.find("card 0", pos)) != std::string::npos) {
            arc.replace(pos, 6, cardLine);
            pos += cardLine.size();
        }
        PutFileContents("/root/.asoundrc", arc);
    }
    // What this boot plays on, for whatever reads AudioOutput later (Simple
    // mode's PHP apply, fppd's volume control).  They use "effective" while
    // AudioOutput still equals "selected", and AudioOutput once the user has
    // changed it.
    if (!runningInDocker) {
        mkdir("/run/fppd", 0755);
        Json::Value eff;
        eff["selected"] = audioOutputId;
        eff["effective"] = getAlsaCardId(card);
        eff["fallback"] = onFallback;
        PutFileContents(EFFECTIVE_AUDIO_OUTPUT_PATH, SaveJsonToString(eff));
    }
    int v = getRawSettingInt("volume", -1);
    if (v == -1) {
        setRawSetting("volume", "70");
        v = 70;
    }
    std::string origAudio0CardType;
    getRawSetting("AudioCard0Type", origAudio0CardType);
    std::string audioCardType = "unknown";
    std::string aplayl = execAndReturn("/usr/bin/aplay -l | grep 'card " + std::to_string(card) + "'");
#ifdef PLATFORM_PI
    // Pi headphone jack needs a volume adjustment, in reality a lot of sound cards do, but we
    // don't want to put in a lot of special cases here so only handle the Pi
    if (card == 0) {
        if (contains(aplayl, "[bcm2") && !contains(aplayl, "-i2s")) {
            v = (v / 2) + 50;
            audioCardType = "bcm2";
        }
    }
#endif
    if (audioCardType != origAudio0CardType) {
        setRawSetting("AudioCard0Type", audioCardType);
    }
    std::string cardType = aplayl.substr(aplayl.find("[") + 1);
    cardType = cardType.substr(0, cardType.find("]"));
    printf("FPP - Found sound card of type %s\n", cardType.c_str());
    std::string asoundrc;
    if (usePipeWireBackend) {
        if (!FileExists("/etc/pipewire/client.conf") && FileExists("/usr/share/pipewire/client.conf")) {
            CopyFileContents("/usr/share/pipewire/client.conf", "/etc/pipewire/client.conf");
        }
        asoundrc = GetFileContents("/opt/fpp/etc/asoundrc.pipewire");
    } else {
        if (FileExists(FPP_MEDIA_DIR + "/tmp/asoundrc")) {
            if (contains(cardType, "pcm510")) {
                printf("FPP - Using Cape Provided asoundrc\n");
                asoundrc = GetFileContents(FPP_MEDIA_DIR + "/tmp/asoundrc");
            } else {
                asoundrc = GetFileContents("/opt/fpp/etc/asoundrc.dmix");
            }
        }
        if (asoundrc.empty()) {
            if (contains(cardType, "vc4-hdmi")) {
                replaceAll(cardType, "-", "");
                asoundrc = GetFileContents("/opt/fpp/etc/asoundrc.hdmi");
            } else if (contains(cardType, "bcm2")) {
                asoundrc = GetFileContents("/opt/fpp/etc/asoundrc.plain");
            } else {
                asoundrc = GetFileContents("/opt/fpp/etc/asoundrc.dmix");
            }
        }
    }
    // The legacy ALSA templates carry a BUFFERSIZE token; the PipeWire one does
    // not, and the ALSA backend is retired (see the migration above), so nothing
    // reachable consumes this any more.  The old AudioBufferSize setting was
    // removed rather than left in the UI doing nothing; substitute the value it
    // defaulted to so the templates stay valid if one is ever used again.
    constexpr int LEGACY_ALSA_BUFFER_SIZE = 3072;
    int perSize = getRawSettingInt("AudioPeriodSize", 1024);
    replaceAll(asoundrc, "CARDTYPE", cardType);
    replaceAll(asoundrc, "BUFFERSIZE", std::to_string(LEGACY_ALSA_BUFFER_SIZE));
    replaceAll(asoundrc, "PERIODSIZE", std::to_string(perSize));
    for (int x = 0; x < 10; x++) {
        if (x != card) {
            replaceAll(asoundrc, "card " + std::to_string(x), "card " + std::to_string(card));
        }
    }
    // AudioFormat (Audio Sample Rate) is stored in Hz; 0 or unset is Default,
    // which is 44100 unless the card clocks at something else (the probe below
    // follows the card).  It used to store codes, first rate and bit depth pairs
    // (1-3 for 44100, 4-6 for 48000, 7-9 for 96000) and then just 1, 4 and 7,
    // which had no room for 88200 or 176400.  Fold any stored code onto its rate
    // so the settings page, which lists rates, shows it as selected.
    int rate = getRawSettingInt("AudioFormat", 0);
    int normalizedRate = rate;
    if (rate >= 1 && rate <= 3) {
        normalizedRate = 44100;
    } else if (rate >= 4 && rate <= 6) {
        normalizedRate = 48000;
    } else if (rate >= 7 && rate <= 9) {
        normalizedRate = 96000;
    } else if (rate < 8000 || rate > 384000) {
        normalizedRate = 0; // nothing a card could run: Default
    }
    if (normalizedRate != rate) {
        printf("FPP - AudioFormat %d is now stored as %d\n", rate, normalizedRate);
        setRawSetting("AudioFormat", std::to_string(normalizedRate));
        rate = normalizedRate;
    }
    int pipewireSampleRate = rate > 0 ? rate : 44100;
    if (pipewireSampleRate != 44100) {
        replaceAll(asoundrc, "rate 44100", "rate " + std::to_string(pipewireSampleRate));
    }
    PutFileContents("/root/.asoundrc", asoundrc);
    const std::string pipewireSinkConfPath = "/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf";
    // Snapshot what PipeWire loaded at boot so we can tell whether the freshly
    // generated sink config actually differs (and thus needs a restart below).
    const std::string existingSinkConf = GetFileContents(pipewireSinkConfPath);
    bool sinkConfigChanged = false;
    // Cheap pre-check: is the persisted 95-fpp-alsa-sink.conf still valid for the
    // cards present right now? It is when its fpp_alsa_* sink adapters cover
    // exactly the present, usable (non-dummy, non-dead-HDMI) cards. When so, skip
    // the whole per-card ALSA probe below -- aplay/amixer/arecord plus a 2s
    // hw-params dump each, all via popen, which is the slowest part of audio
    // setup -- since it only changes anything when a card was added or removed.
    // The conf persists in /etc across reboots, so the common boot hits this.
    //
    // Which cards share an audio group with another sink, which is what decides
    // the USB headroom below.  Derived here, before the probe, so the validity
    // check can compare it: it needs nothing the probe produces, only the groups
    // JSON and the aplay lines already in hand.
    const std::map<std::string, int> groupSizeByCard = pipewireGroupSizeByCard(
        FPP_MEDIA_DIR + "/config/" +
        (mediaBackendLower == "pipewire-simple" ? "pipewire-audio-groups-simple.json"
                                                : "pipewire-audio-groups.json"));
    auto cardSharesGroup = [&groupSizeByCard](const std::string& cId) {
        auto it = groupSizeByCard.find(cId);
        return it != groupSizeByCard.end() && it->second > 1;
    };
    auto lineIsUsbCard = [](const std::string& l) {
        return l.find("USB Audio") != std::string::npos;
    };
    std::set<std::string> sharedGroupUsbCids;   // USB cards that must keep the follower headroom
    std::set<std::string> adapterCandidateCids; // present cards that would get an adapter
    std::set<std::string> adapterCardNames;     // ...and their ALSA short-names, for the WirePlumber rule
    for (const auto& [key, cardId] : cards) {
        std::string cId = getAlsaCardId(std::stoi(key.substr(5)));
        if (cId.empty()) cId = cardId;
        if (cId == "Dummy" || cardIsDeadHDMI(key)) continue;
        adapterCandidateCids.insert(normalizeCardIdForNode(cId));
        if (cardLines.count(key) && lineIsUsbCard(cardLines[key]) && cardSharesGroup(cId)) {
            sharedGroupUsbCids.insert(normalizeCardIdForNode(cId));
        }
        // "card N: <id> [<short name>], device M: ..." -- that first bracketed
        // field is exactly what the ALSA monitor exposes as api.alsa.card.name,
        // which is what ensureWirePlumberAlsaDupeSuppression() matches on.
        if (cardLines.count(key)) {
            const std::string& l = cardLines[key];
            auto b = l.find('[');
            auto e = l.find(']');
            if (b != std::string::npos && e != std::string::npos && e > b) {
                std::string nm = l.substr(b + 1, e - b - 1);
                TrimWhiteSpace(nm);
                // A quote would break out of the generated SPA-JSON string; such a
                // card name has never been seen, but a malformed rules file would
                // take down the whole monitor, so skip rather than risk it.
                if (!nm.empty() && nm.find('"') == std::string::npos) {
                    adapterCardNames.insert(nm);
                }
            }
        }
    }
    std::set<std::string> existingAdapterCids; // fpp_alsa_* sink adapters already in the conf
    std::regex alsaAdapterRe(R"RE(node\.name = "fpp_alsa_([a-z0-9_]+)")RE");
    for (auto it = std::sregex_iterator(existingSinkConf.begin(), existingSinkConf.end(), alsaAdapterRe);
         it != std::sregex_iterator(); ++it) {
        existingAdapterCids.insert((*it)[1].str());
    }
    // A conf written by an older FPP describes the same cards by rules that have
    // since been corrected, and the card-set comparison below cannot see that.
    // Treat a missing or older generation tag as reason enough to re-probe.
    const bool sinkConfGenerationCurrent = startsWith(existingSinkConf, alsaSinkConfGenerationTag());
    if (usePipeWireBackend && !existingSinkConf.empty() && !sinkConfGenerationCurrent) {
        printf("FPP - PipeWire: ALSA sink config predates the current probe rules; re-probing\n");
    }
    // Compared against the recorded candidate list, not against the adapters the
    // conf declares: the probe legitimately writes fewer adapters than there are
    // candidates.  See alsaSinkConfCardsTag().
    const bool sinkConfCardsMatch =
        contains(existingSinkConf, alsaSinkConfCardsTag(adapterCandidateCids) + "\n");
    // Group membership moves independently of the card set, so this has to be
    // reported separately -- blaming a headroom change on the hardware would send
    // anyone reading the boot log looking for a card that did not actually move.
    const bool sinkConfHeadroomMatch =
        contains(existingSinkConf, alsaSinkConfUsbHeadroomTag(sharedGroupUsbCids) + "\n");
    bool sinkConfStillValid = !existingSinkConf.empty() && sinkConfGenerationCurrent &&
                              sinkConfCardsMatch && sinkConfHeadroomMatch;
    if (usePipeWireBackend && !existingSinkConf.empty() && sinkConfGenerationCurrent && !sinkConfStillValid) {
        printf("FPP - PipeWire: %s; re-probing\n",
               !sinkConfCardsMatch ? "set of present sound cards has changed"
                                   : "USB audio group membership has changed");
    }
    // A conf written before a card's channel-count quirk existed (or while the
    // card was held open at a stale stereo negotiation) can cover all cards yet
    // still pin a known multi-channel card to too few channels.  Verify each
    // quirk card's adapter declares at least the quirk count; otherwise reprobe.
    if (usePipeWireBackend && sinkConfStillValid) {
        for (const auto& [key, cardName] : cards) {
            int quirkCh = cardLines.count(key) ? quirkMinChannelsForCard(cardLines[key]) : 0;
            if (quirkCh <= 0) continue;
            std::string cId = getAlsaCardId(std::stoi(key.substr(5)));
            if (cId.empty()) cId = cardName;
            std::regex chRe("node\\.name = \"fpp_alsa_" + normalizeCardIdForNode(cId) +
                            "\"[\\s\\S]*?audio\\.channels = (\\d+)");
            std::smatch chM;
            if (std::regex_search(existingSinkConf, chM, chRe) && std::stoi(chM[1].str()) < quirkCh) {
                printf("FPP - PipeWire: %s adapter has %s channels but card needs %d; regenerating\n",
                       cId.c_str(), chM[1].str().c_str(), quirkCh);
                sinkConfStillValid = false;
                break;
            }
        }
    }
    // A probe that could not open the selected card wrote no adapter for it and
    // fell back to the configured rate for the graph clock.  The card-set tag
    // still matches once the card does open -- after a cape EEPROM update fixes
    // the card's driver binding, say -- so without this the conf from the failed
    // probe is kept on every boot after, clocking the graph at a rate the card
    // may not run.  Only the selected card: another card the probe rightly skips
    // (IEC958 only) must not cost a probe on every boot.
    if (usePipeWireBackend && sinkConfStillValid) {
        std::string selectedCid = getAlsaCardId(card);
        if (!selectedCid.empty() && selectedCid != "Dummy") {
            std::string selectedNorm = normalizeCardIdForNode(selectedCid);
            if (adapterCandidateCids.count(selectedNorm) && !existingAdapterCids.count(selectedNorm)) {
                printf("FPP - PipeWire: the selected card %s has no adapter in the ALSA sink config; re-probing\n",
                       selectedCid.c_str());
                sinkConfStillValid = false;
            }
        }
    }
    // The persisted conf pins each adapter's audio.rate (and, via the probe, the
    // graph clock) to whatever AudioFormat was set when it was written.  Changing
    // that setting has to regenerate, which the card-set comparison above cannot
    // see -- the same cards are still present, just at a different rate.
    //
    // Compared against the recorded request, NOT against default.clock.rate: that
    // field holds the rate the card achieved, so on a cape that refines the
    // request upward it never equals pipewireSampleRate and every boot re-probed.
    if (usePipeWireBackend && sinkConfStillValid &&
        !contains(existingSinkConf, alsaSinkConfRateTag(pipewireSampleRate) + "\n")) {
        printf("FPP - PipeWire: configured sample rate is now %d; regenerating\n", pipewireSampleRate);
        sinkConfStillValid = false;
    }
    // Period size moves independently of everything above -- the card set, the
    // rate and the group membership can all be unchanged while AudioPeriodSize
    // has been retyped in the UI.  A conf written before the tag existed has no
    // such line and re-probes once, which is correct: its period-size is
    // whatever the old default was, not necessarily what the setting now says.
    if (usePipeWireBackend && sinkConfStillValid &&
        !contains(existingSinkConf, alsaSinkConfPeriodSizeTag(perSize) + "\n")) {
        printf("FPP - PipeWire: configured period size is now %d; regenerating\n", perSize);
        sinkConfStillValid = false;
    }
    if (usePipeWireBackend && sinkConfStillValid) {
        printf("FPP - PipeWire: ALSA sink adapters already match present cards; skipping probe\n");
        // bootAdapterCids must still reflect the conf's adapters for the
        // Simple-mode group generator below; take them from the existing conf.
        bootAdapterCids = existingAdapterCids;
    } else if (usePipeWireBackend) {
        exec("/bin/mkdir -p /etc/pipewire/pipewire.conf.d");
        // Create FPP ALSA adapter nodes for ALL playback-capable cards present
        // at boot.  This ensures consistent naming (fpp_alsa_{cardIdNorm}) and
        // prevents WirePlumber from creating confusingly-named duplicates.
        // USB devices plugged in after boot get adapters created at Apply time
        // by GeneratePipeWireGroupsConfig() in pipewire.php.
        std::string arecordAll = execAndReturn("/usr/bin/arecord -l 2>/dev/null");
        std::ostringstream pipewireSink;
        // The rate the graph clock has to run at: what the *selected* card's PCM
        // actually ends up clocked at, which is not always what was asked for.
        // A fixed-bit-clock cape can refine the request upward -- an AM62x
        // PCM5102A cape clocks no lower than 88200, so a 44100 request lands on
        // 88200 -- and a graph pinned to the requested rate then resamples for
        // the life of the process.  Filled in from the device below.
        int graphClockRate = pipewireSampleRate;
        pipewireSink << "context.objects = [\n";
        for (const auto& [key, cardName] : cards) {
            int cardNum = std::stoi(key.substr(5)); // "card N" -> N
            std::string cId = getAlsaCardId(cardNum);
            if (cId.empty()) cId = cardName;
            // Never create a boot-time adapter for the synthetic snd-dummy card.
            // It is only present here when snd-dummy happened to be loaded before
            // the aplay probe (e.g. a re-run of setupAudio within one boot); on a
            // clean boot it is loaded *after* this probe and so isn't in `cards`.
            // Letting it slip in would make the 95-conf non-deterministic and
            // leave the cached 97 group config targeting an fpp_alsa_dummy that
            // vanishes on the next clean reboot. The dummy is always handled
            // inline by the Simple-mode group config (buildSimplePipeWireGroupsConf).
            if (cId == "Dummy") continue;
            // Normalise card ID for node name: lowercase, non-alnum → underscore
            std::string cidNorm = cId;
            std::transform(cidNorm.begin(), cidNorm.end(), cidNorm.begin(), ::tolower);
            for (auto& ch : cidNorm) {
                if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') ch = '_';
            }

            // Probe ALSA HW params with an exclusive open. This can fail for two
            // very different reasons that must NOT be conflated:
            //   1. The device is genuinely dead — e.g. HDMI with nothing
            //      connected (error 524/ENOMEDIUM). Skip it.
            //   2. The device is merely busy because PipeWire/WirePlumber already
            //      grabbed it. This code runs in postNetwork, AFTER
            //      fpp-pipewire.service has started and opened every card it knows
            //      about, so the *selected* card is routinely busy here. Skipping
            //      it would drop the adapter for the very device that's playing
            //      and (once PipeWire is restarted for any reason) silence it.
            // A busy device reports EBUSY and, because it is open, exposes its
            // live negotiated params in /proc; a dead device reports ENOMEDIUM and
            // its /proc hw_params reads "closed".
            std::string hwParams = execAndReturn("timeout 2 /usr/bin/aplay -D hw:" + cId + " --dump-hw-params /dev/zero 2>&1 | head -40");
            // Set when hwParams below is synthesised from /proc rather than read
            // from the device, which changes how much the format line is worth.
            bool paramsFromLiveDevice = false;
            // Rate read straight off a device that is already open, if it is.
            int liveRate = 0;
            if (!contains(hwParams, "HW Params")) {
                std::string procHw = GetFileContents("/proc/asound/card" + std::to_string(cardNum) + "/pcm0p/sub0/hw_params");
                bool busy = contains(hwParams, "resource busy") || contains(hwParams, "Resource busy");
                bool procOpen = !procHw.empty() && !contains(procHw, "closed");
                if (!busy && !procOpen) {
                    printf("FPP - PipeWire: skipping card %d (%s) — device cannot be opened\n",
                           cardNum, cId.c_str());
                    continue;
                }
                // Present but busy: synthesise an aplay-style "HW Params" block
                // from the live /proc values so the channel/format detection below
                // works unchanged. /proc reports the format PipeWire actually
                // negotiated (always a real PCM, never IEC958-only). Fall back to
                // safe stereo S16_LE if /proc lacks the fields.
                std::string synthFmt = "S16_LE";
                std::string synthCh = "2";
                std::smatch pm;
                // /proc reports the rate the driver actually settled on, which is
                // exactly what the graph clock needs and costs no probe.
                if (std::regex_search(procHw, pm, std::regex(R"(rate:\s*(\d+))"))) {
                    liveRate = std::stoi(pm[1].str());
                }
                if (std::regex_search(procHw, pm, std::regex(R"(format:\s*(\S+))"))) {
                    synthFmt = pm[1].str();
                }
                if (std::regex_search(procHw, pm, std::regex(R"(channels:\s*(\d+))"))) {
                    synthCh = pm[1].str();
                }
                hwParams = "HW Params of device (busy — synthesised from /proc)\n"
                           "FORMAT:  " + synthFmt + "\n"
                           "CHANNELS: " + synthCh + "\n";
                paramsFromLiveDevice = true;
                printf("FPP - PipeWire: card %d (%s) busy (held by PipeWire); using live params FORMAT=%s CHANNELS=%s\n",
                       cardNum, cId.c_str(), synthFmt.c_str(), synthCh.c_str());
            }
            // Verify card supports at least one standard PCM format
            bool hasPcmFormat = contains(hwParams, "S16_LE") || contains(hwParams, "S24_LE")
                             || contains(hwParams, "S24_3LE") || contains(hwParams, "S32_LE");
            if (!hasPcmFormat) {
                printf("FPP - PipeWire: skipping card %d (%s) — no standard PCM format (IEC958 only?)\n",
                       cardNum, cId.c_str());
                continue;
            }

            std::string productName = getAlsaCardProductName(cardNum, cardName);
            std::string desc = productName + " (" + cId + ")";

            // USB audio cards need extra headroom and use different channel-detection logic.
            bool isUsbCard = cardLines.count(key) && cardLines[key].find("USB Audio") != std::string::npos;

            // Detect playback channels from ALSA HW params.
            // Formats: "CHANNELS: 8" (fixed), "CHANNELS[2]: 2 8" (discrete
            // list), "CHANNELS: [1 8]" (continuous range).
            //
            // A continuous range like "[1 8]" means the driver accepts any
            // count in that range — it does NOT imply that many physical
            // outputs.  The Pi onboard analog (bcm2835) reports "[1 8]"
            // because it has 8 hardware mixer subdevices, but it is a
            // 2-channel stereo jack.  Opening it as 8ch feeds interleaved
            // 8-channel data to a stereo DAC → garbled, high-pitched noise.
            // So for non-USB cards with a range we default to stereo;
            // only fixed/discrete declarations use the largest value.
            int maxChannels = 2;
            std::smatch chMatch;
            if (std::regex_search(hwParams, chMatch, std::regex(R"(CHANNELS\[?\d*\]?:\s+(.+))"))) {
                std::string chLine = chMatch[1].str();
                bool isRange = chLine.find('[') != std::string::npos;
                std::regex numRe(R"(\d+)");
                std::sregex_iterator it(chLine.begin(), chLine.end(), numRe);
                std::sregex_iterator end;
                std::vector<int> nums;
                for (; it != end; ++it) {
                    nums.push_back(std::stoi((*it)[0].str()));
                }
                if (isRange && nums.size() >= 2) {
                    int lo = nums.front();
                    int hi = nums.back();
                    if (isUsbCard) {
                        // USB audio: a range [lo hi] covers actual multi-channel
                        // altsets — use the maximum.
                        maxChannels = hi;
                    } else {
                        // Non-USB (e.g. bcm2835 analog): range is misleading,
                        // default to stereo clamped into the range.
                        maxChannels = std::min(std::max(2, lo), hi);
                    }
                } else {
                    // Fixed or discrete list: take the largest declared count.
                    for (int ch : nums) {
                        if (ch > maxChannels) maxChannels = ch;
                    }
                }
            }
            // For USB audio also read /proc/asound/cardN/stream0 which lists
            // every playback altset with its exact channel count.  This catches
            // cases where aplay reports a range or probes only one altset.
            if (isUsbCard) {
                std::string stream0 = GetFileContents("/proc/asound/card" + std::to_string(cardNum) + "/stream0");
                if (!stream0.empty()) {
                    // Only look in the Playback section (stop before Capture:)
                    size_t capturePos = stream0.find("\nCapture:");
                    std::string playSection = (capturePos != std::string::npos) ? stream0.substr(0, capturePos) : stream0;
                    std::regex chRe(R"(\bChannels:\s+(\d+))");
                    std::sregex_iterator it(playSection.begin(), playSection.end(), chRe);
                    std::sregex_iterator end;
                    for (; it != end; ++it) {
                        int ch = std::stoi((*it)[1].str());
                        if (ch > maxChannels) maxChannels = ch;
                    }
                }
            }
            // Quirk override: known multi-channel I2S cards report a continuous
            // range and would be clamped to stereo above; a busy card can also
            // synthesise a stale 2ch value from /proc.  Either way the quirk
            // count wins (issue #2620: HiFiBerry DAC8x stuck at 2 channels).
            if (cardLines.count(key)) {
                int quirkCh = quirkMinChannelsForCard(cardLines[key]);
                if (quirkCh > maxChannels) {
                    printf("FPP - PipeWire: card %d (%s) quirk raises channels %d -> %d\n",
                           cardNum, cId.c_str(), maxChannels, quirkCh);
                    maxChannels = quirkCh;
                }
            }
            if (maxChannels > 8) maxChannels = 8; // cap at 7.1

            // Detect best audio format from ALSA HW params
            // FORMAT line examples: "FORMAT: S16_LE S24_3LE", "FORMAT: S16_LE S24_LE S32_LE"
            // Priority: S32 > S24 > S16.  ALSA uses _ (S24_3LE), PipeWire drops it (S24LE).
            // A wider format only counts if the card can still reach the target
            // rate in it — fixed-bit-clock I2S cards advertise S32_LE but reach
            // it only at half the rate (see bestFormatForRate).
            std::string audioFormat = "S16LE"; // legacy fallback when no PCM format is found
            std::smatch fmtMatch;
            if (paramsFromLiveDevice) {
                // The single format in /proc is not an advertisement, it is what
                // the hardware is running right now -- the very thing the probe
                // exists to establish, already established.  Probing it again is
                // worse than redundant: formatHoldsRate() has to open the device,
                // gets the same EBUSY that forced this synthesis in the first
                // place, and (correctly, by its own bias-to-safe rule) reports
                // "unverifiable" -- silently rewriting a working S32 card as
                // S16LE.  PipeWire holds the card on every postNetwork run, so
                // that is not an edge case, it is the normal path for the
                // selected output; measured on an AM62x PCM5102A cape running
                // S32_LE, which the probe demoted on every regeneration.
                if (std::regex_search(hwParams, fmtMatch, std::regex(R"(FORMAT[^:]*:\s+(\S+))"))) {
                    audioFormat = pipewireFormatName(fmtMatch[1].str());
                }
            } else if (std::regex_search(hwParams, fmtMatch, std::regex(R"(FORMAT[^:]*:\s+(.+))"))) {
                audioFormat = bestFormatForRate(fmtMatch[1].str(), "hw:" + cId,
                                                pipewireSampleRate, maxChannels);
            }

            // Channel position arrays matching PipeWire convention
            static const char* positionArrays[] = {
                nullptr,
                "[ MONO ]",
                "[ FL FR ]",
                "[ FL FR FC ]",
                "[ FL FR RL RR ]",
                "[ FL FR FC RL RR ]",
                "[ FL FR FC LFE RL RR ]",
                "[ FL FR FC LFE RL RR RC ]",
                "[ FL FR FC LFE RL RR SL SR ]"
            };
            const char* posStr = (maxChannels >= 1 && maxChannels <= 8) ? positionArrays[maxChannels] : "[ FL FR ]";

            // The graph clock follows the card FPP actually outputs on.  Only that
            // one matters: there is a single graph rate, and any other card is
            // resampled to it regardless.  Prefer the live rate off an already-open
            // device (free, and it is the negotiated truth); otherwise ask the
            // device what it would settle on for the format just chosen, which is
            // the only way to see an upward refinement -- --dump-hw-params reports
            // the unrefined capability space and ignores -r entirely.
            if (cardNum == card) {
                int achieved = liveRate > 0
                                   ? liveRate
                                   : achievedRateForFormat("hw:" + cId, audioFormat, pipewireSampleRate, maxChannels);
                if (achieved > 0 && achieved != graphClockRate) {
                    printf("FPP - PipeWire: card %d (%s) clocks at %d, not the configured %d; "
                           "running the graph at %d to avoid resampling\n",
                           cardNum, cId.c_str(), achieved, pipewireSampleRate, achieved);
                }
                if (achieved > 0) {
                    graphClockRate = achieved;
                }
            }

            // See kUsbHeadroomSoleSink: a USB card only pays the drift headroom
            // when it shares a group with another sink and so may have to follow
            // that sink's clock.  Alone in its group it is the graph driver, and
            // the extra frames are latency bought for nothing.
            const bool usbSharesGroup = isUsbCard && sharedGroupUsbCids.count(cidNorm) > 0;
            int headroom = kHeadroomNonUsb;
            if (isUsbCard) {
                headroom = usbSharesGroup ? kUsbHeadroomSharedGroup : kUsbHeadroomSoleSink;
            }

            std::string usbNote;
            if (isUsbCard) {
                usbNote = std::string(" (USB, ") +
                          (usbSharesGroup ? "shares a group" : "sole sink in its group") +
                          ", headroom=" + std::to_string(headroom) + ")";
            }
            printf("FPP - PipeWire: creating adapter fpp_alsa_%s for card %d (%s) [%dch %s]%s\n",
                   cidNorm.c_str(), cardNum, cId.c_str(), maxChannels, audioFormat.c_str(),
                   usbNote.c_str());
            pipewireSink << "  { factory = adapter\n"
                         << "    args = {\n"
                         << "      factory.name = api.alsa.pcm.sink\n"
                         << "      node.name = \"fpp_alsa_" << cidNorm << "\"\n"
                         << "      node.description = \"" << desc << "\"\n"
                         << "      media.class = \"Audio/Sink\"\n"
                         << "      api.alsa.path = \"hw:" << cId << "\"\n"
                         << "      api.alsa.period-size = " << perSize << "\n"
                         << "      api.alsa.headroom = " << headroom << "\n"
                         << "      audio.format = \"" << audioFormat << "\"\n"
                         << "      audio.rate = " << pipewireSampleRate << "\n"
                         << "      audio.channels = " << maxChannels << "\n"
                         << "      audio.position = " << posStr << "\n"
                         << "    }\n"
                         << "    " << kNoFailFlag << "\n"
                         << "  }\n";
            bootAdapterCids.insert(cidNorm);
            // If this card has capture capability, also create an Audio/Source node.
            if (arecordAll.find("card " + std::to_string(cardNum) + ":") != std::string::npos) {
                // Detect capture channel count from ALSA HW params
                int capChannels = 2; // safe default — most USB cards need at least 2
                std::string capParams = execAndReturn("timeout 2 /usr/bin/arecord -D hw:" + cId + " --dump-hw-params /dev/zero 2>&1 | head -40");
                if (contains(capParams, "HW Params")) {
                    std::smatch capChMatch;
                    if (std::regex_search(capParams, capChMatch, std::regex(R"(CHANNELS\[?\d*\]?:\s+(.+))"))) {
                        std::string capChLine = capChMatch[1].str();
                        // Find the smallest number (minimum channels)
                        std::regex capNumRe(R"(\d+)");
                        std::sregex_iterator capIt(capChLine.begin(), capChLine.end(), capNumRe);
                        std::sregex_iterator capEnd;
                        int minCap = 99;
                        for (; capIt != capEnd; ++capIt) {
                            int c = std::stoi((*capIt)[0].str());
                            if (c > 0 && c < minCap) minCap = c;
                        }
                        if (minCap > 0 && minCap < 99) capChannels = minCap;
                    }
                }
                printf("FPP - PipeWire: card %d (%s) has capture [%dch], creating source node\n",
                       cardNum, cId.c_str(), capChannels);
                pipewireSink << "  { factory = adapter\n"
                             << "    args = {\n"
                             << "      factory.name = api.alsa.pcm.source\n"
                             << "      node.name = \"fpp_alsain_" << cidNorm << "\"\n"
                             << "      node.description = \"" << desc << "\"\n"
                             << "      node.nick = \"" << cId << "\"\n"
                             << "      media.class = \"Audio/Source\"\n"
                             << "      api.alsa.path = \"hw:" << cId << "\"\n"
                             << "      audio.format = \"" << audioFormat << "\"\n"
                             << "      audio.rate = 44100\n"
                             << "      audio.channels = " << capChannels << "\n"
                             << "    }\n"
                             << "    " << kNoFailFlag << "\n"
                             << "  }\n";
            }
        }
        pipewireSink << "]\n";
        // Assembled here rather than streamed from the top: the clock rate is only
        // known once the selected card has been probed.  Section order does not
        // matter to SPA-JSON, but the generation tag must stay the first line --
        // the cache check above matches it as a prefix.
        //
        // Whenever the graph rate differs from the device rate the ALSA sink
        // adapter resamples on every cycle, for as long as the graph runs, not
        // just while media is playing.  The daemon default in 90-fpp.conf is
        // 48000; this file sorts after it, so the value set here wins.  Measured
        // per graph cycle in the sink node: 478us -> 171us on a 44100 I2S cape,
        // 538us -> 107us on a 44100 USB card, 779us -> 86us on an 88200 cape.
        // allowed-rates is deliberately left to 90-fpp.conf -- a clock rate
        // outside that list is honoured anyway (verified with 88200 against the
        // stock [44100 48000 96000]), and narrowing it here would only forbid
        // switches that already do not happen.
        std::ostringstream sinkConf;
        sinkConf << alsaSinkConfGenerationTag() << "\n"
                 // What AudioFormat asked for, which default.clock.rate below no
                 // longer records once a cape refines it.  See alsaSinkConfRateTag().
                 << alsaSinkConfRateTag(pipewireSampleRate) << "\n"
                 // What AudioPeriodSize asked for, which nothing else in the
                 // file records.  See alsaSinkConfPeriodSizeTag().
                 << alsaSinkConfPeriodSizeTag(perSize) << "\n"
                 // The cards considered, including any the probe then skipped as
                 // unusable.  See alsaSinkConfCardsTag().
                 << alsaSinkConfCardsTag(adapterCandidateCids) << "\n"
                 // Which USB cards were charged the follower headroom, which
                 // group membership can change without the card set changing.
                 // See alsaSinkConfUsbHeadroomTag().
                 << alsaSinkConfUsbHeadroomTag(sharedGroupUsbCids) << "\n"
                 << "context.properties = {\n"
                 << "    default.clock.rate = " << graphClockRate << "\n"
                 << "}\n"
                 << pipewireSink.str();
        if (sinkConf.str() != existingSinkConf) {
            PutFileContents(pipewireSinkConfPath, sinkConf.str());
            // PipeWire only reads this file at startup; a card add/remove (or a
            // capability change) rewrites it, so flag a restart below to load it.
            sinkConfigChanged = true;
        }
    } else if (FileExists(pipewireSinkConfPath)) {
        unlink(pipewireSinkConfPath.c_str());
        sinkConfigChanged = true;
    }
    // Stop WirePlumber from double-opening the cards we just declared adapters
    // for.  Runs on the skip-probe path too: the rules file is what makes the
    // static adapters the sole owner of each PCM, and an existing install has
    // never had it written.  Rules are read only at WirePlumber start, so fold a
    // change into sinkConfigChanged to pick up the restart below.
    if (usePipeWireBackend && ensureWirePlumberAlsaDupeSuppression(adapterCardNames)) {
        printf("FPP - PipeWire: suppressing WirePlumber duplicate ALSA devices for %d card(s)\n",
               (int)adapterCardNames.size());
        sinkConfigChanged = true;
    }
    std::string mixers = execAndReturn("/usr/bin/amixer -c " + std::to_string(card) + " scontrols | cut -f2 -d\"'\"");
    if (mixers.empty()) {
        // for some sound cards, the mixer devices won't show up
        // until something is played.  Play one second of silence
        exec("/usr/bin/aplay -d 1 /opt/fpp/media/silence_5sec.wav >> /dev/null 2>&1  &");
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        mixers = execAndReturn("/usr/bin/amixer -c " + std::to_string(card) + " scontrols | cut -f2 -d\"'\"");
    }
    TrimWhiteSpace(mixers);
    std::string mixer;
    getRawSetting("AudioMixerDevice", mixer);
    std::string origMixer = mixer;
    if (mixer.empty() || !contains(mixers, mixer)) {
        mixer = mixers;
        if (mixer.find("\n") != std::string::npos) {
            mixer = mixer.substr(0, mixer.find("\n"));
        }
    }
    if (mixer != origMixer) {
        printf("FPP - Setting mixer device to %s\n", mixer.c_str());
        setRawSetting("AudioMixerDevice", mixer);
    }
    // Quoted for the shell: control names have spaces ("PCM Playback"), and
    // AudioMixerDevice is a setting.
    std::string quotedMixer = "'";
    for (char ch : mixer) {
        quotedMixer += (ch == '\'') ? std::string("'\\''") : std::string(1, ch);
    }
    quotedMixer += "'";
    exec("/usr/bin/amixer -c " + std::to_string(card) + " set " + quotedMixer + " " + std::to_string(v) + "% > /dev/null 2>&1");
    setRawSetting("AudioCardType", cardType);

    if (!runningInDocker) {
        mkdir("/run/fppd", 0755);
        std::ostringstream audioEnv;
        audioEnv << "SDL_AUDIODRIVER=" << (usePipeWireBackend ? "pulse" : "alsa") << "\n";
        // Keep OpenAL on the same backend as the rest of FPP audio.
        // In hardware (ALSA) mode this prevents OpenAL from defaulting to
        // PulseAudio and aborting during teardown if Pulse is unavailable.
        audioEnv << "ALSOFT_DRIVERS=" << (usePipeWireBackend ? "pulse" : "alsa") << "\n";
        if (usePipeWireBackend) {
            audioEnv << "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp\n"
                     << "XDG_RUNTIME_DIR=/run/pipewire-fpp\n"
                     << "PIPEWIRE_CONFIG_DIR=/etc/pipewire\n"
                     << "PULSE_RUNTIME_PATH=/run/pipewire-fpp/pulse\n";
        }
        PutFileContents(audioEnvPath, audioEnv.str());
    } else if (FileExists(audioEnvPath)) {
        unlink(audioEnvPath.c_str());
    }

    // --- Audio Output Groups Configuration ---
    // On first PipeWire setup, create default output and input group configs
    // that mirror the legacy ALSA configuration: one output group with the
    // configured sound card, and one input group with fppd_stream_1 routed
    // to it.  This ensures audio works immediately when switching to PipeWire.
    const std::string groupsJsonPath = FPP_MEDIA_DIR + "/config/pipewire-audio-groups.json";
    const std::string simpleGroupsJsonPath = FPP_MEDIA_DIR + "/config/pipewire-audio-groups-simple.json";
    const std::string igJsonPath = FPP_MEDIA_DIR + "/config/pipewire-input-groups.json";

    // Simple PipeWire mode: the active config lives in pipewire-audio-groups-simple.json
    // and PipeWireSinkName is written by ApplyPipeWireSimpleConfig().  If that file is
    // missing (e.g. OS upgrade, fresh flash, or settings migrated without an explicit
    // UI save) synthesise it now from the current AudioOutput/VideoOutput settings so
    // PipeWireSinkName is populated before fppd starts.
    // Regenerate the simple groups config when it's missing OR when it
    // references a sound card that's no longer present. The latter is the
    // card-changed case (e.g. a USB card added to a previously dummy-only board,
    // or removed): the stale config would otherwise leave an unresolved device,
    // producing a "# WARNING:" conf that (a) is wrong and (b) defeats the
    // skip-regen fast path, forcing the full regen+restart dance on every boot.
    // Regenerating here re-points it at the current AudioOutput card.
    // The selected output card as a stable ALSA card ID (derived from the
    // AudioOutput setting above). The Simple config must point at this card.
    std::string selCid = getAlsaCardId(card);
    if (selCid.empty()) selCid = "Dummy"; // an empty ID only happens with no real card
    // Regenerate the simple config when it is missing, references an absent card,
    // OR points at a different card than the currently-selected output. The last
    // case is the post-upgrade / settings-changed scenario: e.g. AudioOutput is a
    // USB card (card 1) but the cached config still names the onboard card 0,
    // which is present so the cards-present check alone would wrongly skip it.
    bool simpleConfigStale = !FileExists(simpleGroupsJsonPath)
                          || !pipewireConfigCardsPresent(simpleGroupsJsonPath)
                          || simpleConfigCardId(simpleGroupsJsonPath) != selCid;
    // Upgrade case for boards with no sound card: an install configured by an
    // older FPP has a cached config holding the full hw:Dummy adapter ->
    // filter-chain -> combine-stream graph, which never reaches idle and so
    // cycles PipeWire at the quantum rate forever (~47 wakeups/s, ~4% of a core
    // on a single-core PocketBeagle) for audio that can never be heard.
    // None of the tests above catch it: the cached card ID is still "Dummy" so
    // it matches selCid, and snd-dummy was modprobed earlier this boot so
    // /proc/asound/cards lists [Dummy] and the cards-present test passes too.
    // The config is therefore never regenerated and the board keeps the old
    // graph on every boot.  Force exactly one regeneration when the active conf
    // predates the null-sink form.  Self-limiting: the regenerated conf contains
    // support.null-audio-sink, so this cannot drive a regen/restart loop.
    if (!simpleConfigStale && selCid == "Dummy" &&
        GetFileContents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf")
                .find("support.null-audio-sink") == std::string::npos) {
        printf("FPP - No sound card: audio config predates the null sink, regenerating\n");
        simpleConfigStale = true;
    }
    // 97-fpp-audio-groups.conf and 95-fpp-alsa-sink.conf can end up declaring
    // the same fpp_alsa_* node for the same card, and none of the tests above
    // notice: they all ask about the *card*, which has not changed.
    //
    // buildSimplePipeWireGroupsConf() emits its own adapter only when the card
    // had no boot adapter at the time (cardHasBootAdapter, from bootAdapterCids
    // below).  That answer goes stale as soon as 95 is regenerated with the card
    // present -- a USB card that enumerates after the first pass, or the
    // recovery pass re-running this whole function -- and nothing re-runs the
    // simple generator afterwards to hand ownership back.
    //
    // The result is two adapters on one PCM under one node.name.  That is the
    // failure ensureWirePlumberAlsaDupeSuppression() exists to prevent from the
    // WirePlumber side: the loser's snd_pcm_open() returns EBUSY, its node goes
    // to error, and a stream that landed on it blocks in poll() forever.  The
    // rule there cannot see this one, because both declarations are static.
    //
    // Self-limiting: the regenerated conf omits the adapter (the card now has a
    // boot adapter), so this cannot hold on the following pass.
    if (!simpleConfigStale && selCid != "Dummy" &&
        bootAdapterCids.count(normalizeCardIdForNode(selCid)) > 0 &&
        contains(GetFileContents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf"),
                 "node.name = \"fpp_alsa_" + normalizeCardIdForNode(selCid) + "\"")) {
        printf("FPP - Simple audio config duplicates the boot ALSA adapter for %s; regenerating\n",
               selCid.c_str());
        simpleConfigStale = true;
    }
    // The selected card's filter-chain has to play into fpp_alsa_<card> once FPP
    // owns the card, and nothing above checks where it actually points.
    //
    // A card selected while WirePlumber still served it (hot-plugged after boot,
    // so not yet in 95) is resolved by the PHP apply to WirePlumber's
    // alsa_output.* node -- correct at that moment.  The next run here adds the
    // card to 95 and disables its WirePlumber device, so that node never exists
    // again and the filter-chain output stays unlinked: silent, no error.  The
    // run that takes ownership regenerates (ownershipChanged below), but a conf
    // already in this state is not caught by anything else: the card is present
    // and selected, and the Simple JSON records no nodeTarget for
    // pipewireConfigSuppressedTarget() to inspect.  So read the conf itself.
    //
    // Self-limiting: both generators target fpp_alsa_<card> for a card FPP owns,
    // so the regenerated conf passes this on the following run.
    if (!simpleConfigStale && usePipeWireBackend && mediaBackendLower == "pipewire-simple" &&
        selCid != "Dummy" && adapterCandidateCids.count(normalizeCardIdForNode(selCid)) > 0 &&
        FileExists("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf") &&
        !contains(GetFileContents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf"),
                  "node.target = \"fpp_alsa_" + normalizeCardIdForNode(selCid) + "\"")) {
        printf("FPP - Simple audio config does not target FPP's adapter for %s; regenerating\n",
               selCid.c_str());
        simpleConfigStale = true;
    }
    // Upgrade case for #3063: fppd's sink (fpp_group_default) carries
    // priority.session so WirePlumber picks it as the default when it has no
    // stored choice.  Only a regenerated conf has that line, and a box that
    // already had working audio is updated and rebooted with its old conf,
    // which every test above passes (right card, present, targeted).  It then
    // has only syncPipeWireDefaultSink() and no ranking behind it.  Force one
    // regeneration.  The null-sink form (no sound card) has nothing to rank.
    //
    // Self-limiting: both generators emit the line for the Simple group, so
    // the regenerated conf passes this on the following run.
    if (!simpleConfigStale && usePipeWireBackend && mediaBackendLower == "pipewire-simple" &&
        selCid != "Dummy" && FileExists("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf")) {
        const std::string conf = GetFileContents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf");
        if (contains(conf, "node.name = \"fpp_group_default\"") && !contains(conf, "priority.session")) {
            printf("FPP - Simple audio config predates the default-sink ranking; regenerating\n");
            simpleConfigStale = true;
        }
    }
    if (usePipeWireBackend && !runningInDocker && mediaBackendLower == "pipewire-simple"
        && simpleConfigStale) {
        // The simple config is missing or points at an absent card (fresh flash,
        // OS upgrade, or a USB card added/removed). It's always the auto-generated
        // single-group/single-card shape, so synthesise it directly in C++ rather
        // than forking the PHP (apply_pipewire_simple_config), which costs ~10-30s
        // of interpreter startup on a single-core SBC.
        //
        // Two cases keep the PHP for correctness rather than speed:
        //   * VideoOutput is configured — apply_pipewire_simple_config also builds
        //     the video output groups, which the C++ path doesn't cover.
        //   * The shipped WirePlumber combine-fallback hook source isn't present
        //     to copy (a broken checkout — normally can't happen) — defer to the
        //     PHP apply path rather than generating a config without the hook.
        std::string videoOutput;
        getRawSetting("VideoOutput", videoOutput);
        TrimWhiteSpace(videoOutput);
        bool videoConfigured = !(videoOutput.empty() || videoOutput == "Disabled" || videoOutput == "--Default--");
        if (!videoConfigured && ensureWirePlumberLinkingHook()) {
            bool cardHasBootAdapter = bootAdapterCids.count(normalizeCardIdForNode(selCid)) > 0;
            generateSimplePipeWireAudioConfig(card, selCid, cardHasBootAdapter, perSize, pipewireSampleRate);
            cppGeneratedSimpleConfig = true;
        } else {
            printf("FPP - pipewire-simple: simple groups config missing or references an absent card; regenerating from AudioOutput setting...\n");
            system("/usr/bin/php /opt/fpp/scripts/apply_pipewire_simple_config");
        }
    }

    if (usePipeWireBackend && !runningInDocker && !FileExists(groupsJsonPath)) {
        std::string defCardId = getAlsaCardId(card);
        printf("FPP - First PipeWire setup: creating default output group (card %s) and input group\n", defCardId.c_str());

        // Default output group: one group with the legacy audio device
        Json::Value ogRoot;
        Json::Value group;
        group["id"] = 1;
        group["name"] = "Main Output";
        group["enabled"] = true;
        Json::Value member;
        member["cardId"] = defCardId;
        member["channels"] = 2;
        member["delayMs"] = 0.0;
        group["members"] = Json::Value(Json::arrayValue);
        group["members"].append(member);
        ogRoot["groups"] = Json::Value(Json::arrayValue);
        ogRoot["groups"].append(group);

        PutFileContents(groupsJsonPath, SaveJsonToString(ogRoot));

        // Default input group: fppd_stream_1 routed to output group 1
        Json::Value igRoot;
        Json::Value ig;
        ig["id"] = 1;
        ig["name"] = "Mix Bus 1";
        ig["enabled"] = true;
        ig["channels"] = 2;
        ig["volume"] = 100;
        Json::Value igMember;
        igMember["type"] = "fppd_stream";
        igMember["sourceId"] = "fppd_stream_1";
        igMember["name"] = "Media Playback";
        igMember["volume"] = 100;
        igMember["mute"] = false;
        ig["members"] = Json::Value(Json::arrayValue);
        ig["members"].append(igMember);
        ig["outputs"] = Json::Value(Json::arrayValue);
        ig["outputs"].append(1);
        igRoot["inputGroups"] = Json::Value(Json::arrayValue);
        igRoot["inputGroups"].append(ig);

        PutFileContents(igJsonPath, SaveJsonToString(igRoot));
    }

    // Restore cached combine-stream and input group configs so group sinks
    // survive reboot.  These are initially copied as-is so PipeWire starts
    // with the right module layout.  After PipeWire is up and WirePlumber
    // has enumerated devices, a regeneration script re-resolves card→sink
    // mappings to handle card-number changes.
    const std::string groupsConfCache = FPP_MEDIA_DIR + "/config/pipewire-audio-groups.conf";
    const std::string groupsConfDest = "/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf";
    const std::string igConfCache = FPP_MEDIA_DIR + "/config/pipewire-input-groups.conf";
    const std::string igConfDest = "/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf";
    const std::string vbanConfCache = FPP_MEDIA_DIR + "/config/pipewire-vban.conf";
    const std::string vbanConfDest = "/etc/pipewire/pipewire.conf.d/94-fpp-vban.conf";
    bool hasGroupsConfig = false;
    // Track whether the effective PipeWire config actually changes from what it
    // already loaded at boot. PipeWire (fpp-pipewire.service) starts during boot
    // with the persisted /etc/pipewire configs, so a restart in postNetwork is
    // only needed when something actually differs -- otherwise the costly
    // pipewire-pulse/WirePlumber/session-bus restart cascade buys nothing. On a
    // no-soundcard board the config is identical every boot, so this skips it.
    // A changed ALSA-sink adapter config (95-fpp-alsa-sink.conf, handled above)
    // needs the same restart as a changed groups config: PipeWire reads both only
    // at start. Seed the flag from it so a card add/remove isn't silently ignored.
    // A C++-generated Simple config (just written above) always needs the one
    // restart below to take effect — PipeWire started at boot without it.
    bool audioConfigChanged = sinkConfigChanged || cppGeneratedSimpleConfig;
    if (usePipeWireBackend && !runningInDocker && FileExists(groupsConfCache)) {
        if (!FileExists(groupsConfDest) || GetFileContents(groupsConfCache) != GetFileContents(groupsConfDest)) {
            printf("FPP - Restoring PipeWire audio output groups config\n");
            exec("/bin/cp " + groupsConfCache + " " + groupsConfDest);
            audioConfigChanged = true;
        }
        hasGroupsConfig = true;
    } else if (usePipeWireBackend && !runningInDocker && FileExists(groupsJsonPath)) {
        // JSON exists but no cached .conf yet (e.g. first-time default creation).
        // The regeneration script will generate the .conf from the JSON.
        hasGroupsConfig = true;
        audioConfigChanged = true;
    } else if (usePipeWireBackend && !runningInDocker && FileExists(groupsConfDest)) {
        // JSON config was deleted but stale conf remains — clean up
        if (!FileExists(groupsJsonPath)) {
            unlink(groupsConfDest.c_str());
            audioConfigChanged = true;
        }
    }
    if (usePipeWireBackend && !runningInDocker && FileExists(igConfCache)) {
        if (!FileExists(igConfDest) || GetFileContents(igConfCache) != GetFileContents(igConfDest)) {
            printf("FPP - Restoring PipeWire input groups config\n");
            exec("/bin/cp " + igConfCache + " " + igConfDest);
            audioConfigChanged = true;
        }
    }

    // VBAN streams are PipeWire modules declared in 94-fpp-vban.conf, numbered
    // below the group confs so a received source and a send sink both exist
    // before 96/97 try to link them.  Restore it the same way, and drop a stale
    // dest when the cache is gone so deleting every VBAN stream does not leave
    // the modules loading forever.
    if (usePipeWireBackend && !runningInDocker) {
        if (FileExists(vbanConfCache)) {
            if (!FileExists(vbanConfDest) || GetFileContents(vbanConfCache) != GetFileContents(vbanConfDest)) {
                printf("FPP - Restoring PipeWire VBAN config\n");
                exec("/bin/cp " + vbanConfCache + " " + vbanConfDest);
                audioConfigChanged = true;
            }
        } else if (FileExists(vbanConfDest)) {
            unlink(vbanConfDest.c_str());
            audioConfigChanged = true;
        }
    }

    // --- AES67 cleanup ---
    // AES67 is now managed by AES67Manager in fppd (GStreamer-based).
    // Remove any leftover PipeWire RTP module configs from the legacy Python approach.
    // Note the unlinks are all evaluated -- no short-circuiting -- so every stale
    // file goes even if an earlier one was already absent.
    bool hadLegacyAES67 = (unlink("/etc/pipewire/pipewire.conf.d/96-fpp-aes67-rtp.conf") == 0);
    hadLegacyAES67 |= (unlink("/etc/pipewire/pipewire.conf.d/96-fpp-aes67-sap.conf") == 0);
    hadLegacyAES67 |= (unlink("/etc/ptp4l-fpp.conf") == 0);
    // Kill any leftover legacy daemons -- but only when this boot actually found
    // legacy config to remove. The daemons were only ever launched from those
    // files, so once they are gone there is nothing to kill, and two `pkill -f`
    // scans (each a /bin/sh plus a walk of every /proc/*/cmdline) were costing
    // real time on a single-core board on every boot, forever, on the critical
    // path to fppd -- to hunt for processes belonging to a removed feature.
    if (hadLegacyAES67) {
        exec("pkill -f fpp_aes67_sap 2>/dev/null || true");
        exec("pkill -f 'ptp4l.*ptp4l-fpp' 2>/dev/null || true");
    }

    // PipeWire is already running (started at boot with the persisted configs),
    // so only restart it when the config actually changed. A restart is
    // synchronous and triggers an expensive pipewire-pulse/WirePlumber/
    // session-bus cascade, so skipping it on an unchanged boot (always the case
    // on a no-soundcard board) saves ~10-15s on a single-core SBC.
    if (usePipeWireBackend && !runningInDocker) {
        // Keep the FPP PipeWire systemd units current.  install_pipewire.sh
        // copies them once at install time and nothing ever refreshed them
        // afterwards, so unit fixes (e.g. the RestartSec/StartLimitIntervalSec
        // backoff that stops PipeWire from permanently giving up when a USB
        // sound card enumerates a few seconds late) never reached
        // already-installed systems.  Only refresh units that are already
        // installed -- a missing unit means install_pipewire.sh hasn't run yet.
        bool unitsChanged = false;
        for (const char* svc : { "fpp-pipewire.service", "fpp-wireplumber.service", "fpp-pipewire-pulse.service" }) {
            std::string unitSrc = std::string("/opt/fpp/etc/systemd/") + svc;
            std::string unitDst = std::string("/lib/systemd/system/") + svc;
            if (FileExists(unitSrc) && FileExists(unitDst) && GetFileContents(unitSrc) != GetFileContents(unitDst)) {
                printf("FPP - Updating systemd unit %s\n", svc);
                CopyFileContents(unitSrc, unitDst);
                unitsChanged = true;
            }
        }
        if (unitsChanged) {
            exec("/usr/bin/systemctl daemon-reload");
        }

        // The WirePlumber linking hook (blocks rogue default-target fallback
        // links for fpp_* nodes) is needed in ALL PipeWire modes, but was only
        // installed by the Simple-mode C++ path or a groups Apply from the UI.
        // A groups-mode box that never re-applied since the hook shipped runs
        // without it: a member stream whose target is missing (e.g. an fx
        // chain for a disconnected HDMI output) gets fallback-linked to the
        // default sink, double-opening that device and stalling the whole
        // graph mid-playback.  Install it here and restart the stack when it
        // was newly installed (WirePlumber only reads hooks at startup).
        bool linkingHookPresent = FileExists("/usr/share/wireplumber/scripts/linking/fpp-block-combine-fallback.lua")
                               && FileExists("/etc/wireplumber/wireplumber.conf.d/60-fpp-block-combine-fallback.conf");
        if (!linkingHookPresent && ensureWirePlumberLinkingHook()) {
            printf("FPP - Installed WirePlumber FPP linking hook\n");
            audioConfigChanged = true;
        }

        // Validate/regenerate the audio group config from the JSON, and use its
        // exit code (2 == it changed/created the .conf) to decide whether a
        // restart is needed. Run it whenever there's a groups config -- NOT gated
        // on the dest already existing (chicken-and-egg: the regen is what creates
        // it).
        //
        // No real sound card: the synthetic snd-dummy can't go missing or shift
        // cards, so the cached .conf is permanently valid. Run WITHOUT --force so
        // the regen fast-exits (no pw-dump, no rewrite) when the cache is already
        // clean -- avoiding a full regenerate + PipeWire restart on every boot.
        // (--force is non-deterministic and reports "changed" every run, so it
        // would restart PipeWire every boot.) With a real card we keep --force so
        // a removed/shifted device is stripped before PipeWire opens it (PipeWire
        // crashes fatally on a missing ALSA device).
        // Set when the cheap C++ check below proves the cached group conf is
        // complete, already loaded, and references only present cards. Survives
        // that block so the post-start path can skip re-deriving the same answer
        // with a forked, forced PHP regeneration.
        bool cachedGroupsConfValidated = false;
        if (hasGroupsConfig) {
            // Decide whether the cached PipeWire group config is still valid in
            // C++ (cheap file reads) so we only fork the regeneration PHP -- which
            // costs ~3s of php/common.php startup, ~6s under boot contention --
            // when something actually changed. This covers BOTH no-soundcard and
            // real-card boards (e.g. BBB capes with onboard PCM5012A): skip the
            // PHP when the cached conf is complete (no unresolved-device warning),
            // matches what PipeWire loaded at boot (dest), and every sound card it
            // references is still present. The regen only runs on a genuine change
            // (first boot, settings edit, or a card added/removed), which is rare.
            bool needRegen = true;
            if (FileExists(groupsConfCache) && FileExists(groupsConfDest)) {
                std::string cached = GetFileContents(groupsConfCache);
                const std::string& activeJson =
                    (mediaBackendLower == "pipewire-simple") ? simpleGroupsJsonPath : groupsJsonPath;
                // The cached conf bakes in the passive-link choice, and neither
                // the card-presence check nor the dest comparison can see a
                // change to PipeWirePassiveSinks -- both sides stay consistent
                // with each other while disagreeing with the setting.  Only this
                // file carries the marker; the input groups live in 96-*.conf.
                const bool wantPassive = getRawSettingInt("PipeWirePassiveSinks", 1) != 0;
                const bool cachedPassive = cached.find("node.passive = true") != std::string::npos;
                // A new 95 adapter or suppression rule changes which node names
                // can exist at all, so a conf resolved against the old set may
                // now target a node that is never coming back.  The C++ Simple
                // generator just wrote its conf against the new set and needs no
                // second opinion.
                const bool ownershipChanged = sinkConfigChanged && !cppGeneratedSimpleConfig;
                const std::string suppressedTarget = pipewireConfigSuppressedTarget(activeJson, adapterCandidateCids);
                if (!suppressedTarget.empty()) {
                    printf("FPP - PipeWire audio group targets %s, which FPP's own adapter replaces; regenerating\n",
                           suppressedTarget.c_str());
                }
                if (cached.find("# WARNING:") == std::string::npos
                    && wantPassive == cachedPassive
                    && cached == GetFileContents(groupsConfDest)
                    && !ownershipChanged
                    && suppressedTarget.empty()
                    && pipewireConfigCardsPresent(activeJson)) {
                    needRegen = false;
                    // Remember this for the post-start block further down, which
                    // otherwise re-runs the same resolution as a forced PHP regen.
                    cachedGroupsConfValidated = true;
                    printf("FPP - PipeWire audio config valid, loaded, and all referenced cards present; skipping regeneration\n");
                }
            }
            if (needRegen) {
                std::string regenCmd = "/usr/bin/php /opt/fpp/scripts/regenerate_pipewire_groups";
                if (!noRealSoundcard) {
                    regenCmd += " --force";
                }
                printf("FPP - Validating PipeWire audio group config against current hardware...\n");
                int rc = system(regenCmd.c_str());
                if (WEXITSTATUS(rc) == 2) {
                    audioConfigChanged = true;
                }
            }
        }

        // The skip-restart optimisation below assumes PipeWire is already
        // running (started at boot with the persisted configs).  Verify that
        // assumption: with a pre-backoff unit file, a USB sound card that
        // enumerates a few seconds late makes PipeWire exhaust its start-limit
        // burst and give up early in boot (adapter creation is fatal on a
        // missing ALSA device), leaving the whole stack down.  Skipping the
        // restart then silences all audio even though every config matches.
        std::string pwState = execAndReturn("/usr/bin/systemctl is-active fpp-pipewire.service");
        TrimWhiteSpace(pwState);
        bool pipewireRunning = (pwState == "active");
        // "inactive" here is a COLD START, not the crashed-stack case above: the FPP
        // PipeWire units ship disabled (nothing in the boot transaction pulls them
        // in -- postNetwork is what starts them), so on a stock box pwState is
        // "inactive" every single boot. Conflating that with failure made the
        // skip-restart fast path below dead code on exactly the boards it was
        // written for: every boot took the full restart + 3s settle + forced PHP
        // regenerate + PHP volume restore tail (~11s on a single-core BBB) purely to
        // re-derive a config the cheap C++ validation above had already proven
        // byte-identical and card-complete a few seconds earlier.
        // Starting the daemons now is in fact a *stronger* guarantee than the
        // already-running case: they read the configs that are on disk right now.
        // "failed"/"activating"/"deactivating" remain genuine recovery and still
        // take the slow path.
        bool pipewireColdStart = !pipewireRunning && (pwState == "inactive");
        bool pipewireRestarted = false;
        if (!pipewireRunning && !pipewireColdStart) {
            printf("FPP - PipeWire service is '%s'; recovering audio stack\n", pwState.c_str());
            // Clear any start-limit lockout so the restart below can succeed.
            exec("/usr/bin/systemctl reset-failed fpp-pipewire.service fpp-wireplumber.service fpp-pipewire-pulse.service 2>/dev/null");
        }
        bool pipewireColdStarted = false;
        if (!audioConfigChanged && pipewireRunning) {
            // Config matches what PipeWire loaded at boot -- restarting would
            // change nothing (and the volume-restore below only exists to undo a
            // restart's reset of WirePlumber state, so it's unneeded too).
            printf("FPP - PipeWire audio config unchanged since boot; skipping restart\n");
        } else if (!audioConfigChanged && pipewireColdStart) {
            // Cold start with a config nothing has touched: bring the stack up and
            // stop there. A daemon that has not started yet cannot be holding a
            // stale config, so a restart-to-reload would be pure ceremony.
            exec("/usr/bin/systemctl start fpp-pipewire.service fpp-wireplumber.service fpp-pipewire-pulse.service");
            pipewireColdStarted = true;
            printf("FPP - PipeWire started with the unchanged on-disk config\n");
        } else if (hasGroupsConfig && noRealSoundcard) {
            // Config changed but there's no real sound card: a restart is needed
            // to load it, but there are no USB cards to enumerate and no
            // card-number shifts to resolve, so skip the enumerate/regen dance.
            exec("/usr/bin/systemctl restart fpp-pipewire.service fpp-wireplumber.service fpp-pipewire-pulse.service");
            pipewireRestarted = true;
            printf("FPP - No real sound card present; skipping PipeWire device enumeration/regeneration\n");
        } else {
            exec("/usr/bin/systemctl restart fpp-pipewire.service fpp-wireplumber.service fpp-pipewire-pulse.service");
            pipewireRestarted = true;
        }

        // Wait for WirePlumber to enumerate ALSA devices before regenerating
        // configs.  WirePlumber needs a moment to discover USB sound cards
        // and create their PipeWire sink nodes.
        //
        // Skipped when we just generated the Simple config in C++: it's
        // self-contained (combine-stream/filter-chain target the static
        // fpp_alsa_* adapter loaded from 95/97 conf), so there are no card→sink
        // mappings to re-resolve via pw-dump and no need to fork the PHP
        // regenerate/restore-volume scripts. The single restart above is enough.
        //
        // Also skipped when the cheap C++ validation already proved the cached
        // conf byte-identical to what is being loaded and every card it names
        // present: the forced regen re-resolves precisely the card→node mapping
        // that check verified, so it can only ever conclude "unchanged" -- at a
        // cost of 3s of settle plus ~4.5s of PHP on a single-core BBB, on every
        // boot. That was the bulk of a 24s fpp_postnetwork.
        bool audioStackTouched = audioConfigChanged || pipewireRestarted || pipewireColdStarted;
        if (audioStackTouched && hasGroupsConfig && !noRealSoundcard && !cppGeneratedSimpleConfig && !cachedGroupsConfValidated) {
            printf("FPP - Waiting for WirePlumber to enumerate devices...\n");
            std::this_thread::sleep_for(std::chrono::seconds(3));

            // Regenerate output/input group configs using current device state.
            // This fixes card-number shifts after reboot and resolves any
            // previously unresolved members.  Exit code 2 = config changed.
            printf("FPP - Regenerating PipeWire audio group configs...\n");
            int regenResult = system("/usr/bin/php /opt/fpp/scripts/regenerate_pipewire_groups --force");
            regenResult = WEXITSTATUS(regenResult);
            if (regenResult == 2) {
                // Config was changed — restart PipeWire to pick up the new config
                printf("FPP - PipeWire group config changed, restarting PipeWire...\n");
                exec("/usr/bin/systemctl restart fpp-pipewire.service fpp-wireplumber.service fpp-pipewire-pulse.service");
                // Counts as a restart for the fppd reconnect below: a live fppd's
                // cached daemon connection dies here just as surely as it does in
                // the restart paths above.
                pipewireRestarted = true;
                // Wait for WirePlumber & combine-stream/filter-chain nodes to come up
                std::this_thread::sleep_for(std::chrono::seconds(3));
            }
        }

        // A board with a real sound card that reaches this point with no sink in
        // the graph is not merely slow: PipeWire aborts context creation and
        // exits when it cannot build a node the config declares, and systemd then
        // restarts it every few seconds forever.  Nothing else notices -- every
        // check above was satisfied by a config that is internally consistent and
        // names only present cards; it is simply one the hardware rejects.  Until
        // now the only trace at this level was a "timed out waiting for sinks"
        // line we then ignored, so the box booted clean and played no audio, on
        // every boot, until someone deleted the file by hand.
        //
        // The graph is the ground truth the config checks cannot reach, so use it:
        // discard the derived config and re-run the setup, which re-probes the
        // hardware from scratch.  Bounded to a single retry by recoveryPass, and
        // cheap where it matters -- a healthy box gets one extra pactl on the
        // first poll, and only a box that is already silent pays the timeout.
        //
        // Only derived files go.  pipewire-audio-groups.json is the user's own
        // configuration and is what the regeneration reads to rebuild the rest.
        if (!noRealSoundcard && (audioStackTouched || pipewireRunning) && !waitForPipeWireSinks(30)) {
            if (!recoveryPass) {
                printf("FPP - PipeWire produced no sinks; discarding the derived audio config and re-probing\n");
                unlink(pipewireSinkConfPath.c_str());
                unlink((FPP_MEDIA_DIR + "/config/pipewire-audio-groups-simple.json").c_str());
                unlink(groupsConfCache.c_str());
                runAudioSetup(true);
                return;
            }
            printf("FPP - PipeWire still has no sinks after re-probing the audio hardware; audio will not work.\n");
            printf("FPP - Check 'journalctl -u fpp-pipewire' for the reason the daemon is failing to start.\n");
        }

        // Per-group/per-member volume restore is needed whenever the stack came up
        // or changed under us. Deliberately NOT gated on the regeneration above:
        // this is orthogonal to whether the config resolved correctly. WirePlumber
        // reapplies its own persisted volume state every time it starts, so a cold
        // start needs the user's configured levels pushed back just as much as a
        // restart does -- gating it on the regen would silently leave a box booting
        // at whatever level WirePlumber last remembered.
        //
        if (audioStackTouched && hasGroupsConfig && !noRealSoundcard && !cppGeneratedSimpleConfig) {
            restorePipeWireVolumes();
        }

        // Every boot, not only when the stack was touched: what WirePlumber
        // remembers is exactly what goes stale.  On a healthy box the sinks are
        // already up and this costs two pactl calls.
        if ((audioStackTouched || pipewireRunning) && waitForPipeWireSinks(10)) {
            syncPipeWireDefaultSink();
        }

        // fppd cannot survive the daemon being restarted underneath it.  The
        // GStreamer PipeWire plugin caches its connection to the daemon process
        // wide, so once that connection dies every later pipewiresink reuses the
        // dead one: the pipeline reports PLAYING, no error is ever posted on the
        // bus, and playback is silent until the process restarts.  Verified by
        // wedging a box this way and then playing the same pipeline from a
        // separate process, which worked -- the daemon and graph were healthy
        // and only fppd's own connection was dead.
        //
        // So whenever this run brought the stack up or down, restart fppd too.
        // Gated on fppd actually running, which at boot it is not: setupAudio runs
        // in postNetwork, before fppd starts, so a normal boot never takes this.
        // Only a later re-run -- an audio settings apply -- does.
        //
        // pipewireColdStarted counts as well: a stack that was down while fppd was
        // up leaves fppd's cached connection just as dead as a restart does, and
        // starting the daemons underneath it does not revive it.
        //
        // `fpp -r` rather than `systemctl restart fppd`: it asks fppd to re-exec
        // itself, which is an equally fresh process image -- that is what clears
        // the cached connection -- and it resumes a playlist that was running,
        // which systemctl cannot.  It also keeps the PID, so repeated applies do
        // not burn the unit's start limit.  Matches RestartPipeWireStack() in
        // pipewire.php, which is the same decision on the PHP side.
        if ((pipewireRestarted || pipewireColdStarted) &&
            system("/usr/bin/systemctl is-active --quiet fppd") == 0) {
            printf("FPP - PipeWire was restarted under a running fppd; restarting fppd so it reconnects\n");
            exec("/opt/fpp/src/fpp -r");
        }
    } else if (!runningInDocker) {
        exec("/usr/bin/systemctl stop fpp-pipewire-pulse.service fpp-wireplumber.service fpp-pipewire.service");
    }

    // AES67 is now initialized by AES67Manager in fppd after PipeWire is running.
    // No external daemons to start here.
}

void setupAudio() {
    runAudioSetup(false);
}
