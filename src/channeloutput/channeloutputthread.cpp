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

#include "../fpp-pch.h"

#include <sys/time.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <errno.h>
#include <mutex>
#include <thread>

#include "../MultiSync.h"
#include "../Sequence.h"
#include "../Warnings.h"
#include "../channeltester/ChannelTester.h"
#include "../commands/Commands.h"
#include "../common.h"
#include "../effects.h"
#include "../log.h"
#include "../mediaoutput/GStreamerOut.h"
#include "../overlays/PixelOverlay.h"
#include "../settings.h"

#include "ChannelOutputSetup.h"
#include "channeloutputthread.h"

/* used by external sync code */
// Atomic: the output thread, media sync (on the media or MultiSync thread)
// and sequence start all read and write these.
std::atomic<float> RefreshRate{ 20 };
std::atomic_int SequenceLightDelay{ 50000 };
std::atomic_int BridgeLightDelay{ 0 };
std::atomic_int LightDelay{ 50000 };
std::atomic_int FrameSkip{ 0 };
std::atomic_int MasterFramesPlayed{ -1 };
std::atomic_int OutputFrames{ 1 };
// Set by every StartChannelOutputThread(), which an overlay model switched on
// from an API thread calls too, and read on the playlist's thread.
std::atomic<float> mediaOffset{ 0.0 };

/* local variables */
// Atomic, not volatile: volatile orders nothing between threads, and the main
// loop, HTTP threads and MultiSync read and set these while the output thread
// runs.
std::atomic_int RunThread{ 0 };
std::atomic_int ThreadIsRunning{ 0 };
std::atomic_int ThreadIsExiting{ 0 };
std::atomic_int outputForced{ 0 };
std::atomic_int alwaysTransmit{ 0 };

// declared in channeloutputthread.h, which documents what it protects
std::mutex outputThreadLock;
// Threads blocked in LockOutputThread(); the output thread hands the lock over
// at the end of a pass while this is non-zero.
static std::atomic_int outputThreadLockWaiters{ 0 };
std::recursive_mutex inlineOutputLock;
std::mutex outputThreadStatusLock;
// Bumped under outputThreadStatusLock by every StartChannelOutputThread(),
// which its callers make after setting up what they want output for (an
// effect, an active overlay, a video).  The thread reads it at the top of each
// pass, before it samples what needs output, and won't idle past a change.
static std::atomic<uint64_t> outputStartRequests{ 0 };
// Set (under outputThreadStatusLock) by StopChannelOutputThread(), which only
// fppd's shutdown calls, and never cleared.  The teardown after it closes
// outputs and removes overlay models, and a model state change restarts the
// thread; one restarted there outlived the sequence it reads, which main()
// deletes next.  So once stopped, the thread stays stopped.
static bool outputThreadShutDown = false;
std::condition_variable outputThreadCond;
std::condition_variable outputThreadSatusCond;

// The pace of the media clock the sequence follows, relative to the system
// clock, and when it was last reported (GetMonotonicTimeMicros()).  A card's crystal is
// tens to hundreds of ppm off; frames run at its pace so the lights don't walk
// across media sync's whole-frame dead band over a song.  It goes stale (back
// to 1.0) a second after the media stops reporting it.
static std::atomic<double> mediaClockRate{ 1.0 };
static std::atomic<long long> mediaClockRateAt{ 0 };

// Relaxed: two independent values read once a frame.  A reader that pairs a
// new time with the previous rate uses a rate one report old for one frame.
// On an AM335x each seq_cst access is a pair of barriers (~0.1 us), and the
// 64-bit and double ones are ldrexd/strexd as well.
void SetMediaClockRate(double rate) {
    mediaClockRate.store(rate, std::memory_order_relaxed);
    mediaClockRateAt.store(GetMonotonicTimeMicros(), std::memory_order_relaxed);
}

static double CurrentMediaClockRate(long long now) {
    // A remote follows the master's frame numbers, not its own media.
    if (now - mediaClockRateAt.load(std::memory_order_relaxed) > 1000000 || !sequence->IsSequenceRunning() ||
        getFPPmode() == REMOTE_MODE) {
        return 1.0;
    }
    return mediaClockRate.load(std::memory_order_relaxed);
}

// Media phase servo.  Media sync used to compare whole frame counts once a
// second and leave anything within a frame alone, so the lights sat anywhere
// up to two frames (100 ms at 20 fps) from the sound.  Now the output thread
// publishes which frame it sends next and when that is due, each media
// position report works out when the media says it should be due, and the
// difference is closed a little each frame.  Whole-frame skips and holds
// (CalculateNewChannelOutputDelayForFrame()) still handle anything larger.
//
// A MultiSync remote has no media of its own to follow; it holds its frames
// to the master's sync packets the same way (UpdateMasterPosition()).
//
// Pending correction in us: > 0 delays the frames to come, < 0 brings them
// forward.  The output thread takes at most kMaxPhaseStep of a period from it
// per frame, so the cadence never visibly jumps.  It goes stale a second after
// the media (or the master) stops reporting, like the clock rate.
static constexpr double kMaxPhaseStep = 0.1;
static std::atomic<long long> mediaPhaseCorrUs{ 0 };
static std::atomic<long long> mediaPhaseCorrAt{ 0 };
// The next frame the thread sends and when it is due, published together.
static std::mutex nextSendLock;
static long nextSendFrame = -1;
static long long nextSendDueUs = 0;

static void PublishNextSend(long frame, long long dueUs) {
    std::unique_lock<std::mutex> l(nextSendLock);
    nextSendFrame = frame;
    nextSendDueUs = dueUs;
}

