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

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fnmatch.h>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <utility>
#include <vector>

#include "Events.h"
#include "Sequence.h"
#include "common.h"
#include "log.h"
#include "settings.h"
#include "channeloutput/channeloutputthread.h"
#include "commands/Commands.h" // lines 58-58
#include "fseq/FSEQFile.h"

#include "effects.h"

#define MAX_EFFECTS 100

class FPPeffect {
public:
    FPPeffect() :
        fp(nullptr) {}
    ~FPPeffect() {
        if (lastFrame)
            delete lastFrame;
        if (fp)
            delete fp;
    }

    std::string name;
    FSEQFile* fp;
    int loop;
    int background;

    // An effect keeps its own clock, so it plays at its file's frame rate
    // rather than one file frame per output frame: the output thread runs at
    // the playing sequence's rate, and an effect at a different rate used to
    // play at that one instead (a 50 ms effect over a 25 ms sequence ran
    // twice as fast). elapsedUs is how far into the file the effect is; it
    // advances only while the effect is drawn, so a background effect
    // paused by pauseBackgroundEffects resumes where it was.
    long long stepUs = 50000;
    long long elapsedUs = 0;
    long long lastDrawnUs = 0; // 0: not drawn since it (re)started or was paused

    // The frame last read, kept for the output frames that show it again
    // when the effect is slower than the output.
    FSEQFile::FrameData* lastFrame = nullptr;
    uint32_t lastFrameNum = 0;
};

static int effectCount = 0;
// Changed by the settings listener while the output thread reads it.
static std::atomic_int pauseBackgroundEffects{ 0 };
static std::array<FPPeffect*, MAX_EFFECTS> effects;
static std::list<std::pair<uint32_t, uint32_t>> clearRanges;
static std::mutex effectsLock;
// effectIDs in the order OverlayEffects() composites them: oldest (re)started
// first, most-recently (re)started last. Composited in this order, so the
// last entry here is drawn last and wins on any channel two effects share.
static std::vector<int> effectRenderOrder;

/*
 * Initialize effects constructs
 */
int InitEffects(void) {
    std::string localFilename(FPP_DIR_EFFECT("/background.eseq"));

    if ((getFPPmode() == REMOTE_MODE) &&
        CheckForHostSpecificFile(getSetting("HostName").c_str(), localFilename)) {
        // The name of the file that was found: background-<HostName>.eseq and
        // background_<HostName>.eseq are both accepted.
        localFilename = std::filesystem::path(localFilename).stem().string();

        LogInfo(VB_EFFECT, "Automatically starting background effect "
                           "sequence %s\n",
                localFilename.c_str());

        StartEffect(localFilename.c_str(), 0, 1, true);
    } else if (FileExists(localFilename)) {
        LogInfo(VB_EFFECT, "Automatically starting background effect sequence "
                           "background.eseq\n");
        StartEffect("background", 0, 1, true);
    }

    pauseBackgroundEffects = getSettingInt("pauseBackgroundEffects");
    registerSettingsListener("effects", "pauseBackgroundEffects",
                             [](const std::string& value) {
                                 LogDebug(VB_SETTING, "Setting pauseBackgroundEffects to %s\n", value.c_str());
                                 pauseBackgroundEffects = getSettingInt("pauseBackgroundEffects");
                             });

    std::function<void(const std::string&, const std::string&)>
        effect_callback = [](const std::string& topic_in,
                             const std::string& payload) {
            LogDebug(VB_CONTROL, "System Callback for %s\n", topic_in.c_str());

            if (0 == topic_in.compare(topic_in.length() - 5, 5, "/stop")) {
                if (payload == "") {
                    StopAllEffects();
                } else {
                    StopEffect(payload.c_str());
                }
            } else if (0 == topic_in.compare(topic_in.length() - 6, 6, "/start")) {
                StartEffect(payload.c_str(), 0);
            } else if (0 == topic_in.compare(topic_in.length() - 8, 8, "/startbg")) {
                StartEffect(payload.c_str(), 0, 0, true);
            }
        };

    Events::AddCallback("/set/effect/#", effect_callback);

    return 1;
}

/*
 * Close effects constructs
 */
void CloseEffects(void) {
}

/*
 * Get next available effect ID
 *
 * Assumes effectsLock is held already
 */
int GetNextEffectID(void) {
    int i = -1;

    for (i = 0; i < MAX_EFFECTS; i++) {
        if (!effects[i])
            return i;
    }

    return -1;
}

