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

#include "../common.h"
#include "../log.h"
#include "../settings.h"

#include "../Sequence.h"
#include "../channeloutput/ChannelOutputSetup.h"
#include "../channeloutput/channeloutputthread.h"
#include "../fseq/FSEQFile.h"

#include "PlaylistEntrySequence.h"

#include "Events.h"
#include "Timers.h"

#include <chrono>

// Monotonic millisecond stopwatch used for sequence frame-timing sync.
// Must NOT use wall-clock time (gettimeofday/GetTimeMS): RTC-less boards (e.g. a
// Pi with no RTC) start a playlist via FPPD_STARTED with an incorrect clock, and
// the NTP correction that lands mid-playback would jump the wall clock and wedge
// the channel output thread into a permanent hold/skip (see issue #2678).
static inline long long SeqMonotonicMS() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

PlaylistEntrySequence::PlaylistEntrySequence(Playlist* playlist, PlaylistEntryBase* parent) :
    PlaylistEntryBase(playlist, parent),
    m_duration(0),
    m_prepared(false),
    m_adjustTiming(true),
    m_sequenceFrameTime(0),
    m_pausedFrame(-1) {
    LogDebug(VB_PLAYLIST, "PlaylistEntrySequence::PlaylistEntrySequence()\n");

    m_type = "sequence";
}

PlaylistEntrySequence::~PlaylistEntrySequence() {
}

/*
 *
 */
int PlaylistEntrySequence::Init(Json::Value& config) {
    LogDebug(VB_PLAYLIST, "PlaylistEntrySequence::Init()\n");

    if (!config.isMember("sequenceName")) {
        LogErr(VB_PLAYLIST, "Missing sequenceName entry\n");
        return 0;
    }

    m_sequenceName = config["sequenceName"].asString();
    m_pausedFrame = -1;
    return PlaylistEntryBase::Init(config);
}

int PlaylistEntrySequence::PreparePlay(int frame) {
    if (sequence->OpenSequenceFile(m_sequenceName, frame) <= 0) {
        // OpenSequenceFile() has logged why (once per name); a playlist that
        // keeps coming round to a missing sequence must not log it each time.
        LogDebug(VB_PLAYLIST, "Error opening sequence %s\n", m_sequenceName.c_str());
        return 0;
    }
    m_prepared = true;
    m_duration = sequence->m_seqMSDuration;
    m_sequenceFrameTime = sequence->GetSeqStepTime();
    return 1;
}

/*
 *
 */
int PlaylistEntrySequence::StartPlaying(void) {
    LogDebug(VB_PLAYLIST, "PlaylistEntrySequence::StartPlaying()\n");

    if (!CanPlay()) {
        m_prepared = false;
        FinishPlay();
        return 0;
    }

    if (!m_prepared) {
        PreparePlay();
    }
    m_pausedFrame = -1;
    ResetChannelOutputFrameNumber();
    sequence->StartSequence();
    m_startTme = SeqMonotonicMS();
    LogDebug(VB_PLAYLIST, "Started Sequence, ID: %s\n", m_sequenceName.c_str());

    Events::Publish("playlist/sequence/status", m_sequenceName);
    if (m_duration > 0) {
        Events::Publish("playlist/sequence/secondsTotal", m_duration / 1000);
    } else {
        Events::Publish("playlist/sequence/secondsTotal", "");
    }

    return PlaylistEntryBase::StartPlaying();
}

/*
 *
 */
int PlaylistEntrySequence::Process(void) {
    if (!sequence->IsSequenceRunning()) {
        FinishPlay();
        m_prepared = false;

        Events::Publish("playlist/sequence/status", "");
        Events::Publish("playlist/sequence/secondsTotal", "");
    } else if (m_adjustTiming) {
        long long now = SeqMonotonicMS();
        if (MasterPositionUpdatedWithin(1000)) {
            // Something else is setting the position - a plugin following
            // timecode.  Two clocks would fight: each of this entry's
            // corrections undid the other's jump, and the lights held one
            // frame.  Follow the frames instead, and keep the start time moving
            // with them, so that when the outside position stops the sequence
            // carries on from where it is rather than snapping back.
            m_startTme = now - (long long)channelOutputFrame * sequence->GetSeqStepTime();
        } else {
            int total = (now - m_startTme);
            int frame = total / sequence->GetSeqStepTime();
            CalculateNewChannelOutputDelayForFrame(frame);
        }
    }

    return PlaylistEntryBase::Process();
}

/*
 *
 */
int PlaylistEntrySequence::StopAfter(int ms) {
    LogDebug(VB_PLAYLIST, "PlaylistEntrySequence::StopAfter(%d)\n", ms);
    uint64_t generation = sequence->OpenGeneration();
    // Named for its generation: a timer of the same name replaces the last
    // (Timers::addTimer()), and two tails within one would lose the first.
    Timers::INSTANCE.addTimer("SequenceSoundTail" + std::to_string(generation), GetTimeMS() + ms, [generation]() {
        sequence->CloseSequenceFileIfStill(generation);
    });
    m_prepared = false;
    Events::Publish("playlist/sequence/status", "");
    Events::Publish("playlist/sequence/secondsTotal", "");

    return PlaylistEntryBase::Stop();
}