static double TakeMediaPhaseStep(long long now, double period) {
    if (now - mediaPhaseCorrAt.load(std::memory_order_relaxed) > 1000000 || !sequence->IsSequenceRunning()) {
        return 0.0;
    }
    long long pending = mediaPhaseCorrUs.load(std::memory_order_relaxed);
    long long maxStep = (long long)(period * kMaxPhaseStep);
    long long step = std::clamp(pending, -maxStep, maxStep);
    if (step) {
        mediaPhaseCorrUs.fetch_sub(step, std::memory_order_relaxed);
    }
    return (double)step;
}

/* prototypes for functions below */
void CalculateNewChannelOutputDelayForFrame(int expectedFramesSent);
static void AdjustForFrame(int expectedFramesSent, bool phaseServo);

/*
 * Check to see if the channel output thread is running
 */
int ChannelOutputThreadIsRunning(void) {
    // Acquire, not relaxed: callers wait on this for the thread's startup
    // (StartingOutput()) to have happened.  The main loop asks every pass.
    return ThreadIsRunning.load(std::memory_order_acquire);
}

static std::atomic<std::thread::id> outputThreadId{};
std::unique_lock<std::mutex> LockOutputThread(void) {
    ++outputThreadLockWaiters;
    std::unique_lock<std::mutex> lock(outputThreadLock);
    --outputThreadLockWaiters;
    return lock;
}

bool IsChannelOutputThread(void) {
    return outputThreadId.load(std::memory_order_relaxed) == std::this_thread::get_id();
}

int ChannelOutputThreadIsEnabled() {
    return OutputFrames.load(std::memory_order_relaxed);
}

/*
 *
 */
void DisableChannelOutput(void) {
    LogDebug(VB_CHANNELOUT, "DisableChannelOutput()\n");
    OutputFrames = 0;
}

/*
 *
 */
void EnableChannelOutput(void) {
    LogDebug(VB_CHANNELOUT, "EnableChannelOutput()\n");
    OutputFrames = 1;
}

// Bumped under outputThreadStatusLock by every ForceChannelOutputNow().  The
// thread sends a frame for each change it sees, whichever wait it is in.  A
// bare notify was lost whenever the thread wasn't waiting on that condition
// at that moment -- and the idle wait never listened for it at all -- so a
// Stop Now landing within a frame of a sequence hand-over blanked the buffer
// and nothing ever sent it: the last frame stayed lit.
static std::atomic<uint64_t> outputForceRequests{ 0 };
// Set with a force request by ForceChannelOutputSendNow(): the pass that picks
// the request up sends even while output is disabled.
static std::atomic<bool> sendWhileDisabledRequested{ false };

static bool RequestForcedOutput(bool evenIfDisabled) {
    {
        std::unique_lock<std::mutex> statusLock(outputThreadStatusLock);
        if (!ThreadIsRunning || !RunThread) {
            // Not running, or on its way out: it won't send again.
            return false;
        }
        if (evenIfDisabled) {
            // Before the request it rides on: the thread reads it on seeing
            // the request (acquire on outputForceRequests).
            sendWhileDisabledRequested.store(true, std::memory_order_relaxed);
        }
        outputForceRequests.fetch_add(1, std::memory_order_release);
    }
    outputThreadSatusCond.notify_all();
    outputThreadCond.notify_all();
    return true;
}

bool ForceChannelOutputNow(void) {
    LogDebug(VB_CHANNELOUT, "ForceChannelOutputNow()\n");
    return RequestForcedOutput(false);
}

bool ForceChannelOutputSendNow(void) {
    LogDebug(VB_CHANNELOUT, "ForceChannelOutputSendNow()\n");
    return RequestForcedOutput(true);
}

static inline bool forceOutput() {
    return IsEffectRunning() ||
           PixelOverlayManager::INSTANCE.hasActiveOverlays() ||
#ifdef HAS_GSTREAMER
           GStreamerOutput::IsOverlayingVideo() ||
#endif
           ChannelTester::INSTANCE.Testing() ||
           alwaysTransmit.load(std::memory_order_relaxed) ||
           sequence->hasBridgeData() ||
           outputForced.load(std::memory_order_relaxed);
}

/*
 * Main loop in channel output thread
 */
