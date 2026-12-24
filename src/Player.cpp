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
#include "fpphttp.h" // drogon/HTTP helpers used here; no longer pulled transitively (see fpphttp_types.h)

#include <cstdlib>
#include <ctime>
#include <functional>
#include <string>
#include <vector>

#include "Events.h"
#include "common.h"
#include "log.h"
#include "commands/Commands.h"

#include "Player.h"

Player Player::INSTANCE;

Player::Player() :
    lastCheckTime(std::time(nullptr)),
    origStartTime(0),
    origStopTime(0),
    startTime(0),
    stopTime(0),
    stopMethod(0),
    priority(1000),
    allowScheduleOverride(true),
    forceStopped(false) {
}

Player::~Player() {
    if (playlist)
        delete playlist;
}

void Player::Init() {
    /*
   * Start Playlist Callback
   */
    std::function<void(const std::string&, const std::string&)>
        playlist_callback = [](const std::string& topic_in,
                               const std::string& payload) {
            std::string emptyStr;
            std::string topic = topic_in;
            topic.replace(0, 14, emptyStr); // Replace until /#

            int pos = topic.find("/");
            if (pos == std::string::npos) {
                LogWarn(VB_PLAYLIST, "Ignoring Invalid playlist topic: playlist/%s\n",
                        topic.c_str());
                return;
            }

            std::string newPlaylistName = topic.substr(0, pos);
            std::string topicEnd = topic.substr(pos);

            if (topicEnd == "/start") {
                pos = 0;
                if (!payload.empty()) {
                    pos = std::atoi(payload.c_str());
                }

                LogDebug(VB_CONTROL, "Starting Playlist '%s' with message '%s'\n",
                         newPlaylistName.c_str(), payload.c_str());
                Player::INSTANCE.StartPlaylist(newPlaylistName, -1, pos);
                LogDebug(VB_CONTROL, "Call to Player::INSTANCE.StartPlaylist complete\n");
            } else {
                playlist->MQTTHandler(topic, payload);
            };

            LogDebug(VB_CONTROL, "exit playlist_callback (MQTT)\n");
        };
    Events::AddCallback("/set/playlist/#", playlist_callback);

    playlist = new Playlist();
}

int Player::StartPlaylist(const std::string& name, const int repeat,
                          const int startPosition, const int endPosition, const int manualPriority,
                          const bool allowScheduleOverride) {
    if ((GetStatus() == FPP_STATUS_IDLE) ||
        (name != playlistName)) {
        playlistName = name;
        startTime = std::time(nullptr);
        stopTime = 0;
        origStopTime = 0;
        stopMethod = 0;
        priority = manualPriority;
        this->allowScheduleOverride = allowScheduleOverride;
    }

    forceStopped = false;
    forceStoppedPlaylist = "";

    LogDebug(VB_PLAYLIST, "Manually starting %srepeating playlist '%s'\n",
             (repeat == -1 ? playlist->GetRepeat() : repeat) ? "" : "non-",
             playlistName.c_str());

    return playlist->Play(playlistName.c_str(), startPosition, repeat, -1, endPosition);
}

int Player::StartScheduledPlaylist(const std::string& name, const int position,
                                   const int repeat, const int scheduleEntry, const int scheduledPriority,
                                   const time_t sTime, const time_t eTime, const int method) {
    playlistName = name;
    origStartTime = sTime;
    origStopTime = eTime;
    startTime = std::time(nullptr);
    stopTime = eTime;
    stopMethod = method;
    priority = scheduledPriority;
    forceStopped = false;
    forceStoppedPlaylist = "";

    LogDebug(VB_PLAYLIST, "Starting %srepeating playlist '%s' with scheduled '%s' in %d seconds\n",
             repeat ? "" : "non-",
             playlistName.c_str(),
             stopMethod == 0 ? "Graceful Stop" : stopMethod == 1 ? "Hard Stop"
                                             : stopMethod == 2   ? "Graceful Stop After Loop"
                                                                 : "",
             (int)(stopTime - std::time(nullptr)));

    return playlist->Play(playlistName.c_str(), position, repeat, scheduleEntry);
}

