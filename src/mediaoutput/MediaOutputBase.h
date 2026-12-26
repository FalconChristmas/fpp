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

#include <string>
#include <vector>

#include <sys/select.h>
#include <pthread.h>
#include <unistd.h>

#include "MediaOutputStatus.h"

#define MEDIAOUTPUTPIPE_READ 0
#define MEDIAOUTPUTPIPE_WRITE 1

#define MEDIAOUTPUTSTATUS_IDLE 0
#define MEDIAOUTPUTSTATUS_PLAYING 1

#define MediaOutputSpeedDecrease -1
#define MediaOutputSpeedNormal 0
#define MediaOutputSpeedIncrease +1

class MediaOutputBase {
public:
    MediaOutputBase();
    virtual ~MediaOutputBase();

    virtual int Start(int msTime = 0);
    virtual int Stop(void);
    virtual int Process(void);
    virtual int AdjustSpeed(float masterPos);
    virtual void SetVolume(int volume);
    virtual int Close(void);

    virtual int IsPlaying(void);
    // Whether sound is actually coming out yet.  A sequence started with this
    // media holds until it is, instead of running ahead while the output
    // starts up.  Outputs that can't tell say yes.
    virtual bool IsAudible(void) { return true; }
    // Once the media has ended: when (GetMonotonicTimeMS()) the last of its
    // sound reaches the speaker, or 0 if not known.
    virtual uint64_t SoundEndMS(void) { return 0; }

    // Freeze at `seconds`, silent and with the picture still showing, until
    // ReleaseHold() plays on from there or the output is stopped.  False, with
    // nothing changed, if this output can't (or not at the moment).
    virtual bool HoldAt(float seconds) { return false; }
    virtual bool ReleaseHold(void) { return false; }
    virtual bool IsHeld(void) { return false; }
    // Whether there is a picture to keep showing
    virtual bool HasPicture(void) { return false; }

    float getMediaOffset() { return mediaOffset; };
    int getMediaOffsetMS() { return mediaOffsetMS; };

    std::string m_mediaFilename;
    MediaOutputStatus* m_mediaOutputStatus;

protected:
    void setMediaElapsed(float curtime, float remaining);

    float mediaOffset = 0.0;
    int mediaOffsetMS = 0;
};