void RunChannelOutputThread(void) {
    SetThreadName("FPP-ChannelOut");

    // Frame timing must stay consistent under load; a delayed frame bunches
    // with the next one and doubles the size of the UDP burst hitting the
    // network.  The loop sleeps every frame (and kernel RT throttling caps
    // RT CPU at ~95%) so this will not starve the rest of the system.
    if (SetThreadRealtimePriority(10)) {
        LogInfo(VB_CHANNELOUT, "Channel output thread running with real-time priority\n");
    } else {
        LogInfo(VB_CHANNELOUT, "Could not set real-time priority on channel output thread; frame timing may jitter under load\n");
    }

    static long long lastStatTime = 0;
    long long startTime;
    long long sendTime;
    long long readTime;
    long long processTime;
    int onceMore = (getFPPmode() == REMOTE_MODE) ? 20 : 1;
    // When the next frame is due (GetMonotonicTimeMicros()), 0 before the
    // first.  Every time in this loop is on the monotonic clock: the cadence
    // carries nextFrameTime from frame to frame, so on the wall clock a step
    // back (NTP, an RTC that boots in the past) left the next frame due that
    // much later, and output stopped for as long as the step.
    long long nextFrameTime = 0;
    double frameTimeCarry = 0.0;
    struct timespec ts;
    struct timeval tv;
    int slowFrameCount = 0;

    LogDebug(VB_CHANNELOUT, "RunChannelOutputThread() starting\n");

    std::unique_lock<std::mutex> lock(outputThreadLock);
    std::unique_lock<std::mutex> statusLock(outputThreadStatusLock);
    if (outputThreadShutDown) {
        // created just before shutdown stopped the output; touch nothing
        return;
    }
    if (ThreadIsRunning) {
        // Another output thread is still in its loop: only one may be.  A
        // starter that finds the thread in its idle wait gives it 10 ms to
        // say it is staying, and past that takes it for one on its way out
        // and spawns a replacement.  A thread woken and then kept off the CPU
        // longer than that (a busy single-core BeagleBone) carries on all the
        // same, for the start it was woken for, and the replacement ran
        // beside it: each pass reads and sends a frame, so sequences ran up
        // to twice as fast until fppd restarted.  A thread that does exit
        // clears ThreadIsRunning before it lets go of outputThreadLock, which
        // a real replacement waits on above, so one seeing it set here is
        // never needed.
        LogInfo(VB_CHANNELOUT, "Channel output thread already running; not starting another\n");
        return;
    }
    outputThreadId = std::this_thread::get_id();
    struct ClearThreadId {
        // Only our own id: this runs after outputThreadLock is released, by
        // which time a replacement thread may already have stored its id.
        ~ClearThreadId() {
            std::thread::id self = std::this_thread::get_id();
            outputThreadId.compare_exchange_strong(self, std::thread::id());
        }
    } clearThreadId;
    ThreadIsRunning = 1;
    ThreadIsExiting = 0;
    statusLock.unlock();

    StartingOutput();

    if ((getFPPmode() == REMOTE_MODE) && !forceOutput()) {
        // Sleep about 2 seconds waiting for the master
        int loops = 0;
        while ((MasterFramesPlayed < 0) && (loops < 2000) && !forceOutput()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            loops++;
        }

        // Stop playback if the master hasn't sent any sync packets yet
        if (MasterFramesPlayed < 0)
            RunThread = 0;
    }

    bool doForceOutput = false;
    bool sendWhileDisabled = false;
    // The last wait was for a running sequence's next frame and a force
    // request ended it, with that frame still the one to send.
    bool forcedBeforeFrame = false;
    uint64_t forceSeen = outputForceRequests.load();
    // Every frame reads these shared values several times.  They are plain
    // values (frame number, rate, delay, on/off flags) that publish no other
    // data, so the per-frame reads below are relaxed: each seq_cst access is a
    // pair of barriers on an AM335x, about 0.1 us apiece.
    constexpr auto relaxed = std::memory_order_relaxed;
    while (RunThread.load(relaxed)) {
        startTime = GetMonotonicTimeMicros();
        // A forced frame asked for before this pass's send is that send.
        // Acquire: the request is made after the state it wants sent.
        uint64_t forceNow = outputForceRequests.load(std::memory_order_acquire);
        if (forceNow != forceSeen) {
            forceSeen = forceNow;
            doForceOutput = true;
            sendWhileDisabled = sendWhileDisabledRequested.exchange(false, std::memory_order_relaxed);
        }
        // Before forceOutput() below: what a start counted by now set up is
        // seen there, and the idle wait catches any start counted after.
        // Taken at the wait, it missed a start made while this pass sent and
        // processed: the effect was set up too late for forceOutput(), the
        // starter saw a running thread and returned, and the thread idled
        // out under the effect.  Acquire, as for outputForceRequests.
        const uint64_t startsSeen = outputStartRequests.load(std::memory_order_acquire);
        // A forced pass before the frame is due is an extra one: it sends the
        // frame with what is new over it (bridged data), and the regular pass,
        // still due when it was, sends it again and moves on.  Moving on here
        // too played a sequence one frame further for every forced pass, so
        // DDP pushes or sync packets coming in nearly doubled its speed.
        const bool extraPass = forcedBeforeFrame && startTime < nextFrameTime && sequence->IsSequenceRunning();
        // Remotes take the packet's arrival for when the frame is due.
        if (!extraPass && multiSync->isMultiSyncEnabled() && sequence->IsSequenceRunning()) {
            // Per-frame string copy under an uncontended leaf lock: the name is
            // short and the only writers are the open/close paths, so this costs
            // far less than the sync packet it feeds.
            const unsigned long frame = channelOutputFrame.load(relaxed);
            multiSync->SendSeqSyncPacket(sequence->GetSeqFilenameCopy(), frame, 1.0 * ((float)frame) / RefreshRate.load(relaxed));
        }

        doForceOutput |= forceOutput();
        // The frame this pass sends (or, with output disabled, would have
        // sent): the read below moves on only from that one.
        const uint64_t framesLoaded = sequence->FramesLoaded();
        if (OutputFrames.load(relaxed) || sendWhileDisabled) {
            sendWhileDisabled = false;
            if (!sequence->isDataProcessed() || sequence->hasBridgeData()) {
                // first time through or immediately after sequence load, the data might not be
                // processed yet, need to do it
                int msTime = 1000.0 * channelOutputFrame.load(relaxed) / RefreshRate.load(relaxed);
                if (!sequence->IsSequenceRunning()) {
                    msTime = mediaElapsedSeconds.load(relaxed) * 1000;
                }
                sequence->ProcessSequenceData(msTime);
            }
            if (getFPPmode() == REMOTE_MODE && !doForceOutput) {
                // Sleep about 1 seconds waiting for the master.  Only while a
                // sequence is open: with none there is no position to wait for.
                int loops = 0;
                while (sequence->HasOpenSequence() && (MasterFramesPlayed.load(relaxed) < 0) && (loops < 1000) && !sequence->hasBridgeData()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    loops++;
                }
            }
            sequence->SendSequenceData();
        }

        sendTime = GetMonotonicTimeMicros();

        if (!extraPass && (sequence->IsSequenceRunning() || (onceMore >= 1))) {
            if (sequence->IsSequenceRunning()) {
                // Taken in one step: media sync sets it from another thread,
                // and a skip it set between a read and a reset was lost.
                // The plain load first keeps the exchange (a locked RMW)
                // off the frames with nothing to skip, which is nearly all.
                if (FrameSkip.load(relaxed) != 0) {
                    sequence->SkipFrames(FrameSkip);
                }
            }
            sequence->ReadNextSequenceData(framesLoaded);
        }
        readTime = GetMonotonicTimeMicros();

        int msTime = 1000.0 * channelOutputFrame.load(relaxed) / RefreshRate.load(relaxed);
        if (!sequence->IsSequenceRunning()) {
            msTime = mediaElapsedSeconds.load(relaxed) * 1000;
        }
        if (!sequence->hasBridgeData()) {
            // if bridging, we'll have to process later
            sequence->ProcessSequenceData(msTime);
        }
        processTime = GetMonotonicTimeMicros();

        long long totalTime = processTime - startTime;
        if (totalTime > 150000) {
            // very slow, log immediately (this was 3, which the "> 3" test
            // below didn't pass, so it waited for the next slow frame)
            slowFrameCount = 4;
        } else if (totalTime > 50000) {
            // could be a very transient blip, we'll log if
            // it happens 3 frames in a row
            slowFrameCount++;
        } else {
            slowFrameCount = 0;
        }
        if (slowFrameCount > 3) {
            // Once slow, every frame is slow: logging each one wrote a line
            // per frame to the SD card for as long as it lasted.  Log when it
            // starts and then every 10 s, counting the slow frames between.
            static long long lastSlowLogUS = 0;
            static int slowFramesSinceLog = 0;
            slowFramesSinceLog++;
            if (!lastSlowLogUS || processTime - lastSlowLogUS >= 10000000) {
                LogWarn(VB_CHANNELOUT,
                        "SLOW Output Thread: Loop: %dus, Send: %lldus, Read: %lldus, Process: %lldus, FrameNum: %ld (%d slow frames%s)\n",
                        LightDelay.load(),
                        sendTime - startTime,
                        readTime - sendTime,
                        processTime - readTime,
                        channelOutputFrame.load(),
                        slowFramesSinceLog, lastSlowLogUS ? " in the last 10 s" : "");
                lastSlowLogUS = processTime;
                slowFramesSinceLog = 0;
            }
        }

        statusLock.lock();
        if (sequence->IsSequenceRunning() || doForceOutput || sequence->hasBridgeData()) {
            // REMOTE mode keeps looping a few extra times before we blank
            onceMore = (getFPPmode() == REMOTE_MODE) ? 20 : 1;
            int sleepTime = LightDelay.load(relaxed) - (processTime - startTime);
            if ((channelOutputFrame.load(relaxed) <= 1) || (sleepTime <= 0) || (startTime > (lastStatTime + 1000000))) {
                if (sleepTime < 0)
                    sleepTime = 0;
                if (startTime > (lastStatTime + 1000000)) {
                    lastStatTime = startTime;
                }
                LogDebug(VB_CHANNELOUT,
                         "Output Thread: Loop: %dus, Send: %lldus, Read: %lldus, Process: %lldus, Sleep: %dus, FrameNum: %ld\n",
                         LightDelay.load(),
                         sendTime - startTime,
                         readTime - sendTime,
                         processTime - readTime,
                         sleepTime, channelOutputFrame.load());
            }
        } else {
            LightDelay = BridgeLightDelay.load();
            if (onceMore) {
                onceMore--;
            } else {
                // we will wait up to 2500ms to see if the thread is still needed
                ThreadIsExiting = 1;
                // On a start request, counted under statusLock, not on any
                // notify: StartChannelOutputThread() used to notify without
                // the lock, and a notify that landed before this wait began
                // was lost - the start then spawned a replacement and this
                // thread's timeout below cleared RunThread under it.
                // Shutdown ends the wait too: left to time out, every fppd
                // stop took the rest of the 2.5 s.
                //
                // outputThreadLock is let go for the wait: nothing walks the
                // output list or sends while idle, and an output reload
                // (LockOutputThread() on the main loop) landing just after a
                // test or sequence stopped otherwise held the main loop for
                // the rest of the 2.5 s, so the UI's command-socket calls got
                // no answer.  ThreadIsRunning stays set, so outputs added
                // meanwhile get their StartingOutput() and the StoppingOutput()
                // at exit still pairs with it.  Retaken below, after statusLock
                // is let go: outputThreadLock is always taken first.
                lock.unlock();
                auto wanted = [startsSeen, forceSeen]() {
                    return outputThreadShutDown ||
                           outputStartRequests.load() != startsSeen ||
                           outputForceRequests.load() != forceSeen;
                };
                bool keepGoing = outputThreadSatusCond.wait_for(statusLock, std::chrono::milliseconds(2500), wanted) &&
                                 !outputThreadShutDown;
                if (!keepGoing) {
                    // Timed out.  Retake outputThreadLock before deciding to
                    // exit, and count as running meanwhile: a start in this
                    // gap then leaves its request to this thread rather than
                    // spawning a replacement, which could take the lock first
                    // and run while this one goes on to StoppingOutput().
                    ThreadIsExiting = 0;
                    statusLock.unlock();
                    lock.lock();
                    statusLock.lock();
                    keepGoing = !outputThreadShutDown && wanted();
                }
                if (keepGoing) {
                    // signal to keep going
                    ThreadIsExiting = 0;
                    statusLock.unlock();
                    outputThreadSatusCond.notify_all();
                    if (!lock.owns_lock()) {
                        lock.lock();
                    }
                    onceMore = 1;
                    // Back from idle: the cadence starts again at this wake.
                    // Left to the "more than a frame behind" test below, a
                    // start within a frame of the last idle pass (a playlist's
                    // next sequence, as the last one's blanking ends) kept the
                    // old phase: the first frame went out at the wake and the
                    // second at the old tick, a few ms later, and the
                    // sequence's timing sync then slowed the next frames by up
                    // to 15 ms each to give the lead back.
                    nextFrameTime = 0;
                    continue;
                } else {
                    RunThread = 0;
                    ThreadIsExiting = 1;
                }
            }
        }
        statusLock.unlock();
        doForceOutput = false;
        // Frames are due on a fixed cadence: each one LightDelay after the
        // previous one was due, not after this pass happened to start. Waking
        // is always a little late, and measuring from the wake-up added that
        // to every frame: on a Pi 5 the lights ran 125 ppm slow, and media
        // sync, which only acts on whole frames, let them fall behind the
        // sound by tens of ms over a song before correcting.
        // The period is LightDelay of media time (see SetMediaClockRate()),
        // kept to a fraction of a microsecond so 100 fps doesn't round it off.
        const int lightDelay = LightDelay.load(relaxed);
        double period = lightDelay / CurrentMediaClockRate(startTime);
        if (nextFrameTime == 0 || startTime >= nextFrameTime + lightDelay) {
            // First frame, or more than a frame behind (back from idle, or a
            // stall): start the cadence again here rather than racing to catch up.
            nextFrameTime = startTime + lightDelay;
            frameTimeCarry = 0.0;
        } else if (startTime >= nextFrameTime) {
            frameTimeCarry += period + TakeMediaPhaseStep(startTime, period);
            long long whole = (long long)std::floor(frameTimeCarry);
            frameTimeCarry -= whole;
            nextFrameTime += whole;
        }
        // else: a forced wake ran this pass early; the regular frame stays due
        // when it was.
        if (sequence->IsSequenceRunning()) {
            // The frame just read goes out at the next wake.
            PublishNextSend((long)channelOutputFrame.load(relaxed), nextFrameTime);
        }
        forcedBeforeFrame = false;
        long dt = (nextFrameTime - GetMonotonicTimeMicros()) * 1000;
        if (RunThread.load(relaxed) && dt > 0) {
            // With no sequence running the wait is the bridging interval
            // (50 ms by default).  A sequence starting meanwhile ends it: its
            // first frame goes out now, not at the end of that interval.  A
            // playlist's next sequence starts just after the last one ends (as
            // its song's sound comes in right behind the last one's), and
            // left to the interval its lights started up to 50 ms behind
            // their sound.  While a sequence runs this never fires.
            const bool runningAtSleep = sequence->IsSequenceRunning();
            const uint64_t loadedAtSleep = sequence->FramesLoaded();
            if (outputThreadCond.wait_for(lock, std::chrono::nanoseconds(dt),
                                          [&forceSeen, runningAtSleep]() {
                                              return outputForceRequests.load() != forceSeen ||
                                                     (!runningAtSleep && sequence->IsSequenceRunning());
                                          })) {
                if (!runningAtSleep && sequence->IsSequenceRunning()) {
                    // The sequence's cadence starts with this pass.
                    nextFrameTime = 0;
                } else {
                    LogDebug(VB_CHANNELOUT, "Forced output\n");
                    // Not when another sequence was opened meanwhile: its
                    // first frame hasn't gone out yet.
                    forcedBeforeFrame = runningAtSleep && sequence->FramesLoaded() == loadedAtSleep;
                }
            }
        }
        if (outputThreadLockWaiters.load(relaxed)) {
            // Another thread is waiting in LockOutputThread() (an output
            // reload).  The wait above lets it in, but not while the next
            // frame is already due, and while every cycle runs over its frame
            // time that is every pass.  Let go until it has the lock: a bare
            // unlock() and lock() would most likely take it straight back.
            lock.unlock();
            for (int i = 0; i < 100 && outputThreadLockWaiters.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
            lock.lock();
        }
    }

    // StoppingOutput() fires the OUTPUTS_DISABLED presets, which run arbitrary
    // commands on this thread. It must run while outputThreadLock is still held
    // so a replacement thread's StartingOutput() cannot interleave with it (a
    // disable landing after the new thread's enable would leave outputs dark),
    // but ThreadIsRunning must still be set and statusLock must be released.
    // Previously ThreadIsRunning was cleared first: a preset that reached
    // StartChannelOutputThread() spawned a replacement that blocked on
    // outputThreadLock (held here) while the preset spun on
    // ChannelOutputThreadIsRunning() -- which only the blocked replacement
    // could set -- wedging this thread, the replacement, and then the main
    // loop at the next config reload. With ThreadIsRunning still set, such a
    // preset queues its replacement on outputThreadLock (it runs once this
    // thread releases) and its startup wait returns immediately.
    // ThreadIsExiting is set so a Start during this window falls through to
    // spawn rather than early-returning against a thread already on its way
    // out.
    statusLock.lock();
    ThreadIsExiting = 1;
    statusLock.unlock();
    StoppingOutput();
    statusLock.lock();
    ThreadIsRunning = 0;
    statusLock.unlock();
    lock.unlock();
    statusLock.lock();
    ThreadIsExiting = 0;
    statusLock.unlock();
    outputThreadSatusCond.notify_all();

    LogDebug(VB_CHANNELOUT, "RunChannelOutputThread() completed\n");
}

/*
 * Set the step time
 */
void SetChannelOutputRefreshRate(float rate) {
    // Under the status lock, because the output thread sets LightDelay to the
    // bridging interval, under that lock, when it finds no sequence running.
    // Unlocked, that store could land just after this one when a sequence was
    // starting, and the whole sequence then ran at the bridging interval
    // (50ms by default) instead of its own frame time. StartSequence() marks
    // the sequence running before calling this, so the thread either sees it
    // running or finishes its store first.
    std::unique_lock<std::mutex> statusLock(outputThreadStatusLock);
    RefreshRate = rate;
    SequenceLightDelay = 1000000 / RefreshRate;
    LightDelay = SequenceLightDelay.load();
}
float GetChannelOutputRefreshRate() {
    return RefreshRate;
}

/*
 * Kick off the channel output thread
 */
void StartChannelOutputThread(void) {
    LogDebug(VB_CHANNELOUT, "StartChannelOutputThread()\n");

    if (BridgeLightDelay == 0) {
        alwaysTransmit = getSettingInt("alwaysTransmit");
        BridgeLightDelay = getSettingInt("E131BridgingInterval", 50) * 1000;
        registerSettingsListener("ChannelOutputThread", "alwaysTransmit", [](const std::string& value) {
            alwaysTransmit = getSettingInt("alwaysTransmit");
        });
        registerSettingsListener("ChannelOutputThread", "E131BridgingInterval", [](const std::string& value) {
            BridgeLightDelay = getSettingInt("E131BridgingInterval", 50) * 1000;
        });
    }
    if (getFPPmode() & PLAYER_MODE) {
        int mediaOffsetInt = getSettingInt("mediaOffset");
        if (mediaOffsetInt) {
            mediaOffset = (float)mediaOffsetInt * 0.001;
        } else {
            mediaOffset = 0.0;
        }
        LogDebug(VB_MEDIAOUT, "Using mediaOffset of %.3f\n", mediaOffset.load());
    }

    {
        std::unique_lock<std::mutex> lock(outputThreadStatusLock);
        ++outputStartRequests;
    }
    outputThreadSatusCond.notify_all();
    // And out of the frame wait, if a sequence has just started (see there).
    // Not under outputThreadLock: callers may hold the sequence lock, which
    // the thread takes while holding that one.  A notify that slips in just
    // before the thread waits only leaves the wait to run its course.
    outputThreadCond.notify_all();
    if (ChannelOutputThreadIsRunning()) {
        // Give a little time in case we were shutting down
        std::unique_lock<std::mutex> lock(outputThreadStatusLock);
        if (ThreadIsExiting) {
            outputThreadSatusCond.wait_for(lock, std::chrono::milliseconds(10));
        }
        if (ThreadIsRunning && !ThreadIsExiting) {
            LogDebug(VB_CHANNELOUT, "Channel Output thread is already running\n");
            return;
        }
    }

    {
        // Checked and started under the lock StopChannelOutputThread() latches
        // outputThreadShutDown under, so a start can't slip in after it.
        std::unique_lock<std::mutex> lock(outputThreadStatusLock);
        if (outputThreadShutDown) {
            LogDebug(VB_CHANNELOUT, "Not starting the channel output thread: fppd is shutting down\n");
            return;
        }
        RunThread = 1;
        ThreadIsExiting = 0;
        // The thread is detached immediately (as the pthread version was via
        // pthread_detach) — its lifecycle is coordinated through the
        // RunThread/ThreadIsRunning/ThreadIsExiting flags and condition
        // variables, never by joining.  std::thread reports creation failure
        // by throwing std::system_error rather than returning an errno.
        try {
            std::thread(RunChannelOutputThread).detach();
        } catch (const std::system_error& ex) {
            RunThread = 0;
            LogErr(VB_CHANNELOUT, "ERROR creating channel output thread: %s (code %d)\n",
                   ex.what(), ex.code().value());
            return;
        }
    }

    // Wait for thread to start, but bounded (mirrors StopChannelOutputThread's
    // cap): if the new thread cannot come up — e.g. it is queued on
    // outputThreadLock behind an exiting thread that is stuck in a slow
    // OUTPUTS_DISABLED command — spinning here forever would pin the calling
    // thread (which can be an HTTP handler or a command preset) as well.
    int waitLoops = 0;
    while (!ChannelOutputThreadIsRunning() && (waitLoops++ < 1000))
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!ChannelOutputThreadIsRunning())
        LogErr(VB_CHANNELOUT, "Channel output thread did not start within 5 seconds\n");
}

