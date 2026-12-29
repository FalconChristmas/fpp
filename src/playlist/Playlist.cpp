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

#include <sys/wait.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <algorithm>
#include <cstring> // strnlen -- needed directly for NOPCH builds
#include <functional>
#include <time.h>

#include "../Events.h"
#include "../Sequence.h"
#include "../Warnings.h"
#include "../common.h"
#include "../log.h"
#include "../settings.h"

#include "../fseq/FSEQFile.h"

#include "../MultiSync.h"
#include "../Player.h"
#include "Playlist.h"
#include "Plugins.h"
#include "fpp.h"

#include "PlaylistEntryBoth.h"
#include "PlaylistEntryBranch.h"
#include "PlaylistEntryCommand.h"
#include "PlaylistEntryDynamic.h"
#include "PlaylistEntryImage.h"
#include "PlaylistEntryMedia.h"
#include "PlaylistEntryPause.h"
#include "PlaylistEntryPlaylist.h"
#include "PlaylistEntryRemap.h"
#include "PlaylistEntryScript.h"
#include "PlaylistEntrySequence.h"
#include "PlaylistEntryURL.h"
#include "../mediaoutput/StreamSlotManager.h"
#include "../util/RegExCache.h"

// Playlists the player is done with.  Retiring is still a two-step deferral:
// pushed here at the moment the instance stops being current, and only at the
// top of Process() — after the stack has unwound — handed back to the owner.
// What changed in stage 2 is the second step: the drain drops the player's
// owning reference instead of calling delete, so an instance a reader thread is
// still holding a snapshot of survives until that reader is done with it.
// Between push and drain the instance is fully alive, which is what SetIdle's
// "is this parent condemned" walk below relies on.
// Both lists are reached from command threads as well as the main loop --
// SetIdle/SwitchToInsertedPlaylist condemn instances from whatever thread runs
// the transition, and a Load() on a command thread parks replaced entries -- so
// every access holds PL_CLEANUPS_LOCK.  Deletes never run under it.
static std::mutex PL_CLEANUPS_LOCK;
static std::list<Playlist*> PL_CLEANUPS;
// Entries deleted while one of their own methods may still be on the
// call stack (e.g. a "Start Playlist" command entry that reloads this
// playlist from inside StartPlaying) are parked here and freed at the
// top of Process(), after the stack has unwound.  Mirrors PL_CLEANUPS.
static std::list<PlaylistEntryBase*> PL_ENTRY_CLEANUPS;

// See the façade's comment in Playlist.h.  Stateless, so no static
// initialization order concerns of its own; the snapshot it hands out comes
// from Player::INSTANCE.
PlaylistRef playlist;

PlaylistHandle PlaylistRef::operator->() const {
    return PlaylistHandle{ Player::INSTANCE.PlaylistSnapshot() };
}

PlaylistRef::operator bool() const {
    return Player::INSTANCE.PlaylistSnapshot() != nullptr;
}

// ──────────────────────────────────────────────────────────────────────────
// Crash snapshot
//
// What was playing, and where, at the moment fppd died.  The crash handler
// already records the sequence file and elapsed ms; the playlist half is the
// part that explains *why* a given entry was being started -- most usefully
// the three section sizes, since an empty section that a caller believed was
// non-empty is the shape of a whole class of bug here.
//
// Deliberately plain scalars in file statics, never the live Playlist: see
// PlaylistDumpCrashState in the header for why the handler cannot lock or
// walk containers.  Torn reads are accepted.
// ──────────────────────────────────────────────────────────────────────────
namespace {
// A playlist file's "random" field, as the UI and older files write it: a
// number, a bool, or a number in a string. Anything else is 0 (in order).
int PlaylistRandomSetting(const Json::Value& v) {
    if (v.isNumeric()) {
        return v.asInt();
    }
    if (v.isBool()) {
        return v.asBool() ? 1 : 0;
    }
    if (v.isString()) {
        return std::atoi(v.asString().c_str());
    }
    return 0;
}

struct CrashSnapshot {
    char playlistName[128];
    char section[24];
    int sectionPosition;
    int leadInSize;
    int mainSize;
    int leadOutSize;
    int status;
    bool everSet;
};
CrashSnapshot s_crashSnapshot{};

void copyFixed(char* dst, size_t dstSize, const std::string& src) {
    size_t n = src.size() < dstSize - 1 ? src.size() : dstSize - 1;
    memcpy(dst, src.data(), n);
    dst[n] = '\0';
}
} // namespace

void Playlist::UpdateCrashSnapshot(void) {
    CrashSnapshot& s = s_crashSnapshot;
    copyFixed(s.playlistName, sizeof(s.playlistName), m_name);
    copyFixed(s.section, sizeof(s.section), m_currentSectionStr);
    s.sectionPosition = m_sectionPosition;
    s.leadInSize = (int)m_leadIn.size();
    s.mainSize = (int)m_mainPlaylist.size();
    s.leadOutSize = (int)m_leadOut.size();
    s.status = (int)m_status;
    s.everSet = true;
}

