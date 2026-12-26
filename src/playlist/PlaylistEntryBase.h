#pragma once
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

#include <pthread.h>
#include "fpp-json.h"

#include <string>

class Playlist;

class PlaylistEntryBase {
public:
    PlaylistEntryBase(Playlist* playlist, PlaylistEntryBase* parent = NULL);
    virtual ~PlaylistEntryBase();

    virtual int Init(Json::Value& config);

    virtual int StartPlaying(void);
    // Back to "not started" for an entry that is about to be played again
    // but will be started later than its parent (see PlaylistEntryBoth).
    // FinishPlay() leaves the entry started and finished, and only
    // StartPlaying() clears that, so without this a repeating playlist's
    // second pass sees the first pass's state.
    void ResetPlayState(void);
    // StartPlaying(), then finish an entry that came back neither playing nor
    // finished -- an early return that skipped FinishPlay() (e.g. a random
    // media entry with no files).  Callers only advance past a finished entry,
    // so such an entry stalled the playlist for good.  Use this wherever a
    // playlist starts one of its entries.
    int StartPlayingOrFinish(void);
    virtual int IsStarted(void);
    virtual int IsPlaying(void);
    virtual int IsFinished(void);

    virtual int Prep(void);
    virtual int Process(void);
    virtual int Stop(void);

    virtual void Pause() {}
    virtual bool IsPaused() { return false; }
    virtual void Resume() {}

    virtual void Dump(void);

    virtual Json::Value GetConfig(void);

    virtual Json::Value GetMqttStatus(void);

    virtual std::string ReplaceMatches(std::string in);

    virtual uint64_t GetLengthInMS() { return 0; }
    virtual uint64_t GetElapsedMS() { return 0; }

    // This entry plays next: get its media ready now, as far as that can be
    // done without playing it (Playlist::PrepareNextIfDue()).
    virtual void PrepareAhead() {}

    std::string GetType(void) { return m_type; }
    int IsPrepped(void) { return m_isPrepped; }

    int64_t GetTimeCode() const { return m_timeCode; }

    enum class PlaylistBranchType {
        NoBranch,
        Index,
        Offset,
        Playlist
    };
    virtual PlaylistBranchType GetNextBranchType() { return PlaylistBranchType::NoBranch; }
    virtual std::string GetNextSection(void) { return ""; }
    virtual int GetNextItem(void) { return 0; }
    virtual std::string GetNextData(void) { return ""; }

    void SetPositionInPlaylist(int i) { m_playlistPosition = i; }
    int GetPositionInPlaylist() { return m_playlistPosition; }

    // Pause, but keep outputting the current sequence frame instead of blanking.
    // The picture of a video stays on too.  Entries with neither just pause.
    virtual void PauseAndHold() { Pause(); }
    // Called on every pass of the main loop while paused
    virtual void ProcessPaused() {}
    // Still paused, but something else is about to play: let go of the media
    virtual void EndMediaHold() {}

protected:
    int CanPlay(void);
    void FinishPlay(void);

    std::string m_type;
    std::string m_note;
    int m_enabled;
    int m_isStarted;
    int m_isPlaying;
    int m_isFinished;
    int m_playOnce;
    int m_playCount;
    int m_isPrepped;
    int m_deprecated;
    int m_playlistPosition;

    Json::Value m_config;
    PlaylistEntryBase* m_parent;
    Playlist* m_parentPlaylist;

    int64_t m_timeCode = -1;
};
