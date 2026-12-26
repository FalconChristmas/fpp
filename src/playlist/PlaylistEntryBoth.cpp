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

#include <thread>

#include "../common.h"
#include "../log.h"

#include "PlaylistEntryBoth.h"
#include "mediadetails.h"
#include "../MultiSync.h"
#include "../Sequence.h"

// Longest the sequence waits for the media to become audible.  Covers a cold
// audio output (~0.6 s on an AM335x, a PipeWire output stream gives up at 3 s)
// with margin; past it the sequence starts and the sync servo takes over.
static constexpr long long AUDIO_START_HOLD_MS = 4000;
// Most a song's lights go on past the end of its media for the sound still on
// its way to the speaker (the output stream's queue and the card's).  Any
// more than this and the media didn't reach its end: it failed or was
// stopped, and its lights stop with it.
static constexpr uint64_t MAX_SOUND_TAIL_MS = 500;

PlaylistEntryBoth::PlaylistEntryBoth(Playlist* playlist, PlaylistEntryBase* parent) :
    PlaylistEntryBase(playlist, parent),
    m_duration(0),
    m_mediaEntry(NULL),
    m_sequenceEntry(NULL) {
    LogDebug(VB_PLAYLIST, "PlaylistEntryBoth::PlaylistEntryBoth()\n");

    m_type = "both";
}

PlaylistEntryBoth::~PlaylistEntryBoth() {
    if (m_sequenceEntry) {
        delete m_sequenceEntry;
    }
    if (m_mediaOwned) {
        delete m_mediaOwned;
    }
}

/*
 *
 */
int PlaylistEntryBoth::Init(Json::Value& config) {
    LogDebug(VB_PLAYLIST, "PlaylistEntryBoth::Init()\n");

    m_sequenceEntry = new PlaylistEntrySequence(m_parentPlaylist, this);
    if (!m_sequenceEntry)
        return 0;

    m_mediaOwned = new PlaylistEntryMedia(m_parentPlaylist, this);
    m_mediaEntry = m_mediaOwned;

    if (!m_mediaEntry->Init(config)) {
        // Media init failed — run sequence-only.  The rest of this class
        // already null-checks m_mediaEntry; the unconditional GetMediaName()
        // call that used to sit below this branch dereferenced the pointer
        // just nulled here.
        delete m_mediaOwned;
        m_mediaOwned = nullptr;
        m_mediaEntry = nullptr;
    } else {
        m_mediaName = m_mediaEntry->GetMediaName();
    }

    if (!m_sequenceEntry->Init(config))
        return 0;

    m_sequenceName = m_sequenceEntry->GetSequenceName();
    return PlaylistEntryBase::Init(config);
}

void PlaylistEntryBoth::PrepareAhead() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (CanPlay() && m_mediaOwned) {
        m_mediaOwned->PrepareAhead();
    }
}

/*
 *
 */
int PlaylistEntryBoth::StartPlaying(void) {
    LogDebug(VB_PLAYLIST, "PlaylistEntryBoth::StartPlaying()\n");

    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (!CanPlay()) {
        FinishPlay();
        return 0;
    }

    // The sequence may start later than this (held until the media is
    // audible, or after a media offset), and Process() acts on whether it is
    // started or finished.  On a repeating playlist's next pass it still
    // carries the last pass's "started and finished" -- which ended the entry
    // at once, so a repeating playlist ran through every entry in a fraction
    // of a second at the wrap and never played again.
    m_sequenceEntry->ResetPlayState();
    m_resumingFromHold = false;

    // Each pass decides afresh whether it has media.
    m_mediaEntry = m_mediaOwned;
    if (m_mediaEntry && !m_mediaEntry->PreparePlay()) {
        m_mediaEntry = nullptr;
    }
    if (!m_mediaEntry) {
        LogDebug(VB_PLAYLIST, "Skipping media playlist entry, likely blacklisted audio: %s\n", m_mediaName.c_str());
    }
    // The media drives the timing when there is media; without it this pass,
    // the sequence has to keep its own time.
    m_sequenceEntry->setAdjustTiming(m_mediaEntry == nullptr);
    // A sequence held until its media is audible (below) is opened only then,
    // by its StartPlaying().  Opening it shows its first frame at once, and
    // takes over from the sequence before it -- which is still playing the
    // end of its own song's sound (see Process()) while this song's sound,
    // carried on right behind it in the output stream, comes up.
    bool openLater = m_mediaEntry && m_mediaEntry->GetMediaOffsetMS() <= 0;
    if (!openLater && !m_sequenceEntry->PreparePlay()) {
        LogDebug(VB_PLAYLIST, "Problems starting sequence: %s\n", m_sequenceEntry->GetSequenceName().c_str());
    }
    if (openLater && !sequence->IsSequenceRunning() && multiSync->isMultiSyncEnabled()) {
        // With nothing running, the remotes have no tail to finish either:
        // tell them now, so they read the file ahead of its start rather
        // than at it.  Our own open sends it again at the start, which a
        // remote with the file open and not yet started takes as a no-op.
        multiSync->SendSeqOpenPacket(m_sequenceEntry->GetSequenceName());
    }

    if (multiSync->isMultiSyncEnabled() && m_mediaEntry && m_mediaEntry->m_openTime) {
        long long st = GetMonotonicTimeMS() - m_mediaEntry->m_openTime;
        if (st < PlaylistEntryMedia::m_openStartDelay) {
            std::this_thread::sleep_for(std::chrono::milliseconds(PlaylistEntryMedia::m_openStartDelay - st - 2));
        }
    }

    // With media, the sequence normally starts from Process() once the media
    // is audible rather than here.  Starting both together put the lights
    // ahead of the sound by however long the audio output took to come up --
    // most of a second on slow boards -- and they only caught up as the sync
    // servo slowed them, which looks like the first second of audio is missing.
    m_holdingForAudio = m_mediaEntry && m_mediaEntry->GetMediaOffsetMS() <= 0;
    if (!m_mediaEntry) {
        if (!m_sequenceEntry->StartPlaying()) {
            LogDebug(VB_PLAYLIST, "Could not start sequence: %s\n", m_sequenceEntry->GetSequenceName().c_str());
            FinishPlay();
            return 0;
        }
    }
    if (m_mediaEntry && !m_mediaEntry->StartPlaying()) {
        LogDebug(VB_PLAYLIST, "Could not start media: %s\n", m_mediaName.c_str());
        m_mediaEntry->Stop();
        m_mediaEntry = nullptr;
        m_holdingForAudio = false;
        m_sequenceEntry->Stop();
        FinishPlay();
        return 0;
    }
    m_holdStartMS = GetMonotonicTimeMS();

    return PlaylistEntryBase::StartPlaying();
}