void PlaylistDumpCrashState(int fd) {
    const CrashSnapshot& s = s_crashSnapshot;
    char buf[512];
    int n;
    if (!s.everSet) {
        n = snprintf(buf, sizeof(buf), "Playlist state: none (no playlist has run)\n");
    } else {
        n = snprintf(buf, sizeof(buf),
                     "Playlist state: name='%.127s' section=%.23s pos=%d status=%d "
                     "sizes(leadIn=%d main=%d leadOut=%d)\n",
                     s.playlistName, s.section, s.sectionPosition, s.status,
                     s.leadInSize, s.mainSize, s.leadOutSize);
    }
    if (n > 0) {
        (void)!write(fd, buf, (size_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
    }
}

// ──────────────────────────────────────────────────────────────────────────
// Deferred notifications and deferred re-entrant starts.
//
// TriggerPreset() and PluginManager::playlistCallback() run arbitrary code
// INLINE on the calling thread: preset commands can start/stop playlists,
// native plugins can call any FPP API, and script plugins fork and block in
// waitpid.  Historically these fired from inside Play()/Start()/StopNow()/
// SetIdle()/Process() while m_playlistMutex (recursive) was held and while
// this playlist's state was mid-transition.  The recursion "worked", but:
//   - PLAYLIST_STARTED presets that start another playlist re-entered
//     Play() on the same stack; chains (A starts B, B starts A) recursed
//     without bound until stack overflow.
//   - Presets/plugins observed and mutated half-updated playlist state
//     (the PL_CLEANUPS / PL_ENTRY_CLEANUPS / deferred-start machinery is
//     scar tissue from exactly this).
//   - The mutex stayed held across fork/waitpid script runs, stalling the
//     status API.
//
// The invariant now: a state transition COMPLETES before any preset or
// playlist callback runs.  Notification sites queue a snapshot-capturing
// closure via QueuePlaylistNotification(); every public transition method
// holds a PlaylistTransitionGuard, and when the OUTERMOST guard on this
// thread unwinds (mutex already released — the guard is declared before
// the lock), the queue is drained iteratively.  A Play() triggered by a
// drained notification runs inline at depth 1 and appends its own
// notifications to the same queue, so chains flatten into iteration
// instead of recursion; runaway chains hit MAX_NOTIFICATION_CASCADE and
// stop with a warning instead of a stack overflow.
//
// Re-entrant Play() (depth > 1, e.g. a "Start Playlist" COMMAND ENTRY
// executing inside its own StartPlaying() frame) is recorded in
// s_pendingStart* and replayed by the same drain.  This generalizes the
// old PlaylistEntryCommand/PlaylistEntryScript dynamic_cast special-case
// in Play() to every re-entrant caller.
// ──────────────────────────────────────────────────────────────────────────
static thread_local int tl_transitionDepth = 0;
static thread_local bool tl_drainingNotifications = false;
// Set while StopNowAllLevelsImpl() unwinds an inserted-playlist stack: each
// level's SetIdle() still hands the player back to its parent, but doesn't
// resume it, because the parent is stopped next.
static thread_local bool tl_stoppingAllLevels = false;
static thread_local std::vector<std::function<void()>> tl_pendingNotifications;
// One drain may legitimately fire a handful of chained events (playlist A's
// STOPPED preset starts B, etc.).  Each start/stop cycle queues ~4-5
// notifications, so 20 allows ~4 chained playlist switches — anything past
// that is a preset loop (PLAYLIST_STARTED → Start Playlist → ...).
static constexpr int MAX_NOTIFICATION_CASCADE = 20;

// Pending re-entrant start request.  File-scope (not per-Playlist members)
// because the active Playlist object can be swapped/queued for cleanup
// between the defer and the drain (inserted playlists, SetIdle-to-parent) —
// the request belongs to "the player", not to one instance.
static std::mutex s_pendingStartMutex;
static std::string s_pendingStartFilename;
static int s_pendingStartPosition = 0;
static int s_pendingStartRepeat = 0;
static int s_pendingStartScheduleEntry = 0;
static int s_pendingStartEndPosition = 0;

// Set while a PLAYLIST_STOPPED preset runs for an inserted playlist that has
// handed the player back to the playlist it interrupted.  That playlist has
// already stopped; the preset runs after the transition (above), by which
// time the parent has resumed, so a Stop in it would stop the parent -- a
// show went dark after every Remote Falcon request (#3114).  FPP 9 ran the
// preset while the inserted playlist was still current, where a Stop did
// nothing; Player's stops do nothing here for the same reason.
static thread_local int tl_handedBackStoppedPreset = 0;

bool InHandedBackStoppedPreset() {
    return tl_handedBackStoppedPreset > 0;
}

namespace {
struct HandedBackStoppedPresetScope {
    bool on;
    explicit HandedBackStoppedPresetScope(bool b) :
        on(b) {
        if (on)
            tl_handedBackStoppedPreset++;
    }
    ~HandedBackStoppedPresetScope() {
        if (on)
            tl_handedBackStoppedPreset--;
    }
};
}

static void QueuePlaylistNotification(std::function<void()>&& fn) {
    if (tl_transitionDepth == 0) {
        // Not inside a transition (shouldn't happen — all queue sites are in
        // guarded methods) — fire directly rather than parking it on this
        // thread's queue where it would only drain on some later transition.
        fn();
        return;
    }
    tl_pendingNotifications.push_back(std::move(fn));
}

namespace {
class PlaylistTransitionGuard {
public:
    PlaylistTransitionGuard() { tl_transitionDepth++; }
    ~PlaylistTransitionGuard() {
        if (--tl_transitionDepth > 0 || tl_drainingNotifications) {
            // Inner frame, or a frame created by the drain itself — the
            // outermost/draining frame owns the queue.
            return;
        }
        tl_drainingNotifications = true;
        int fired = 0;
        while (true) {
            if (!tl_pendingNotifications.empty()) {
                if (++fired > MAX_NOTIFICATION_CASCADE) {
                    LogErr(VB_PLAYLIST, "Playlist notification cascade exceeded %d events — presets/plugins are starting playlists in a loop (e.g. PLAYLIST_STARTED -> Start Playlist -> PLAYLIST_STARTED), or a playlist command entry keeps restarting its own playlist item. Dropping %d pending notifications.\n",
                           MAX_NOTIFICATION_CASCADE, (int)tl_pendingNotifications.size());
                    WarningHolder::AddWarningTimeout(300, 36, "Playlist loop detected: a playlist preset (e.g. PLAYLIST_STARTED) starts a playlist which re-triggers the preset, or a playlist command entry (Restart/Next/Prev Playlist Item) keeps landing on itself. Fix the preset or playlist.");
                    tl_pendingNotifications.clear();
                    std::lock_guard<std::mutex> l(s_pendingStartMutex);
                    s_pendingStartFilename.clear();
                    break;
                }
                std::function<void()> fn = std::move(tl_pendingNotifications.front());
                tl_pendingNotifications.erase(tl_pendingNotifications.begin());
                fn();
                continue;
            }
            // Replay a deferred re-entrant start, if one was recorded.
            std::string nm;
            int pos, rep, sched, endPos;
            {
                std::lock_guard<std::mutex> l(s_pendingStartMutex);
                if (s_pendingStartFilename.empty())
                    break;
                nm = s_pendingStartFilename;
                s_pendingStartFilename.clear();
                pos = s_pendingStartPosition;
                rep = s_pendingStartRepeat;
                sched = s_pendingStartScheduleEntry;
                endPos = s_pendingStartEndPosition;
            }
            std::shared_ptr<Playlist> cur = Player::INSTANCE.PlaylistSnapshot();
            if (cur) {
                // Runs at depth 0 → executes inline; its notifications land
                // back on this queue and the loop continues.
                cur->Play(nm, pos, rep, sched, endPos);
            }
        }
        tl_drainingNotifications = false;
    }
};
} // namespace
// The atomic members replaced plain ones in place; a plugin's inline getter
// built against the old header must still find the same bytes.
static_assert(sizeof(std::atomic<int>) == sizeof(int) && alignof(std::atomic<int>) == alignof(int));
static_assert(sizeof(std::atomic<time_t>) == sizeof(time_t) && alignof(std::atomic<time_t>) == alignof(time_t));

/*
 *
 */
Playlist::Playlist(std::shared_ptr<Playlist> parent) :
    m_parent(parent),
    m_repeat(0),
    m_loop(0),
    m_loopCount(0),
    m_random(0),
    m_blankAtEnd(1),
    m_startTime(0),
    m_subPlaylistDepth(0),
    m_scheduleEntry(-1),
    m_forceStop(0),
    m_stopAtPos(-1),
    m_loadStartPos(-1),
    m_loadEndPos(-1),
    m_fileTime(0),
    m_configTime(0),
    m_currentSection(nullptr),
    m_currentSectionStr("New"),
    m_sectionPosition(0),
    m_startPosition(0),
    m_globalPauseBetweenSequencesMS(0),
    m_isInGlobalPause(false),
    m_shouldStartGlobalPause(false),
    m_globalPauseStartTime(0),
    m_status(FPP_STATUS_IDLE) {
    if (!parent) {
        // The resident playlist announces the player's idle state at startup.
        // An inserted playlist must not: it is constructed mid-show, and this
        // published status=idle and repeat=0 over MQTT and sent plugins a
        // "stop" while the parent was still playing.
        SetIdle(false);
        SetRepeat(0);
    }

    // The legacy /playlist/*/set MQTT topics are registered once, in
    // Player::Init(), and dispatched to whichever playlist is current.  They
    // used to be registered here with [this]: every inserted playlist
    // overwrote the callback with a pointer to itself and never removed it,
    // so once that playlist finished and was freed, the next message on those
    // topics called into freed memory.
}

/*
 *
 */
Playlist::~Playlist() {
    Cleanup();
}

PlaylistStatus Playlist::getPlaylistStatus() {
    return m_status;
}

// Maps each status to the exact camelCase string the code has always used for
// the "status"/"currentState" fields and the "status" event, plus the "paused"
// value the paused state never had.  This is the ONLY place m_status becomes a
// string, which is what keeps the two from drifting.  (The space-separated
// human names "stopping gracefully" etc. are a separate representation built
// from the same enum in httpAPI.cpp's status_name / Variables.cpp; those are
// unaffected.)  FPP_STATUS_STOPPING_NOW never had a string mirror -- SetIdle()
// overwrites the status within the same lock hold in StopNowImpl(), so no
// reader observes it -- "stoppingNow" simply completes the mapping.
const char* Playlist::PlaylistStatusToString(PlaylistStatus status) {
    switch (status) {
    case FPP_STATUS_IDLE:
        return "idle";
    case FPP_STATUS_PLAYLIST_PLAYING:
        return "playing";
    case FPP_STATUS_STOPPING_GRACEFULLY:
        return "stoppingGracefully";
    case FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP:
        return "stoppingAfterLoop";
    case FPP_STATUS_STOPPING_NOW:
        return "stoppingNow";
    case FPP_STATUS_PLAYLIST_PAUSED:
        return "paused";
    }
    return "idle";
}

/*
 *
 */
int Playlist::LoadJSONIntoPlaylist(std::vector<PlaylistEntryBase*>& playlistPart, const Json::Value& entries, int startPos, int& maxEntries) {
    return LoadSection(playlistPart, entries, startPos, maxEntries, nullptr);
}

int Playlist::LoadSection(std::vector<PlaylistEntryBase*>& playlistPart, const Json::Value& entries, int startPos,
                          int& maxEntries, std::vector<int>* rowStart) {
    PlaylistEntryBase* plEntry = NULL;

    if (rowStart)
        rowStart->assign(entries.size(), -1);

    int c = startPos;
    for (; (c < entries.size()) && (maxEntries > 0); c++) {
        if (rowStart)
            (*rowStart)[c] = playlistPart.size();
        // Long-term handle sub-playlists on-demand instead of at load time
        if (entries[c]["type"].asString() == "playlist") {
            m_subPlaylistDepth++;
            if (m_subPlaylistDepth < 5) {
                std::string filename = FPP_DIR_PLAYLIST("/" + entries[c]["name"].asString() + ".json");

                Json::Value subPlaylist = LoadJSON(filename);
                int tmpMax = 999999;

                if (subPlaylist.isMember("leadIn"))
                    LoadJSONIntoPlaylist(playlistPart, subPlaylist["leadIn"], 0, tmpMax);

                if (subPlaylist.isMember("mainPlaylist"))
                    LoadJSONIntoPlaylist(playlistPart, subPlaylist["mainPlaylist"], 0, tmpMax);

                if (subPlaylist.isMember("leadOut"))
                    LoadJSONIntoPlaylist(playlistPart, subPlaylist["leadOut"], 0, tmpMax);
            } else {
                LogErr(VB_PLAYLIST, "Error, recursive playlist.  Sub-playlist depth exceeded 5 trying to include '%s'\n", entries[c]["name"].asString().c_str());
                WarningHolder::AddWarningTimeout(60, 24, "Recursive playlist: sub-playlist depth exceeded trying to include '" + entries[c]["name"].asString() + "'");
            }

            m_subPlaylistDepth--;
        } else {
            plEntry = LoadPlaylistEntry(entries[c]);
            if (plEntry) {
                playlistPart.push_back(plEntry);
            }
        }
        // An end position counts rows of the file: a sub-playlist row used not
        // to count at all, and an entry that failed to load let one more in.
        maxEntries--;
    }
    if (rowStart) {
        // Rows past an end position start where the section ends.
        for (; c < entries.size(); c++)
            (*rowStart)[c] = playlistPart.size();
    }

    return 1;
}

/*
 *
 */
int Playlist::Load(Json::Value& config) {
    LogDebug(VB_PLAYLIST, "Playlist::Load(JSON)\n");

    // Everything is parsed into locals and only committed once the whole
    // config has been read.  jsoncpp throws on a wrong-typed value ("repeat":
    // "1", a section that is an object, ...), and this runs from Process()
    // when a playing playlist's file is edited (ReloadIfNeeded) with nothing
    // above it to catch -- that terminated fppd mid-show.  Cleaning up first,
    // as this used to, also meant any failure left a half-loaded playlist in
    // place of the running one.
    std::string name;
    std::string desc;
    int repeat = 0;
    int loopCount = 0;
    int globalPauseMS = 0;
    int random = 0;
    Json::Value playlistInfo;
    std::vector<PlaylistEntryBase*> leadIn;
    std::vector<PlaylistEntryBase*> mainPlaylist;
    std::vector<PlaylistEntryBase*> leadOut;
    std::vector<int> leadInRows;
    std::vector<int> mainRows;
    std::vector<int> leadOutRows;
    bool randomSingle = false;

    try {
        if (config.isMember("name"))
            name = config["name"].asString();

        if (config.isMember("desc"))
            desc = config["desc"].asString();

        repeat = config["repeat"].asInt();
        loopCount = config["loopCount"].asInt();
        m_subPlaylistDepth = 0;

        // Load global pause between sequences configuration
        if (config.isMember("globalPauseBetweenSequencesMS"))
            globalPauseMS = config["globalPauseBetweenSequencesMS"].asInt();

        playlistInfo = config["playlistInfo"];

        int startPos = 0;
        int maxEntries = 999999;
        int origEntryCount = 0;

        if (m_loadEndPos >= 0) {
            maxEntries = m_loadEndPos + 1 - ((m_loadStartPos >= 0) ? m_loadStartPos : 0);
        }

        // Start -2 / end 0 asks for one random main-playlist item (Insert
        // Random Item From Playlist).  The lead-in and lead-out are not part of
        // the pick: the lead-in used to load first and take the single slot, so
        // a playlist with a lead-in always "randomly" played its first lead-in
        // item.
        randomSingle = (m_loadStartPos == -2) && (m_loadEndPos == 0);

        if (!randomSingle && config.isMember("leadIn") && config["leadIn"].size()) {
            LogDebug(VB_PLAYLIST, "Loading LeadIn:\n");
            const Json::Value leadInCfg = config["leadIn"];

            if (m_loadStartPos >= 0)
                startPos = m_loadStartPos;
            else
                startPos = 0;

            leadInRows.assign(leadInCfg.size(), -1);
            if (startPos < leadInCfg.size())
                LoadSection(leadIn, leadInCfg, startPos, maxEntries, &leadInRows);

            origEntryCount += leadInCfg.size();
        }

        if (config.isMember("mainPlaylist") && config["mainPlaylist"].size()) {
            LogDebug(VB_PLAYLIST, "Loading MainPlaylist:\n");
            const Json::Value playlist = config["mainPlaylist"];

            if ((m_loadStartPos >= 0) && (m_loadStartPos > origEntryCount)) {
                startPos = m_loadStartPos - origEntryCount;
            } else if (randomSingle) {
                // random single item
                int l = playlist.size();
                if (l > 1) {
                    startPos = FPPrand() % l;
                    maxEntries = 1;
                }
            } else {
                startPos = 0;
            }

            mainRows.assign(playlist.size(), -1);
            if (startPos < playlist.size()) {
                LoadSection(mainPlaylist, playlist, startPos, maxEntries, &mainRows);
            }

            origEntryCount += playlist.size();
        }

        if (!randomSingle && config.isMember("leadOut") && config["leadOut"].size()) {
            LogDebug(VB_PLAYLIST, "Loading LeadOut:\n");
            const Json::Value leadOutCfg = config["leadOut"];

            if ((m_loadStartPos >= 0) && (m_loadStartPos > origEntryCount))
                startPos = m_loadStartPos - origEntryCount;
            else
                startPos = 0;

            leadOutRows.assign(leadOutCfg.size(), -1);
            if (startPos < leadOutCfg.size())
                LoadSection(leadOut, leadOutCfg, startPos, maxEntries, &leadOutRows);
        }

        // Sections skipped above still count their rows.
        if (leadInRows.empty() && config.isMember("leadIn"))
            leadInRows.assign(config["leadIn"].size(), -1);
        if (leadOutRows.empty() && config.isMember("leadOut"))
            leadOutRows.assign(config["leadOut"].size(), -1);

        if (config.isMember("random")) {
            random = PlaylistRandomSetting(config["random"]);
        }
    } catch (const std::exception& ex) {
        std::string warn = "Playlist " + (name.empty() ? m_filename : name) + " is invalid: " + ex.what();
        LogErr(VB_PLAYLIST, "%s\n", warn.c_str());
        WarningHolder::AddWarningTimeout(60, 24, warn);
        // Entries built before the throw were never published; retire them
        // the same way Cleanup() does (destroyed on the main thread).
        std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
        for (auto* section : { &leadIn, &mainPlaylist, &leadOut }) {
            for (auto* e : *section) {
                PL_ENTRY_CLEANUPS.push_back(e);
            }
        }
        return 0;
    }

    Cleanup();

    {
        std::lock_guard<std::mutex> nl(m_nameLock);
        m_name = name;
    }
    m_desc = desc;
    m_repeat = repeat;
    m_loopCount = loopCount;
    m_globalPauseBetweenSequencesMS = globalPauseMS;
    m_playlistInfo = playlistInfo;
    m_random = random;
    m_leadIn.swap(leadIn);
    m_mainPlaylist.swap(mainPlaylist);
    m_leadOut.swap(leadOut);
    m_leadInRows.swap(leadInRows);
    m_mainRows.swap(mainRows);
    m_leadOutRows.swap(leadOutRows);

    // set the positions prior to any randomizations
    int curPos = 0;
    for (auto& a : m_leadIn) {
        a->SetPositionInPlaylist(curPos);
        ++curPos;
    }
    for (auto& a : m_mainPlaylist) {
        a->SetPositionInPlaylist(curPos);
        ++curPos;
    }
    for (auto& a : m_leadOut) {
        a->SetPositionInPlaylist(curPos);
        ++curPos;
    }

    // Given an end item, only the items up to it were loaded: stop at the last
    // entry.  Not at the item's own number, as a sub-playlist is one item but
    // several entries.  One random item is one entry, also of a sub-playlist.
    // An end item that loaded no entry (past the end, or an empty sub-playlist)
    // is never played: the range just ends, and a Branch before it is followed.
    if (randomSingle)
        m_stopAtPos = 0;
    else if ((m_loadEndPos >= 0) && (FileRowToPosition(m_loadEndPos) < curPos))
        m_stopAtPos = curPos - 1;
    else
        m_stopAtPos = -1;

    m_sectionPosition = 0;
    m_currentSection = nullptr;

    if (WillLog(LOG_DEBUG, VB_PLAYLIST))
        Dump();

    return 1;
}

/*
 *
 */
Json::Value Playlist::LoadJSON(const std::string& filename) {
    LogDebug(VB_PLAYLIST, "Playlist::LoadJSON(%s)\n", filename.c_str());

    Json::Value root;

    if (filename.empty()) {
        LogErr(VB_PLAYLIST, "Playlist::LoadJSON() called with empty filename\n");
        return root;
    }

    if (!LoadJsonFromFile(filename, root, JsonRoot::Object)) {
        std::string warn = "Could not load playlist ";
        warn += filename;
        WarningHolder::AddWarningTimeout(30, 24, warn);
        LogErr(VB_PLAYLIST, "Error loading %s\n", filename.c_str());
        // Signal load failure with a null root.  LoadJsonFromFile normalizes a
        // failure to an empty object, which is indistinguishable from a valid
        // but empty playlist -- returning null instead lets ReloadPlaylist tell
        // "file missing / half-written / unparseable" (null) apart from "a real
        // playlist that happens to be empty" (a parsed object), so a transient
        // read failure can't Cleanup() a playing show. Callers that treat this
        // as an empty playlist (isMember checks, Load()) behave as before: a
        // null Json::Value reports no members and loads nothing.
        return Json::Value();
    }

    if (m_filename == filename) {
        // stat() can fail (the file replaced between the read and here); its
        // st_mtime is then uninitialized, so leave m_fileTime as it was rather
        // than copying garbage into the reload check.
        struct stat attr;
        if (stat(filename.c_str(), &attr) == 0) {
            char timeBuf[32];
            LogDebug(VB_PLAYLIST, "Playlist Last Modified: %s\n", ctime_r(&attr.st_mtime, timeBuf));

            m_fileTime = attr.st_mtime;
        }
    }

    return root;
}

std::string sanitizeMediaName(std::string mediaName) {
    LogDebug(VB_PLAYLIST, "Searching for Media File (%s)\n", mediaName.c_str());
    // Same regex as PHP's sanitizeFilename
    RegExCache rec("([^\\w\\s\\d\\-_~,;\\[\\]\\(\\).])");
    // Check raw format for older Music uploads
    std::string tmpMedia = FPP_DIR_MUSIC("/" + mediaName);
    std::string tmpMedialClean = std::regex_replace(mediaName, *rec.regex, "");

    LogDebug(VB_PLAYLIST, "SanitizeMedia: Checking Raw Music (%s)\n", tmpMedia.c_str());
    if (FileExists(tmpMedia)) {
        return mediaName;
    }

    // Try Cleaned Music
    tmpMedia = FPP_DIR_MUSIC("/" + tmpMedialClean);
    LogDebug(VB_PLAYLIST, "SanitizeMedia: Checking Cleaned Music (%s)\n", tmpMedia.c_str());
    if (FileExists(tmpMedia)) {
        return tmpMedialClean;
    }

    // Try Older (orginal) Video upload
    tmpMedia = FPP_DIR_VIDEO("/" + mediaName);
    LogDebug(VB_PLAYLIST, "SanitizeMedia: Checking Raw Video (%s)\n", tmpMedia.c_str());
    if (FileExists(tmpMedia)) {
        return mediaName;
    }

    // Try cleaned video file
    tmpMedia = FPP_DIR_VIDEO("/" + tmpMedialClean);
    LogDebug(VB_PLAYLIST, "SanitizeMedia: Checking Clean Video (%s)\n", tmpMedia.c_str());
    if (FileExists(tmpMedia)) {
        return tmpMedialClean;
    }

    LogWarn(VB_PLAYLIST, "SanitizeMedia: Unable to find Media: (%s)\n", mediaName.c_str());
    tmpMedia = "";
    return tmpMedia;
}

/*
 * The one-entry playlist a bare sequence or media name plays (Start/Insert
 * Playlist accept those as well as saved playlists), into root, and the
 * file it plays into *path.  False for any other name: a saved playlist.
 * warn reports an fseq whose media can't be found; the prepare-ahead for an
 * insert passes false and leaves that to the load when the insert starts.
 */
static bool GeneratedPlaylistJSON(const std::string& tmpFilename, Json::Value& root, std::string* path, bool warn) {
    if (endsWith(tmpFilename, ".fseq")) {
        std::string seqFile = FPP_DIR_SEQUENCE("/" + tmpFilename);
        if (path)
            *path = seqFile;

        root["name"] = tmpFilename;
        root["repeat"] = 0;
        root["loopCount"] = 0;

        std::string mediaName;
        FSEQFile* src = FSEQFile::openFSEQFile(seqFile);
        if (src && !src->getVariableHeaders().empty()) {
            for (auto& head : src->getVariableHeaders()) {
                if ((head.code[0] == 'm') && (head.code[1] == 'f')) {
                    const auto& data = head.getData();
                    if (data.empty()) {
                        continue;
                    }
                    const char* d = (const char*)data.data();
                    size_t len = strnlen(d, data.size());
                    if (len == 0) {
                        continue;
                    }
                    std::string raw(d, len);
                    size_t pos = raw.find_last_of("/\\");
                    if (pos == std::string::npos) {
                        mediaName = raw;
                    } else {
                        mediaName = raw.substr(pos + 1);
                    }
                    std::string tmpMedia = sanitizeMediaName(mediaName);
                    if (tmpMedia == "" && warn) {
                        std::string w = "fseq \"" + tmpFilename + "\" lists a media file of \"" + mediaName + "\" but it can not be found";

                        WarningHolder::AddWarningTimeout(60, 24, w);
                        LogDebug(VB_PLAYLIST, "%s\n", w.c_str());
                    }
                    // Set the Media to the correct name
                    mediaName = tmpMedia;
                }
            }
        }

        if (src)
            delete src;

        Json::Value mp(Json::arrayValue);
        Json::Value pe;
        if (mediaName.empty()) {
            pe["type"] = "sequence";
            LogDebug(VB_PLAYLIST, "Generated an on-the-fly playlist for %s\n", tmpFilename.c_str());
        } else {
            pe["type"] = "both";
            pe["mediaName"] = mediaName;
            LogDebug(VB_PLAYLIST, "Generated an on-the-fly playlist for %s/%s\n", tmpFilename.c_str(), mediaName.c_str());
        }

        pe["enabled"] = 1;
        pe["playOnce"] = 0;
        pe["sequenceName"] = tmpFilename;
        pe["videoOut"] = "--Default--";

        mp.append(pe);
        root["mainPlaylist"] = mp;
        return true;
    }

    std::string ext = GetFileExtension(tmpFilename);
    if (IsExtensionAudio(ext) || IsExtensionVideo(ext)) {
        if (path)
            *path = IsExtensionAudio(ext) ? FPP_DIR_MUSIC("/" + tmpFilename) : FPP_DIR_VIDEO("/" + tmpFilename);

        root["name"] = tmpFilename;
        root["repeat"] = 0;
        root["loopCount"] = 0;

        Json::Value mp(Json::arrayValue);
        Json::Value pe;

        pe["type"] = "media";
        pe["mediaName"] = tmpFilename;

        LogDebug(VB_PLAYLIST, "Generated an on-the-fly playlist for %s\n", tmpFilename.c_str());

        pe["enabled"] = 1;
        pe["playOnce"] = 0;
        pe["videoOut"] = "--Default--";
        mp.append(pe);
        root["mainPlaylist"] = mp;
        return true;
    }
    return false;
}

/*
 *
 */
int Playlist::Load(const std::string& filename) {
    LogDebug(VB_PLAYLIST, "Playlist::Load(%s)\n", filename.c_str());

    if (filename.empty()) {
        LogErr(VB_PLAYLIST, "Playlist::Load() called with empty filename\n");
        return 0;
    }

    Events::Publish("playlist/name/status", filename);

    try {
        Json::Value root;
        std::string tmpFilename = filename;

        std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

        // Whether this load synthesizes a one-entry playlist from a bare
        // media file rather than loading a saved .json playlist.  Captured
        // here from how the name was loaded (a saved playlist could itself be
        // named "something.fseq", so the filename alone cannot decide below).
        bool generated = GeneratedPlaylistJSON(tmpFilename, root, &m_filename, true);
        if (!generated) {
            m_filename = FPP_DIR_PLAYLIST("/" + filename + ".json");
            root = LoadJSON(m_filename);
        }
        int rc = Load(root);
        // NB: Load(Json) runs Cleanup() first, which resets
        // m_generatedOnTheFly, so the flag captured from the branch above
        // has to be (re)asserted here, after the load.
        m_generatedOnTheFly = generated;
        return rc;
    } catch (std::exception& er) {
        std::string warn = "Playlist " + GetPlaylistName() + " is invalid: " + er.what();
        LogWarn(VB_PLAYLIST, "%s\n", warn.c_str());
        WarningHolder::AddWarningTimeout(60, 24, warn);
        return 0;
    }
}

/*
 *
 */
PlaylistEntryBase* Playlist::LoadPlaylistEntry(Json::Value entry) {
    PlaylistEntryBase* result = NULL;

    // jsoncpp throws on a wrong-typed value ("enabled":"1", an entry that is
    // not an object, ...).  Contain it here, the one place every entry is
    // built: nothing above this catches on the reload-from-Process() path, so
    // an escaped exception terminated fppd mid-show.
    try {
        std::string type = entry["type"].asString();
        if (type == "both")
            result = new PlaylistEntryBoth(this);
        else if (type == "branch")
            result = new PlaylistEntryBranch(this);
        else if (type == "dynamic")
            result = new PlaylistEntryDynamic(this);
        else if (type == "image")
            result = new PlaylistEntryImage(this);
        else if (type == "media")
            result = new PlaylistEntryMedia(this);
        else if (type == "pause")
            result = new PlaylistEntryPause(this);
        else if (type == "playlist")
            result = new PlaylistEntryPlaylist(this);
        else if (type == "remap")
            result = new PlaylistEntryRemap(this);
        else if (type == "script")
            result = new PlaylistEntryScript(this);
        else if (type == "sequence")
            result = new PlaylistEntrySequence(this);
        else if (type == "url")
            result = new PlaylistEntryURL(this);
        else if (type == "command")
            result = new PlaylistEntryCommand(this);
        else {
            LogErr(VB_PLAYLIST, "Unknown Playlist Entry Type: %s\n", type.c_str());
            WarningHolder::AddWarningTimeout(60, 24, "Unknown playlist entry type: " + type);
            return NULL;
        }

        if (result->Init(entry))
            return result;
    } catch (const std::exception& ex) {
        LogErr(VB_PLAYLIST, "Invalid playlist entry, skipping it: %s\n", ex.what());
        WarningHolder::AddWarningTimeout(60, 24, std::string("Invalid playlist entry skipped: ") + ex.what());
    }

    // Init failed or threw: the entry was never handed to a caller, so this is
    // its only owner and it must be destroyed here rather than leaked.
    delete result;
    return NULL;
}

/*
 *
 */
int Playlist::ReloadPlaylist(void) {
    LogDebug(VB_PLAYLIST, "Playlist::ReloadPlaylist()\n");

    if (m_filename == "") {
        LogErr(VB_PLAYLIST, "Playlist::ReloadPlaylist() called but m_filename is empty\n");
        return 0;
    }

    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    std::string currentSectionStr = m_currentSectionStr;
    int repeat = m_repeat;
    int loopCount = m_loopCount;
    long long startTime = m_startTime;

    Json::Value root = LoadJSON(m_filename);

    // Invariant: a reload must never replace a playing playlist with nothing.
    // LoadJSON returns a null root when the file is missing, half-written, or
    // unparseable (a non-atomic UI save leaves a brief window where a reload
    // was already triggered).  Load() would Cleanup() the running playlist and
    // then load an empty one, silently stopping the show.  Bail here instead so
    // ReloadIfNeeded takes its "continuing with existing copy" path and keeps
    // the current playlist.  A genuinely empty playlist still parses to an
    // object (not null), so a real reload -- even to an empty playlist -- works.
    if (root.isNull()) {
        LogErr(VB_PLAYLIST, "Playlist::ReloadPlaylist() got no usable playlist from %s; keeping the running playlist\n", m_filename.c_str());
        return 0;
    }

    if (!Load(root))
        return 0;

    if (m_random > 0) {
        RandomizeMainPlaylist();
    }

    m_repeat = repeat;
    m_loopCount = loopCount;
    m_startTime = startTime;
    m_sectionPosition = 0;
    m_currentSectionStr = "MainPlaylist";
    m_currentSection = &m_mainPlaylist;

    return 1;
}

/*
 *
 */
void Playlist::ReloadIfNeeded(void) {
    if (FileHasBeenModified()) {
        m_nextShuffle.clear();
        LogDebug(VB_PLAYLIST, "Playlist .json file has been modified, reloading playlist\n");

        if (!ReloadPlaylist())
            LogErr(VB_PLAYLIST, "Error reloading playlist, continuing with existing copy.");
    }
}

/*
 *
 */
void Playlist::SwitchToMainPlaylist(void) {
    LogDebug(VB_PLAYLIST, "Switching to MainPlaylist\n");

    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    UpdateCrashSnapshot();

    // A caller's "does this section have entries" test can be invalidated
    // before we get here: ReloadIfNeeded() runs Cleanup(), which pops every
    // entry into PL_ENTRY_CLEANUPS and then reloads from the file, so a
    // playlist edited mid-play can come back without this section.  The
    // vector is empty but keeps its capacity, so [0] hands back a stale
    // pointer to an entry that Process() is about to delete -- the vtable is
    // still mapped, the virtual call dispatches, and the fault lands inside
    // StartPlaying().  Check here, at the one place the section is indexed,
    // rather than at each call site.
    if (m_mainPlaylist.empty()) {
        LogDebug(VB_PLAYLIST, "MainPlaylist is empty, switching to idle.\n");
        SetIdle();
        return;
    }

    m_currentSectionStr = "MainPlaylist";
    m_currentSection = &m_mainPlaylist;
    m_sectionPosition = 0;
    if (m_loopHoldUntilMS && GetMonotonicTimeMS() < m_loopHoldUntilMS) {
        // Process() starts it when the hold runs out.
        return;
    }
    m_loopHoldUntilMS = 0;
    m_loopStartMS = GetMonotonicTimeMS();
    StartPlayingWithGlobalPause(m_mainPlaylist[0]);
}

/*
 *
 */
void Playlist::SwitchToLeadOut(void) {
    LogDebug(VB_PLAYLIST, "Switching to LeadOut\n");

    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    UpdateCrashSnapshot();

    // See SwitchToMainPlaylist() -- a reload between the caller's size check
    // and here can leave this section empty.
    if (m_leadOut.empty()) {
        LogDebug(VB_PLAYLIST, "LeadOut is empty, switching to idle.\n");
        SetIdle();
        return;
    }

    m_currentSectionStr = "LeadOut";
    m_currentSection = &m_leadOut;
    m_sectionPosition = 0;
    // A hold is for the next main pass only; one still set here would
    // restart this lead-out entry when it ran out.
    m_loopHoldUntilMS = 0;
    StartPlayingWithGlobalPause(m_leadOut[0]);
}

/*
 *
 */
int Playlist::Start(void) {
    return StartInternal(false);
}

// keepStatus: Next/Prev while stopping (lead-in or lead-out). The playlist is still
// stopping, so it stays in that status, keeps m_forceStop, and plugins are
// told an item is "playing", not that the playlist started. m_startTime and
// m_loop are still reset, as for any Next/Prev.
int Playlist::StartInternal(bool keepStatus) {
    // Name it here rather than leaving that to the per-entry Init() lines
    // below: this is the line the crash-time log ring is read from first, and
    // "which playlist" is the question it is read to answer.
    LogDebug(VB_PLAYLIST, "Playlist::Start(%s)\n", GetPlaylistName().c_str());

    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    if ((!m_leadIn.size()) &&
        (!m_mainPlaylist.size()) &&
        (!m_leadOut.size())) {
        std::string warn = "Playlist " + GetPlaylistName() + " is empty. Nothing to play.";
        WarningHolder::AddWarningTimeout(30, 24, warn);

        SetIdle();
        return 0;
    }

    // Capture the pre-start status before we flip to PLAYING (keepStatus
    // doesn't): the callback below distinguishes a fresh start from a restart
    // of an already-playing playlist.
    PlaylistStatus origStatus = m_status;
    if (!keepStatus) {
        m_status = FPP_STATUS_PLAYLIST_PLAYING;
    }

    m_startTime = GetTime();
    m_loop = 0;
    if (!keepStatus) {
        m_forceStop = 0;
    }
    // Also cleared by Cleanup(); repeated for the restart-in-place path,
    // which starts again without cleaning up.
    m_isInGlobalPause = false;
    m_shouldStartGlobalPause = false;
    m_loopHoldUntilMS = 0;

    LogDebug(VB_PLAYLIST, "============================================================================\n");

    if (m_startPosition > 0) {
        if (m_startPosition >= (m_leadIn.size() + m_mainPlaylist.size() + m_leadOut.size()))
            m_startPosition = 0;

        if (m_startPosition >= (m_leadIn.size() + m_mainPlaylist.size())) {
            m_sectionPosition = m_startPosition - (m_leadIn.size() + m_mainPlaylist.size());
            m_currentSectionStr = "LeadOut";
            m_currentSection = &m_leadOut;
        } else if (m_startPosition >= m_leadIn.size()) {
            m_sectionPosition = m_startPosition - m_leadIn.size();
            m_currentSectionStr = "MainPlaylist";
            m_currentSection = &m_mainPlaylist;
        } else {
            m_sectionPosition = m_startPosition;
            m_currentSectionStr = "LeadIn";
            m_currentSection = &m_leadIn;
        }
    } else {
        if (m_leadIn.size()) {
            m_currentSectionStr = "LeadIn";
            m_currentSection = &m_leadIn;
        } else if (m_mainPlaylist.size()) {
            m_currentSectionStr = "MainPlaylist";
            m_currentSection = &m_mainPlaylist;
        } else { // must be only lead Out
            m_currentSectionStr = "LeadOut";
            m_currentSection = &m_leadOut;
        }

        m_sectionPosition = 0;
    }

    {
        // Deferred — plugin callbacks run arbitrary code inline; snapshot the
        // state now, deliver after the transition completes (see
        // PlaylistTransitionGuard).
        Json::Value info = GetInfo();
        std::string action = (keepStatus || origStatus == FPP_STATUS_PLAYLIST_PLAYING) ? "playing" : "start";
        std::string sec = m_currentSectionStr;
        int pos = m_sectionPosition;
        QueuePlaylistNotification([info, action, sec, pos]() {
            PluginManager::INSTANCE.playlistCallback(info, action, sec, pos);
            if (action == "start") {
                // "playing" is sent as each subsequent item begins, so without
                // this the first item is the only one never announced that way
                // - and a plugin listening for "playing" waits until item two,
                // or forever on a single-item playlist. The two are not
                // alternatives: "start" means the playlist began, "playing"
                // means an item is playing, and at item zero both are true.
                PluginManager::INSTANCE.playlistCallback(info, "playing", sec, pos);
            }
        });
    }
    Events::Publish("status", PlaylistStatusToString(m_status));
    Events::Publish("playlist/section/status", m_currentSectionStr);
    Events::Publish("playlist/sectionPosition/status", m_sectionPosition);

    m_currentSection->at(m_sectionPosition)->StartPlayingOrFinish();

    LogDebug(VB_PLAYLIST, "Exiting Playlist::Start()\n");
    return 1;
}

/*
 *
 */
int Playlist::StopNow(int forceStop) {
    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->StopNow(forceStop);
    }
    if (m_status == FPP_STATUS_IDLE) {
        return 1;
    }

    if (tl_transitionDepth > 1) {
        // Re-entrant stop — e.g. a "Stop Now" (or "Start Playlist At Item",
        // which pre-stops) command executing from inside a playlist entry's
        // own StartPlaying frame.  Running inline would tear the playlist
        // stack out from under the frames above us: with inserted (nested)
        // playlists, SetIdle() switches the player's current playlist to the
        // parent and condemns levels to PL_CLEANUPS while
        // SwitchToInsertedPlaylist/Start frames still reference them.  Queue
        // it; the outermost transition drains it (before any deferred start —
        // queue order is preserved), targeting whatever playlist is current at
        // that point.
        LogDebug(VB_PLAYLIST, "Playlist::StopNow(%d) re-entrant (depth %d) — deferring until current transition completes\n",
                 forceStop, tl_transitionDepth);
        QueuePlaylistNotification([forceStop]() {
            std::shared_ptr<Playlist> cur = Player::INSTANCE.PlaylistSnapshot();
            if (cur) {
                cur->StopNowImpl(forceStop);
            }
        });
        return 1;
    }
    return StopNowImpl(forceStop);
}

// The body of StopNow().  Called from StopNow() (non-re-entrant), from the
// deferred-stop drain closure, and directly by internal orchestration
// (PlayImpl's stop-before-load, Process()'s invalid-section bail-out) that
// must stop inline as part of its own transition.
int Playlist::StopNowImpl(int forceStop) {
    LogDebug(VB_PLAYLIST, "Playlist::StopNow(%d)\n", forceStop);

    if (m_status == FPP_STATUS_IDLE) {
        return 1;
    }

    PlaylistTransitionGuard guard;

    // Stop background stream slots (2-5).  Slot 1 is stopped by the current
    // entry's Stop() below, which sends the MultiSync media stop packet
    // BEFORE the (slow) pipeline teardown — stopping slot 1 here first would
    // delay that packet by ~0.5s and make remotes stop late (issue #2676).
    StreamSlotManager::Instance().StopBackgroundSlots();

    std::map<std::string, std::string> keywords;
    keywords["PLAYLIST_NAME"] = GetPlaylistName();
    if (CommandManager::INSTANCE.HasPreset("PLAYLIST_STOPPING_NOW")) {
        // Deferred — preset commands run inline and can re-enter the
        // playlist; fired after this stop completes (PlaylistTransitionGuard).
        QueuePlaylistNotification([keywords]() mutable {
            CommandManager::INSTANCE.TriggerPreset("PLAYLIST_STOPPING_NOW", keywords);
        });
    }

    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    m_status = FPP_STATUS_STOPPING_NOW;

    PlaylistEntryBase* entry = CurrentEntry();
    if (entry && entry->IsPlaying())
        entry->Stop();

    m_forceStop = forceStop;
    SetIdle();

    return 1;
}

void Playlist::StopNowAllLevels(int forceStop) {
    PlaylistTransitionGuard guard;
    if (tl_transitionDepth > 1) {
        // Re-entrant, as in StopNow(): the outermost transition drains it.
        QueuePlaylistNotification([forceStop]() {
            StopNowAllLevelsImpl(forceStop);
        });
        return;
    }
    StopNowAllLevelsImpl(forceStop);
}

// Stopping the levels one StopNow() at a time handed back to each parent
// between them: SetIdle() resumed the parent's paused entry and published
// it as playing, and only the next StopNow() stopped it, so a hard stop of
// an inserted playlist briefly restarted the playlist it was inserted
// into.  Here the levels stop inside one transition, no parent is resumed,
// and the presets and callbacks of every level run once the stack is idle.
void Playlist::StopNowAllLevelsImpl(int forceStop) {
    PlaylistTransitionGuard guard;
    bool wasStopping = tl_stoppingAllLevels;
    tl_stoppingAllLevels = true;
    // Every level is locked before the first is stopped, so the stack counted
    // here is the one that is stopped.  Read without the locks, a playlist
    // being inserted at that moment was missed: only the one it interrupted
    // was stopped, and the insert played on.  One ending read as idle, and
    // the playlist it handed back to played on.  Child before parent, the
    // order SetIdle() takes them in.
    std::vector<std::shared_ptr<Playlist>> levels;
    std::vector<std::unique_lock<std::recursive_mutex>> locks; // after levels: let go first
    while (levels.empty()) {
        std::shared_ptr<Playlist> top = Player::INSTANCE.PlaylistSnapshot();
        if (!top) {
            break;
        }
        std::unique_lock<std::recursive_mutex> lck(top->m_playlistMutex);
        if (!top->CurrentIfNotThis()) {
            levels.push_back(std::move(top));
            locks.push_back(std::move(lck));
        }
    }
    while (!levels.empty()) {
        std::shared_ptr<Playlist> par = levels.back()->m_parent.load();
        if (!par) {
            break;
        }
        locks.emplace_back(par->m_playlistMutex);
        levels.push_back(std::move(par));
    }
    for (size_t i = 0; i < levels.size(); i++) {
        std::shared_ptr<Playlist> cur = Player::INSTANCE.PlaylistSnapshot();
        if (cur->getPlaylistStatus() == FPP_STATUS_IDLE) {
            break;
        }
        cur->StopNowImpl(forceStop);
    }
    tl_stoppingAllLevels = wasStopping;
}

/*
 *
 */
int Playlist::StopGracefully(int forceStop, int afterCurrentLoop) {
    LogDebug(VB_PLAYLIST, "Playlist::StopGracefully(%d, %d)\n", forceStop, afterCurrentLoop);

    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->StopGracefully(forceStop, afterCurrentLoop);
    }
    // Nothing to stop.  Going on would set a stopping status on an idle
    // playlist, which nothing then clears: fppd reported "stopping
    // gracefully" with nothing playing.
    if (m_status == FPP_STATUS_IDLE) {
        return 1;
    }
    return StopGracefullyImpl(forceStop, afterCurrentLoop);
}