/*
 * Check to see if any effects are running
 */
int IsEffectRunning(void) {
    int result = 0;
    std::unique_lock<std::mutex> lock(effectsLock);
    result = effectCount;
    if (!clearRanges.empty()) {
        ++result;
    }
    return result;
}

/*
 * Assumes effectsLock is already held. Moves effectID to the most-recent end
 * of effectRenderOrder (the back of the vector, since OverlayEffects() walks
 * it front-to-back and composites last = wins), inserting it if not already
 * present. Used by both a fresh StartEffect() allocation and a
 * RestartEffect() re-trigger of an existing slot, so that whichever effect
 * started or restarted most recently visually wins regardless of its array
 * slot.
 */
static void BringEffectToFront(int effectID) {
    auto it = std::find(effectRenderOrder.begin(), effectRenderOrder.end(), effectID);
    if (it != effectRenderOrder.end()) {
        effectRenderOrder.erase(it);
    }
    effectRenderOrder.push_back(effectID);
}

/*
 * Assumes effectsLock is already held. Removes effectID from the render order if
 * present.
 */
static void RemoveEffectFromRenderOrder(int effectID) {
    auto it = std::find(effectRenderOrder.begin(), effectRenderOrder.end(), effectID);
    if (it != effectRenderOrder.end()) {
        effectRenderOrder.erase(it);
    }
}

int StartEffect(FSEQFile* fseq, const std::string& effectName, int loop, bool bg) {
    std::unique_lock<std::mutex> lock(effectsLock);
    if (effectCount >= MAX_EFFECTS) {
        LogErr(VB_EFFECT, "Unable to start effect %s, maximum number of effects already running\n", effectName.c_str());
        // This function takes ownership of fseq -- the effectID failure below
        // deletes it, and so does StopEffect. Returning here without deleting
        // leaked the whole FSEQFile, mapping and all, on every rejected start,
        // which is exactly when a controller is already at the ceiling and
        // retrying: one report leaked 48 of them before running out of address
        // space to create the next read-ahead thread in.
        delete fseq;
        return -1;
    }
    int effectID = -1;
    int frameTime = fseq->getStepTime();
    if (frameTime <= 0) {
        frameTime = 50;
    }

    effectID = GetNextEffectID();

    if (effectID < 0) {
        LogErr(VB_EFFECT, "Unable to start effect %s, unable to determine next effect ID\n", effectName.c_str());
        delete fseq;
        return effectID;
    }

    effects[effectID] = new FPPeffect;
    effects[effectID]->name = effectName;
    effects[effectID]->fp = fseq;
    effects[effectID]->loop = loop;
    effects[effectID]->background = bg;
    effects[effectID]->stepUs = frameTime * 1000LL;
    BringEffectToFront(effectID);

    effectCount++;
    int tmpec = effectCount;
    lock.unlock();

    StartChannelOutputThread();

    // No sequence running: output at the rate of the fastest effect, so none of
    // them has frames dropped, but no slower than 20 fps (or the bridging
    // interval, if longer): a slower rate would hold up overlays, bridge input
    // and tests, even after the effect stops. Each plays at its own rate either
    // way (see OverlayEffect()); this only sets how often they're sampled.
    frameTime = std::min(frameTime, std::max(50, getSettingInt("E131BridgingInterval", 50)));
    if (!sequence->IsSequenceRunning() &&
        (tmpec == 1 || frameTime < 1000.0f / GetChannelOutputRefreshRate())) {
        SetChannelOutputRefreshRate(1000.0f / frameTime);
    }

    return effectID;
}

int StartFSEQAsEffect(const std::string& fseqName, int loop, bool bg) {
    LogInfo(VB_EFFECT, "Starting FSEQ %s as effect\n", fseqName.c_str());

    std::string filename = FPP_DIR_SEQUENCE("/" + fseqName + ".fseq");

    FSEQFile* fseq = FSEQFile::openFSEQFile(filename);
    if (!fseq) {
        LogErr(VB_EFFECT, "Unable to open effect: %s\n", filename.c_str());
        WarningHolder::AddWarningTimeout(60, 49, "Effect could not be started: cannot open " + filename);
        return -1;
    }
    return StartEffect(fseq, fseqName, loop, bg);
}

/*
 * Start a new effect offset at the specified channel number
 */