int Player::AdjustPlaylistStopTime(const int seconds) {
    if ((GetStatus() != FPP_STATUS_PLAYLIST_PLAYING) &&
        (GetStatus() != FPP_STATUS_STOPPING_GRACEFULLY) &&
        (GetStatus() != FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP)) {
        LogInfo(VB_SCHEDULE, "Tried to extend a running playlist, but there is no playlist running.\n");
        return 0;
    }

    if (!WasScheduled()) {
        LogInfo(VB_SCHEDULE, "Tried to extend running playlist, but it was manually started.\n");
        return 0;
    }

    // UI should catch this, but also check here
    if ((seconds > (12 * 60 * 60)) ||
        (seconds < (-3 * 60 * 60))) {
        return 0;
    }

    if (seconds >= 0) {
        LogDebug(VB_PLAYLIST, "Extending scheduled playlist '%s' by %d seconds\n",
                 playlistName.c_str(), seconds);
    } else {
        LogDebug(VB_PLAYLIST, "Shortening scheduled playlist '%s' by %d seconds\n",
                 playlistName.c_str(), seconds);
    }

    stopTime += seconds;

    char timeBuf[32];
    LogDebug(VB_PLAYLIST, "New end time is now: %s", ctime_r(&stopTime, timeBuf));

    return 1;
}

void Player::InsertPlaylistAsNext(const std::string& filename, const int startPosition, const int endPos) {
    playlist->InsertPlaylistAsNext(filename, startPosition, endPos);
}

void Player::InsertPlaylistImmediate(const std::string& filename, const int startPosition, const int endPos) {
    playlist->InsertPlaylistImmediate(filename, startPosition, endPos);
}

int Player::StopNow(int forceStop) {
    forceStopped = (bool)forceStop;
    if (forceStopped)
        forceStoppedPlaylist = playlistName;
    else
        forceStoppedPlaylist = "";
    return playlist->StopNow(forceStop);
}

int Player::StopGracefully(int forceStop, int afterCurrentLoop) {
    forceStopped = (bool)forceStop;
    if (forceStopped)
        forceStoppedPlaylist = playlistName;
    else
        forceStoppedPlaylist = "";

    return playlist->StopGracefully(forceStop, afterCurrentLoop);
}

int Player::Process() {
    std::time_t procTime = std::time(nullptr);

    // See if we need to stop a scheduled playlist
    PlaylistStatus plStatus = playlist->getPlaylistStatus();
    if (((plStatus == FPP_STATUS_PLAYLIST_PLAYING) || (plStatus == FPP_STATUS_PLAYLIST_PAUSED)) &&
        (stopTime) &&
        (lastCheckTime != procTime)) {
        lastCheckTime = procTime;

        if (stopTime > procTime) {
            bool logSwitch = false;
            int diff = stopTime - procTime;

            // Print the countdown more frequently as we get closer
            if (((diff > 300) && ((diff % 300) == 0)) ||
                ((diff > 60) && (diff <= 300) && ((diff % 60) == 0)) ||
                ((diff > 10) && (diff <= 60) && ((diff % 10) == 0)) ||
                ((diff <= 10))) {
                logSwitch = true;
            }

            if (logSwitch) {
                LogDebug(VB_PLAYLIST, "Playlist '%s' will switch to '%s' in %d second%s\n",
                         playlistName.c_str(),
                         stopMethod == 0 ? "Stopping Gracefully" : stopMethod == 1 ? "Hard Stop"
                                                               : stopMethod == 2   ? "Stopping Gracefully After Loop"
                                                                                   : "",
                         diff,
                         diff == 1 ? "" : "s");
            }
        }

        if (stopTime <= procTime) {
            // if user shortened the scheduled end time mark as force stopped
            int forceStop = (stopTime < origStopTime) ? 1 : 0;

            // A graceful stop would resume a paused playlist to finish the current
            // item, starting the show back up after it was supposed to be over
            int method = (plStatus == FPP_STATUS_PLAYLIST_PAUSED) ? 1 : stopMethod;

            switch (method) {
            case 0: // Gracefully
                StopGracefully(forceStop);
                break;
            case 2: // After Loop
                StopGracefully(forceStop, 1);
                break;
            case 1: // Hard Stop
            default:
                while (GetStatus() != FPP_STATUS_IDLE)
                    StopNow(forceStop);
                break;
            }
        }
    }

    return playlist->Process();
}

void Player::ProcessMedia() {
    playlist->ProcessMedia();
}

int Player::IsPlaying() {
    return playlist->IsPlaying();
}

std::string Player::GetPlaylistName() {
    return playlist->GetPlaylistName();
}

PlaylistStatus Player::GetStatus() {
    return playlist->getPlaylistStatus();
}

int Player::GetRepeat() {
    return playlist->GetRepeat();
}

