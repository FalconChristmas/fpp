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

// PLUGIN API: native plugins compile against this header and are loaded with
// dlopen().
//   - Plugins use the global `sequence` and call its methods by symbol
//     (SendBlankingData, ...), and rely on FPPD_MAX_CHANNELS.
// Data layout here is NOT plugin ABI, so members can change freely. Changing
// or removing a signature a plugin calls is: keep the old one as an overload
// (as Timers::addPeriodicTimer does) or bump FPP_PLUGIN_API_VERSION in
// Plugin.h. See .claude/PLUGIN-ABI.md for which plugins use what.

#include <stdio.h>
#include <string>

#include <atomic>
#include <condition_variable>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "AtomicSharedPtr.h"
#include "fseq/FSEQFile.h"

#define FPPD_MAX_CHANNELS (8192 * 1024)
#define DATA_DUMP_SIZE 28

// reserve 4 channels of 0 and 4 channels of 0xFF for indexes
// that require one or the other
#define FPPD_OFF_CHANNEL FPPD_MAX_CHANNELS
#define FPPD_WHITE_CHANNEL (FPPD_MAX_CHANNELS + 4)
#define FPPD_MAX_CHANNEL_NUM (FPPD_WHITE_CHANNEL + 4)

class Sequence {
public:
    Sequence();
    ~Sequence();

    int IsSequenceRunning(void);
    int IsSequenceRunning(const std::string& filename);
    int OpenSequenceFile(const std::string& filename, int startFrame = 0, int startSecond = -1);
    void StartSequence(const std::string& filename, int startFrame);
    void StartSequence();
    void ProcessSequenceData(int ms);
    void SeekSequenceFile(int frameNumber);
    // Takes the channel output thread's pending frame skip and seeks that
    // many frames on from the frame being output.  Under m_sequenceLock, which
    // every open holds while it cancels the pending skip, so a skip counted
    // from one open's position is never applied to the next: a remote's stale
    // sync packet from the last play-through of the same file used to jump the
    // next one to its end.
    void SkipFrames(std::atomic_int& skip);
    void ReadSequenceData(bool forceFirstFrame = false);
    // The output thread's read.  It takes FramesLoaded() before it sends and
    // passes it here after: the next frame is read only if m_seqData still
    // holds the one it sent.  An open loads the first frame itself, and an
    // output pass already under way (an effect, an overlay, always-transmit,
    // the idle pass after startup) sent what was there before; reading on
    // from there put the second frame over the first before it went out.
    uint64_t FramesLoaded() const { return m_framesLoaded.load(std::memory_order_acquire); }
    void ReadNextSequenceData(uint64_t framesLoadedAtSend);
    void SendSequenceData(void);
    void SendBlankingData(void);
    void CloseIfOpen(const std::string& filename);
    void CloseSequenceFile(void);
    // Every OpenSequenceFile() starts a new generation.  Closing by
    // generation closes the file only if no other has been opened since:
    // a sequence left to play out the end of its song's sound
    // (PlaylistEntrySequence::StopAfter()) must not close the next one.
    uint64_t OpenGeneration();
    void CloseSequenceFileIfStill(uint64_t generation);
    void ToggleSequencePause(void);
    void SingleStepSequence(void);
    void SingleStepSequenceBack(void);
    int SequenceIsPaused(void);

    // Keep the current frame on every channel output with the sequence left
    // open, until ReleaseSequenceHold() or the sequence is closed.  Unlike
    // ToggleSequencePause(), it belongs to a paused playlist: the pause toggle
    // and the single steps do nothing meanwhile.
    // A frameNumber of -1 holds what is currently displayed, any other seeks
    // to that frame; a remote may be a little ahead of its player.
    void HoldSequence(int frameNumber = -1);
    void ReleaseSequenceHold(void);
    // The frame being held, or -1 when not holding
    int GetHeldFrame(void) const { return m_heldFrame; }