int StartEffect(const std::string& effectName, int startChannel, int loop, bool bg) {
    LogInfo(VB_EFFECT, "Starting effect %s at channel %d\n", effectName.c_str(), startChannel);

    std::string filename = FPP_DIR_EFFECT("/" + effectName + ".eseq");

    FSEQFile* fseq = FSEQFile::openFSEQFile(filename);
    if (!fseq) {
        LogErr(VB_EFFECT, "Unable to open effect: %s\n", filename.c_str());
        WarningHolder::AddWarningTimeout(60, 49, "Effect could not be started: cannot open " + filename);
        return -1;
    }
    V2FSEQFile* v2fseq = dynamic_cast<V2FSEQFile*>(fseq);
    if (!v2fseq) {
        delete fseq;
        LogErr(VB_EFFECT, "Effect file not a correct eseq file: %s\n", filename.c_str());
        WarningHolder::AddWarningTimeout(60, 49, "Effect could not be started: " + filename + " is not a valid eseq file");
        return -1;
    }

    if (v2fseq->m_sparseRanges.size() == 0) {
        LogErr(VB_EFFECT, "eseq file must have at least one model range.");
        WarningHolder::AddWarningTimeout(60, 49, "Effect could not be started: " + filename + " has no model range");
        delete fseq;
        return -1;
    }

    if (startChannel != 0) {
        // This will need to change if/when we support multiple models per file
        v2fseq->m_sparseRanges[0].first = startChannel - 1;
    }
    return StartEffect(v2fseq, effectName, loop, bg);
}

/*
 * Queue a channel range to be zeroed by OverlayEffects().  The ranges come
 * from the effect file's header (or a caller-supplied start channel), so they
 * are clamped to the channel buffer here: readFrame() already ignores a range
 * past FPPD_MAX_CHANNELS, but the memset() that clears it would not.  Assumes
 * effectsLock is already held.
 */
static void AddClearRange(uint32_t start, uint32_t len) {
    if (start >= FPPD_MAX_CHANNELS) {
        return;
    }
    len = std::min(len, (uint32_t)FPPD_MAX_CHANNELS - start);
    if (len) {
        clearRanges.push_back(std::pair<uint32_t, uint32_t>(start, len));
    }
}

/*
 * Helper function to stop an effect, assumes effectsLock is already held
 */
void StopEffectHelper(int effectID) {
    FPPeffect* e = NULL;
    // Slots are validated by all callers, but effect IDs also arrive parsed
    // from sequence tracks and command arguments -- never trust the index.
    if (effectID < 0 || effectID >= MAX_EFFECTS) {
        return;
    }
    e = effects[effectID];

    if (e->fp) {
        V2FSEQFile* v2fseq = dynamic_cast<V2FSEQFile*>(e->fp);
        if (v2fseq && v2fseq->m_sparseRanges.size() != 0) {
            for (auto& a : v2fseq->m_sparseRanges) {
                AddClearRange(a.first, a.second);
            }
            for (auto& a : v2fseq->m_rangesToRead) {
                AddClearRange(a.first, a.second);
            }
        } else {
            // not sparse and not eseq, entire range
            AddClearRange(0, e->fp->getChannelCount());
        }
    }
    delete e;
    effects[effectID] = NULL;
    effectCount--;
    RemoveEffectFromRenderOrder(effectID);
}

/*
 * Stop all effects named effectName
 */
int StopEffect(const std::string& effectName) {
    LogDebug(VB_EFFECT, "StopEffect(%s)\n", effectName.c_str());

    std::vector<std::string> names = split(effectName, ',');

    // A list, unless there is an effect with exactly this name, running or as
    // a file: a file name can have a comma in it.
    if (names.size() > 1 &&
        (FileExists(FPP_DIR_EFFECT("/" + effectName + ".eseq")) || FileExists(FPP_DIR_SEQUENCE("/" + effectName + ".fseq")))) {
        LogDebug(VB_EFFECT, "There is a file \"%s\", so that is one effect and not a list\n", effectName.c_str());
        names = { effectName };
    }

    std::unique_lock<std::mutex> lock(effectsLock);
    for (int i = 0; i < MAX_EFFECTS; i++) {
        if (effects[i] && effects[i]->name == effectName) {
            names = { effectName };
            break;
        }
    }

    for (int j = 0; j < names.size(); j++) {
        for (int i = 0; i < MAX_EFFECTS; i++) {
            if (effects[i]) {
                if ((effects[i]->name == names[j]) ||
                    (!fnmatch(names[j].c_str(), effects[i]->name.c_str(), FNM_PATHNAME))) {
                    StopEffectHelper(i);
                }
            }
        }
    }

    lock.unlock();

    if ((!IsEffectRunning()) &&
        (!sequence->IsSequenceRunning())) {
        sequence->SendBlankingData();
    }

    return 1;
}