int PlaylistEntrySequence::Stop(void) {
    LogDebug(VB_PLAYLIST, "PlaylistEntrySequence::Stop()\n");

    sequence->CloseSequenceFile();
    m_prepared = false;
    Events::Publish("playlist/sequence/status", "");
    Events::Publish("playlist/sequence/secondsTotal", "");

    return PlaylistEntryBase::Stop();
}

uint64_t PlaylistEntrySequence::GetLengthInMS() {
    if (m_duration == 0) {
        std::string n = FPP_DIR_SEQUENCE("/" + m_sequenceName);
        if (FileExists(n)) {
            FSEQFile* fs = FSEQFile::openFSEQFile(n);
            if (fs) {
                m_duration = fs->getTotalTimeMS();
                delete fs;
            }
        }
    }
    return m_duration;
}
uint64_t PlaylistEntrySequence::GetElapsedMS() {
    if (m_prepared) {
        return sequence->m_seqMSElapsed;
    }
    return 0;
}

/*
 *
 */
void PlaylistEntrySequence::Dump(void) {
    PlaylistEntryBase::Dump();

    LogDebug(VB_PLAYLIST, "Sequence Filename: %s\n", m_sequenceName.c_str());
}

/*
 *
 */
Json::Value PlaylistEntrySequence::GetConfig(void) {
    Json::Value result = PlaylistEntryBase::GetConfig();

    result["sequenceName"] = m_sequenceName;
    if (sequence->GetSeqFilenameCopy() == m_sequenceName) {
        if (IsPaused()) {
            int pos = m_pausedFrame * m_sequenceFrameTime;
            result["millisecondsElapsed"] = pos;
            result["secondsElapsed"] = pos / 1000;
            result["secondsRemaining"] = (m_duration - pos) / 1000;
        } else {
            result["millisecondsElapsed"] = sequence->m_seqMSElapsed.load();
            result["secondsElapsed"] = sequence->m_seqMSElapsed / 1000;
            result["secondsRemaining"] = sequence->m_seqMSRemaining / 1000;
        }
    }
    return result;
}
Json::Value PlaylistEntrySequence::GetMqttStatus(void) {
    Json::Value result = PlaylistEntryBase::GetMqttStatus();
    result["sequenceName"] = m_sequenceName;
    if (IsPaused()) {
        int pos = m_pausedFrame * m_sequenceFrameTime;
        result["millisecondsElapsed"] = pos;
        result["secondsElapsed"] = pos / 1000;
        result["secondsRemaining"] = (m_duration - pos) / 1000;
        result["secondsTotal"] = m_duration / 1000;
    } else {
        result["secondsElapsed"] = sequence->m_seqMSElapsed / 1000;
        result["secondsRemaining"] = sequence->m_seqMSRemaining / 1000;
        result["secondsTotal"] = sequence->m_seqMSDuration / 1000;
        result["millisecondsElapsed"] = sequence->m_seqMSElapsed.load();
    }
    return result;
}

void PlaylistEntrySequence::Pause() {
    if (sequence->GetSeqStepTime() == 0) {
        m_pausedFrame = 0;
    } else {
        m_pausedFrame = sequence->m_seqMSElapsed / sequence->GetSeqStepTime();
    }
    sequence->CloseSequenceFile();
    sequence->SendBlankingData();
    m_prepared = false;
}
void PlaylistEntrySequence::PauseAndHold() {
    if (!sequence->IsSequenceRunning(m_sequenceName)) {
        // nothing on the outputs to hold
        Pause();
        return;
    }
    sequence->HoldSequence();
    m_pausedFrame = sequence->GetHeldFrame();
}
bool PlaylistEntrySequence::IsHolding() {
    return m_pausedFrame >= 0 && sequence->GetHeldFrame() == m_pausedFrame && sequence->IsSequenceRunning(m_sequenceName);
}
bool PlaylistEntrySequence::IsPaused() {
    return m_pausedFrame != -1;
}
void PlaylistEntrySequence::Resume() {
    if (m_pausedFrame >= 0) {
        if (IsHolding()) {
            // Still open and holding our frame, just let it go
            sequence->ReleaseSequenceHold();
        } else {
            // Closed by Pause(), or by something else that played while we were held
            PreparePlay(m_pausedFrame);
            sequence->StartSequence();
        }
        m_startTme = SeqMonotonicMS() - m_pausedFrame * sequence->GetSeqStepTime();
        LogDebug(VB_PLAYLIST, "Started Sequence, ID: %s\n", m_sequenceName.c_str());
        m_pausedFrame = -1;
        Events::Publish("playlist/sequence/status", m_sequenceName);
    }
}