/*
 *
 */
int StopChannelOutputThread(void) {
    LogDebug(VB_CHANNELOUT, "StopChannelOutputThread()\n");

    // Stop the thread for good (see outputThreadShutDown), wake it from
    // whichever wait it is in, and wait a few seconds for it to exit (it
    // notifies outputThreadSatusCond once ThreadIsRunning is clear).
    std::unique_lock<std::mutex> lock(outputThreadStatusLock);
    outputThreadShutDown = true;
    RunThread = 0;
    outputThreadSatusCond.notify_all();
    outputThreadCond.notify_all();
    if (!outputThreadSatusCond.wait_for(lock, std::chrono::seconds(5), []() { return !ThreadIsRunning; })) {
        // Didn't stop for some reason, so it was hung somewhere
        return -1;
    }
    return 0;
}

void StartForcingChannelOutput(void) {
    outputForced = outputForced + 1;

    StartChannelOutputThread();
}

void StopForcingChannelOutput(void) {
    outputForced = outputForced - 1;

    if (outputForced < 0)
        outputForced = 0;
}

// Where the master's recent sync packets put its frame 0 on our clock.  A
// packet can arrive late -- the master's own loop, the network, this box's
// scheduling -- but never early, so the earliest of the last couple of
// seconds is the master's timeline; following each packet as it came put
// half of every delay on the lights, frame to frame.
static constexpr long long kMasterWindowUs = 2000000;
struct MasterEpoch {
    long long at;
    double frame0Us;
};
static std::mutex masterEpochLock;
static std::deque<MasterEpoch> masterEpochs;
static int masterLastFrame = -1;
static double masterFrameUs = 0.0;