/*
 * Stop a single effect
 */
int StopEffect(int effectID) {
    FPPeffect* e = NULL;

    LogDebug(VB_EFFECT, "StopEffect(%d)\n", effectID);

    std::unique_lock<std::mutex> lock(effectsLock);
    if (effectID < 0 || effectID >= MAX_EFFECTS || !effects[effectID]) {
        return 0;
    }

    StopEffectHelper(effectID);
    lock.unlock();

    if ((!IsEffectRunning()) &&
        (!sequence->IsSequenceRunning())) {
        sequence->SendBlankingData();
    }

    return 1;
}

/*
 * Restart a single effect in place, i.e. jump it back to frame 0 without
 * closing and reopening the underlying FSEQFile. This reuses the exact same
 * mechanism OverlayEffect() already uses to wrap a looping effect back to
 * the start (its clock goes back to zero), so it needs no new file
 * open, no new read-ahead thread, and no teardown of the one already
 * running - unlike a stop+start, it can't add to the concurrent-thread
 * pressure that caused the crashes in issue #2815.
 *
 * Matches on both ID and name: effectID slots are recycled, so a caller
 * that remembered an ID from an earlier point in time could otherwise end
 * up restarting an unrelated effect that has since taken over that slot.
 * Requiring the name to also match makes that mismatch a safe no-op.
 */
int RestartEffect(int effectID, const std::string& effectName) {
    LogDebug(VB_EFFECT, "RestartEffect(%d, %s)\n", effectID, effectName.c_str());

    std::unique_lock<std::mutex> lock(effectsLock);
    if (effectID < 0 || effectID >= MAX_EFFECTS || !effects[effectID] || effects[effectID]->name != effectName) {
        return 0;
    }

    effects[effectID]->elapsedUs = 0;
    effects[effectID]->lastDrawnUs = 0;
    BringEffectToFront(effectID);
    return 1;
}

/*
 * Stop all effects
 */
void StopAllEffects(void) {
    int i;

    LogDebug(VB_EFFECT, "Stopping all effects\n");

    std::unique_lock<std::mutex> lock(effectsLock);

    for (i = 0; i < MAX_EFFECTS; i++) {
        if (effects[i])
            StopEffectHelper(i);
    }
    lock.unlock();
    if ((!IsEffectRunning()) &&
        (!sequence->IsSequenceRunning()))
        sequence->SendBlankingData();
}

/*
 * Overlay a single effect onto raw channel data
 */
int OverlayEffect(int effectID, char* channelData) {
    FPPeffect* e = NULL;
    if (effectID < 0 || effectID >= MAX_EFFECTS || !effects[effectID]) {
        LogErr(VB_EFFECT, "Invalid Effect ID %d\n", effectID);
        return 0;
    }

    e = effects[effectID];

    long long now = GetMonotonicTimeMicros();
    if (e->lastDrawnUs) {
        e->elapsedUs += now - e->lastDrawnUs;
    }
    e->lastDrawnUs = now;

    // Which file frame is showing now. The output samples the effect every
    // output period, and wakes a little early or late each time; a frame
    // boundary that fell right where a sample does would show a frame twice
    // or skip one at random (at equal rates, nearly every frame). The
    // samples land on multiples of gcd(output period, step) into a frame, so
    // shifting the boundaries half that puts them as far from any sample as
    // can be: at equal rates, half a frame either way.
    long long periodUs = std::lround(1000000.0 / GetChannelOutputRefreshRate());
    long long offsetUs = periodUs > 0 ? std::gcd(periodUs, e->stepUs) / 2 : 0;
    long long frame = (e->elapsedUs + offsetUs) / e->stepUs;

    uint32_t numFrames = e->fp->getNumFrames();
    if (frame >= numFrames && e->loop && numFrames) {
        long long loops = frame / numFrames;
        frame -= loops * numFrames;
        e->elapsedUs -= loops * numFrames * e->stepUs;
    }

    FSEQFile::FrameData* d = nullptr;
    if (frame < numFrames) {
        if (e->lastFrame && e->lastFrameNum == frame) {
            d = e->lastFrame;
        } else {
            d = e->fp->getFrame(frame);
            if (d) {
                delete e->lastFrame;
                e->lastFrame = d;
                e->lastFrameNum = frame;
            }
        }
    }
    if (d) {
        d->readFrame((uint8_t*)channelData, FPPD_MAX_CHANNELS);
        return 1;
    } else {
        StopEffectHelper(effectID);
        for (auto& rng : clearRanges) {
            memset(&channelData[rng.first], 0, rng.second);
        }
        clearRanges.clear();
    }

    return 0;
}