// The body of StopGracefully(), minus the is-this-current check: it walks up
// the m_parent chain, and the parents of an inserted playlist are never the
// current one.
int Playlist::StopGracefullyImpl(int forceStop, int afterCurrentLoop) {
    PlaylistTransitionGuard guard;
    if (m_status == FPP_STATUS_PLAYLIST_PAUSED && this == Player::INSTANCE.PlaylistSnapshot().get()) {
        Resume();
    }
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    std::map<std::string, std::string> keywords;
    keywords["PLAYLIST_NAME"] = m_name;

    if (afterCurrentLoop) {
        if (CommandManager::INSTANCE.HasPreset("PLAYLIST_STOPPING_AFTER_LOOP")) {
            QueuePlaylistNotification([keywords]() mutable {
                CommandManager::INSTANCE.TriggerPreset("PLAYLIST_STOPPING_AFTER_LOOP", keywords);
            });
        }
        m_status = FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP;
    } else {
        if (CommandManager::INSTANCE.HasPreset("PLAYLIST_STOPPING_GRACEFULLY")) {
            QueuePlaylistNotification([keywords]() mutable {
                CommandManager::INSTANCE.TriggerPreset("PLAYLIST_STOPPING_GRACEFULLY", keywords);
            });
        }
        m_status = FPP_STATUS_STOPPING_GRACEFULLY;
    }
    m_forceStop = forceStop;
    m_requestedItem = -1;
    if (std::shared_ptr<Playlist> par = m_parent.load()) {
        par->StopGracefullyImpl(forceStop, afterCurrentLoop);
    }

    return 1;
}

void Playlist::Pause() {
    LogDebug(VB_PLAYLIST, "Playlist::Pause called on %s\n", GetPlaylistName().c_str());
    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->Pause();
    }
    if (IsPlaying()) {
        PlaylistEntryBase* entry = CurrentEntry();
        if (entry && entry->IsPlaying()) {
            // Once only: the entry works out where it is from a clock, or an
            // output, that is no longer its own while it is paused.
            if (!entry->IsPaused()) {
                entry->Pause();
            }
            if (entry->IsPaused() && m_status != FPP_STATUS_PLAYLIST_PAUSED) {
                m_statusBeforePause = m_status;
                m_status = FPP_STATUS_PLAYLIST_PAUSED;
            }
        }
    }
}
void Playlist::Resume() {
    LogDebug(VB_PLAYLIST, "Playlist::Resume called on %s\n", GetPlaylistName().c_str());
    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->Resume();
    }
    if (IsPlaying()) {
        // Two ways to be paused: the playlist status, or -- for a parent that
        // was told to stop gracefully while paused under an "insert
        // immediate" child -- a STOPPING_* status over an entry that is still
        // paused.  The second used to be unresumable: the parent sat on its
        // paused entry forever, never finishing the stop.
        PlaylistEntryBase* entry = CurrentEntry();
        bool statusPaused = (m_status == FPP_STATUS_PLAYLIST_PAUSED);
        // Whatever still waits to be inserted now waits for this entry to end.
        m_insertedPlaylistImmediate = false;
        if (statusPaused || (entry && entry->IsPaused())) {
            if (entry) {
                entry->Resume();
            }
            if (statusPaused) {
                // Back to what Pause() interrupted, which may be a stop.
                m_status = m_statusBeforePause;
            }

            // Notify of current playlists because was likely changed when Paused.
            Events::Publish("playlist/name/status", m_name);
            Events::Publish("status", PlaylistStatusToString(m_status));
            Events::Publish("playlist/section/status", m_currentSectionStr);
            Events::Publish("playlist/sectionPosition/status", m_sectionPosition);
            {
                Json::Value info = GetInfo();
                std::string sec = m_currentSectionStr;
                int pos = m_sectionPosition;
                QueuePlaylistNotification([info, sec, pos]() {
                    PluginManager::INSTANCE.playlistCallback(info, "playing", sec, pos);
                });
            }
        }
    }
}

/*
 *
 */
int Playlist::IsPlaying(void) {
    if ((m_status == FPP_STATUS_PLAYLIST_PLAYING) ||
        (m_status == FPP_STATUS_STOPPING_GRACEFULLY) ||
        (m_status == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP) ||
        (m_status == FPP_STATUS_PLAYLIST_PAUSED)) // paused is technically still "running"
        return 1;

    return 0;
}

/*
 *
 */
int Playlist::FileHasBeenModified(void) {
    if ((endsWith(m_filename, ".fseq")) ||
        (IsExtensionAudio(GetFileExtension(m_filename))) ||
        (IsExtensionVideo(GetFileExtension(m_filename)))) {
        return 0;
    }

    struct stat attr;
    if (stat(m_filename.c_str(), &attr) != 0) {
        // The file is momentarily unstat-able -- a non-atomic UI save (write a
        // temp then rename, or a slow write) makes it briefly absent.  attr is
        // uninitialized on failure, so comparing attr.st_mtime would read stack
        // garbage and fabricate a spurious "modified", triggering a reload that
        // wipes the running playlist.  A file we can't stat right now is not a
        // reason to reload: report unmodified and let the next tick retry.
        return 0;
    }

    char timeBuf[32];
    LogDebug(VB_PLAYLIST, "Playlist Last Modified: %s\n", ctime_r(&attr.st_mtime, timeBuf));

    if (attr.st_mtime > m_fileTime)
        return 1;

    return 0;
}

// Process() used to re-enter itself on this thread: after switching to an
// inserted playlist it tail-called `return pl->Process()` while the outer frame
// still held its own m_playlistMutex -- and that outer instance may already be
// on PL_CLEANUPS.  It no longer does (see the switch sites), but draining only
// in the outermost frame is what makes the PL_CLEANUPS/PL_ENTRY_CLEANUPS
// promise ("freed after the stack has unwound") true, so the depth guard stays
// for any path that still nests.
static thread_local int tl_processDepth = 0;
namespace {
class ProcessDepthGuard {
public:
    ProcessDepthGuard() { tl_processDepth++; }
    ~ProcessDepthGuard() { tl_processDepth--; }
};
} // namespace