/*
 * Reset the master frames played position
 */
// GetMonotonicTimeMicros() of the last UpdateMasterPosition(), 0 for none
// since the last reset.
static std::atomic<long long> masterPositionAtUs{ 0 };

void ResetMasterPosition(void) {
    MasterFramesPlayed = -1;
    masterPositionAtUs = 0;
    std::unique_lock<std::mutex> l(masterEpochLock);
    masterEpochs.clear();
}

void CancelFrameSkip(void) {
    FrameSkip = 0;
}

// The master's frame 0 on our clock, from the packet that put it at
// framePosition (frameNumber rounded) arriving now, and the ones before it.
static double MasterFrame0(int frameNumber, double framePosition, long long now, double frameUs) {
    double frame0 = now - framePosition * frameUs;
    std::unique_lock<std::mutex> l(masterEpochLock);
    if (frameUs != masterFrameUs || frameNumber < masterLastFrame) {
        // Another rate, or the master went back: a new timeline.
        masterEpochs.clear();
    }
    masterFrameUs = frameUs;
    masterLastFrame = frameNumber;
    while (!masterEpochs.empty() && now - masterEpochs.front().at > kMasterWindowUs) {
        masterEpochs.pop_front();
    }
    double best = frame0;
    for (auto& e : masterEpochs) {
        best = std::min(best, e.frame0Us);
    }
    if (frame0 - best > 3 * frameUs) {
        // Far later than all of them: the master held or paused, or this
        // packet is very late.  Start over from it; a late one is replaced
        // by the next packet, and is too far off to steer by meanwhile.
        masterEpochs.clear();
        best = frame0;
    }
    masterEpochs.push_back({ now, frame0 });
    return best;
}