/*
 * Overlay current effects onto raw channel data
 */
int OverlayEffects(char* channelData) {
    int dataRead = 0;

    std::unique_lock<std::mutex> lock(effectsLock);

    // for effects that have been stopped, we need to clear the data
    for (auto& rng : clearRanges) {
        memset(&channelData[rng.first], 0, rng.second);
    }
    clearRanges.clear();

    if (effectCount == 0) {
        return 0;
    }

    int skipBackground = 0;
    if (pauseBackgroundEffects && sequence->IsSequenceRunning()) {
        skipBackground = 1;
    }

    // Snapshot into a reused scratch buffer (not a fresh local) so this
    // doesn't malloc/free every frame: OverlayEffect() below can call
    // StopEffectHelper() -> RemoveEffectFromRenderOrder() on natural EOF,
    // mutating the live list mid-loop, so we still need a copy to iterate
    // safely - just not a newly-allocated one each time. Safe as `static`
    // even though OverlayEffects() can be entered from more than one thread
    // (normally RunChannelOutputThread, but also directly from whatever
    // thread calls Sequence::SendBlankingData() when the channel output
    // thread isn't running) because the whole function body, including
    // every access to `order`, runs under effectsLock - concurrent calls
    // are serialized by the mutex, not by single-thread ownership.
    static std::vector<int> order;
    order = effectRenderOrder;
    for (int id : order) {
        if (effects[id]) {
            if ((!skipBackground) ||
                (skipBackground && (!effects[id]->background))) {
                dataRead |= OverlayEffect(id, channelData);
            } else {
                // paused: its clock stops until it's drawn again
                effects[id]->lastDrawnUs = 0;
            }
        }
    }

    lock.unlock();

    if ((dataRead == 0) &&
        (!IsEffectRunning()) &&
        (!sequence->IsSequenceRunning())) {
        sequence->SendBlankingData();
    }

    return 1;
}

Json::Value GetRunningEffectsJson() {
    Json::Value arr(Json::arrayValue);
    int i;
    std::unique_lock<std::mutex> lock(effectsLock);

    for (i = 0; i < MAX_EFFECTS; i++) {
        if (effects[i]) {
            Json::Value obj;
            obj["id"] = i;
            obj["name"] = effects[i]->name;
            arr.append(obj);
        }
    }

    return arr;
}

/*
 * Get list of running effects and their IDs
 *
 * Format: [EFFECTID1,EFFECTNAME1[,EFFECTID2,EFFECTNAME2]...]
 *
 * NOTE: Caller is responsible for freeing string allocated
 */
int GetRunningEffects(char* msg, char** result) {
    int length = strlen(msg) + 2; // 1 for LF, 1 for NULL termination
    int i = 0;

    std::unique_lock<std::mutex> lock(effectsLock);

    for (i = 0; i < MAX_EFFECTS; i++) {
        if (effects[i]) {
            // delimiters
            length += 2;

            // ID
            length++;
            if (i > 9)
                length++;
            if (i > 99)
                length++;

            // Name
            length += strlen(effects[i]->name.c_str());
        }
    }

    *result = (char*)malloc(length);
    char* cptr = *result;
    *cptr = '\0';

    strcat(cptr, msg);
    cptr += strlen(msg);

    for (i = 0; i < MAX_EFFECTS; i++) {
        if (effects[i]) {
            strcat(cptr, ";");
            cptr++;

            cptr += snprintf(cptr, 4, "%d", i);

            strcat(cptr, ",");
            cptr++;

            strcat(cptr, effects[i]->name.c_str());
            cptr += strlen(effects[i]->name.c_str());
        }
    }

    strcat(cptr, "\n");
    return strlen(*result);
}