// Release playlists condemned to PL_CLEANUPS, run the destructors the
// shared_ptr deleter deferred, then free retired entries.  Main thread only,
// and never with a Process() frame on the stack.  Process() does this at its
// outermost depth; the main loop also calls it while the player is idle,
// because Process() only runs while something plays -- a stop used to leave
// the stopped playlist's entries (an image entry's prep thread, a media
// entry's state) alive until the next show started.
void Playlist::ReleaseRetired(void) {
    {
        // Held across the whole condemned pass (not swap-and-release) so
        // SetIdle's condemned-parent walk on another thread sees either the
        // full pre-drain list or the post-release state, never a moment
        // where a condemned instance has left the list but still looks
        // current-able.  ReleasePlaylist only nests the owner's registry
        // lock inside; nothing takes these two in the other order.
        std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
        if (!PL_CLEANUPS.empty()) {
            PL_CLEANUPS.sort();
            PL_CLEANUPS.unique();
            while (!PL_CLEANUPS.empty()) {
                Playlist* p = PL_CLEANUPS.front();
                // Drops the player's owning reference rather than deleting.
                // If a reader thread still holds a snapshot of p, the
                // instance stays alive until that snapshot releases; its
                // destructor then runs on this thread in a later
                // DrainRetiredPlaylists().
                Player::INSTANCE.ReleasePlaylist(p);
                PL_CLEANUPS.pop_front();
            }
        }
    }
    // Runs the destructors the shared_ptr deleter deferred — here, between
    // the two lists, because ~Playlist parks its entries on
    // PL_ENTRY_CLEANUPS and those must be freed in the same tick, exactly
    // as when the drain above did the delete itself.  Not under the lock:
    // those destructors push onto PL_ENTRY_CLEANUPS themselves.
    Player::INSTANCE.DrainRetiredPlaylists();
    // Entry destructors can park further entries (nested sub-entries), so
    // swap-and-delete until a pass drains nothing.
    while (true) {
        std::list<PlaylistEntryBase*> entries;
        {
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            entries.swap(PL_ENTRY_CLEANUPS);
        }
        if (entries.empty())
            break;
        for (auto* e : entries) {
            delete e;
        }
    }
}

static void StopOrSkipEntry(PlaylistEntryBase* entry); // with NextItem() below

/*
 *
 */
int Playlist::Process(void) {
    static time_t lastCheckTime = time(nullptr);
    time_t procTime = time(nullptr);

    PlaylistTransitionGuard guard;
    ProcessDepthGuard depthGuard;

    // Process any background stream slots (2-5) — fire-and-forget media on secondary streams
    StreamSlotManager::Instance().ProcessBackgroundSlots();

    // Pull sync-enabled slots toward the primary media's position so extra
    // streams (a second language on another audio output, a second display)
    // stay locked to the show rather than free-running.  Hooked here rather
    // than in ProcessMedia(), which the main loop only calls in REMOTE_MODE.
    float mediaSecs;
    {
        // A resume on a command thread rewrites these (PlaylistEntryMedia).
        std::lock_guard<std::mutex> fieldsLock(MediaOutputStatus::FieldsLock());
        mediaSecs = mediaOutputStatus.mediaSeconds;
    }
    if (mediaOutputStatus.status == MEDIAOUTPUTSTATUS_PLAYING && mediaSecs > 0.0f) {
        StreamSlotManager::Instance().SyncSlotsToMaster(mediaSecs);
    }

    // LogExcess(VB_PLAYLIST, "Playlist::Process: %s, section %s, position: %d\n", m_name.c_str(), m_currentSectionStr.c_str(), m_sectionPosition);

    if (tl_processDepth == 1) {
        ReleaseRetired();
    }
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (m_currentSectionStr == "New") {
        return 0;
    }

    UpdateCrashSnapshot();

    if (m_currentSection == nullptr || m_sectionPosition >= m_currentSection->size()) {
        LogErr(VB_PLAYLIST, "Section position %d is outside of section %s\n",
               m_sectionPosition, m_currentSectionStr.c_str());
        StopNowImpl();
        return 0;
    }

    // Stop Gracefully lets the item that is playing finish.  In the global pause,
    // and while an instant-only playlist holds its next pass, none is: the current
    // one hasn't started, so skip it, and the graceful stop below goes to the
    // LeadOut or, without one, ends the playlist.  Not in the LeadOut itself: a
    // graceful stop plays all of that.
    if ((m_isInGlobalPause || m_loopHoldUntilMS) && (m_status == FPP_STATUS_STOPPING_GRACEFULLY) &&
        (m_currentSectionStr != "LeadOut")) {
        m_shouldStartGlobalPause = false;
        m_isInGlobalPause = false;
        m_loopHoldUntilMS = 0;
        StopOrSkipEntry(m_currentSection->at(m_sectionPosition));
    }

    // An item asked for with SetNextItem() while none was playing, in the hold or
    // the global pause below, plays instead of the one that waits there.  That
    // one is only ended, and the item asked for follows without another pause.
    bool skippedWaiting = false;

    // Holding off the next pass of an instant-only repeating playlist.
    if (m_loopHoldUntilMS) {
        if (GetMonotonicTimeMS() < m_loopHoldUntilMS) {
            return 1;
        }
        m_loopHoldUntilMS = 0;
        m_loopStartMS = GetMonotonicTimeMS();
        if (m_requestedItem != -1) {
            skippedWaiting = true;
            StopOrSkipEntry(CurrentEntry());
        } else if (m_currentSection && m_sectionPosition < m_currentSection->size()) {
            StartPlayingWithGlobalPause(m_currentSection->at(m_sectionPosition));
        }
        if (!skippedWaiting) {
            return 1;
        }
    }

    // Handle global pause between sequences
    if (m_isInGlobalPause) {
        long long currentTime = GetMonotonicTimeMS();
        if ((currentTime - m_globalPauseStartTime) >= m_globalPauseBetweenSequencesMS) {
            LogDebug(VB_PLAYLIST, "Global pause between sequences completed, starting next item\n");
            m_isInGlobalPause = false;
            // Start the current item (which was delayed by the pause)
            if (m_requestedItem != -1) {
                skippedWaiting = true;
                StopOrSkipEntry(CurrentEntry());
            } else if (m_currentSection && m_sectionPosition < m_currentSection->size()) {
                m_currentSection->at(m_sectionPosition)->StartPlayingOrFinish();
            }
        } else {
            // Still in pause period, don't process anything
            return 1;
        }
    }

    if (!m_currentSection->at(m_sectionPosition)->IsPaused() && m_currentSection->at(m_sectionPosition)->IsPlaying()) {
        m_currentSection->at(m_sectionPosition)->Process();
        PrepareNextIfDue();
    }

    Playlist* pl = nullptr;
    if (m_currentSection->at(m_sectionPosition)->IsPaused() && !m_immediatePlaylist.empty() && m_insertedPlaylistImmediate) {
        if ((pl = SwitchToInsertedPlaylist()) == nullptr) {
            // The insert was refused (nesting limit) or failed to start.  A
            // failed start already resumed us from the child's SetIdle; a
            // refusal didn't, and we'd sit paused under nothing.  Resume() is a
            // no-op if we're not paused.
            if (Player::INSTANCE.PlaylistSnapshot().get() == this) {
                Resume();
            }
            return 1;
        }
        // SwitchToInsertedPlaylist() already started pl (via PlayImpl) and made
        // it current; the next tick processes it.  Never process the child from
        // here: this frame holds our lock, and a thread stopping the child
        // takes the child's lock and then ours (StopGracefully forwards to
        // m_parent, SetIdle resumes it) -- taking pl's lock here deadlocked
        // against that.  Processing it inline also recursed once per level of
        // a playlist that inserts itself.
        return 1;
    }

    if (m_currentSection->at(m_sectionPosition)->IsFinished()) {
        LogDebug(VB_PLAYLIST, "Playlist entry finished\n");
        if (WillLog(LOG_DEBUG, VB_PLAYLIST))
            m_currentSection->at(m_sectionPosition)->Dump();

        LogDebug(VB_PLAYLIST, "============================================================================\n");

        // Check if we should start a global pause before the next item
        if (m_globalPauseBetweenSequencesMS > 0 && !skippedWaiting) {
            bool isStoppingGracefully = (m_status == FPP_STATUS_STOPPING_GRACEFULLY || 
                                       m_status == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP);
            
            if (!isStoppingGracefully) {
                LogDebug(VB_PLAYLIST, "Marking for global pause between sequences for %d ms\n", m_globalPauseBetweenSequencesMS);
                m_shouldStartGlobalPause = true;
            }
        }

        // "query_next" stays SYNCHRONOUS by design: it is the decision-point
        // hook plugins use to insert the next item (InsertPlaylistAsNext)
        // before the SwitchToInsertedPlaylist checks just below — deferring
        // it would make the insertion miss this cycle.  Re-entrant Play()
        // from the callback is safe now (Play() defers it), which was the
        // only hazard of calling it inline.
        PluginManager::INSTANCE.playlistCallback(GetInfo(), "query_next", m_currentSectionStr, m_sectionPosition);

        if (m_status == FPP_STATUS_STOPPING_GRACEFULLY) {
            if ((m_currentSectionStr == "LeadIn") ||
                (m_currentSectionStr == "MainPlaylist")) {
                ReloadIfNeeded();

                if (m_leadOut.size()) {
                    LogDebug(VB_PLAYLIST, "Stopping Gracefully\n");
                    SwitchToLeadOut();
                } else {
                    SetIdle();
                }
                return 1;
            }
        }
        if (m_stopAtPos != -1 && m_stopAtPos <= (GetPosition() - 1) && m_requestedItem == -1) {
            if ((pl = SwitchToInsertedPlaylist(true)) != nullptr) {
                return 1; // next tick processes pl; see the paused case above
            }
            if (Player::INSTANCE.PlaylistSnapshot().get() != this) {
                // The insert failed to start and handed the player back to our
                // parent, condemning us; nothing here is ours to run any more.
                return 1;
            }
            LogDebug(VB_PLAYLIST, "Stopping after end position\n");
            SetIdle();
            return 1;
        }
        if ((pl = SwitchToInsertedPlaylist(WillStopAfterCurrent())) != nullptr) {
            return 1; // next tick processes pl; see the paused case above
        }
        if (Player::INSTANCE.PlaylistSnapshot().get() != this) {
            return 1; // condemned by a failed insert; see above
        }

        auto currentEntry = m_currentSection->at(m_sectionPosition);
        if (m_requestedItem != -1) {
            GoToRequestedItem();
        } else if (currentEntry->GetNextBranchType() == PlaylistEntryBase::PlaylistBranchType::Index) {
            if (currentEntry->GetNextSection() != "") {
                LogDebug(VB_PLAYLIST, "Attempting Switch to %s section.\n",
                         currentEntry->GetNextSection().c_str());

                if (currentEntry->GetNextSection() == "leadIn") {
                    m_currentSectionStr = "LeadIn";
                    m_currentSection = &m_leadIn;
                } else if (currentEntry->GetNextSection() == "leadOut") {
                    m_currentSectionStr = "LeadOut";
                    m_currentSection = &m_leadOut;
                } else {
                    m_currentSectionStr = "MainPlaylist";
                    m_currentSection = &m_mainPlaylist;
                }

                // A Branch's item number is a row of the playlist as the
                // editor shows it; map it through the row table, as a
                // sub-playlist row expands to several entries.
                const std::vector<int>& rows = CurrentSectionRows();
                int rowCount = rows.empty() ? (int)m_currentSection->size() : (int)rows.size();
                int item = currentEntry->GetNextItem();
                if ((item >= 0) && (item < rowCount)) {
                    m_sectionPosition = RowToSectionPosition(rows, item, m_currentSection->size());
                } else {
                    m_sectionPosition = 0;
                }
            } else if (currentEntry->GetNextItem() != -1) {
                m_sectionPosition = RowToSectionPosition(CurrentSectionRows(), currentEntry->GetNextItem(), m_currentSection->size());
            } else {
                m_sectionPosition++;
            }
        } else if (currentEntry->GetNextBranchType() == PlaylistEntryBase::PlaylistBranchType::Offset) {
            // Offsets count rows too (see the Index case above).
            const std::vector<int>& rows = CurrentSectionRows();
            int nextRow = SectionPositionToRow(rows, m_sectionPosition) + currentEntry->GetNextItem();
            LogDebug(VB_PLAYLIST, "Attempting Offset Branch to section row %d\n", nextRow);
            if (nextRow < 0) {
                LogDebug(VB_PLAYLIST, "New position negative, branching to first position in section\n");
                m_sectionPosition = 0;
            } else {
                m_sectionPosition = RowToSectionPosition(rows, nextRow, m_currentSection->size());
                if (m_sectionPosition >= m_currentSection->size())
                    LogDebug(VB_PLAYLIST, "Offset outside current section, ending section\n");
            }
        } else if (currentEntry->GetNextBranchType() == PlaylistEntryBase::PlaylistBranchType::Playlist) {
            // handled internally to PlaylistEntryBranch
            m_sectionPosition++;
        } else {
            m_sectionPosition++;
        }

        if (m_sectionPosition >= m_currentSection->size()) {
            if (m_currentSectionStr == "LeadIn") {
                LogDebug(VB_PLAYLIST, "At end of leadIn.\n");

                ReloadIfNeeded();

                if (m_mainPlaylist.size()) {
                    SwitchToMainPlaylist();
                } else if (m_leadOut.size()) {
                    SwitchToLeadOut();
                } else {
                    LogDebug(VB_PLAYLIST, "No more playlist entries, switching to idle.\n");
                    SetIdle();
                }
            } else if (m_currentSectionStr == "MainPlaylist") {
                m_loop++;
                LogDebug(VB_PLAYLIST, "mainPlaylist loop now: %d\n", m_loop.load());
                if ((m_repeat) && (!m_loopCount || (m_loop < m_loopCount))) {
                    ReloadIfNeeded();

                    if (m_status == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP) {
                        if (m_leadOut.size()) {
                            LogDebug(VB_PLAYLIST, "Stopping Gracefully after loop\n");
                            SwitchToLeadOut();
                        } else {
                            LogDebug(VB_PLAYLIST, "Stopping Gracefully after loop. Empty leadOut, setting to Idle state\n");
                            SetIdle();
                        }

                        return 1;
                    }

                    if (!m_loopCount)
                        LogDebug(VB_PLAYLIST, "mainPlaylist repeating for another loop, loopCount == 0\n");
                    else
                        LogDebug(VB_PLAYLIST, "mainPlaylist repeating for another loop, %d <= %d\n", m_loop.load(), m_loopCount);

                    // A pass this short has nothing in it that takes time;
                    // repeated as-is it would spin the main loop. Hold the next
                    // pass until a second after this one began. Any pass with a
                    // real entry in it (a sequence, a pause, media) is far
                    // longer and unaffected.  Only here, where another pass
                    // starts: Process() restarts whatever entry is current when
                    // the hold runs out, so a hold left set on the way to the
                    // lead-out played its first entry twice.
                    static constexpr long long MIN_INSTANT_PASS_MS = 50;
                    static constexpr long long INSTANT_PASS_PERIOD_MS = 1000;
                    long long passMS = GetMonotonicTimeMS() - m_loopStartMS;
                    if (m_loopStartMS && passMS < MIN_INSTANT_PASS_MS) {
                        m_loopHoldUntilMS = m_loopStartMS + INSTANT_PASS_PERIOD_MS;
                        if (!m_warnedInstantLoop) {
                            m_warnedInstantLoop = true;
                            LogWarn(VB_PLAYLIST, "Playlist '%s' repeats with nothing in it that takes time; limiting it to one pass a second\n",
                                    m_name.c_str());
                        }
                    }

                    if (m_random == 2) {
                        if (m_nextShuffle.size() == m_mainPlaylist.size()) {
                            // Drawn when this pass's first entry was prepared.
                            m_mainPlaylist = m_nextShuffle;
                        } else {
                            RandomizeMainPlaylist();
                        }
                    }
                    m_nextShuffle.clear();

                    // Goes through SwitchToMainPlaylist() for its empty-section
                    // guard; we are already in the MainPlaylist section, so the
                    // section/position it sets are the values this branch wants.
                    // ReloadIfNeeded() above may have emptied the section.
                    SwitchToMainPlaylist();
                } else if (m_leadOut.size()) {
                    ReloadIfNeeded();

                    SwitchToLeadOut();
                } else {
                    LogDebug(VB_PLAYLIST, "No more playlist entries, switching to idle.\n");
                    SetIdle();
                }
            } else {
                LogDebug(VB_PLAYLIST, "No more playlist entries, switching to idle.\n");
                SetIdle();
            }
        } else {
            // Start the next item in the current section
            StartPlayingWithGlobalPause(m_currentSection->at(m_sectionPosition));
        }

        // NOTE: deferred "Start Playlist" requests recorded by re-entrant
        // Play() calls are replayed by the outermost PlaylistTransitionGuard
        // when this Process() frame unwinds — the drain loop that used to
        // live here moved there so it also covers requests deferred during
        // idle transitions (Process() stops running once the player goes
        // idle, so a drain only here could strand them).

        // Only if we are still playing.  Several of the branches above end the
        // playlist via SetIdle(), which queues the "stop" callback and resets
        // the section to "New" - falling through to here then told every plugin
        // "playing" immediately after "stop", for a section that isn't running.
        // Plugins that key powering hardware up off "playing" turned it right
        // back on at the end of a show.
        if (m_status != FPP_STATUS_IDLE) {
            {
                Json::Value info = GetInfo();
                std::string sec = m_currentSectionStr;
                int pos = m_sectionPosition;
                QueuePlaylistNotification([info, sec, pos]() {
                    PluginManager::INSTANCE.playlistCallback(info, "playing", sec, pos);
                });
            }
            Events::Publish("playlist/section/status", m_currentSectionStr);
            Events::Publish("playlist/sectionPosition/status", m_sectionPosition);
        }
    }

    return 1;
}

// How long before the current entry ends the next one's media is prepared:
// enough for a pipeline to build and decode its first frame on a slow board,
// little enough that a guess overtaken by an insert costs little.
static constexpr uint64_t PREPARE_NEXT_LEAD_MS = 1500;

void Playlist::PrepareNextIfDue() {
    PlaylistEntryBase* cur = m_currentSection->at(m_sectionPosition);
    uint64_t length = cur->GetLengthInMS();
    uint64_t elapsed = cur->GetElapsedMS();
    if (!length || elapsed + PREPARE_NEXT_LEAD_MS < length) {
        // Not due, so the next time it is, it is a new pass -- the same
        // entry comes round again when a playlist of one entry repeats.
        m_preparedAfter = nullptr;
        return;
    }
    if (cur == m_preparedAfter) {
        return;  // done for this pass
    }
    m_preparedAfter = cur;
    bool ends = false;
    if (!m_immediatePlaylist.empty() || !m_insertedPlaylist.empty()) {
        PrepareInsertedPlaylist();
    } else if (PlaylistEntryBase* next = PeekNextEntry(&ends)) {
        next->PrepareAhead();
    } else if (ends) {
        PrepareParentsNext();
    }
}