/*
 * Update the count of frames that the master has played so we can sync to it
 */
void UpdateMasterPosition(int frameNumber) {
    UpdateMasterPosition(frameNumber, (double)frameNumber);
}

void UpdateMasterPosition(int frameNumber, double framePosition) {
    MasterFramesPlayed = frameNumber;
    masterPositionAtUs = GetMonotonicTimeMicros();
    // The master sends frame F's sync packet just before it puts F on the
    // wire, so F goes out there about when the packet arrives (the earliest
    // arrival of the last few, MasterFrame0()).  The frame this thread sends
    // next is due that many frames on; the difference from when it is
    // actually due is closed by the phase servo, as a player's lights follow
    // its media.  Frame counts alone left a remote's lights most of a frame
    // late at 40 fps, and one also playing the show's audio settled a
    // different distance late each start, up to most of a frame at 20 fps.
    //
    // A packet comes every ten frames, so the correction left from the last
    // one has been taken by the next; each takes half the error it measures,
    // which closes it without overshoot.
    bool phaseServo = false;
    if (sequence->IsSequenceRunning() && RefreshRate > 0) {
        long long now = GetMonotonicTimeMicros();
        double frameUs = 1000000.0 / RefreshRate;
        double frame0 = MasterFrame0(frameNumber, framePosition, now, frameUs);
        long frame;
        long long due;
        {
            std::unique_lock<std::mutex> l(nextSendLock);
            frame = nextSendFrame;
            due = nextSendDueUs;
        }
        if (frame >= 0 && due > 0) {
            double ideal = frame0 + (double)frame * frameUs;
            double err = (double)due - ideal;  // > 0: our frames are late
            if (std::fabs(err) < 3 * frameUs) {
                mediaPhaseCorrUs.store(llround(-0.5 * err), std::memory_order_relaxed);
                mediaPhaseCorrAt.store(now, std::memory_order_relaxed);
                phaseServo = true;
            }
        }
    }
    AdjustForFrame(frameNumber, phaseServo);
}

