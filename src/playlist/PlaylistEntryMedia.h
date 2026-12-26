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

#include "fpp-json-fwd.h"
#include <atomic>
#include <mutex>
#include <string>

#include "PlaylistEntryBase.h"
#include "mediaoutput/StreamSlotManager.h"
#include "mediaoutput/mediaoutput.h"

class PlaylistEntryMedia : public PlaylistEntryBase {
public:
    PlaylistEntryMedia(Playlist* playlist, PlaylistEntryBase* parent = NULL);
    virtual ~PlaylistEntryMedia();

    virtual int Init(Json::Value& config) override;

    virtual int PreparePlay();
    virtual void PrepareAhead() override;
    virtual int StartPlaying(void) override;
    virtual int Process(void) override;
    virtual int Stop(void) override;

    virtual void Pause() override;
    // Video stays open, paused on its current frame.  Sound alone is closed as
    // by Pause(); the remotes are told of the hold either way, as they may be
    // showing a video that goes with it.
    virtual void PauseAndHold() override;
    virtual void ProcessPaused() override;
    virtual void EndMediaHold() override;
    virtual bool IsPaused() override;
    virtual void Resume() override;

    virtual void Dump(void) override;

    virtual Json::Value GetConfig(void) override;
    virtual Json::Value GetMqttStatus(void) override;

    std::string GetMediaName(void) { return m_mediaFilename; }
    int GetStreamSlot(void) { return m_streamSlot; }
    bool IsBackgroundSlot(void) { return m_streamSlot > 1; }

    // Companion streams started alongside this entry's own media and stopped
    // with it -- e.g. a second language on another audio device, or a second
    // video on a second HDMI.  Declared on the entry so they share its
    // lifetime instead of having to be fired and cleaned up by hand.
    struct ExtraMedia {
        std::string mediaName;
        int slot = 2;
        std::string videoOut;
        bool sync = false;
        bool held = false; // paused rather than stopped
    };

    virtual uint64_t GetLengthInMS() override;
    virtual uint64_t GetElapsedMS() override;

    bool HasExtraAtEnd();
    // Whether the media's sound has reached the output yet (see
    // MediaOutputBase::IsAudible).  True when there is no media output.
    bool IsAudible();
    int32_t GetMediaOffsetMS();
    // Once the media has ended: when the last of its sound is heard
    // (GetMonotonicTimeMS()), or 0 if not known (MediaOutputBase::SoundEndMS).
    uint64_t SoundEndMS() const { return m_soundEndMs; }

    int m_status;

    long long m_openTime;
    long long m_startTime;
    uint64_t m_soundEndMs = 0;
    // With a media offset the MultiSync start goes out from Process() once the
    // offset has passed.  Once: there used to be no flag, so it was resent on
    // every main-loop tick for the whole song and remotes restarted their media
    // on each one.
    bool m_syncStartSent = false;
    // Set while Resume() reopens the paused media through PreparePlay(): the
    // same file, not a new random pick, and no play-once check (the entry is
    // already playing -- that check made Resume() finish a play-once entry).
    bool m_resuming = false;
    static int m_openStartDelay;

private:
    int OpenMediaOutput(void);
    // keepHold: for PauseAndHold(), don't tell the remotes to stop
    int CloseMediaOutput(bool keepHold = false);

    unsigned int m_fileSeed;
    int GetFileList(void);
    std::string GetNextRandomFile(void);

    /// startMS > 0 resumes the companions at that offset instead of from zero.
    void StartExtraMedia(int startMS = 0);
    void StopExtraMedia(void);
    void HoldExtraMedia(void);

    std::vector<ExtraMedia> m_extraMedia;
    bool m_extraMediaStarted = false;

    std::string m_mediaFilename;
    std::string m_mediaPrefix;
    std::string m_videoOutput;
    int m_streamSlot;                // stream slot (1-5), default 1
    MediaOutputStatus* m_slotStatus; // per-slot status pointer
    MediaOutputBase* m_mediaOutput;
    std::mutex m_mediaOutputLock;
    // m_mediaOutput != nullptr, written under m_mediaOutputLock and read without it
    // by getters a MultiSync plugin hook re-enters from inside Process() (#3245).
    std::atomic<bool> m_hasMediaOutput{ false };

    std::atomic<uint64_t> m_duration;

    std::string m_fileMode;
    std::vector<std::string> m_files;
    // A random pick made by PrepareAhead(), which the next PreparePlay()
    // plays instead of drawing again.
    std::string m_preparedFile;

    std::atomic<int> m_pausedTime;
    std::atomic<bool> m_holding{ false }; // the remotes were told to hold
    MediaOutputStatus m_pausedStatus;
};