void Playlist::PrepareParentsNext() {
    // The level SetIdle() would hand back to: condemned levels are skipped.
    std::shared_ptr<Playlist> par = m_parent.load();
    {
        std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
        while (par && std::find(PL_CLEANUPS.begin(), PL_CLEANUPS.end(), par.get()) != PL_CLEANUPS.end()) {
            par = par->m_parent.load();
        }
    }
    if (par) {
        // Child before parent: the order StopGracefully takes the locks in.
        par->PrepareNextOnResume();
    }
}

void Playlist::PrepareNextOnResume() {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (m_currentSectionStr == "New" || !m_currentSection || m_sectionPosition >= m_currentSection->size()) {
        return;
    }
    // Inserted after the current entry, which has finished: once resumed it
    // moves on, exactly as if the insert had never been.  Inserted
    // immediately, the current entry is paused and resumes instead.
    if (!m_currentSection->at(m_sectionPosition)->IsFinished()) {
        return;
    }
    bool ends = false;
    if (!m_immediatePlaylist.empty() || !m_insertedPlaylist.empty()) {
        // Still waiting here while an immediate insert plays.
        PrepareInsertedPlaylist();
    } else if (PlaylistEntryBase* next = PeekNextEntry(&ends)) {
        next->PrepareAhead();
    } else if (ends) {
        PrepareParentsNext();
    }
}

// An insert (Insert Playlist After Current: Remote Falcon's requests) plays
// next.  Its entries aren't loaded until it starts, so its first media is
// read from its file -- where that is certain: from the top, unshuffled, a
// plain media entry first.
void Playlist::PrepareInsertedPlaylist() {
    // The one SwitchToInsertedPlaylist() takes first.
    const bool immediate = !m_immediatePlaylist.empty();
    const std::string& plname = immediate ? m_immediatePlaylist : m_insertedPlaylist;
    if ((immediate ? m_immediatePlaylistPosition : m_insertedPlaylistPosition) > 0 ||
        m_status == FPP_STATUS_STOPPING_GRACEFULLY ||
        m_status == FPP_STATUS_STOPPING_NOW) {
        return;
    }
    // A bare sequence or media name plays a playlist made on the fly (see
    // Load()); there is no playlist file to read for it.
    Json::Value root;
    if (!GeneratedPlaylistJSON(plname, root, nullptr, false)) {
        root = LoadJSON(FPP_DIR_PLAYLIST("/" + plname + ".json"));
    }
    if (!root.isObject() || PlaylistRandomSetting(root.get("random", 0)) > 0) {
        return;
    }
    std::string media;
    std::string videoOut;
    int slot = 1;
    // The file is read unchecked, and jsoncpp's as*() throw on a field of the
    // wrong type ("random": "0" did, aborting fppd). Preparing is only a head
    // start, so an entry that doesn't read cleanly is left for the insert to
    // load (and report) when it starts.
    try {
        const Json::Value& leadIn = root["leadIn"];
        const Json::Value& entries = leadIn.isArray() && leadIn.size() ? leadIn : root["mainPlaylist"];
        if (!entries.isArray() || !entries.size() || !entries[0].isObject()) {
            return;
        }
        const Json::Value& e = entries[0];
        std::string type = e.get("type", "").asString();
        if ((type != "media" && type != "both") || !e.get("enabled", 1).asBool() ||
            e.get("fileMode", "single").asString() != "single" || !e.get("mediaPrefix", "").asString().empty()) {
            return;
        }
        slot = std::clamp(e.get("streamSlot", 1).asInt(), 1, StreamSlotManager::MAX_SLOTS);
        media = e.get("mediaName", "").asString();
        videoOut = e.get("videoOut", "").asString();
    } catch (const std::exception& ex) {
        LogWarn(VB_PLAYLIST, "Not preparing inserted playlist %s: %s\n", plname.c_str(), ex.what());
        return;
    }
    PrepareMediaOutput(media, ResolveVideoOutput(videoOut), slot);
    if (multiSync->isMultiSyncEnabled()) {
        multiSync->SendMediaPreparePacket(media);
    }
}

// The same decisions Process() makes once the current entry has finished,
// as far as they can be made now; nullptr wherever they can't.
PlaylistEntryBase* Playlist::PeekNextEntry(bool* ends) {
    bool endsHere = false;
    if (!ends) {
        ends = &endsHere;
    }
    *ends = false;
    if (!m_immediatePlaylist.empty() || !m_insertedPlaylist.empty() || m_globalPauseBetweenSequencesMS > 0 ||
        m_requestedItem != -1 || m_status == FPP_STATUS_STOPPING_GRACEFULLY || m_status == FPP_STATUS_STOPPING_NOW) {
        return nullptr;
    }
    PlaylistEntryBase* cur = m_currentSection->at(m_sectionPosition);
    if (cur->GetNextBranchType() != PlaylistEntryBase::PlaylistBranchType::NoBranch) {
        return nullptr;
    }
    if (m_stopAtPos != -1 && m_stopAtPos <= (GetPosition() - 1)) {
        *ends = true;  // the end position Process() stops at
        return nullptr;
    }
    if (m_sectionPosition + 1 < m_currentSection->size()) {
        return m_currentSection->at(m_sectionPosition + 1);
    }
    if (m_currentSectionStr == "LeadIn") {
        if (!m_mainPlaylist.empty()) {
            return m_mainPlaylist[0];  // already shuffled, when it is, by Start()
        }
        if (m_leadOut.empty()) {
            *ends = true;
            return nullptr;
        }
        return m_leadOut[0];
    }
    if (m_currentSectionStr != "MainPlaylist") {
        *ends = m_currentSectionStr == "LeadOut";
        return nullptr;
    }
    bool loopsAgain = m_repeat && (!m_loopCount || (m_loop + 1) < m_loopCount) &&
                      m_status != FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP;
    if (!loopsAgain) {
        if (m_leadOut.empty()) {
            *ends = true;
            return nullptr;
        }
        return m_leadOut[0];
    }
    if (m_random == 2) {
        // Reshuffled at the wrap: draw that shuffle now and keep it.
        if (m_nextShuffle.size() != m_mainPlaylist.size()) {
            m_nextShuffle = ShuffledMainPlaylist();
        }
        return m_nextShuffle.empty() ? nullptr : m_nextShuffle[0];
    }
    return m_mainPlaylist.empty() ? nullptr : m_mainPlaylist[0];
}

// Deepest stack of inserted playlists SwitchToInsertedPlaylist will build,
// counting the resident playlist at the bottom.
static constexpr int MAX_INSERTED_PLAYLIST_DEPTH = 10;

// True when this playlist ends once the current entry finishes -- i.e. an
// inserted playlist can take our place instead of nesting under us.  Both
// section branches used to be inverted (true exactly when more was left to
// play): an insert queued near the end of a nested playlist dropped its
// remaining sections, while a playlist that really was ending nested the
// insert one level deeper every time -- without bound for a playlist that
// branches back to itself.
bool Playlist::WillStopAfterCurrent() {
    if (m_requestedItem != -1) {
        return false;
    }
    if ((m_sectionPosition + 1) < m_currentSection->size()) {
        return false;
    }
    PlaylistEntryBase* entry = CurrentEntry();
    if (entry && (entry->GetNextBranchType() == PlaylistEntryBase::PlaylistBranchType::Index ||
                  entry->GetNextBranchType() == PlaylistEntryBase::PlaylistBranchType::Offset)) {
        // A last-entry branch can jump back into the playlist.
        return false;
    }
    if (m_currentSectionStr == "LeadIn") {
        return m_mainPlaylist.empty() && m_leadOut.empty();
    } else if (m_currentSectionStr == "MainPlaylist") {
        // Same test Process() applies once m_loop has been incremented.
        bool loopsAgain = m_repeat && (!m_loopCount || ((m_loop + 1) < m_loopCount)) &&
                          (m_status != FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP);
        return !loopsAgain && m_leadOut.empty();
    }
    return true;
}

Playlist* Playlist::SwitchToInsertedPlaylist(bool isStopping) {
    const bool immediate = !m_immediatePlaylist.empty();
    if (immediate || !m_insertedPlaylist.empty()) {
        // Taken before the start: a command in the first entry runs inside
        // PlayImpl(), while we are still the current playlist, so an insert it
        // makes lands in these members.
        const std::string plname = immediate ? m_immediatePlaylist : m_insertedPlaylist;
        const int plStart = immediate ? m_immediatePlaylistPosition : m_insertedPlaylistPosition;
        const int plEnd = immediate ? m_immediatePlaylistEndPosition : m_insertedPlaylistEndPosition;
        // An insert still waiting for our current entry to end stays ours.
        const std::string waiting = immediate ? m_insertedPlaylist : "";
        const int waitingStart = m_insertedPlaylistPosition;
        const int waitingEnd = m_insertedPlaylistEndPosition;
        m_immediatePlaylist = "";
        m_insertedPlaylistImmediate = false;
        m_insertedPlaylist = "";
        // Every way of not starting plname ends here, so that none of them
        // loses the insert waiting behind it.
        auto playWaiting = [&]() -> Playlist* {
            if (waiting.empty() || !m_insertedPlaylist.empty() || m_status == FPP_STATUS_IDLE) {
                return nullptr;
            }
            m_insertedPlaylist = waiting;
            m_insertedPlaylistPosition = waitingStart;
            m_insertedPlaylistEndPosition = waitingEnd;
            if (m_currentSection->at(m_sectionPosition)->IsFinished()) {
                // The entry it waits for has ended, so it is due now.
                return SwitchToInsertedPlaylist(isStopping);
            }
            return nullptr;
        };

        // We are exiting, so there is no point wasting our memory on the stack
        // of playlists: the new playlist takes our place by inheriting our
        // parent, and we clean ourselves up once it is known to be running.
        bool replaceSelf = isStopping && waiting.empty() && (m_parent.load() != nullptr);
        // The new playlist's parent: ours if it replaces us, else us.
        std::shared_ptr<Playlist> newParent = replaceSelf ? m_parent.load() : weak_from_this().lock();
        if (!newParent) {
            // Only an instance the player owns is processed, so this can't
            // happen; without an owning reference to link to, don't insert.
            LogErr(VB_PLAYLIST, "Not inserting playlist '%s': the playlist it interrupts is not owned by the player\n",
                   plname.c_str());
            return nullptr;
        }

        // Bound the stack of inserted playlists.  Inline sub-playlists stop at
        // 5 levels in LoadJSONIntoPlaylist, but inserts (Insert Playlist
        // commands, Branch-to-playlist) had no limit: a playlist that branches
        // to itself, or A -> B -> A, nested one level per pass until memory or
        // the stack ran out.
        int depth = 1;
        for (std::shared_ptr<Playlist> p = newParent; p; p = p->m_parent.load()) {
            depth++;
        }
        if (depth > MAX_INSERTED_PLAYLIST_DEPTH) {
            LogErr(VB_PLAYLIST, "Not inserting playlist '%s': inserted playlists are already nested %d deep (does a playlist insert or branch to itself?)\n",
                   plname.c_str(), depth - 1);
            WarningHolder::AddWarningTimeout(60, 24, "Recursive playlist: too many nested inserts trying to start '" + plname + "'");
            return playWaiting();
        }

        // The player owns the new instance from birth; plRef only keeps it
        // alive across the start attempt below, before it is published.
        std::shared_ptr<Playlist> plRef = Player::INSTANCE.CreatePlaylist(newParent);
        Playlist* pl = plRef.get();
        // PlayImpl, not Play: this runs inside the parent's transition
        // (depth > 1) and the child MUST start inline as part of the switch —
        // the public Play() would defer it.
        pl->PlayImpl(plname, plStart, 0, m_scheduleEntry, plEnd);
        // An instance is condemned to PL_CLEANUPS only once it is no longer
        // the current playlist — the drain drops the owning reference
        // unconditionally, so condemning the instance the player is still
        // running would leave nothing owning it.  That is why the cleanup of
        // `this` waits until the replacement is known to be playing.
        if (pl->IsPlaying()) {
            LogDebug(VB_PLAYLIST, "Switching to inserted playlist '%s'\n", plname.c_str());
            // Inserted by pl's own first entry, so it goes after that
            // entry, not after ours.  No lock: pl isn't published yet.
            pl->m_immediatePlaylist = m_immediatePlaylist;
            pl->m_immediatePlaylistPosition = m_immediatePlaylistPosition;
            pl->m_immediatePlaylistEndPosition = m_immediatePlaylistEndPosition;
            pl->m_insertedPlaylist = m_insertedPlaylist;
            pl->m_insertedPlaylistPosition = m_insertedPlaylistPosition;
            pl->m_insertedPlaylistEndPosition = m_insertedPlaylistEndPosition;
            m_immediatePlaylist = "";
            m_insertedPlaylistImmediate = false;
            m_insertedPlaylist = waiting;
            m_insertedPlaylistPosition = waitingStart;
            m_insertedPlaylistEndPosition = waitingEnd;
            Player::INSTANCE.SetCurrentPlaylist(pl);
            if (replaceSelf) {
                m_parent = nullptr;
                std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
                PL_CLEANUPS.push_back(this);
            }
            return pl;
        }
        {
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            PL_CLEANUPS.push_back(pl);
        }
        if (replaceSelf && Player::INSTANCE.PlaylistSnapshot().get() != this) {
            // pl failed to start and its own SetIdle() already handed the
            // player on to our parent, so nothing will process us again.
            m_parent = nullptr;
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            PL_CLEANUPS.push_back(this);
        }
        return playWaiting();
    }
    return nullptr;
}

/*
 *
 */
void Playlist::ProcessMedia(void) {
    std::unique_lock<std::mutex> lock(mediaOutputLock);
    if (mediaOutput) {
        mediaOutput->Process();
    }
}

/*
 *
 */
void Playlist::SetIdle(bool exit) {
    PlaylistTransitionGuard guard;
    // What the "stop" callback tells plugins stopped: taken before the status
    // goes idle (GetInfo() blanks the name, description and size of an idle
    // playlist) and before Cleanup() resets the section and position, or
    // every plugin was told that an unnamed playlist stopped at item 0 of
    // section "New".
    Json::Value stoppedInfo = GetInfo();
    stoppedInfo["currentState"] = PlaylistStatusToString(FPP_STATUS_IDLE);
    std::string stoppedSection = m_currentSectionStr;
    int stoppedPosition = m_sectionPosition;
    m_status = FPP_STATUS_IDLE;

    std::map<std::string, std::string> keywords;
    if (m_name != "") {
        keywords["PLAYLIST_NAME"] = m_name;
    }
    Cleanup();
    // An insert still waiting for the current item to end goes with the
    // playlist it was for.  Not in Cleanup(), which a reload also runs.
    m_insertedPlaylist = "";
    m_immediatePlaylist = "";
    m_insertedPlaylistImmediate = false;

    bool publishIdle = true;
    // Walk up past parents that are already condemned to PL_CLEANUPS — making
    // one current again would resurrect an object the next Process() tick
    // releases (leaving the player pointing at a corpse), or double-play it.  A
    // parent can be condemned while we're exiting when a re-entrant stop tore
    // down an intermediate level of an inserted-playlist stack.
    // par is held, not borrowed: another thread can condemn it once the walk
    // lets go of the lock (a second Start Playlist that already sees it as
    // current), and the main loop then releases it while this hand-back is
    // still resuming it and reading its status.
    std::shared_ptr<Playlist> par = m_parent.load();
    {
        std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
        while (par && std::find(PL_CLEANUPS.begin(), PL_CLEANUPS.end(), par.get()) != PL_CLEANUPS.end()) {
            par = par->m_parent.load();
        }
    }
    bool handingBack = par && exit;
    // A stop of every level hands back without resuming: the parent is the
    // next level to stop, not a playlist that carries on.
    bool resumeParent = handingBack && !tl_stoppingAllLevels;
    // Media prepared for what would have played next holds a decoder and
    // keeps the display up behind it, so it goes -- unless this is an insert
    // ending and the media is the resumed playlist's next entry
    // (PrepareParentsNext()).  That claims it, or discards it on a mismatch.
    if (!resumeParent) {
        DiscardPreparedMediaOutput();
    }

    // Both deferred (see PlaylistTransitionGuard): a PLAYLIST_STOPPED preset
    // that starts another playlist used to run here, mid-SetIdle — the rest
    // of this function then continued tearing down state the preset's Play()
    // had just replaced, and the trailing "idle" publishes lied about the
    // actual (playing) state.  The "stop" callback carries the snapshot taken
    // at the top, of the playlist the plugin is being told stopped.
    if (!keywords.empty()) {
        if (CommandManager::INSTANCE.HasPreset("PLAYLIST_STOPPED")) {
            QueuePlaylistNotification([keywords, resumeParent]() mutable {
                HandedBackStoppedPresetScope scope(resumeParent);
                CommandManager::INSTANCE.TriggerPreset("PLAYLIST_STOPPED", keywords);
            });
        }
    }

    QueuePlaylistNotification([info = std::move(stoppedInfo), sec = std::move(stoppedSection), pos = stoppedPosition]() {
        PluginManager::INSTANCE.playlistCallback(info, "stop", sec, pos);
    });

    if (handingBack) {
        // par is still owned: it is on the parent chain and not condemned, so
        // the player has never released it.
        Player::INSTANCE.SetCurrentPlaylist(par.get());
        if (resumeParent) {
            // Unconditional: Resume() is a no-op unless par is paused, and par
            // may be STOPPING_* over a paused entry (stopped while we played).
            par->Resume();
            // Resume() only republishes when par was paused (Insert Immediate).
            // After an Insert After Current par never paused, so the MQTT name and
            // status topics would still describe the finished insert.
            if (par->IsPlaying()) {
                Events::Publish("playlist/name/status", par->m_name);
                Events::Publish("status", PlaylistStatusToString(par->m_status));
                Events::Publish("playlist/section/status", par->m_currentSectionStr);
                Events::Publish("playlist/sectionPosition/status", par->m_sectionPosition);
            }
        }
        {
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            PL_CLEANUPS.push_back(this);
        }
        // Retired: a thread still holding a snapshot of this level must not
        // reach the parent (released on a later tick) through us.
        m_parent = nullptr;

        if (par->getPlaylistStatus() != FPP_STATUS_IDLE)
            publishIdle = false;
    } else if (exit) {
        if (m_parent.load()) {
            // Whole remaining chain was condemned — we are still the current
            // playlist, so we must NOT be condemned too (the PL_CLEANUPS drain
            // releases unconditionally, and the player's own reference is the
            // only thing that would be left holding us).  We become the
            // resident idle playlist, like any top-level SetIdle; just drop
            // the dangling pointer into the condemned chain.
            m_parent = nullptr;
        }
        sequence->SendBlankingData();
    }

    if (publishIdle) {
        Events::Publish("status", "idle");
        Events::Publish("playlist/name/status", "");
        Events::Publish("playlist/section/status", "");
        Events::Publish("playlist/sectionPosition/status", 0);
        Events::Publish("playlist/repeat/status", 0);
    }
}