/*
 * Calculate the new sync offset based on the current position reported
 * by the media player.
 */
void CalculateNewChannelOutputDelay(float mediaPosition) {
    static float nextSyncCheck = 0.5;
    static double phaseErrUs = 0.0;
    static long long phaseErrAt = 0;

    const float offset = mediaOffset;
    float offsetMediaPosition = mediaPosition - offset;
    mediaElapsedSeconds = offsetMediaPosition < 0.0 ? 0.0 : offsetMediaPosition;

    if (getFPPmode() == REMOTE_MODE || !sequence->IsSequenceRunning())
        return;

    // Frame F belongs on the wire when the media reaches F / RefreshRate.
    long long now = GetMonotonicTimeMicros();
    long frame;
    long long due;
    {
        std::unique_lock<std::mutex> l(nextSendLock);
        frame = nextSendFrame;
        due = nextSendDueUs;
    }
    double frameUs = 1000000.0 / RefreshRate;
    bool phaseServo = false;
    if (frame >= 0 && due > 0 && offsetMediaPosition > 0.0) {
        double rate = CurrentMediaClockRate(now);
        double ideal = now + ((double)frame / RefreshRate - offsetMediaPosition) * 1000000.0 / rate;
        double err = (double)due - ideal;  // > 0: the lights are late
        if (std::fabs(err) < 3 * frameUs) {
            // Smoothed: each report is only as good as the position query.
            phaseErrUs = (now - phaseErrAt > 1000000) ? err : phaseErrUs + 0.2 * (err - phaseErrUs);
            phaseErrAt = now;
            mediaPhaseCorrUs.store(llround(-phaseErrUs), std::memory_order_relaxed);
            mediaPhaseCorrAt.store(now, std::memory_order_relaxed);
            phaseServo = true;
        } else {
            phaseErrAt = 0;
        }
    }

    if ((mediaPosition <= nextSyncCheck) &&
        (nextSyncCheck < (mediaPosition + 2.0))) {
        return;
    }

    nextSyncCheck = mediaPosition + (20.0 / RefreshRate);

    int expectedFramesSent = (int)(offsetMediaPosition * RefreshRate);

    LogDebug(VB_CHANNELOUT,
             "Media Position: %.2f, Offset: %.3f, Frames Sent: %d, Expected: %d, Diff: %d\n",
             mediaPosition, offset, channelOutputFrame.load(), expectedFramesSent,
             channelOutputFrame - expectedFramesSent);

    AdjustForFrame(expectedFramesSent, phaseServo);
}