int Player::GetStopMethod() {
    return stopMethod;
}

int Player::GetPosition() {
    return playlist->GetPosition();
}

Json::Value Player::GetInfo(void) {
    return playlist->GetInfo();
}

int Player::GetScheduleEntry() {
    return playlist->GetScheduleEntry();
}

uint64_t Player::GetFileTime() {
    return playlist->GetFileTime();
}

Json::Value Player::GetConfig() {
    return playlist->GetConfig();
}

Json::Value Player::GetMqttStatusJSON() {
    return playlist->GetMqttStatusJSON();
}

int Player::WasScheduled() {
    return playlist->WasScheduled();
}

int Player::FindPosForMS(uint64_t& ms, bool itemDefinedOnly) {
    return playlist->FindPosForMS(ms, itemDefinedOnly);
}

void Player::GetFilenamesForPos(int pos, std::string& seq, std::string& med) {
    playlist->GetFilenamesForPos(pos, seq, med);
}

int Player::Load(const std::string filename) {
    return playlist->Load(filename.c_str());
}

int Player::Start() {
    return playlist->Start();
}

void Player::RestartItem() {
    playlist->RestartItem();
}

void Player::NextItem() {
    playlist->NextItem();
}

void Player::PrevItem() {
    playlist->PrevItem();
}

void Player::Pause() {
    playlist->Pause();
}

void Player::PauseAndHold() {
    playlist->PauseAndHold();
}

void Player::Resume() {
    playlist->Resume();
}

int Player::Cleanup(void) {
    return playlist->Cleanup();
}

void Player::GetCurrentStatus(Json::Value& result) {
    playlist->GetCurrentStatus(result);
}

Json::Value Player::GetStatusJSON() {
    Json::Value result;
    Json::Value playlists(Json::arrayValue);
    Json::Value pl;

    pl = playlist->GetInfo();
    pl["details"] = playlist->GetConfig();
    pl["status"] = (int)playlist->getPlaylistStatus();
    pl["scheduled"] = playlist->WasScheduled() ? true : false;
    pl["position"] = playlist->GetPosition();
    pl["lastModified"] = (Json::UInt64)playlist->GetFileTime();

    // things we store locally that would need to be in an array if we can
    // play multiple playlists concurrently
    pl["origStartTime"] = (Json::UInt64)origStartTime;
    pl["origStopTime"] = (Json::UInt64)origStopTime;
    pl["startTime"] = (Json::UInt64)startTime;
    pl["stopTime"] = (Json::UInt64)stopTime;
    pl["stopMethod"] = stopMethod;
    pl["priority"] = priority;

    playlists.append(pl);

    result["playlists"] = playlists;

    return result;
}

// --------------------------------------------------------------------------
// OpenAPI docs for the /player/* endpoints handled below.
// --------------------------------------------------------------------------

/**
 * Get the player status. Equivalent to /api/player/status.
 *
 * @route GET /api/player
 * @response 200 Player status JSON.
 */

/**
 * Get the player status (playlist, sequence, timing, mode, etc.).
 *
 * @route GET /api/player/status
 * @response 200 Player status JSON.
 */

/**
 * Get information about the currently playing playlist.
 *
 * @route GET /api/player/current
 * @response 200 Object with a `playlist` member describing the current playlist.
 */
HttpResponsePtr Player::render_GET(const HttpRequestPtr& req) {
    auto pieces = getPathPieces(req->path());
    int plen = pieces.size();

    Json::Value result;

    if ((plen == 1) || ((plen == 2) && (pieces[1] == "status"))) {
        result = GetStatusJSON();
        return makeStringResponse(SaveJsonToString(result, "  "), 200, "application/json");
    } else if ((plen == 2) && (pieces[1] == "current")) {
        Json::Value result;
        Json::Value pl;
        pl = playlist->GetInfo();
        result["playlist"] = pl;
        return makeStringResponse(SaveJsonToString(result, "  "), 200, "application/json");
    }

    return makeStringResponse("Not Found", 404, "text/plain");
}

HttpResponsePtr Player::render_POST(const HttpRequestPtr& req) {
    auto pieces = getPathPieces(req->path());
    int plen = pieces.size();

    return makeStringResponse("Not Found", 404, "text/plain");
}

HttpResponsePtr Player::render_PUT(const HttpRequestPtr& req) {
    auto pieces = getPathPieces(req->path());
    int plen = pieces.size();

    return makeStringResponse("Not Found", 404, "text/plain");
}