/*
 *
 */
int Playlist::CleanupIfIdle(void) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (m_status != FPP_STATUS_IDLE)
        return 0;
    return Cleanup();
}

int Playlist::Cleanup(void) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    {
        std::lock_guard<std::mutex> nl(m_nameLock);
        m_name = "";
    }
    m_desc = "";
    m_generatedOnTheFly = false;
    m_currentSectionStr = "New";
    m_currentSection = nullptr;
    m_startPosition = 0;
    m_requestedItem = -1;
    m_sectionPosition = 0;
    m_repeat = 0;
    m_loopCount = 0;
    m_startTime = 0;
    // A stop during the gap between sequences left these set, and the next
    // playlist's first Process() "ended the pause" by starting its first
    // entry a second time (media restarted, command entries ran twice).
    m_isInGlobalPause = false;
    m_shouldStartGlobalPause = false;
    m_loopHoldUntilMS = 0;
    // Here, not in Start(): navigation restarts in place through Start().
    m_warnedInstantLoop = false;
    m_leadInRows.clear();
    m_mainRows.clear();
    m_leadOutRows.clear();
    m_nextShuffle.clear();
    m_preparedAfter = nullptr;

    while (m_leadIn.size()) {
        PlaylistEntryBase* entry = m_leadIn.back();
        m_leadIn.pop_back();
        {
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            PL_ENTRY_CLEANUPS.push_back(entry);
        }
    }

    while (m_mainPlaylist.size()) {
        PlaylistEntryBase* entry = m_mainPlaylist.back();
        m_mainPlaylist.pop_back();
        {
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            PL_ENTRY_CLEANUPS.push_back(entry);
        }
    }

    while (m_leadOut.size()) {
        PlaylistEntryBase* entry = m_leadOut.back();
        m_leadOut.pop_back();
        {
            std::lock_guard<std::mutex> lk(PL_CLEANUPS_LOCK);
            PL_ENTRY_CLEANUPS.push_back(entry);
        }
    }
    return 1;
}

void Playlist::InsertPlaylistAsNext(const std::string& filename, const int position, int endPosition) {
    // Guard before the lock, like every transition: when idle the Play()
    // below is then deferred and run after the lock is released, instead of
    // draining its presets and plugin callbacks while holding it.
    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        cur->InsertPlaylistAsNext(filename, position, endPosition);
        return;
    }
    PluginManager::INSTANCE.playlistInserted(filename, position, endPosition, false);
    if (m_status == FPP_STATUS_IDLE) {
        Play(filename, position, 0, m_scheduleEntry, endPosition);
    } else {
        m_insertedPlaylist = filename;
        m_insertedPlaylistPosition = position;
        m_insertedPlaylistEndPosition = endPosition;
        // What was prepared is no longer what plays next: prepare again (at
        // once, if the current entry is already in its last moments).
        m_preparedAfter = nullptr;
    }
}
void Playlist::InsertPlaylistImmediate(const std::string& filename, const int position, int endPosition) {
    // Guard before the lock, like every transition: when idle the Play()
    // below is then deferred and run after the lock is released, instead of
    // draining its presets and plugin callbacks while holding it.
    PlaylistTransitionGuard guard;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        cur->InsertPlaylistImmediate(filename, position, endPosition);
        return;
    }
    PluginManager::INSTANCE.playlistInserted(filename, position, endPosition, true);
    if (m_status == FPP_STATUS_IDLE) {
        Play(filename, position, 0, m_scheduleEntry, endPosition);
    } else {
        Pause();
        PlaylistEntryBase* entry = CurrentEntry();
        if (entry && entry->IsPaused()) {
            m_immediatePlaylist = filename;
            m_immediatePlaylistPosition = position;
            m_immediatePlaylistEndPosition = endPosition;
            m_insertedPlaylistImmediate = true;
        } else {
            // Nothing pauses in the gap between items, or on an entry that
            // can't pause (a command, say).  The insert then waits for the
            // current entry to end, like an Insert Playlist After Current, and
            // a later Pause from the user must not start it.
            m_insertedPlaylist = filename;
            m_insertedPlaylistPosition = position;
            m_insertedPlaylistEndPosition = endPosition;
        }
    }
}

int Playlist::Play(const std::string& filename, const int position, const int repeat, const int scheduleEntry, const int endPosition) {
    if (filename.empty())
        return 0;

    PlaylistTransitionGuard guard;
    if (tl_transitionDepth > 1) {
        // Re-entrant call: another transition on THIS thread is still on the
        // stack — e.g. a "Start Playlist" command entry executing inside its
        // own StartPlaying() frame, or a native plugin callback.  Executing
        // inline would reload/clobber playlist state that the outer frames
        // still reference (m_currentSection, positions), so record the
        // request; the outermost PlaylistTransitionGuard replays it after
        // the stack unwinds.  This replaces (and generalizes) the old
        // PlaylistEntryCommand/PlaylistEntryScript dynamic_cast check that
        // deferred via the startNewPlaylistFilename members.
        LogDebug(VB_PLAYLIST, "Playlist::Play('%s') re-entrant (depth %d) — deferring until current transition completes\n",
                 filename.c_str(), tl_transitionDepth);
        std::lock_guard<std::mutex> l(s_pendingStartMutex);
        s_pendingStartFilename = filename;
        s_pendingStartPosition = position;
        s_pendingStartRepeat = repeat;
        s_pendingStartScheduleEntry = scheduleEntry;
        s_pendingStartEndPosition = endPosition;
        return 1;
    }
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        // An idle, condemned level would otherwise load and start the new
        // playlist itself, where nothing processes it.
        lck.unlock();
        return cur->Play(filename, position, repeat, scheduleEntry, endPosition);
    }
    return PlayImpl(filename, position, repeat, scheduleEntry, endPosition);
}

// The body of Play().  Called only from Play() (guarded, non-re-entrant) and
// from SwitchToInsertedPlaylist(), which must start the inserted child
// playlist inline as part of the parent's own transition.
int Playlist::PlayImpl(const std::string& filename, const int position, const int repeat, const int scheduleEntry, const int endPosition) {
    LogDebug(VB_PLAYLIST, "Playlist::Play('%s', %d, %d, %d, %d)\n",
             filename.c_str(), position, repeat, scheduleEntry, endPosition);

    // From before the stop below until the new playlist has started, and no
    // longer: the deferred presets and plugin callbacks run after this.
    Player::SwitchScope switching;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    // Paused counts as running: it used to fall through to the load below,
    // which replaced the paused entry without stopping it -- no stop
    // callback, no PLAYLIST_STOPPED preset, and an inserted level loaded in
    // place instead of handing back to its parent.
    if ((m_status == FPP_STATUS_PLAYLIST_PLAYING) ||
        (m_status == FPP_STATUS_PLAYLIST_PAUSED) ||
        (m_status == FPP_STATUS_STOPPING_GRACEFULLY) ||
        (m_status == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP)) {
        // Running but not current: a playlist was inserted under us since
        // Play() looked (or we were reached by the delegation below, after a
        // stop).  Everything past here locks the current level while holding
        // ours -- parent before child, the reverse of SetIdle() resuming its
        // parent under the child's lock -- so hand the start to the current
        // level, as Play() does.  Under our lock no child can be inserted, so
        // once this check passes it holds.  A level SwitchToInsertedPlaylist()
        // is starting is idle and never gets here.
        if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
            lck.unlock();
            return cur->PlayImpl(filename, position, repeat, scheduleEntry, endPosition);
        }
        std::string fullfilename = FPP_DIR_PLAYLIST("/" + filename + ".json");

        // Only a fully loaded copy can be jumped within: SetPosition() indexes
        // the loaded entries, and a copy Load() trimmed (given a start and
        // end item) no longer lines up with the playlist's positions.
        bool loadedWhole = ((m_loadStartPos == -1) || (m_loadStartPos == 0)) && (m_loadEndPos < 0);
        if ((m_filename == fullfilename) && (repeat == m_repeat) && m_currentSection && position >= 0 &&
            loadedWhole && (endPosition < 0)) {
            // the requested playlist is already running and loaded, we can jump right to the index
            PlaylistEntryBase* entry = CurrentEntry();
            if (entry && entry->IsPlaying()) {
                entry->Stop();
            }

            m_sectionPosition = 0;
            // position is a row of the playlist file; the loaded copy counts
            // a sub-playlist row's entries separately.
            int p = FileRowToPosition(position);
            int mainPos = p - (int)m_leadIn.size();
            if ((m_random > 0) && (mainPos >= 0) && (mainPos < (int)m_mainPlaylist.size())) {
                // The row maps to where the entry was loaded, and the main
                // playlist is shuffled by now: as when starting part-way in
                // below, play that entry next and the rest in a fresh shuffle.
                p = ShuffleMainPlaylistFrom(p);
            }
            SetPosition(p);
            m_requestedItem = -1;
            // Deliberate here, unlike the call at the end of this function:
            // this branch is a jump inside a playlist that is already running
            // (possibly stopping gracefully), so normalising to PLAYING is what
            // makes Start() report "playing" rather than "start".
            m_status = FPP_STATUS_PLAYLIST_PLAYING;
            Start();
            return 1;
        } else if (m_currentSection) {
            // Re-entrant callers (command/script entries, plugin callbacks)
            // never reach here — Play() deferred them — so it is safe to
            // stop the current playlist and load the new one directly.  Every
            // level: stopped one at a time, each parent resumed in between,
            // for the 100 ms below, before the next pass stopped it.
            StopNowAllLevelsImpl(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            std::shared_ptr<Playlist> cur = Player::INSTANCE.PlaylistSnapshot();
            if (cur.get() != this) {
                // This was an inserted (nested) playlist: the stop unwound the
                // stack -- the current playlist is now the outermost one (idle),
                // and `this` is already queued on PL_CLEANUPS.
                // Loading the new playlist into `this` would start it on a
                // condemned object the player never processes and the next
                // Process() tick releases (the historical "started a playlist
                // from inside nested playlists and it blipped and vanished
                // while the outer playlist resumed" bug).  Delegate to the
                // now-active level instead, which performs the load.  Not
                // under our lock: `this` is done with, and holding it while
                // the next level locks itself would order the two locks.
                lck.unlock();
                return cur->PlayImpl(filename, position, repeat, scheduleEntry, endPosition);
            }
        }
    }
    m_scheduleEntry = scheduleEntry;
    m_forceStop = 0;

    int tmpStartPos = position;
    int tmpEndPos = endPosition;

    if ((tmpEndPos >= 0) && (tmpEndPos < tmpStartPos)) {
        LogWarn(VB_PLAYLIST, "Playlist::Play() called with end position less than start position: Play('%s', %d, %d, %d, %d)\n",
                filename.c_str(), position, repeat, scheduleEntry, endPosition);
        tmpEndPos = -1;
    }

    // Only a range (a start AND an end, as Insert Playlist sends to play one
    // item) trims the loaded copy.  A start alone -- Start Playlist At Item, or
    // the resume after an fppd restart -- loads every entry and starts part-way
    // in.  Trimming those left the status page, and every later reload of the
    // file, showing only the entries from the start point on: a show resumed
    // after a restart came back with part of its playlist missing.
    int startRow = -1;
    if ((tmpStartPos > 0) && (tmpEndPos < 0)) {
        startRow = tmpStartPos;
        tmpStartPos = -1;
    }

    m_loadStartPos = tmpStartPos;
    m_loadEndPos = tmpEndPos;

    Load(filename);

    if (tmpStartPos >= 0) {
        // Load() would have trimmed our internal copy of the playlist, so adjust our value
        tmpStartPos = 0;
    }

    int p = tmpStartPos;
    if (startRow > 0) {
        // A row past the end maps to the end, which Start() wraps to the start.
        p = FileRowToPosition(startRow);
    }

    if (p == -2) {
        // random
        int l = m_mainPlaylist.size();
        if (l > 1) {
            p = FPPrand() % l;
            p = p + m_leadIn.size();
        }
    }

    if (m_random > 0) {
        // Starting at an item, chosen or random: that one first, then the rest.
        bool atItem = (startRow > 0) || (tmpStartPos == -2);
        int mainPos = p - (int)m_leadIn.size();
        if (atItem && (mainPos >= 0) && (mainPos < (int)m_mainPlaylist.size())) {
            p = ShuffleMainPlaylistFrom(p);
        } else {
            RandomizeMainPlaylist();
        }
    }
    if (p >= 0)
        SetPosition(p);

    if (repeat >= 0)
        SetRepeat(repeat);

    // Deliberately not setting m_status here. Start() tells a fresh start from
    // a restart by reading m_status before it flips to PLAYING, and it sets
    // PLAYING itself a few lines in. Setting it first made that read always say
    // PLAYING, so the playlist callback reported "playing" even when the player
    // had been idle - which made "start" unreachable in player mode, the only
    // other site that sends it being the remote-mode fake in mediaoutput.cpp.
    // Plugins that key on the documented "start" action therefore never ran.
    // This call is made holding m_playlistMutex, so no other thread can observe
    // the window before Start() sets the status.
    int result = Start();

    if (result == 1) {
        std::map<std::string, std::string> keywords;
        keywords["PLAYLIST_NAME"] = m_name;
        if (CommandManager::INSTANCE.HasPreset("PLAYLIST_STARTED")) {
            // Deferred: preset commands run arbitrary code inline (including
            // "Start Playlist", which used to recurse into Play() under the
            // lock).  Fires after this transition completes and the mutex is
            // released — see PlaylistTransitionGuard.
            QueuePlaylistNotification([keywords]() mutable {
                CommandManager::INSTANCE.TriggerPreset("PLAYLIST_STARTED", keywords);
            });
        }
    }

    return result;
}

/*
 *
 */
void Playlist::SetPosition(int position) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    m_startPosition = position;

    Events::Publish("playlist/position/status", position);
}

// The item to play once the current one ends (the MQTT startPosition topic): a
// row of the playlist file, from 0 across the lead-in, main playlist and
// lead-out.  Used once.  A stop, Next, Prev and another start forget it.
void Playlist::SetNextItem(const std::string& item) {
    // Called on the MQTT thread.
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->SetNextItem(item);
    }

    // A paused playlist goes back to the status it had.
    PlaylistStatus running = (m_status == FPP_STATUS_PLAYLIST_PAUSED) ? m_statusBeforePause : m_status.load();
    const char* refused = nullptr;
    char* end = nullptr;
    long row = strtol(item.c_str(), &end, 10);
    bool isNumber = (end != item.c_str()) && (item.find_first_not_of(" \t\r\n", end - item.c_str()) == std::string::npos);
    if (!IsPlaying()) {
        refused = "nothing is playing";
    } else if ((running == FPP_STATUS_STOPPING_GRACEFULLY) ||
               ((running == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP) && (m_currentSectionStr == "LeadOut"))) {
        refused = "the playlist is stopping";
    } else if (!isNumber || !IsLoadedRow(row)) {
        refused = "the playlist that is playing has no such item";
    }
    if (refused) {
        LogWarn(VB_PLAYLIST, "Ignoring '%s' as the next item of playlist '%s': %s\n",
                item.c_str(), GetPlaylistName().c_str(), refused);
        return;
    }
    m_requestedItem = row;

    Events::Publish("playlist/position/status", m_requestedItem);
}

// Whether there is an entry to play at a file row counted as in
// FileRowToPosition().  The rows outside an inserted range aren't loaded.
bool Playlist::IsLoadedRow(long row) {
    if (row < 0)
        return false;
    size_t r = row;
    for (const auto* rows : { &m_leadInRows, &m_mainRows, &m_leadOutRows }) {
        if (r < rows->size()) {
            // The position check is for an empty sub-playlist at the very end.
            return ((*rows)[r] >= 0) && (FileRowToPosition(row) < GetSize());
        }
        r -= rows->size();
    }
    return false;
}

void Playlist::GoToRequestedItem() {
    int p = FileRowToPosition(m_requestedItem);
    m_requestedItem = -1;

    int mainPos = p - (int)m_leadIn.size();
    if ((m_random > 0) && (mainPos >= 0) && (mainPos < (int)m_mainPlaylist.size())) {
        // As Start Playlist At Item: that entry, then the rest in a fresh shuffle.
        p = ShuffleMainPlaylistFrom(p);
        mainPos = p - (int)m_leadIn.size();
    }

    if (mainPos < 0) {
        m_currentSectionStr = "LeadIn";
        m_currentSection = &m_leadIn;
        m_sectionPosition = p;
    } else if (mainPos < (int)m_mainPlaylist.size()) {
        m_currentSectionStr = "MainPlaylist";
        m_currentSection = &m_mainPlaylist;
        m_sectionPosition = mainPos;
    } else {
        m_currentSectionStr = "LeadOut";
        m_currentSection = &m_leadOut;
        m_sectionPosition = mainPos - (int)m_mainPlaylist.size();
    }
    LogDebug(VB_PLAYLIST, "Going to the requested item, %s position %d\n", m_currentSectionStr.c_str(), m_sectionPosition);
}

/*
 *
 */
void Playlist::SetRepeat(int repeat) {
    m_repeat = repeat;

    Events::Publish("playlist/repeat/status", repeat);
}

void Playlist::RandomizeMainPlaylist() {
    if (m_random == 0) {
        return;
    }

    if (m_mainPlaylist.empty()) {
        return;
    }

    m_mainPlaylist = ShuffledMainPlaylist();
}

std::vector<PlaylistEntryBase*> Playlist::ShuffledMainPlaylist() const {
    std::vector<PlaylistEntryBase*> tmpPlaylist = m_mainPlaylist;
    std::vector<PlaylistEntryBase*> shuffled;
    int origSize = tmpPlaylist.size();

    while (tmpPlaylist.size()) {
        int l = tmpPlaylist.size();
        if (l > 1) {
            int p = FPPrand() % l;

            // If this is the first item found and it is the last
            // item in the previous list then try again unless our playlist is only 2 items long
            if ((!shuffled.size()) && (p == (origSize - 1)) && origSize > 2)
                continue;

            shuffled.push_back(tmpPlaylist[p]);
            tmpPlaylist.erase(tmpPlaylist.begin() + p);
        } else {
            shuffled.push_back(tmpPlaylist.back());
            tmpPlaylist.pop_back();
        }
    }
    return shuffled;
}