/*
 * Calculate the new sync offset based on a desired frame number
 */
bool MasterPositionUpdatedWithin(int withinMS) {
    const long long at = masterPositionAtUs;
    return at != 0 && (GetMonotonicTimeMicros() - at) < (long long)withinMS * 1000;
}

void CalculateNewChannelOutputDelayForFrame(int expectedFramesSent) {
    AdjustForFrame(expectedFramesSent, false);
}

static void AdjustForFrame(int expectedFramesSent, bool phaseServo) {
    int diff = channelOutputFrame - expectedFramesSent;
    bool allowFrameSkip = !multiSync->isMultiSyncEnabled();
    if (!allowFrameSkip && diff <= -(RefreshRate / 2)) {
        // A player sending multisync normally only slews LightDelay so the
        // remotes aren't yanked around by frame jumps, but the slew is capped
        // at 15ms per frame.  If the output is persistently slower than the
        // step time, slewing can never catch back up to the media clock and
        // playback drifts out of sync without bound.  Once we are more than
        // half a second behind, jump — the remotes follow the frame numbers
        // in the sync packets, so they jump with us.
        LogWarn(VB_CHANNELOUT, "Sequence is %d frames behind the media position and cannot catch up by slewing; skipping ahead.  Channel output may be too slow for %d fps.\n",
                -diff, (int)RefreshRate);
        WarningHolder::AddWarningTimeout("Sequence playback cannot keep up with the media; skipping frames to stay in sync", 30);
        allowFrameSkip = true;
    }
    if (allowFrameSkip) {
        if (diff < -4) {
            // pretty far behind master, lets just skip forward
            if (diff > -(RefreshRate / 2)) {
                LogDebug(VB_CHANNELOUT, "Skipping a few frames - We are at %d, master is at: %d\n", (int)channelOutputFrame.load(), expectedFramesSent);
                // off, but not super off, we'll skip a few frames, but not too much to try and keep using
                // the frames in the cache and avoid hitting the storage, we'll then have the OS preload
                // the next bunch and we can skip a few more next time
                FrameSkip = 4;
                diff += 4;
            } else {
                LogDebug(VB_CHANNELOUT, "Skipping many frames - We are at %d, master is at: %d\n", (int)channelOutputFrame.load(), expectedFramesSent);
                // more than 1/2 second behind, just jump
                FrameSkip = expectedFramesSent - channelOutputFrame;
                LightDelay = sequence->IsSequenceRunning() ? SequenceLightDelay.load() : BridgeLightDelay.load();
                return;
            }
        } else if (diff > 2) {
            // hold the last frame
            FrameSkip = -1;
            diff--;
        }
    }
    int DefaultLightDelay = sequence->IsSequenceRunning() ? SequenceLightDelay.load() : BridgeLightDelay.load();
    if (phaseServo && diff >= -3 && diff <= 3) {
        // Within a few frames the phase servo has it, to well under a frame.
        LightDelay = DefaultLightDelay;
        return;
    }
    if (diff > 1 || diff < -1) {
        int timerOffset = diff * (DefaultLightDelay / 100);
        int newLightDelay = LightDelay;
        if (channelOutputFrame > expectedFramesSent) {
            // correct if we slingshot past 0, otherwise offset further
            if (LightDelay < DefaultLightDelay)
                newLightDelay = DefaultLightDelay;
            else
                newLightDelay += timerOffset;
        } else {
            // correct if we slingshot past 0, otherwise offset further
            if (LightDelay > DefaultLightDelay)
                newLightDelay = DefaultLightDelay;
            else
                newLightDelay += timerOffset;
        }

        // Don't let us go more than 15ms out from the default.  If we
        // can't keep up using that delta then we probably won't be able to.
        if ((DefaultLightDelay - 15000) > newLightDelay)
            newLightDelay = DefaultLightDelay - 15000;
        // Same bound when we are ahead.  The offset added above scales with
        // the frame difference and accumulates on every check, so without it a
        // large lead (a media position that fell back to 0 while the sequence
        // resumed minutes in) grew LightDelay to seconds.  The output thread
        // sleeps for LightDelay, so the lights froze until the media caught
        // up.  At +15ms per frame a lead still closes steadily.
        if ((DefaultLightDelay + 15000) < newLightDelay)
            newLightDelay = DefaultLightDelay + 15000;

        LogDebug(VB_CHANNELOUT, "LightDelay: %d, newLightDelay: %d,   DiffFrames: %d     %d/%d\n",
                 LightDelay.load(), newLightDelay, diff, channelOutputFrame.load(), expectedFramesSent);
        LightDelay = newLightDelay;
    } else if (diff == -1) {
        // for the one frame off cases, keep the existing light delay unless the
        // previous "off" frame was on the other side of default
        if (LightDelay > DefaultLightDelay) {
            LightDelay = DefaultLightDelay;
        }
    } else if (diff == 1) {
        if (LightDelay < DefaultLightDelay) {
            LightDelay = DefaultLightDelay;
        }
    } else if (LightDelay != DefaultLightDelay) {
        LightDelay = DefaultLightDelay;
    }
}