/*
 *
 */
int PlaylistEntryBoth::Process(void) {
    LogExcess(VB_PLAYLIST, "PlaylistEntryBoth::Process()\n");
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);

    if (m_mediaEntry)
        m_mediaEntry->Process();

    if (m_holdingForAudio && m_mediaEntry) {
        long long held = GetMonotonicTimeMS() - m_holdStartMS;
        if (m_mediaEntry->IsAudible() || held >= AUDIO_START_HOLD_MS) {
            m_holdingForAudio = false;
            if (held >= AUDIO_START_HOLD_MS) {
                LogWarn(VB_PLAYLIST, "No sound from %s after %lld ms, starting sequence %s anyway\n",
                        m_mediaName.c_str(), held, m_sequenceEntry->GetSequenceName().c_str());
            } else {
                LogDebug(VB_PLAYLIST, "Media audible after %lld ms, starting sequence %s\n",
                         held, m_sequenceEntry->GetSequenceName().c_str());
            }
            if (!m_sequenceEntry->StartPlaying()) {
                LogDebug(VB_PLAYLIST, "Could not start sequence: %s\n", m_sequenceEntry->GetSequenceName().c_str());
                m_mediaEntry->Stop();
                FinishPlay();
                return PlaylistEntryBase::Process();
            }
        }
    }

    if (m_resumingFromHold) {
        // As at the start: the lights stay on the held frame until the media is
        // back, rather than running ahead of it.
        long long held = GetMonotonicTimeMS() - m_holdStartMS;
        if (!m_mediaEntry || m_mediaEntry->IsAudible() || held >= AUDIO_START_HOLD_MS) {
            LogDebug(VB_PLAYLIST, "Media resumed after %lld ms, releasing held sequence %s\n",
                     held, m_sequenceEntry->GetSequenceName().c_str());
            m_resumingFromHold = false;
            m_sequenceEntry->Resume();
        }
    }

    if (m_mediaEntry && m_mediaEntry->GetMediaOffsetMS() > 0) {
        long long ct = GetMonotonicTimeMS();
        long long df = ct - m_mediaEntry->m_startTime;
        if (df > (m_mediaEntry->GetMediaOffsetMS() - m_sequenceEntry->GetSequenceFrameTime())) {
            if (!m_sequenceEntry->IsStarted()) {
                m_sequenceEntry->StartPlaying();
            }
        }
    }
    if (m_sequenceEntry->IsStarted()) {
        m_sequenceEntry->Process();
    }

    if (m_mediaEntry && m_mediaEntry->IsFinished()) {
        FinishPlay();
        if (!m_sequenceEntry->IsFinished()) {
            // The media ends as its last sound is handed to the output, and
            // that sound is then still to play: the stream's queue and the
            // card's, as far as the lights following it are behind the end.
            // They play to the end of it; the next song's sequence takes over
            // when its own sound starts.
            // As measured where the output knows (the sound still queued for
            // the card when the media ended); else the media's length less
            // how far the sequence has got, which is only as good as the
            // length (a VBR mp3's can be off).
            uint64_t tail;
            uint64_t soundEnd = m_mediaEntry->SoundEndMS();
            if (soundEnd) {
                uint64_t now = GetMonotonicTimeMS();
                tail = soundEnd > now ? soundEnd - now : 0;
            } else {
                uint64_t length = m_mediaEntry->GetLengthInMS();
                uint64_t at = m_sequenceEntry->GetElapsedMS();
                tail = length > at ? length - at : 0;
            }
            if (m_sequenceEntry->IsStarted() && tail > 0 && tail <= MAX_SOUND_TAIL_MS) {
                m_sequenceEntry->StopAfter((int)tail);
            } else {
                m_sequenceEntry->Stop();
            }
        }
    }

    if (m_sequenceEntry->IsFinished() && (!m_mediaEntry || !m_mediaEntry->HasExtraAtEnd())) {
        FinishPlay();
        if (m_mediaEntry)
            m_mediaEntry->Stop();
    }

    // FIXME PLAYLIST, handle sync in here somehow

    return PlaylistEntryBase::Process();
}