    bool hasBridgeData();
    bool isDataProcessed() const { return m_dataProcessed.load(std::memory_order_acquire); }
    void setDataNotProcessed() { m_dataProcessed = false; }

    // Advanced by the output thread every frame and read by status, the
    // playlist and the crash handler from other threads.
    std::atomic_int m_seqMSDuration;
    std::atomic_int m_seqMSElapsed;
    std::atomic_int m_seqMSRemaining;
    char* m_seqData;
    std::string m_seqFilename;

    // Every read of m_seqFilename from a thread that is not holding
    // m_sequenceLock must go through this.  The open/close paths reassign the
    // string, and a reallocating assignment hands a concurrent raw reader a
    // freed buffer; copying under m_seqFilenameLock is the only safe read.
    std::string GetSeqFilenameCopy() const;

    // Run every queued sequence preset now, on the calling thread.  Normally
    // driven by the main-loop timer queuePreset() arms; called directly once
    // during shutdown, because a preset queued in the last loop iteration
    // (a sequence that ended, or a stop command, right as the loop exits) has
    // no later tick to fire on and would otherwise be dropped.  MUST be called
    // with no sequence lock held -- presets run arbitrary commands.
    void drainPendingPresets();

    int GetSeqStepTime() const { return m_seqStepTime; }
    void BlankSequenceData(bool clearBridge = false);

    // expireMS is on the GetMonotonicTimeMS() clock.
    void SetBridgeData(uint8_t* data, int startChannel, int len, uint64_t expireMS);

    // Bridge data arrives in bursts (one recvmmsg drain can be hundreds of
    // packets). WriteBridgeData copies one packet's channels into the bridge
    // buffer without touching the range bookkeeping; CommitBridgeRanges then
    // records all of a burst's ranges under a single lock acquisition.
    // SetBridgeData above is the two combined, for single-packet callers.
    bool WriteBridgeData(uint8_t* data, int startChannel, int len);
    // As above, but instead of raising the generic "while a sequence is
    // running" warning, sets warnDue to true when the data was dropped under
    // Bridge Data Priority "Warn If Sequence Running", for a caller that
    // raises its own naming the sender (the bridge does).
    bool WriteBridgeData(uint8_t* data, int startChannel, int len, bool& warnDue);
    void CommitBridgeRanges(const std::vector<std::pair<uint32_t, uint32_t>>& ranges, uint64_t expireMS);

private:
    void ProcessVariableHeaders();
    void SetLastFrameData(FSEQFile::FrameData* data);

    // A sequence file we are asked to play that isn't present here.  The
    // "does not exist" warning carries a timeout so it clears itself once the
    // player moves on, but a remote gets no second open attempt after the
    // first failure (m_seqFilename is left set, so StartSequence short-circuits),
    // so the warning has to be re-armed from the sync path or it expires while
    // the sequence is still playing on the player.
    void SetMissingSequenceWarning(const std::string& filename, const std::string& warning);
    void RefreshMissingSequenceWarning();
    void ClearMissingSequenceWarning();

    void setBridgePrioritySetting(const std::string& value);
    bool m_prioritize_sequence_over_bridge;
    bool m_warn_if_bridging = false;

    class BridgeRangeData {
    public:
        BridgeRangeData() :
            startChannel(0) {}

        uint32_t startChannel;
        // map of len -> ms when it expires, in MOST cases, this will be a single len (like 512 for e1.31)
        std::map<uint32_t, uint64_t> expires;
    };
    std::map<uint64_t, BridgeRangeData> m_bridgeRanges;
    std::mutex m_bridgeRangesLock;
    uint8_t* m_bridgeData;
    // Mirrors !m_bridgeRanges.empty(); updated wherever the map is modified
    // (under m_bridgeRangesLock) so hasBridgeData() - called several times a
    // frame from both the main loop and the output thread - needs no lock.
    std::atomic<bool> m_hasBridgeRanges{ false };
    // Per-frame scratch for the merge in ProcessSequenceData, kept as a
    // member so its allocation is reused frame to frame.
    std::vector<std::pair<uint32_t, uint32_t>> m_bridgeRangeScratch;