// Starting part-way into a shuffled main playlist: the entry loaded at
// position (counted across the whole playlist, as loaded) plays first, then
// the rest in a fresh shuffle -- its row says nothing about which of the
// others have played.  The entry is found by its load position, not by
// index, since the main playlist may already be shuffled.  Returns the
// position it now starts at.
int Playlist::ShuffleMainPlaylistFrom(int position) {
    PlaylistEntryBase* first = nullptr;
    for (auto* e : m_mainPlaylist) {
        if (e->GetPositionInPlaylist() == position) {
            first = e;
            break;
        }
    }
    RandomizeMainPlaylist();
    if (!first) {
        return position;
    }
    m_mainPlaylist.erase(std::find(m_mainPlaylist.begin(), m_mainPlaylist.end(), first));
    m_mainPlaylist.insert(m_mainPlaylist.begin(), first);
    return m_leadIn.size();
}

/*
 *
 */
void Playlist::Dump(void) {
    LogDebug(VB_PLAYLIST, "Playlist: %s\n", m_name.c_str());

    LogDebug(VB_PLAYLIST, "  Description      : %s\n", m_desc.c_str());
    LogDebug(VB_PLAYLIST, "  Repeat           : %d\n", m_repeat.load());
    LogDebug(VB_PLAYLIST, "  Loop Count       : %d\n", m_loopCount);
    LogDebug(VB_PLAYLIST, "  Current Section  : %s\n", m_currentSectionStr.c_str());
    LogDebug(VB_PLAYLIST, "  Section Position : %d\n", m_sectionPosition);

    if (m_leadIn.size()) {
        LogDebug(VB_PLAYLIST, "  Lead In:\n");
        for (int c = 0; c < m_leadIn.size(); c++)
            m_leadIn[c]->Dump();
    } else {
        LogDebug(VB_PLAYLIST, "  Lead In          : (No Lead In)\n");
    }

    if (m_mainPlaylist.size()) {
        LogDebug(VB_PLAYLIST, "  Main Playlist:\n");
        for (int c = 0; c < m_mainPlaylist.size(); c++)
            m_mainPlaylist[c]->Dump();
    } else {
        LogDebug(VB_PLAYLIST, "  Main Playlist    : (No Main Playlist)\n");
    }

    if (m_leadOut.size()) {
        LogDebug(VB_PLAYLIST, "  Lead Out:\n");
        for (int c = 0; c < m_leadOut.size(); c++)
            m_leadOut[c]->Dump();
    } else {
        LogDebug(VB_PLAYLIST, "  Lead Out         : (No Lead Out)\n");
    }
}

std::string Playlist::GetPlaylistName(void) {
    std::lock_guard<std::mutex> nl(m_nameLock);
    return m_name;
}

const std::vector<int>& Playlist::CurrentSectionRows() const {
    static const std::vector<int> none;
    if (m_currentSection == &m_leadIn)
        return m_leadInRows;
    if (m_currentSection == &m_mainPlaylist)
        return m_mainRows;
    if (m_currentSection == &m_leadOut)
        return m_leadOutRows;
    return none;
}

// File row (0-based, within a section) to a position in the loaded section.
// A row that wasn't loaded (before a start position) maps to the section's
// start; one past the last row, to its end.  With no row table (nothing
// loaded from a file) rows and positions are the same.
int Playlist::RowToSectionPosition(const std::vector<int>& rows, int row, int sectionSize) {
    if (row < 0)
        return 0;
    if (rows.empty())
        return std::min(row, sectionSize);
    if (row >= (int)rows.size())
        return sectionSize;
    return std::max(rows[row], 0);
}

// The file row a loaded position came from.
int Playlist::SectionPositionToRow(const std::vector<int>& rows, int pos) {
    if (rows.empty())
        return pos;
    int row = 0;
    for (int r = 0; r < (int)rows.size(); r++) {
        if ((rows[r] >= 0) && (rows[r] <= pos))
            row = r;
    }
    return row;
}

// File row counted across the whole playlist (lead-in, then main, then
// lead-out) to an overall loaded position.
int Playlist::FileRowToPosition(int row) {
    int li = m_leadInRows.empty() ? (int)m_leadIn.size() : (int)m_leadInRows.size();
    int mi = m_mainRows.empty() ? (int)m_mainPlaylist.size() : (int)m_mainRows.size();
    if (row < li)
        return RowToSectionPosition(m_leadInRows, row, m_leadIn.size());
    if (row < li + mi)
        return m_leadIn.size() + RowToSectionPosition(m_mainRows, row - li, m_mainPlaylist.size());
    return m_leadIn.size() + m_mainPlaylist.size() + RowToSectionPosition(m_leadOutRows, row - li - mi, m_leadOut.size());
}

std::shared_ptr<Playlist> Playlist::CurrentIfNotThis(void) {
    std::shared_ptr<Playlist> cur = Player::INSTANCE.PlaylistSnapshot();
    if (cur && cur.get() != this)
        return cur;
    return nullptr;
}

// Re-entrant Restart/Next/Prev Item: a command entry for one of them runs
// inside its own StartPlaying() frame (Start()/Process() are on the stack).
// Inline, RestartItem() restarted that same command entry, which ran
// RestartItem() again, until the main thread's stack overflowed; Next and Prev
// did the same whenever they landed back on the entry itself (the only entry
// of a repeating playlist, Prev on the first). Defer like StopNow(): the
// outermost guard replays it against whatever playlist is current then, so an
// entry that restarts itself is a drain cascade, which
// MAX_NOTIFICATION_CASCADE bounds, rather than recursion.
static bool DeferIfReentrant(const char* what, void (Playlist::*fn)(void)) {
    if (tl_transitionDepth <= 1) {
        return false;
    }
    LogDebug(VB_PLAYLIST, "Playlist::%s() re-entrant (depth %d) — deferring until current transition completes\n",
             what, tl_transitionDepth);
    QueuePlaylistNotification([fn]() {
        std::shared_ptr<Playlist> cur = Player::INSTANCE.PlaylistSnapshot();
        if (cur) {
            ((*cur).*fn)();
        }
    });
    return true;
}

void Playlist::RestartItem(void) {
    LogDebug(VB_PLAYLIST, "RestartItem called for '%s'\n", GetPlaylistName().c_str());
    PlaylistTransitionGuard guard;
    if (DeferIfReentrant("RestartItem", &Playlist::RestartItem)) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->RestartItem();
    }
    if (m_status == FPP_STATUS_IDLE) {
        return;
    }
    if (m_status != FPP_STATUS_PLAYLIST_PLAYING) {
        return;
    }
    
    // Clear global pause state when manually navigating
    m_shouldStartGlobalPause = false;
    m_isInGlobalPause = false;
    m_loopHoldUntilMS = 0;
    
    int pos = GetPosition() - 1;
    PlaylistEntryBase* entry = CurrentEntry();
    if (entry && entry->IsPlaying())
        entry->Stop();

    m_sectionPosition = 0;
    m_startPosition = pos;
    Start();
}

// End the current entry, for Process() to move on from.  It may not have
// started yet: during the global pause, and while a playlist of instant items
// holds its next pass, the current entry is the one still waiting.  That one has
// nothing to stop and is only marked finished, or Process() would wait for it.
static void StopOrSkipEntry(PlaylistEntryBase* entry) {
    if (!entry) {
        return;
    }
    if (entry->IsPlaying()) {
        entry->Stop();
    } else {
        entry->PlaylistEntryBase::Stop();
    }
}

void Playlist::NextItem(void) {
    LogDebug(VB_PLAYLIST, "NextItem called for '%s'\n", GetPlaylistName().c_str());
    PlaylistTransitionGuard guard;
    if (DeferIfReentrant("NextItem", &Playlist::NextItem)) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->NextItem();
    }
    if (m_status == FPP_STATUS_IDLE) {
        return;
    }
    // Next works while stopping too.
    bool stoppingInLeadIn = IsStoppingGracefullyIn("LeadIn");
    bool stoppingInMain = IsStoppingGracefullyIn("MainPlaylist");
    bool stoppingInLeadOut = IsStoppingGracefullyIn("LeadOut");
    bool stoppingAfterLoopInMain = stoppingInMain &&
                                   (m_status == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP);
    if (m_status != FPP_STATUS_PLAYLIST_PLAYING && !stoppingInLeadIn && !stoppingInMain &&
        !stoppingInLeadOut) {
        return;
    }
    
    // The current entry hasn't started yet
    const bool waiting = m_isInGlobalPause || m_loopHoldUntilMS;

    // Clear global pause state when manually navigating
    m_shouldStartGlobalPause = false;
    m_isInGlobalPause = false;
    m_loopHoldUntilMS = 0;
    m_requestedItem = -1;

    if ((stoppingInLeadIn || stoppingInMain) && (m_status == FPP_STATUS_STOPPING_GRACEFULLY)) {
        // Stop Gracefully skips the rest of the lead-in and the main playlist
        // once this entry ends: end it now, and Process() goes on to the
        // lead-out (or idle).
        StopOrSkipEntry(CurrentEntry());
        return;
    }

    bool somewhereToGo = true;
    int pos = GetPosition();
    if (m_currentSectionStr == "LeadIn") {
        if ((pos < m_leadIn.size()) ||
            (m_mainPlaylist.size()) ||
            (m_leadOut.size())) {
            // as long as we have somewhere to go then go to next
            pos++;
        } else {
            // nowhere to go, stop playlist
            somewhereToGo = false;
        }
    } else if (m_currentSectionStr == "MainPlaylist") {
        if (pos < (m_leadIn.size() + m_mainPlaylist.size())) {
            // if not at end of main go to next item
            pos++;
        } else if (m_repeat && !stoppingAfterLoopInMain) {
            // if at end of main and repeating, go to first item in main
            // (stopping after the loop, this was the loop's last item)
            pos = m_leadIn.size() + 1;
        } else if (m_leadOut.size()) {
            // if at end of main and non-repeating, go to first in LeadOut
            pos++;
        } else {
            // nowhere to go, stop playlist
            somewhereToGo = false;
        }
    } else if (m_currentSectionStr == "LeadOut") {
        if (pos < (m_leadIn.size() + m_mainPlaylist.size() + m_leadOut.size())) {
            // more in leadOut so go to next
            pos++;
        } else {
            // nowhere to go, stop playlist
            somewhereToGo = false;
        }
    } else {
        return;
    }

    PlaylistEntryBase* entry = CurrentEntry();
    if (!somewhereToGo && waiting && dynamic_cast<PlaylistEntryBranch*>(entry)) {
        // Only its test tells whether a waiting Branch has somewhere to go, so
        // run it (pos is still its own), as Next during the item before it
        // does.  Skipped, it would send Process() where it went the last time.
        somewhereToGo = true;
    }

    // With nowhere to go, Process() ends the playlist.
    StopOrSkipEntry(entry);

    if (somewhereToGo) {
        pos--;
        m_sectionPosition = 0;
        m_startPosition = pos;
        StartInternal(stoppingInLeadIn || stoppingInLeadOut || stoppingAfterLoopInMain);
    }
}

/*
 *
 */
void Playlist::PrevItem(void) {
    LogDebug(VB_PLAYLIST, "PrevItem called for '%s'\n", GetPlaylistName().c_str());
    PlaylistTransitionGuard guard;
    if (DeferIfReentrant("PrevItem", &Playlist::PrevItem)) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->PrevItem();
    }
    if (m_status == FPP_STATUS_IDLE) {
        return;
    }
    // While stopping, Prev works only in the lead-out.
    bool stoppingInLeadOut = IsStoppingGracefullyIn("LeadOut");
    if (m_status != FPP_STATUS_PLAYLIST_PLAYING && !stoppingInLeadOut) {
        return;
    }
    
    // Clear global pause state when manually navigating
    m_shouldStartGlobalPause = false;
    m_isInGlobalPause = false;
    m_loopHoldUntilMS = 0;
    m_requestedItem = -1;
    
    int pos = GetPosition();
    if ((m_currentSectionStr == "LeadIn") ||
        (m_currentSectionStr == "LeadOut")) {
        // No repeat on LeadIn/Out so just go to previous item; while stopping,
        // not back out of the lead-out into the main playlist
        int first = stoppingInLeadOut ? (m_leadIn.size() + m_mainPlaylist.size() + 1) : 1;
        if (pos > first)
            pos--;
    } else if (m_currentSectionStr == "MainPlaylist") {
        if (pos > (m_leadIn.size() + 1)) {
            // If not first item in Main, go to prev item
            pos--;
        } else if (m_repeat) {
            // if first item in main and repeating, go to end of main
            pos = m_leadIn.size() + m_mainPlaylist.size();
        } else if (m_leadIn.size()) {
            // if first item in main and non-repeating go to end of LeadIn
            pos = m_leadIn.size();
        }
    }

    PlaylistEntryBase* entry = CurrentEntry();
    if (entry && entry->IsPlaying())
        entry->Stop();

    m_sectionPosition = 0;
    m_startPosition = pos - 1;
    StartInternal(stoppingInLeadOut);
}

bool Playlist::IsStoppingGracefullyIn(const char* section) {
    return ((m_status == FPP_STATUS_STOPPING_GRACEFULLY) ||
            (m_status == FPP_STATUS_STOPPING_GRACEFULLY_AFTER_LOOP)) &&
           (m_currentSectionStr == section);
}

PlaylistEntryBase* Playlist::CurrentEntry(void) {
    if (m_currentSection == nullptr || m_sectionPosition >= (int)m_currentSection->size())
        return nullptr;

    return m_currentSection->at(m_sectionPosition);
}

/*
 *
 */
int Playlist::GetPosition(void) {
    // Read from status, restart and sync paths on other threads; the sections
    // and m_currentSectionStr change under this lock.
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    int result = 0;

    if (m_status == FPP_STATUS_IDLE)
        return result;

    if (m_currentSectionStr == "LeadIn")
        return m_sectionPosition + 1;

    if (m_currentSectionStr == "MainPlaylist")
        return m_leadIn.size() + m_sectionPosition + 1;

    if (m_currentSectionStr == "LeadOut")
        return m_leadIn.size() + m_mainPlaylist.size() + m_sectionPosition + 1;

    return result;
}

/*
 * 0-based position a restart should resume this playlist at: the current
 * entry if it still has work left, the one after it if it does not.
 *
 * Resuming AT an entry that has already done its work replays it.  For a
 * command entry that is the command that asked for the restart ("Restart
 * FPPD", "Switch To Player Mode"), so the new fppd runs it again and restarts
 * in a loop for the rest of the schedule window.  That entry is not yet marked
 * finished -- Process() only does that on the next main-loop pass, and the
 * restart ends the loop first -- so a completed command counts as finished
 * here too.
 *
 * The position is counted in the playlist FILE, which is what the restarted
 * fppd loads.  A playlist that was itself given a start and end item (an
 * Insert Playlist range) was loaded with every entry before the start trimmed
 * off (see Load()), so GetPosition() counts from the trimmed start; add the
 * trimmed entries back or a second restart resumes too early.
 *
 * A position past the end is wrapped back to the start by Start().
 */
int Playlist::GetResumePosition(void) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    bool done = false;
    PlaylistEntryBase* entry = CurrentEntry();
    if (entry) {
        PlaylistEntryCommand* cmdEntry = dynamic_cast<PlaylistEntryCommand*>(entry);
        if (entry->IsFinished() || (cmdEntry && cmdEntry->CommandDone())) {
            done = true;
        }
    }

    const std::vector<int>& rows = CurrentSectionRows();
    if (rows.empty() || !m_currentSection || (m_status == FPP_STATUS_IDLE)) {
        // No row table (not loaded from a playlist file): positions are rows.
        int pos = GetPosition() - 1;
        if (m_loadStartPos > 0) {
            pos += m_loadStartPos;
        }
        return done ? pos + 1 : pos;
    }

    // The row of the file this entry came from, counted across the whole
    // playlist.  It used to be the loaded position plus the trimmed rows,
    // which mixed the two once a sub-playlist row had expanded into several
    // entries.  Resuming inside a sub-playlist restarts that sub-playlist: a
    // row is as fine as a position in the file can be.
    int pos = m_sectionPosition + (done ? 1 : 0);
    int base = 0;
    int loadedBase = 0;
    if (m_currentSection == &m_mainPlaylist) {
        base = m_leadInRows.size();
        loadedBase = m_leadIn.size();
    } else if (m_currentSection == &m_leadOut) {
        base = m_leadInRows.size() + m_mainRows.size();
        loadedBase = m_leadIn.size() + m_mainPlaylist.size();
    }
    int row = (int)rows.size();
    if (pos < (int)m_currentSection->size()) {
        // The row table is in load order, and a random playlist's main
        // section is shuffled: go by where the entry was loaded, not by its
        // index, or the resume lands on whichever entry was loaded at that
        // index -- one that may already have played.
        int loadedPos = (*m_currentSection)[pos]->GetPositionInPlaylist() - loadedBase;
        row = SectionPositionToRow(rows, loadedPos);
    }
    return base + row;
}

/*
 *
 */
int Playlist::GetSize(void) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (m_status == FPP_STATUS_IDLE)
        return 0;

    return m_leadIn.size() + m_mainPlaylist.size() + m_leadOut.size();
}

/*
 *
 */
Json::Value Playlist::GetCurrentEntry(void) {
    Json::Value result;

    if (m_status == FPP_STATUS_IDLE)
        return result;

    PlaylistEntryBase* entry = CurrentEntry();
    if (entry)
        result = entry->GetConfig();

    return result;
}
static void GetFilenames(PlaylistEntryBase* entry, std::string& seq, std::string& med) {
    PlaylistEntrySequence* se = dynamic_cast<PlaylistEntrySequence*>(entry);
    PlaylistEntryMedia* me = dynamic_cast<PlaylistEntryMedia*>(entry);
    PlaylistEntryBoth* be = dynamic_cast<PlaylistEntryBoth*>(entry);
    if (se) {
        seq = se->GetSequenceName();
    }
    if (me) {
        med = me->GetMediaName();
    }
    if (be) {
        seq = be->GetSequenceName();
        med = be->GetMediaName();
    }
}

void Playlist::GetFilenamesForPos(int pos, std::string& seq, std::string& med) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    for (auto& a : m_leadIn) {
        if (a->GetPositionInPlaylist() == pos) {
            GetFilenames(a, seq, med);
            return;
        }
    }
    for (auto& a : m_mainPlaylist) {
        if (a->GetPositionInPlaylist() == pos) {
            GetFilenames(a, seq, med);
            return;
        }
    }
    for (auto& a : m_leadOut) {
        if (a->GetPositionInPlaylist() == pos) {
            GetFilenames(a, seq, med);
            return;
        }
    }
}