/*
 *
 */
int PlaylistEntryBoth::Stop(void) {
    LogDebug(VB_PLAYLIST, "PlaylistEntryBoth::Stop()\n");
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    m_resumingFromHold = false;
    m_holdingForAudio = false;

    if (m_mediaEntry)
        m_mediaEntry->Stop();
    m_sequenceEntry->Stop();

    return PlaylistEntryBase::Stop();
}

/*
 *
 */
void PlaylistEntryBoth::Dump(void) {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    PlaylistEntryBase::Dump();

    if (m_mediaEntry)
        m_mediaEntry->Dump();
    m_sequenceEntry->Dump();
}

uint64_t PlaylistEntryBoth::GetLengthInMS() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    uint64_t m = m_mediaEntry ? m_mediaEntry->GetLengthInMS() : 0;
    uint64_t s = m_sequenceEntry ? m_sequenceEntry->GetLengthInMS() : 0;
    if (m && m < s) {
        // media drives it, when media completes, we stop
        return m;
    }
    return s;
}
uint64_t PlaylistEntryBoth::GetElapsedMS() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (m_mediaEntry) {
        return m_mediaEntry->GetElapsedMS();
    }
    if (m_sequenceEntry) {
        return m_sequenceEntry->GetElapsedMS();
    }
    return 0;
}

/*
 *
 */
Json::Value PlaylistEntryBoth::GetConfig(void) {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    Json::Value result = PlaylistEntryBase::GetConfig();

    if (m_mediaEntry) {
        result["media"] = m_mediaEntry->GetConfig();
    } else {
        // fake it so the display will display the times
        // where the sequence is
        result["media"] = m_sequenceEntry->GetConfig();
    }
    result["sequence"] = m_sequenceEntry->GetConfig();

    return result;
}

Json::Value PlaylistEntryBoth::GetMqttStatus(void) {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    Json::Value result = PlaylistEntryBase::GetMqttStatus();
    if (m_mediaEntry) {
        uint64_t l = m_mediaEntry->GetLengthInMS();
        uint64_t e = m_mediaEntry->GetElapsedMS();
        result["secondsRemaining"] = (int)((l - e) / 1000);
        result["secondsTotal"] = (int)(l / 1000);
        result["secondsElapsed"] = (int)(e / 1000);
        result["mediaName"] = m_mediaEntry->GetMediaName();
    }
    if (m_sequenceEntry) {
        Json::Value se = m_sequenceEntry->GetMqttStatus();
        result["sequenceName"] = se["sequenceName"];
        result["secondsRemaining"] = se["secondsRemaining"];
        result["secondsTotal"] = se["secondsTotal"];
        result["secondsElapsed"] = se["secondsElapsed"];
    }

    result["mediaTitle"] = MediaDetails::INSTANCE.title;
    result["mediaArtist"] = MediaDetails::INSTANCE.artist;

    return result;
}

void PlaylistEntryBoth::Pause() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    m_resumingFromHold = false;
    if (m_mediaEntry)
        m_mediaEntry->Pause();
    m_sequenceEntry->Pause();
}
void PlaylistEntryBoth::PauseAndHold() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    m_resumingFromHold = false;
    // Hold the sequence first, closing the media can take long enough for the
    // sequence to visibly run on
    m_sequenceEntry->PauseAndHold();
    if (m_mediaEntry)
        m_mediaEntry->PauseAndHold();
}
void PlaylistEntryBoth::ProcessPaused() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (m_mediaEntry)
        m_mediaEntry->ProcessPaused();
}
void PlaylistEntryBoth::EndMediaHold() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (m_mediaEntry)
        m_mediaEntry->EndMediaHold();
}
bool PlaylistEntryBoth::IsPaused() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (m_mediaEntry) {
        return m_mediaEntry->IsPaused();
    }
    return m_sequenceEntry->IsPaused();
}
void PlaylistEntryBoth::Resume() {
    std::unique_lock<std::recursive_mutex> seqLock(m_mutex);
    if (m_mediaEntry)
        m_mediaEntry->Resume();
    if (m_mediaEntry && m_sequenceEntry->IsHolding()) {
        // Process() lets it go once the media is audible
        m_holdStartMS = GetMonotonicTimeMS();
        m_resumingFromHold = true;
        return;
    }
    m_sequenceEntry->Resume();
}