    AtomicSharedPtr<FSEQFile> m_seqFile;

    // 2 while a file opens, 1 once its header is read, 0 when it plays. Set
    // by whichever thread opens or starts the sequence; read by the
    // read-ahead thread, the output thread and status.
    std::atomic_int m_seqStarting;
    int m_seqPaused;
    int m_seqStepTime;
    int m_seqSingleStep;
    int m_seqSingleStepBack;
    float m_seqRefreshRate;
    int m_remoteBlankCount;
    // Set by whichever thread processed the frame (normally the output
    // thread) and cleared by the bridge receive path and sequence loads.
    std::atomic<bool> m_dataProcessed;
    // Frames ReadSequenceData() has put in m_seqData.  Advanced under
    // m_sequenceLock; see ReadNextSequenceData().
    std::atomic<uint64_t> m_framesLoaded{ 0 };
    int m_numSeek;

    int m_blankBetweenSequences;

    // A sequence that played to its end, until the next open.  Guarded by
    // m_sequenceLock.  A remote whose copy is shorter than the master's
    // finishes first, and every later sync packet for it used to reopen the
    // file at a frame past its end -- several reopens a second, each firing
    // SEQUENCE_STARTED/STOPPED, until the master stopped.
    std::string m_endedSeqFilename;
    // Sync packets for the ended sequence are ignored only from this frame
    // on: the last two seconds of our copy, or past its end.  One asking for
    // an earlier frame means we ended early (a stale sync packet from the
    // previous play-through of the same file jumped us to the end), and it
    // reopens the file there, as remotes did before m_endedSeqFilename.
    int m_endedSeqIgnoreFrom = 0;

    // The name the sequence was opened as -- the master's name for it -- even
    // when a remote is playing fallback.fseq in its place.  m_seqFilename names
    // the file actually playing; sync packets and stop packets carry this one.
    // Matching sync against m_seqFilename alone meant a fallback never took the
    // master's position (so the output thread gave up after two seconds) and
    // was never stopped by the master's stop.  Guarded by m_sequenceLock.
    std::string m_seqSyncName;

    // Bumped by every OpenSequenceFile() under m_sequenceLock.  The open drops
    // that lock while it sends the MultiSync open packet; if another open ran
    // in that window, the older one stands down instead of replacing the newer
    // file with its own (leaving the newer one's caches and triggers behind).
    uint64_t m_openGeneration = 0;

    // Both guarded by m_sequenceLock.
    std::string m_missingSeqFilename;
    std::string m_missingSeqWarning;

    std::recursive_mutex m_sequenceLock;
    // Covers m_seqFilename only, and is always the innermost lock taken.  The
    // three assignments to m_seqFilename all happen under m_sequenceLock, so
    // readers that hold m_sequenceLock need nothing more; this exists for the
    // readers that don't (the status producers, the output thread, MultiSync).
    mutable std::mutex m_seqFilenameLock;

    std::atomic_int m_lastFrameRead;
    // Read by the read-ahead thread outside frameCacheLock (under readFileLock
    // only), written by CloseSequenceFile() under frameCacheLock.
    std::atomic<bool> m_doneRead;
    // Set by the destructor while the read-ahead thread is still checking it.
    std::atomic<bool> m_shuttingDown;
    std::thread* m_readThread;
    std::list<FSEQFile::FrameData*> frameCache;
    std::list<FSEQFile::FrameData*> pastFrameCache;
    FSEQFile::FrameData* m_lastFrameData;
    void clearCaches();
    std::mutex frameCacheLock;
    std::mutex readFileLock; // lock for just the stuff needed to read from the file (m_seqFile variable)
    std::condition_variable frameLoadSignal;
    std::condition_variable frameLoadedSignal;

