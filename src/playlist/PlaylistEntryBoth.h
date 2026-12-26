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

#include <mutex>
#include "fpp-json-fwd.h"
#include <string>

#include "PlaylistEntryBase.h"
#include "PlaylistEntryMedia.h"
#include "PlaylistEntrySequence.h"

class PlaylistEntryBoth : public PlaylistEntryBase {
public:
    PlaylistEntryBoth(Playlist* playlist, PlaylistEntryBase* parent = NULL);
    virtual ~PlaylistEntryBoth();

    virtual int Init(Json::Value& config) override;

    virtual int StartPlaying(void) override;
    virtual int Process(void) override;
    virtual int Stop(void) override;

    virtual void Dump(void) override;

    virtual Json::Value GetConfig(void) override;
    virtual Json::Value GetMqttStatus(void) override;

    std::string GetSequenceName(void) { return m_sequenceName; }
    std::string GetMediaName(void) { return m_mediaName; }

    virtual uint64_t GetLengthInMS() override;
    virtual uint64_t GetElapsedMS() override;
    virtual void PrepareAhead() override;

    virtual void Pause() override;
    virtual void PauseAndHold() override;
    virtual void ProcessPaused() override;
    virtual void EndMediaHold() override;
    virtual bool IsPaused() override;
    virtual void Resume() override;

private:
    int m_duration;

    std::string m_sequenceName;
    std::string m_mediaName;

    // m_mediaEntry is the media for the current pass, null when this pass is
    // running lights-only; m_mediaOwned owns the child.  A media start that
    // fails once (an audio output not up yet) used to delete the child, so
    // every later pass of a repeating playlist played without sound.
    PlaylistEntryMedia* m_mediaEntry;
    PlaylistEntryMedia* m_mediaOwned = nullptr;
    PlaylistEntrySequence* m_sequenceEntry;

    // The sequence is held until the media is audible, so the lights don't
    // run ahead while the audio output starts up.  Process() starts it.
    bool m_holdingForAudio = false;
    long long m_holdStartMS = 0;

    std::recursive_mutex m_mutex;

    // Resumed, but the sequence is still on its held frame waiting for the media
    bool m_resumingFromHold = false;
};
