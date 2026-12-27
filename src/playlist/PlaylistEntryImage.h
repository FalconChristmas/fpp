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

#include <atomic>
#include "fpp-json-fwd.h"
#include <condition_variable>
#include <list>
#include <mutex>
#include <memory>
#include <string>
#include <thread>

#include "overlays/PixelOverlayModel.h"
#include "PlaylistEntryBase.h"

namespace Magick
{
    class Image;
};

class PlaylistEntryImage : public PlaylistEntryBase {
public:
    PlaylistEntryImage(Playlist* playlist, PlaylistEntryBase* parent = NULL);
    virtual ~PlaylistEntryImage();

    virtual int Init(Json::Value& config) override;

    virtual int StartPlaying(void) override;
    virtual int Process(void) override;
    virtual int Stop(void) override;

    virtual void Dump(void) override;

    virtual Json::Value GetConfig(void) override;

    void PrepLoop(void);

private:
    void SetFileList(void);

    const std::string GetNextFile(void);
    void PrepImage(void);

    void Draw(void);

    std::string GetCacheFileName(std::string fileName);
    bool GetImageFromCache(std::string fileName, Magick::Image& image);
    void CacheImage(std::string fileName, Magick::Image& image);
    void CleanupCache(void);

    std::string m_imagePath;
    std::string m_imageFullPath;
    std::string m_curFileName;
    std::string m_nextFileName;

    std::string m_cacheDir;
    int m_cacheEntries; // # of items
    int m_cacheSize;    // MB used by cached files
    int m_freeSpace;    // MB free on filesystem

    std::vector<std::string> m_files;

    int m_width;
    int m_height;

    std::string m_modelName;
    // A reference, not a raw pointer: an output reload can remove the model
    // while this entry is drawing into it.
    std::shared_ptr<PixelOverlayModel> m_model;
    // Counted among the entries that keep the model on (see s_turnedOn).
    bool m_holdsModel = false;

    unsigned char* m_buffer;
    int m_bufferSize;

    unsigned int m_fileSeed;

    // Shared by the playlist thread (Process, Draw) and the prep thread.
    std::atomic<bool> m_runLoop{ false };
    std::atomic<bool> m_imagePrepped{ false };
    std::atomic<bool> m_imageDrawn{ false };
    // Set by PrepImage() when there is no file to show (missing or empty
    // imagePath).  The prep counts as done so the prep thread waits instead
    // of retrying in a tight loop, and Draw() finishes the entry without
    // drawing -- previously the entry never finished and stalled the playlist.
    std::atomic<bool> m_noImage{ false };

    std::thread* m_prepThread = nullptr;
    std::mutex m_bufferLock;

    std::condition_variable m_prepSignal;
};