int Playlist::FindPosForMS(uint64_t& t, bool itemDefinedOnly) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    if (itemDefinedOnly) {
        PlaylistEntryBase* bestOption = nullptr;
        uint64_t diff = 0xFFFFFFFFFFL;
        for (auto& a : m_leadIn) {
            if (a->GetTimeCode() < t) {
                uint64_t d2 = t - a->GetTimeCode();
                if (d2 < diff) {
                    diff = d2;
                    bestOption = a;
                }
            }
        }
        for (auto& a : m_mainPlaylist) {
            if (a->GetTimeCode() < t) {
                uint64_t d2 = t - a->GetTimeCode();
                if (d2 < diff) {
                    diff = d2;
                    bestOption = a;
                }
            }
        }
        for (auto& a : m_leadOut) {
            if (a->GetTimeCode() < t) {
                uint64_t d2 = t - a->GetTimeCode();
                if (d2 < diff) {
                    diff = d2;
                    bestOption = a;
                }
            }
        }
        if (bestOption) {
            t -= bestOption->GetTimeCode();
            return bestOption->GetPositionInPlaylist();
        }
    } else {
        for (auto& a : m_leadIn) {
            uint64_t i = a->GetLengthInMS();
            if (t < i) {
                return a->GetPositionInPlaylist();
            }
            t -= i;
        }
        for (auto& a : m_mainPlaylist) {
            uint64_t i = a->GetLengthInMS();
            if (t < i) {
                return a->GetPositionInPlaylist();
            }
            t -= i;
        }
        for (auto& a : m_leadOut) {
            uint64_t i = a->GetLengthInMS();
            if (t < i) {
                return a->GetPositionInPlaylist();
            }
            t -= i;
        }
    }
    t = 0;
    return -1;
}

uint64_t Playlist::GetCurrentPosInMS() {
    int pos = 0;
    uint64_t posms;
    return GetCurrentPosInMS(pos, posms, false);
}
uint64_t Playlist::GetCurrentPosInMS(int& position, uint64_t& posms, bool itemDefinedOnly) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    position = -1;
    posms = 0;
    if (m_status == FPP_STATUS_IDLE) {
        return 0;
    }
    PlaylistEntryBase* entry = CurrentEntry();
    if (entry == nullptr) {
        return 0;
    }
    position = entry->GetPositionInPlaylist();
    posms = entry->GetElapsedMS();
    if (itemDefinedOnly) {
        int pos = entry->GetTimeCode();
        if (pos >= 0) {
            return pos + posms;
        } else {
            posms = 0;
            return 0;
        }
    }

    uint64_t pos = 0;
    for (int x = 0; x < m_sectionPosition; x++) {
        pos += m_currentSection->at(x)->GetLengthInMS();
    }
    pos += posms;
    // if we aren't in the LeadIn, add the time of the LeadIn
    if (m_currentSectionStr != "LeadIn") {
        for (auto& a : m_leadIn) {
            pos += a->GetLengthInMS();
        }
    } else {
        return pos;
    }
    if (m_currentSectionStr != "MainPlaylist") {
        // must be in the leadOut, add the main list length
        for (auto& a : m_mainPlaylist) {
            pos += a->GetLengthInMS();
        }
    }
    return pos;
}
uint64_t Playlist::GetPosStartInMS(int pos) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    uint64_t ms = 0;

    for (auto& a : m_leadIn) {
        if (a->GetPositionInPlaylist() == pos) {
            return ms;
        }
        ms += a->GetLengthInMS();
    }
    for (auto& a : m_mainPlaylist) {
        if (a->GetPositionInPlaylist() == pos) {
            return ms;
        }
        ms += a->GetLengthInMS();
    }
    for (auto& a : m_leadOut) {
        if (a->GetPositionInPlaylist() == pos) {
            return ms;
        }
        ms += a->GetLengthInMS();
    }
    return ms;
}

Json::Value Playlist::GetMqttStatusJSON(void) {
    // this is called on background thread, need to lock
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);

    Json::Value result;
    result["status"] = PlaylistStatusToString(m_status); // Works because single playlist
    Json::Value playlistArray = Json::Value(Json::arrayValue);

    PlaylistEntryBase* entry = (m_status != FPP_STATUS_IDLE) ? CurrentEntry() : nullptr;
    if (entry) {
        Json::Value entryArray = Json::Value(Json::arrayValue);
        Json::Value playlist;
        // Only one entry right now.
        Json::Value playlistEntry = entry->GetMqttStatus();
        entryArray.append(playlistEntry);

        playlist["name"] = m_name;
        playlist["repeat"] = m_repeat.load();
        playlist["description"] = m_desc;
        playlist["currentItems"] = entryArray;
        playlistArray.append(playlist);
    }

    result["activePlaylists"] = playlistArray;
    return result;
}

void Playlist::GetCurrentStatus(Json::Value& result) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    // The caller took its snapshot of the current playlist before it got our
    // lock, and the player can have moved on in between.  When an inserted
    // playlist ends, SetIdle() goes idle, clears the name and entries, and
    // hands the player back to the playlist it interrupted, all under our
    // lock: a read waiting for it then found an idle playlist with no name
    // while the show carried on.  Read the playlist that is current now, as
    // the commands do.  Our lock is let go first, so the forward takes only
    // the lock a fresh read would take.
    if (std::shared_ptr<Playlist> cur = CurrentIfNotThis()) {
        lck.unlock();
        return cur->GetCurrentStatus(result);
    }
    // Under the same lock as the fields below, so "status" describes the same
    // playlist at the same moment they do.
    result["status"] = (int)m_status.load();
    if (m_status == FPP_STATUS_IDLE || m_currentSection == nullptr) {
        result["repeat_mode"] = "0";
        result["current_playlist"]["description"] = "";
        result["current_playlist"]["playlist"] = "";
        result["current_playlist"]["count"] = "0";
        result["current_playlist"]["index"] = "0";
        result["current_playlist"]["type"] = "";
        result["current_playlist"]["generated"] = false;

        result["current_sequence"] = "";
        result["current_song"] = "";
        result["seconds_played"] = "0";
        result["seconds_remaining"] = "0";
        result["time_elapsed"] = "00:00";
        result["time_remaining"] = "00:00";
        
        // Still provide global pause and random info even when idle
        result["global_pause"]["configured"] = m_globalPauseBetweenSequencesMS > 0;
        result["global_pause"]["duration_ms"] = m_globalPauseBetweenSequencesMS;
        result["global_pause"]["active"] = false; // Always false when idle
        result["random"] = m_random;
        return;
    }

    std::string plname = m_name;
    result["repeat_mode"] = m_repeat.load();
    result["current_playlist"]["description"] = m_desc;
    result["current_playlist"]["count"] = std::to_string(GetSize());
    result["current_playlist"]["index"] = std::to_string(GetPosition());

    result["random"] = m_random;

    // Global pause between sequences status
    result["global_pause"]["configured"] = m_globalPauseBetweenSequencesMS > 0;
    result["global_pause"]["duration_ms"] = m_globalPauseBetweenSequencesMS;
    result["global_pause"]["active"] = m_isInGlobalPause;
    if (m_isInGlobalPause && m_globalPauseBetweenSequencesMS > 0) {
        long long elapsed = GetMonotonicTimeMS() - m_globalPauseStartTime;
        long long remaining = m_globalPauseBetweenSequencesMS - elapsed;
        if (remaining < 0) remaining = 0;
        result["global_pause"]["elapsed_ms"] = static_cast<Json::Int64>(elapsed);
        result["global_pause"]["remaining_ms"] = static_cast<Json::Int64>(remaining);
        result["global_pause"]["remaining_seconds"] = static_cast<Json::Int64>((remaining + 999) / 1000); // Round up
    }

    // CurrentEntry() returns null while the playlist is between items --
    // Process() parks m_sectionPosition at exactly the section size when
    // advancing past the end of a section, and checks for that state rather
    // than treating it as invalid.  Indexing unguarded here would throw
    // std::out_of_range out of the /api/fppd/status handler on a drogon I/O
    // thread, which aborts fppd; treat "no current entry" as the null case
    // the code below already handles.
    PlaylistEntryBase* ple = CurrentEntry();
    std::string type;
    if (ple) {
        type = ple->GetType();
    }

    while (type == "dynamic") {
        PlaylistEntryDynamic* dyn = dynamic_cast<PlaylistEntryDynamic*>(ple);
        ple = dyn->GetCurrentEntry();
        if (ple) {
            type = ple->GetType();
        } else {
            type = "unknown";
        }
    }

    plname = plname.substr(plname.find_last_of("\\/") + 1);
    if (endsWith(plname, ".json")) {
        plname = plname.substr(0, plname.find_last_of("."));
    }
    result["current_playlist"]["playlist"] = plname;
    result["current_playlist"]["type"] = type;
    result["current_playlist"]["generated"] = m_generatedOnTheFly;

    if (ple) {
        // Check if we're currently in a global pause - if so, show pause progress instead of item progress
        if (m_isInGlobalPause && m_globalPauseBetweenSequencesMS > 0) {
            // Show global pause progress
            long long elapsed = GetMonotonicTimeMS() - m_globalPauseStartTime;
            long long remaining = m_globalPauseBetweenSequencesMS - elapsed;
            if (remaining < 0) remaining = 0;
            
            int secsElapsed = (int)(elapsed / 1000);
            int secsRemaining = (int)(remaining / 1000);
            
            result["current_sequence"] = "Global Pause";
            result["current_song"] = "";
            result["seconds_played"] = std::to_string(secsElapsed);
            result["seconds_elapsed"] = std::to_string(secsElapsed);
            result["milliseconds_elapsed"] = static_cast<Json::Int64>(elapsed);
            result["seconds_remaining"] = std::to_string(secsRemaining);
            result["time_elapsed"] = secondsToTime(secsElapsed);
            result["time_remaining"] = secondsToTime(secsRemaining);
        } else {
            // Normal item progress.  A finished entry has played out and this
            // playlist has not moved past it yet: an inserted playlist took
            // over the player while this read waited for our lock, or an
            // insert has just handed the player back and our next Process()
            // has not advanced.  Its media is closed by then, so
            // GetElapsedMS() says 0 and the entry read as restarted with its
            // whole length to go; the global sequence fields below belong to
            // whatever plays next.  Report it at its end instead.
            const bool finished = ple->IsFinished();
            int msecs = finished ? ple->GetLengthInMS() : ple->GetElapsedMS();
            int secsElapsed = (int)(msecs / 1000);
            int secsRemaining = finished ? 0 : (int)((ple->GetLengthInMS() - ple->GetElapsedMS()) / 1000);
            
            std::string currentSeq;
            std::string currentSong;
            if (type == "media") {
                PlaylistEntryMedia* med = dynamic_cast<PlaylistEntryMedia*>(ple);
                currentSong = med->GetMediaName();
            } else if (type == "both") {
                PlaylistEntryBoth* both = dynamic_cast<PlaylistEntryBoth*>(ple);
                currentSeq = both->GetSequenceName();
                currentSong = both->GetMediaName();
            } else if (type == "sequence") {
                PlaylistEntrySequence* seq = dynamic_cast<PlaylistEntrySequence*>(ple);
                currentSeq = seq->GetSequenceName();
                if (!finished) {
                    secsElapsed = sequence->m_seqMSElapsed / 1000;
                    secsRemaining = sequence->m_seqMSRemaining / 1000;
                }
            } else if (type == "script") {
                PlaylistEntryScript* scr = dynamic_cast<PlaylistEntryScript*>(ple);
                currentSeq = scr->GetScriptName();
            }
            result["current_sequence"] = currentSeq;
            result["current_song"] = currentSong;
            result["seconds_played"] = std::to_string(secsElapsed);
            result["seconds_elapsed"] = std::to_string(secsElapsed);
            result["milliseconds_elapsed"] = msecs;
            result["seconds_remaining"] = std::to_string(secsRemaining);
            result["time_elapsed"] = secondsToTime(secsElapsed);
            result["time_remaining"] = secondsToTime(secsRemaining);
        }
    } else {
        // No current entry (between items, or a dynamic entry with nothing
        // resolved).  Emit the same placeholders the idle branch above uses so
        // the status JSON keeps a stable shape for API consumers.
        result["current_sequence"] = "";
        result["current_song"] = "";
        result["seconds_played"] = "0";
        result["seconds_remaining"] = "0";
        result["time_elapsed"] = "00:00";
        result["time_remaining"] = "00:00";
    }

    std::list<std::string> parents;
    GetParentPlaylistNames(parents);
    if (!parents.empty()) {
        for (auto& n : parents) {
            result["breadcrumbs"].append(n);
        }
    }
}
int Playlist::GetLevelCount() {
    int levels = 1;
    for (std::shared_ptr<Playlist> par = m_parent.load(); par; par = par->m_parent.load()) {
        levels++;
    }
    return levels;
}
void Playlist::GetParentPlaylistNames(std::list<std::string>& names) {
    if (std::shared_ptr<Playlist> par = m_parent.load()) {
        par->GetParentPlaylistNames(names);
        names.push_back(par->GetPlaylistName());
    }
}

/*
 *
 */
Json::Value Playlist::GetInfo(void) {
    Json::Value result;
    GetInfo(result);
    return result;
}

void Playlist::GetInfo(Json::Value& result) {
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    result["currentState"] = PlaylistStatusToString(m_status);
    if (m_status == FPP_STATUS_IDLE) {
        result["name"] = "";
        result["desc"] = "";
        result["repeat"] = 0;
        result["loop"] = 0;
        result["loopCount"] = 0;
        result["random"] = 0;
        result["blankAtEnd"] = 0;
        result["size"] = 0;
    } else {
        result["name"] = m_name;
        result["desc"] = m_desc;
        result["repeat"] = m_repeat.load();
        result["loop"] = m_loop.load();
        result["loopCount"] = m_loopCount;
        result["random"] = m_random;
        result["blankAtEnd"] = m_blankAtEnd;
        result["size"] = GetSize();
    }
    result["currentEntry"] = GetCurrentEntry();
}

/*
 *
 */
std::string Playlist::GetConfigStr(void) {
    return SaveJsonToString(GetConfig());
}

/*
 *
 */
Json::Value Playlist::GetConfig(void) {
    Json::Value result;
    std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
    GetInfo(result);

    if (m_leadIn.size()) {
        result["leadIn"] = Json::Value(Json::arrayValue);
        Json::Value& jsonArray = result["leadIn"];
        for (int c = 0; c < m_leadIn.size(); c++) {
            jsonArray.append(m_leadIn[c]->GetConfig());
        }
    }

    if (m_mainPlaylist.size()) {
        result["mainPlaylist"] = Json::Value(Json::arrayValue);
        Json::Value& jsonArray = result["mainPlaylist"];
        for (int c = 0; c < m_mainPlaylist.size(); c++) {
            jsonArray.append(m_mainPlaylist[c]->GetConfig());
        }
    }

    if (m_leadOut.size()) {
        result["leadOut"] = Json::Value(Json::arrayValue);
        Json::Value& jsonArray = result["leadOut"];
        for (int c = 0; c < m_leadOut.size(); c++) {
            jsonArray.append(m_leadOut[c]->GetConfig());
        }
    }

    m_configTime = time(NULL);
    result["configTime"] = (Json::UInt64)m_configTime;

    result["random"] = m_random;
    result["globalPauseBetweenSequencesMS"] = m_globalPauseBetweenSequencesMS;

    result["playlistInfo"] = m_playlistInfo;
    m_config = result;

    return result;
}

/*
 *
 */
int Playlist::MQTTHandler(std::string topic, std::string msg) {
    LogDebug(VB_PLAYLIST, "Playlist::MQTTHandler('%s', '%s') while playing '%s'\n",
             topic.c_str(), msg.c_str(), GetPlaylistName().c_str());

    // note the leading /set/playlist will be removed from topic by now

    int pos = topic.find("/");
    if (pos == std::string::npos) {
        LogWarn(VB_PLAYLIST, "Ignoring Invalid playlist topic: playlist/%s\n",
                topic.c_str());
        return 0;
    }
    std::string newPlaylistName = topic.substr(0, pos);
    std::string topicEnd = topic.substr(pos);

    /*
     * NOTE: This because multiple playlist are not supported, the newPlaylistname value
     * is only considered when starting a playlist.  All other actions will
     * apply to the current running playlist even if the names don't match
     */

    // Stops go through the Player, as the API's and the commands' do, so the
    // force-stop is recorded and the scheduler does not start the playlist
    // straight back up.
    // ALLPLAYLIST should be checked first to avoid name colision.
    if (topic == "ALLPLAYLISTS/stop/now") {
        Player::INSTANCE.StopNow(1);

    } else if (topic == "ALLPLAYLISTS/stop/graceful") {
        Player::INSTANCE.StopGracefully(1);

    } else if (topic == "ALLPLAYLISTS/stop/afterloop") {
        Player::INSTANCE.StopGracefully(1, 1);

    } else if (topicEnd == "/next") {
        NextItem();

    } else if (topicEnd == "/prev") {
        PrevItem();

    } else if (topicEnd == "/repeat") {
        SetRepeat(atoi(msg.c_str()));

    } else if (topicEnd == "/startPosition") {
        SetNextItem(msg);

    } else if (topicEnd == "/stop/now") {
        Player::INSTANCE.StopNow(1);

    } else if (topicEnd == "/stop/graceful") {
        Player::INSTANCE.StopGracefully(1);

    } else if (topicEnd == "/stop/afterloop") {
        Player::INSTANCE.StopGracefully(1, 1);

        // These three are depgrecated and should be removed
    } else if (topic == "name/set") {
        LogInfo(VB_CONTROL, "playlist/%s is deprecated and will be removed in a future release\n",
                topic.c_str());
        // On the MQTT thread: the playlist thread moves m_sectionPosition
        // under the lock as it advances.
        int position;
        {
            std::unique_lock<std::recursive_mutex> lck(m_playlistMutex);
            position = m_sectionPosition;
        }
        Play(msg, position, m_repeat);

    } else if (topic == "repeat/set") {
        LogInfo(VB_PLAYLIST, "playlist/%s is deprecated and will be removed in a future release\n",
                topic.c_str());
        SetRepeat(atoi(msg.c_str()));

    } else if (topic == "sectionPosition/set") {
        LogInfo(VB_PLAYLIST, "playlist/%s is deprecated and will be removed in a future release\n",
                topic.c_str());
        SetNextItem(msg);

    } else {
        LogWarn(VB_PLAYLIST, "Ignoring Invalid playlist topic: playlist/%s\n", topic.c_str());
        return 0;
    }

    return 1;
}

/*
 *
 */
std::string Playlist::ReplaceMatches(std::string in) {
    std::string out = in;

    LogDebug(VB_PLAYLIST, "In: '%s'\n", in.c_str());

    // FIXME, Playlist

    LogDebug(VB_PLAYLIST, "Out: '%s'\n", out.c_str());

    return out;
}

/*
 * Helper method to start playing an entry, handling global pause between sequences
 */
void Playlist::StartPlayingWithGlobalPause(PlaylistEntryBase* entry) {
    if (m_shouldStartGlobalPause && m_globalPauseBetweenSequencesMS > 0) {
        LogDebug(VB_PLAYLIST, "Starting global pause between sequences for %d ms before next item\n", m_globalPauseBetweenSequencesMS);
        m_shouldStartGlobalPause = false;
        m_isInGlobalPause = true;
        m_globalPauseStartTime = GetMonotonicTimeMS();
        // Don't start the entry yet, it will be started when the pause completes
    } else {
        // No global pause needed, start immediately
        entry->StartPlayingOrFinish();
    }
}