    // Frame-triggered presets and effects from the file's FC/FE variable
    // headers.  Built whole by ProcessVariableHeaders() and published with the
    // file; the output thread reads a snapshot.  They used to be plain maps
    // that open/close cleared and refilled while the output thread was
    // looking things up in them.
    //
    // Each command/effect name is stored once in `names` and the frame maps
    // hold indexes into it.  An FC/FE block gives a name followed by its frame
    // ranges, and copying the name into every range let one long name with a
    // few million ranges expand a small header into hundreds of MB.
    struct Triggers {
        std::vector<std::string> names;
        std::map<uint32_t, std::vector<uint32_t>> commandPresets;
        std::map<uint32_t, std::vector<uint32_t>> effectsOn;
        std::map<uint32_t, std::vector<uint32_t>> effectsOff;
    };
    AtomicSharedPtr<Triggers> m_triggers;
    // Frame number of m_lastFrameData (-1 for none), set with it under
    // frameCacheLock, so the output thread can read it without the lock --
    // and without touching a frame another thread may be freeing.
    std::atomic<int64_t> m_lastFrameNumber{ -1 };
    // Last frame whose triggers have fired; reset when a file opens.
    std::atomic<int64_t> m_lastTriggeredFrame{ -1 };
    // FE-started effects still running.  They loop, so they are stopped when
    // the sequence closes rather than left running after it.
    std::mutex m_triggerEffectsLock;
    std::vector<std::string> m_triggerEffects;
    // The trigger table m_triggerEffects belongs to, or null once it has been
    // forgotten (closed).  Guarded by m_triggerEffectsLock.  The output thread
    // can be inside FireFrameTriggers() with a snapshot of the old table while
    // the close swaps m_triggerEffects out; an effect it starts after that
    // swap would be recorded in a list nobody stops.  It checks this under the
    // same lock and stops such an effect itself.  Compared only against a
    // table the caller still holds a reference to, so the address cannot have
    // been reused.
    const Triggers* m_triggerEffectsOwner = nullptr;
    void FireFrameTriggers();
    void ForgetTriggers();

    // Sequence-fired presets (SEQUENCE_STARTED/SEQUENCE_STOPPED and the FSEQ
    // frame-triggered commands) must never run at the call site: the open/close
    // paths hold m_sequenceLock (often recursively, from callers that also hold
    // it) and SendSequenceData runs on the channel output thread under
    // outputThreadLock, so a preset that touches the playlist deadlocks against
    // a playlist thread opening a sequence (m_playlistMutex -> m_sequenceLock
    // vs m_sequenceLock -> m_playlistMutex).  They are queued here and drained
    // in FIFO order by a main-loop timer with no sequence locks held.
    std::mutex m_pendingPresetsLock;
    std::list<std::pair<std::string, std::map<std::string, std::string>>> m_pendingPresets;
    // Effects to stop, drained with the presets for the same reason.
    std::list<std::string> m_pendingEffectStops;

public:
    // Also used by outputs that fire presets from the output thread (the
    // control channel output), for the same reason.
    void queuePreset(const std::string& preset, std::map<std::string, std::string>&& keywords);

    void ReadFramesLoop();

private:
    // Whether m_seqFile and m_triggers are set, so the per-frame checks
    // (IsSequenceRunning(), FireFrameTriggers()) need no lock: an
    // AtomicSharedPtr load is a mutex and a refcount round trip, about 0.5 us
    // on an AM335x, and the output thread asks several times a frame.  Both
    // pointers are stored only through setSeqFile()/setTriggers(), which keep
    // these in step.  Declared last so no existing member moves.
    std::atomic<bool> m_haveSeqFile{ false };
    std::atomic<bool> m_haveTriggers{ false };
    void setSeqFile(std::shared_ptr<FSEQFile> f);
    void setTriggers(std::shared_ptr<Triggers> t);

private:
    // New members go last, the inline accessors above are compiled into plugins
    std::atomic_int m_heldFrame{ -1 };
    bool m_holdSeekPending = false;
};

extern Sequence* sequence;
