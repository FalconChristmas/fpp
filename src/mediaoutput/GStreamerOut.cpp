/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2025 by the Falcon Player Developers.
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

#include "Warnings.h" // WarningHolder -- needed directly for NOPCH builds
#include <cmath>

#include "GStreamerOut.h"

#ifdef HAS_GSTREAMER

#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <algorithm>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <vector>
#include <sstream>
#include <condition_variable>
#include <thread>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
// DRM/KMS is Linux-only. Without libdrm (macOS) there is no kmssink to hand a
// DRM fd or plane to, so the helpers below report "none" and every caller
// already falls back on that.
#ifdef PLATFORM_OSX
// No DRM/KMS on macOS: the display output is a window (MacOSApp.mm) that
// glimagesink renders into through GstVideoOverlay.
#include <gst/video/videooverlay.h>
#include "../MacOSApp.h"
#endif
#if __has_include(<xf86drm.h>)
#define FPP_GST_HAS_DRM
#include <libdrm/drm.h>
#include <libdrm/drm_mode.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#endif

#if defined(HAS_GST_ALLOCATORS) && __has_include(<gst/allocators/gstdmabuf.h>)
#include <gst/allocators/gstdmabuf.h>
#define FPP_KMS_BRANCH_ISOLATION 1
#endif

#include "common.h"
#include "log.h"
#include "PipeWireOutputStream.h"
#include "StreamSlotManager.h"

#include <array>
#include <functional>
#include "VideoDisplay.h"
#include "VideoOutputManager.h"
#include "RTSPOutputManager.h"
#include "mediadetails.h"
#include "mediaoutput.h"
#include "settings.h"
#include "Timers.h"
#include "channeloutput/channeloutputthread.h"
#include "../MultiSync.h"
#include "../FileMonitor.h"
#include "overlays/PixelOverlay.h"
#include "overlays/PixelOverlayModel.h"

// Static instance pointer for callbacks
GStreamerOutput* GStreamerOutput::m_currentInstance = nullptr;
std::mutex GStreamerOutput::m_overlayOutputsLock;
std::vector<GStreamerOutput*> GStreamerOutput::m_overlayOutputs;

// Raised once per run, so long enough to outlast a looping playlist's pass.
static constexpr int MEDIA_FAILURE_WARNING_SECONDS = 300;

// ──────────────────────────────────────────────────────────────────────────────
// Keeping kmssinks behind one video tee from using each other's framebuffers.
//
// With two kmssinks on the tee -- two outputs of a video group, or the primary
// display plus one -- each on its own DRM lease, kmssink shares framebuffers
// across them two ways, both in gst-plugins-bad:
//
//  - A decoder that allocates from a kmssink's buffer pool (proposed back up
//    through the tee) hands every sink that sink's KMS memories, and kmssink
//    shows any KMS memory by its framebuffer id without checking which sink
//    made it (gst_kms_sink_get_input_buffer()).  The other sink scans out
//    framebuffers that belong to the first one's DRM fd.
//  - A DMABuf frame (a hardware decoder's) is imported as a framebuffer and
//    cached on the upstream GstMemory under one qdata key ("kmsmem") shared by
//    every kmssink in the process (gst_kms_allocator_cache()/get_cached(); its
//    own source notes it "is not tee safe").  Each sink finds the other's
//    framebuffer cached and uses it, or replaces it, which frees the
//    framebuffer the other sink is scanning out.
//
// When the owning sink frees one of those framebuffers, the other sink's next
// drmModeSetPlane fails with ENOENT (and its branch is cut off), or its plane
// is left on a stale framebuffer and stops updating.  Which side loses changes
// from run to run.
//
// So, only when two or more kmssinks share the tee, each branch
//  - keeps its sink's pool to itself: the pools are taken out of the
//    allocation query on the way back up, so the decoder allocates its own
//    buffers.  A software decoder's frames then reach each sink in system
//    memory, and each sink copies them into framebuffers of its own; and
//  - gets its own GstMemory per decoder DMABuf memory: a wrapper around a
//    dup() of the same fd, which is still zero-copy.  kmssink then caches on
//    objects only it sees.  The wrapper is kept as qdata on the decoder memory
//    under a key unique to the branch, so it lives as long as the decoder's
//    pooled memory (one import per pool buffer, as with a single sink) and is
//    freed with it.
// A lone kmssink is left exactly as it was, zero-copy from its own pool.
static GstPadProbeReturn DropKmsBranchPools(GstPad*, GstPadProbeInfo* info, gpointer) {
    GstQuery* query = GST_PAD_PROBE_INFO_QUERY(info);
    if (query && GST_QUERY_TYPE(query) == GST_QUERY_ALLOCATION) {
        while (gst_query_get_n_allocation_pools(query) > 0) {
            gst_query_remove_nth_allocation_pool(query, 0);
        }
    }
    return GST_PAD_PROBE_OK;
}

#ifdef FPP_KMS_BRANCH_ISOLATION
static GstAllocator* KmsBranchDmabufAllocator() {
    static GstAllocator* alloc = gst_dmabuf_allocator_new();
    return alloc;
}

// The branch's wrapper for `mem`, made (or remade, if the decoder memory's
// region moved since) as needed.  A new reference, or nullptr on failure.
static GstMemory* KmsBranchWrapper(GstMemory* mem, GQuark key) {
    gsize offset = 0, maxsize = 0;
    gsize size = gst_memory_get_sizes(mem, &offset, &maxsize);
    GstMemory* w = (GstMemory*)gst_mini_object_get_qdata(GST_MINI_OBJECT_CAST(mem), key);
    if (w && w->offset == offset && w->size == size && w->maxsize == maxsize) {
        return gst_memory_ref(w);
    }
    GstAllocator* alloc = KmsBranchDmabufAllocator();
    if (!alloc) {
        return nullptr;
    }
    int fd = dup(gst_dmabuf_memory_get_fd(mem));
    if (fd < 0) {
        return nullptr;
    }
    w = gst_dmabuf_allocator_alloc(alloc, fd, maxsize);
    if (!w) {
        close(fd);
        return nullptr;
    }
    if (offset != 0 || size != maxsize) {
        gst_memory_resize(w, (gssize)offset, size);
    }
    // The decoder memory owns the wrapper (replacing, and so releasing, any
    // stale one); buffers this branch has already sent keep their own refs.
    gst_mini_object_set_qdata(GST_MINI_OBJECT_CAST(mem), key, w, (GDestroyNotify)gst_memory_unref);
    return gst_memory_ref(w);
}

static GstPadProbeReturn IsolateKmsBranchProbe(GstPad*, GstPadProbeInfo* info, gpointer data) {
    GstBuffer* in = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!in) {
        return GST_PAD_PROBE_OK;
    }
    guint n = gst_buffer_n_memory(in);
    if (n == 0) {
        return GST_PAD_PROBE_OK;
    }
    for (guint i = 0; i < n; i++) {
        if (!gst_is_dmabuf_memory(gst_buffer_peek_memory(in, i))) {
            return GST_PAD_PROBE_OK;
        }
    }
    GQuark key = (GQuark)GPOINTER_TO_UINT(data);
    GstBuffer* out = gst_buffer_new();
    for (guint i = 0; i < n; i++) {
        GstMemory* w = KmsBranchWrapper(gst_buffer_peek_memory(in, i), key);
        if (!w) {
            // Pass the shared memory on rather than drop the frame.
            gst_buffer_unref(out);
            return GST_PAD_PROBE_OK;
        }
        gst_buffer_append_memory(out, w);
    }
    gst_buffer_copy_into(out, in, (GstBufferCopyFlags)(GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS | GST_BUFFER_COPY_META), 0, -1);
    // Without COPY_MEMORY, copy_into leaves out the metas tagged as describing
    // the memory -- GstVideoMeta's plane offsets and strides among them, which
    // kmssink needs.  The memories are equivalent, so copy those through each
    // meta's own transform.
    GQuark memoryTag = g_quark_from_static_string(GST_META_TAG_MEMORY_STR);
    gpointer state = nullptr;
    while (GstMeta* meta = gst_buffer_iterate_meta(in, &state)) {
        if (meta->info->transform_func && gst_meta_api_type_has_tag(meta->info->api, memoryTag)) {
            GstMetaTransformCopy copy = { FALSE, 0, (gsize)-1 };
            meta->info->transform_func(out, meta, in, _gst_meta_transform_copy, &copy);
        }
    }
    // Keeps the decoder's buffer (and its slot in the decoder's pool) busy
    // until the sink is done showing the frame, as passing it through did.
    gst_buffer_add_parent_buffer_meta(out, in);
    gst_buffer_unref(in);
    GST_PAD_PROBE_INFO_DATA(info) = out;
    return GST_PAD_PROBE_OK;
}
#endif

// Isolate the kmssink branches on one tee from each other, if there is more
// than one.  Each entry is a branch's first element after the tee (its queue)
// and a name unique to the branch.
static void IsolateKmsBranches(const std::vector<std::pair<GstElement*, std::string>>& branches) {
    if (branches.size() < 2) {
        return;
    }
    for (const auto& [queue, branch] : branches) {
        GstPad* src = gst_element_get_static_pad(queue, "src");
        if (!src) {
            continue;
        }
        // PULL: the query on its way back, answered by the branch's sink.
        gst_pad_add_probe(src, (GstPadProbeType)(GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM | GST_PAD_PROBE_TYPE_PULL),
                          DropKmsBranchPools, nullptr, nullptr);
#ifdef FPP_KMS_BRANCH_ISOLATION
        GQuark key = g_quark_from_string(("fpp-kms-branch-" + branch).c_str());
        gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_BUFFER, IsolateKmsBranchProbe, GUINT_TO_POINTER(key), nullptr);
#endif
        gst_object_unref(src);
    }
    LogDebug(VB_MEDIAOUT, "GStreamer: %zu kmssink branches on the video tee, isolated from each other\n",
             branches.size());
}

// ──────────────────────────────────────────────────────────────────────────────
// Wedged-decoder recovery (issue #2695).
//
// The Pi's V4L2 hardware decoder can wedge after ~24h of continuous use even
// with CMA healthy (confirmed on the 2026-07-03 soak: preroll failure with
// 402MB CmaFree).  Once wedged, two things go wrong in-process:
//   1. gst_element_set_state(NULL) on the wedged pipeline blocks FOREVER —
//      the soak's playlist thread hung 2h25m in that call and then died with
//      SIGBUS.  Teardown is therefore supervised: the state change runs on a
//      reaper thread with a deadline, and on timeout the pipeline is
//      deliberately ABANDONED (leaked, ~40 fds + threads) so the playlist
//      thread survives.  One leaked pipeline is recoverable; a hung playlist
//      thread is not.
//   2. The decoder stays wedged, so subsequent videos fail preroll too.
//      Consecutive wedge events (preroll-watchdog fires, abandoned
//      teardowns) are counted here; at the limit fppd restarts itself via
//      RestartFPPDResumingPlaylist() — a fresh process re-opens the V4L2
//      device (and picks the show back up where it left off), which
//      bounds the abandoned-pipeline fd leakage and recovers the decoder in
//      the cases we can recover.  The count resets the moment any pipeline
//      reports a valid playback position (decoder demonstrably healthy).
// ──────────────────────────────────────────────────────────────────────────────
static constexpr int PIPELINE_TEARDOWN_TIMEOUT_MS = 10000;

// Gain the File Manager's Normalize stored for a song in the music folder or a
// video's sound (<config>/media_gain.json, written by
// www/common/audioNormalize.inc.php): { "<name relative to the music dir>" or
// "videos/<name relative to the videos dir>": { "gainDb": -3.2, "size": 1234, ... } }.
// Applied at playback instead of rewriting the file, so timing, quality and
// format never change.  An entry whose size no longer matches the file (the
// song was replaced) is ignored.  Returns a linear factor; 1.0 = none.
//
// The file is parsed once and again whenever FileMonitor says it changed
// (inotify, or a timestamp poll where there is none; the PHP side replaces it
// by rename, which FileMonitor follows), not at every song start.  Slots start
// on different threads, so the parsed copy is shared under a lock and handed
// out as a snapshot.
static std::mutex s_normalizeGainsLock;
static std::shared_ptr<const Json::Value> s_normalizeGains;

static void LoadNormalizeGains(const std::string& gainFile) {
    std::shared_ptr<Json::Value> root;
    if (FileExists(gainFile)) {
        root = std::make_shared<Json::Value>();
        if (!LoadJsonFromFile(gainFile, *root) || !root->isObject()) {
            // An empty one restored from a backup is "[]": PHP's json_encode
            // of an empty array.
            if (!(root->isArray() && root->empty())) {
                LogWarn(VB_MEDIAOUT, "GStreamer: %s is not a JSON object; normalize gains not applied\n", gainFile.c_str());
            }
            root.reset();
        }
    }
    std::unique_lock<std::mutex> l(s_normalizeGainsLock);
    s_normalizeGains = root;
}

static std::shared_ptr<const Json::Value> NormalizeGains() {
    static std::once_flag watching;
    std::call_once(watching, []() {
        const std::string gainFile = FPP_DIR_CONFIG("/media_gain.json");
        FileMonitor::INSTANCE.AddFile("GStreamer:media_gain", gainFile, [gainFile]() {
            LoadNormalizeGains(gainFile);
        });
        LoadNormalizeGains(gainFile);
    });
    std::unique_lock<std::mutex> l(s_normalizeGainsLock);
    return s_normalizeGains;
}

static double LookupNormalizeGain(const std::string& fullPath) {
    const std::string musicDir = FPP_DIR_MUSIC("/");
    const std::string videoDir = FPP_DIR_VIDEO("/");
    std::string name;
    if (fullPath.compare(0, musicDir.size(), musicDir) == 0) {
        name = fullPath.substr(musicDir.size());
    } else if (fullPath.compare(0, videoDir.size(), videoDir) == 0) {
        name = "videos/" + fullPath.substr(videoDir.size());
    } else {
        return 1.0;
    }
    std::shared_ptr<const Json::Value> root = NormalizeGains();
    if (!root) {
        return 1.0;
    }
    const Json::Value& e = (*root)[name];
    if (!e.isObject() || !e["gainDb"].isNumeric() || !e["size"].isNumeric()) {
        return 1.0;
    }
    struct stat st;
    if (stat(fullPath.c_str(), &st) != 0 || (Json::Int64)st.st_size != e["size"].asInt64()) {
        LogDebug(VB_MEDIAOUT, "GStreamer: normalize gain for %s ignored (file changed since it was measured)\n", name.c_str());
        return 1.0;
    }
    // +20 dB = 10.0, the volume element's maximum.
    double db = std::clamp(e["gainDb"].asDouble(), -30.0, 20.0);
    LogDebug(VB_MEDIAOUT, "GStreamer: normalize gain for %s: %+.1f dB\n", name.c_str(), db);
    return pow(10.0, db / 20.0);
}
// Longest a track waits for its slot's PipeWire output stream to reach the
// card.  A cold open is ~0.6 s on an AM335x.
static constexpr int PW_STREAM_READY_TIMEOUT_MS = 3000;
// Longest a track waits for the previous one's leftovers to play out of the
// stream (normally ~100 ms: the feed's lead plus the tail-flush silence).
static constexpr int PW_STREAM_DRAIN_MAX_MS = 500;
// How long a track that would carry on the output stream's timeline waits
// for its pipeline to preroll first.  A prepared pipeline already has; one
// built as its entry started takes tens of ms, bridged meanwhile with silence.
static constexpr int PW_STREAM_PREROLL_WAIT_MS = 2000;
static std::atomic<int> s_consecutiveWedgeEvents{ 0 };
// Ensures the escalation decision (restart vs reboot) is made exactly once
// per process — additional wedge events racing in while shutdown is already
// underway must not re-record restarts or re-trigger anything.
static std::atomic<bool> s_wedgeShutdownTriggered{ false };

// Wedge-triggered restart history, kept in tmpfs: survives fppd restarts but
// is cleared by a reboot — exactly the lifetime of the VideoCore firmware
// state we're trying to recover.  On platforms without /run/fppd (macOS,
// Docker) the file is unusable and the count stays at 1, which keeps the
// reboot rung disengaged there by construction.
static constexpr const char* WEDGE_RESTART_STATE_FILE = "/run/fppd/gstreamer_wedge_restarts";
static constexpr long long WEDGE_RESTART_WINDOW_MS = 2LL * 60 * 60 * 1000; // 2 hours

// Record that a wedge-triggered fppd restart is happening now and return how
// many such restarts (including this one) occurred within the window.
static int RecordWedgeRestartAndCount() {
    long long now = GetTimeMS();
    std::vector<long long> stamps;
    {
        std::ifstream in(WEDGE_RESTART_STATE_FILE);
        std::string line;
        while (in && std::getline(in, line)) {
            long long v = atoll(line.c_str());
            if (v > 0 && v <= now && (now - v) < WEDGE_RESTART_WINDOW_MS) {
                stamps.push_back(v);
            }
        }
    }
    stamps.push_back(now);
    std::ofstream out(WEDGE_RESTART_STATE_FILE, std::ios::trunc);
    if (!out) {
        return 1;
    }
    for (long long s : stamps) {
        out << s << "\n";
    }
    return (int)stamps.size();
}

// Set on a decodebin that chose a hardware video decoder (OnAutoplugSelect).
static constexpr const char* HW_DECODER_CHOSEN_KEY = "fpp-hw-decoder-chosen";

// Whether `pipeline` holds a hardware video decoder (element class
// "Codec/Decoder/Video/Hardware" -- the V4L2 stateful and stateless decoders),
// or its decodebin chose one that never got made.  decodebin chooses from the
// registry, and making the element loads its plugin, whose init opens every
// V4L2 device to register the decoders.  A decoder driver that has died (a
// bcm2835-codec oops leaves its mutex held) blocks that open() for good, and
// every later load waits behind it, so no decoder shows up in the pipeline.
// A pipeline that chose one and holds no video decoder at all is stuck there;
// one that fell back to a software decoder is not.
static bool PipelineHasHwVideoDecoder(GstElement* pipeline) {
    if (!pipeline || !GST_IS_BIN(pipeline)) {
        return false;
    }
    bool found = false;
    bool chosen = false;
    bool videoDecoder = false;
    GstIterator* it = gst_bin_iterate_recurse(GST_BIN(pipeline));
    GValue item = G_VALUE_INIT;
    bool done = false;
    while (!done && !found) {
        switch (gst_iterator_next(it, &item)) {
        case GST_ITERATOR_OK: {
            GstElement* element = GST_ELEMENT(g_value_get_object(&item));
            GstElementFactory* f = gst_element_get_factory(element);
            const gchar* klass = f ? gst_element_factory_get_metadata(f, GST_ELEMENT_METADATA_KLASS) : nullptr;
            if (klass && strstr(klass, "Decoder") && strstr(klass, "Video")) {
                videoDecoder = true;
                found = strstr(klass, "Hardware") != nullptr;
            }
            if (g_object_get_data(G_OBJECT(element), HW_DECODER_CHOSEN_KEY)) {
                chosen = true;
            }
            g_value_reset(&item);
            break;
        }
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&item);
    gst_iterator_free(it);
    return found || (chosen && !videoDecoder);
}

// The restart and reboot rungs below exist for one failure: a hardware video
// decoder (V4L2 / VideoCore firmware) that has wedged and only a process
// restart or a reboot recovers.  A pipeline without one that times out --
// an audio-only track whose pipewiresink stalled in teardown, a stream that
// never prerolled on a BeagleBone -- has nothing a reboot fixes, and counting
// it restarted fppd and rebooted show controllers that have no such decoder.
// Those are logged and left at that.
// The UI warning for a pipeline that never got to PLAYING with no hardware
// decoder to blame: in practice a PipeWire daemon restarted under fppd.
// Raised by whichever of the start thread and Process()'s preroll watchdog
// sees it first; the two are the same warning, so it shows once.
static const char* const kMediaDidNotStartWarning =
    "Media playback did not start (audio backend connection lost — restart FPPD)";

// Reboot for a decoder wedge, failing back to a restart where there is no
// reboot (a container, a dev box).  The warning is permanent: the reboot
// that follows clears it.
static void RebootForWedge(const char* warning) {
    WarningHolder::AddWarning(37, warning);
    sync();
    if (system("/usr/sbin/reboot") != 0) {
        LogErr(VB_MEDIAOUT, "GStreamer: reboot command failed, falling back to fppd restart\n");
        RestartFPPDResumingPlaylist();
        return;
    }
    // Exit cleanly while the system goes down.
    ShutdownFPPD(false);
}

// Whether the kernel itself is what wedged, so that no fppd restart can help,
// as a line for the log ("" when nothing says so).  A restart replaces the
// process (execve) and exiting ends it, and both first wait for every one of
// its threads to die.  A thread asleep uninterruptibly in a driver never
// does: on a Pi 4 whose bcm2835-codec oopsed in its buffer callback, the
// thread that had asked the decoder to stop waited for that callback for
// good, the restart never finished and the box sat with no fppd, and no
// second restart to escalate from, until someone rebooted it.  Two signs:
//   - the kernel has oopsed since boot (taint flag D, bit 7).  The oops may
//     have been elsewhere, but a kernel that has died once in a driver is
//     not one to restart into while the decoder is wedged.
//   - a thread of ours stays in uninterruptible sleep (state D) across three
//     looks a second apart.  A thread waiting on the SD card leaves it in
//     milliseconds.  Its kernel stack goes to the log: it names the driver.
// Blocks the caller about 2 s; only called on the way to a restart.
static std::string KernelWedgeEvidence() {
#ifdef __linux__
    FILE* t = fopen("/proc/sys/kernel/tainted", "r");
    if (t) {
        unsigned long long taint = 0;
        int n = fscanf(t, "%llu", &taint);
        fclose(t);
        if (n == 1 && (taint & (1ULL << 7))) {
            return "the kernel has oopsed since boot (tainted " + std::to_string(taint) + ")";
        }
    }
    auto uninterruptible = []() {
        std::vector<std::string> tids;
        DIR* d = opendir("/proc/self/task");
        if (!d) {
            return tids;
        }
        while (struct dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') {
                continue;
            }
            std::ifstream in(std::string("/proc/self/task/") + e->d_name + "/stat");
            std::string stat;
            std::getline(in, stat);
            // "tid (comm) S ...": comm can hold spaces and parentheses.
            size_t close = stat.rfind(')');
            if (close != std::string::npos && close + 2 < stat.size() && stat[close + 2] == 'D') {
                tids.push_back(e->d_name);
            }
        }
        closedir(d);
        return tids;
    };
    std::vector<std::string> stuck = uninterruptible();
    for (int i = 0; i < 2 && !stuck.empty(); i++) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        std::vector<std::string> now = uninterruptible();
        std::vector<std::string> both;
        for (auto& tid : stuck) {
            if (std::find(now.begin(), now.end(), tid) != now.end()) {
                both.push_back(tid);
            }
        }
        stuck.swap(both);
    }
    if (!stuck.empty()) {
        std::string tid = stuck.front();
        std::ifstream sin("/proc/self/task/" + tid + "/stack");
        std::string stack, line;
        while (std::getline(sin, line)) {
            // "[<0>] vb2_core_streamoff+0x2c/0xe0 [videobuf2_common]"
            size_t from = line.find("] ");
            from = (from == std::string::npos) ? 0 : from + 2;
            stack += (stack.empty() ? "" : " < ") + line.substr(from, line.find('+', from) - from);
        }
        return std::to_string(stuck.size()) + " thread(s) stuck in the kernel (tid " + tid +
               (stack.empty() ? std::string() : ": " + stack) + ")";
    }
#endif
    return "";
}

// Start scripts/fppd_restart_watchdog on this process: it reboots the box
// when the restart that follows never completes (a thread of fppd still
// stuck in the kernel, nothing answering the API), whatever got it stuck
// after KernelWedgeEvidence() looked.  Run apart from fppd, which by then
// can do nothing: double-forked so neither image of fppd has to reap it, and
// with none of fppd's files.  Only fork() and async-signal-safe calls happen
// in the child of this multithreaded process.
static void StartRestartWatchdog() {
#ifdef __linux__
    std::string script = getFPPDDir("/scripts/fppd_restart_watchdog");
    std::string pid = std::to_string(getpid());
    std::string logFile = getSetting("logFile");
    if (access(script.c_str(), X_OK) != 0) {
        LogErr(VB_MEDIAOUT, "GStreamer: %s is missing, a restart that hangs will not be rebooted\n", script.c_str());
        return;
    }
    const char* argv[] = { script.c_str(), pid.c_str(), logFile.c_str(), nullptr };
    pid_t child = fork();
    if (child == 0) {
        if (fork() == 0) {
            setsid();
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) {
                dup2(fd, 0);
                dup2(fd, 1);
                dup2(fd, 2);
            }
            for (int i = 3; i < 1024; i++) {
                close(i);
            }
            execv(argv[0], (char* const*)argv);
        }
        _exit(0);
    }
    if (child > 0) {
        waitpid(child, nullptr, 0);
    }
#endif
}

// A wedge restart: or a reboot, when the kernel itself is stuck and a restart
// could only hang.  rebootLimit 0 (the reboot rung turned off) restarts
// regardless and leaves out the watchdog, which reboots.
static void RestartOrRebootForWedge(int rebootLimit) {
    if (rebootLimit > 0) {
        std::string kernel = KernelWedgeEvidence();
        if (!kernel.empty()) {
            LogErr(VB_MEDIAOUT, "GStreamer: %s — an fppd restart cannot finish, REBOOTING the system\n", kernel.c_str());
            RebootForWedge("Rebooting: the kernel's video driver is stuck; an fppd restart cannot recover it");
            return;
        }
        StartRestartWatchdog();
    }
    RestartFPPDResumingPlaylist();
}

static void RecordWedgeEventAndMaybeRestart(const char* what, bool hwDecoder) {
    if (!hwDecoder) {
        LogErr(VB_MEDIAOUT, "GStreamer: %s (no hardware decoder involved, not counted toward a restart)\n", what);
        return;
    }
    int fails = s_consecutiveWedgeEvents.fetch_add(1) + 1;
    // 0 disables the self-restart escalation (teardown abandonment still applies)
    int limit = getSettingInt("GStreamerWedgeRestartLimit", 3);
    LogErr(VB_MEDIAOUT, "GStreamer: %s (consecutive decoder-wedge events: %d, restart limit: %d)\n",
           what, fails, limit);
    if (limit <= 0 || fails < limit) {
        return;
    }
    if (s_wedgeShutdownTriggered.exchange(true)) {
        return; // restart/reboot already in flight
    }

    // A process restart re-opens the V4L2 device, which recovers the decoder
    // when the wedge is driver-side.  But the dmesg evidence from issue #2727
    // shows the wedge can live in the VideoCore FIRMWARE (VCHIQ stops
    // answering, "invalid message context") — no userspace restart resets
    // that; only a reboot reinitializes the firmware.  So: restart first,
    // and if wedge-triggered restarts keep happening within the window, the
    // restart rung clearly isn't working — escalate to a system reboot.
    // GStreamerWedgeRebootLimit is the number of wedge-triggered restarts
    // within 2 hours that triggers the reboot (default 2: one restart gets a
    // chance to fix it, the second escalates).  0 disables the reboot rung.
    int rebootLimit = getSettingInt("GStreamerWedgeRebootLimit", 2);
    int recentRestarts = RecordWedgeRestartAndCount();
    if (rebootLimit > 0 && recentRestarts >= rebootLimit) {
        LogErr(VB_MEDIAOUT, "GStreamer: %d wedge-triggered fppd restarts within %d minutes did not recover the decoder — "
                            "VideoCore firmware is wedged (issues #2695/#2727), REBOOTING the system\n",
               recentRestarts, (int)(WEDGE_RESTART_WINDOW_MS / 60000));
        RebootForWedge("Rebooting: hardware video decoder firmware wedged; fppd restart did not recover it");
        return;
    }

    LogErr(VB_MEDIAOUT, "GStreamer: %d consecutive pipeline wedges — hardware decoder is not recoverable in-process, restarting fppd (restart %d/%d before reboot escalation)\n",
           fails, recentRestarts, rebootLimit);
    WarningHolder::AddWarningTimeout(300, 37, "Restarting fppd: hardware media decoder wedged (repeated pipeline hangs, issue #2695)");
    // Resume whatever was playing: the restart exists to keep the show (and
    // the remotes syncing to it) alive, not just to reset the decoder.
    RestartOrRebootForWedge(rebootLimit);
}

// Reaper threads still inside gst_element_set_state(NULL): the teardowns in
// progress, plus every abandoned one that has not let go.
static std::atomic<int> s_liveReapers{ 0 };
// How many of those may be stuck before fppd restarts.  Each abandoned
// teardown keeps its pipeline, its streaming threads and its reaper for good,
// and the decoder-wedge ladder above does not bound that: a pipeline without
// a hardware decoder is never counted, and the count resets whenever a clip
// plays.  A box whose every teardown wedged (a leaked DRM lease left each
// kmssink after it sharing the card's fd) abandoned 226 pipelines in 50
// minutes, until a 32-bit fppd could not create another thread and aborted.
// A teardown that stalls and then lets go leaves this count again, so only
// pipelines that are genuinely stuck add up.
static constexpr int STUCK_TEARDOWN_RESTART_LIMIT = 4;

// Restart fppd, resuming the playlist, because abandoned teardowns are piling
// up.  Not a decoder recovery: it does not count toward the reboot rung, but
// a kernel too stuck for any restart still reboots (RestartOrRebootForWedge).
static void RestartForStuckTeardowns(const char* why) {
    if (getSettingInt("GStreamerWedgeRestartLimit", 3) <= 0) {
        return; // self-restarts are turned off; the pipelines stay leaked
    }
    if (s_wedgeShutdownTriggered.exchange(true)) {
        return; // restart/reboot already in flight
    }
    LogErr(VB_MEDIAOUT, "GStreamer: %s, restarting fppd\n", why);
    WarningHolder::AddWarningTimeout(300, 37, "Restarting fppd: media pipeline teardowns stuck");
    RestartOrRebootForWedge(getSettingInt("GStreamerWedgeRebootLimit", 2));
}

// Drive a pipeline to GST_STATE_NULL on a reaper thread with a deadline.
// Returns true when the pipeline reached NULL in time.  Returns false when
// the transition wedged: the reaper thread keeps its own ref and either
// finishes late (logged) or blocks forever, in which case the pipeline and
// its resources are intentionally leaked.  After a false return the caller
// must NOT release the pipeline's kernel-side resources (DRM planes, shared
// DRM fd refs) — the wedged pipeline still owns them.
// The picture's delay behind its sound on each slot, less a track's carry-on
// shift (m_timelineShiftNs): what the stream, graph and card add, the same from
// one track to the next.  A new track's picture starts with it (Go()), rather
// than with none until its first position, which put the picture ahead of the
// sound for the first frames and then held it that long.
static std::array<std::atomic<int64_t>, StreamSlotManager::MAX_SLOTS + 1> s_pictureDelayBaseNs{};
// On a MultiSync remote, how far each slot's next prepared track starts ahead
// of (> 0) or behind (< 0) the master's start packet, in ms: learnt from how
// far off the last such track's sound began (AdjustFeedSpeed()).  The
// difference is the two boxes' output delays, the same from track to track.
static std::array<std::atomic<int>, StreamSlotManager::MAX_SLOTS + 1> s_remoteStartAdjustMs{};
static constexpr int kMaxRemoteStartAdjustMs = 250;

// Hand the memory a finished track freed back to the system, a few seconds
// after it closes.  Each track starts streaming threads of its own, and on a
// 64-bit board glibc gives them arenas of up to 64 MB each, which keep what
// those threads freed for reuse: a remote looping a 15 s video grew from 128
// to 157 MB over five hours, all of it given back by a malloc_trim().  Done
// on a thread of its own once the next track is playing (each close pushes
// it back), so nothing on the way from one track to the next waits for it.
static void TrimHeapSoon() {
#ifdef __GLIBC__
    struct Trimmer {
        std::mutex lock;
        std::condition_variable cv;
        uint64_t dueMs = 0;
    };
    // Never freed: its thread waits on it for the life of the process.
    static Trimmer* trimmer = [] {
        Trimmer* t = new Trimmer();
        std::thread([t]() {
            SetThreadName("FPP-HeapTrim");
            std::unique_lock<std::mutex> lock(t->lock);
            while (true) {
                t->cv.wait(lock, [t] { return t->dueMs != 0; });
                uint64_t now = GetMonotonicTimeMS();
                if (now < t->dueMs) {
                    t->cv.wait_for(lock, std::chrono::milliseconds(t->dueMs - now));
                    continue;
                }
                t->dueMs = 0;
                lock.unlock();
                auto t0 = std::chrono::steady_clock::now();
                malloc_trim(0);
                double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                LogDebug(VB_MEDIAOUT, "GStreamer: returned freed memory to the system in %.1f ms\n", ms);
                lock.lock();
            }
        }).detach();
        return t;
    }();
    {
        std::lock_guard<std::mutex> lock(trimmer->lock);
        trimmer->dueMs = GetMonotonicTimeMS() + 3000;
    }
    trimmer->cv.notify_one();
#endif
}

// `ifLate` runs on the teardown thread if the pipeline does reach NULL after
// all, once the caller has given up on it (returned false).
static bool SetPipelineToNullSupervised(GstElement* pipeline, int timeoutMs,
                                        std::function<void()> ifLate = nullptr) {
    struct TeardownCtx {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        bool abandoned = false;
        std::function<void()> ifLate;
    };
    auto ctx = std::make_shared<TeardownCtx>();
    ctx->ifLate = std::move(ifLate);
    gst_object_ref(pipeline);
    s_liveReapers++;
    try {
        std::thread([pipeline, ctx, timeoutMs]() {
            SetThreadName("FPP-GstReaper");
            uint64_t start = GetMonotonicTimeMS();
            gst_element_set_state(pipeline, GST_STATE_NULL);
            gst_object_unref(pipeline);
            s_liveReapers--;
            uint64_t took = GetMonotonicTimeMS() - start;
            if (took > (uint64_t)timeoutMs) {
                // The caller already gave up and abandoned this pipeline —
                // record that the kernel/GStreamer eventually let go so a
                // "late but not never" wedge is distinguishable in soak logs.
                LogWarn(VB_MEDIAOUT, "GStreamer: abandoned pipeline teardown eventually completed after %llu ms\n",
                        (unsigned long long)took);
            }
            std::function<void()> late;
            {
                std::lock_guard<std::mutex> l(ctx->m);
                ctx->done = true;
                if (ctx->abandoned) {
                    late = std::move(ctx->ifLate);
                }
            }
            ctx->cv.notify_all();
            if (late) {
                late();
            }
        }).detach();
    } catch (const std::system_error& e) {
        // Out of threads.  The pipeline is still running, so its last unref
        // must not happen here: keep the reaper's ref and abandon it like a
        // wedged one.
        s_liveReapers--;
        LogErr(VB_MEDIAOUT, "GStreamer: could not start a teardown thread (%s), abandoning the pipeline\n", e.what());
        RestartForStuckTeardowns("out of threads for pipeline teardowns");
        return false;
    }

    std::unique_lock<std::mutex> l(ctx->m);
    if (ctx->cv.wait_for(l, std::chrono::milliseconds(timeoutMs), [&] { return ctx->done; })) {
        return true;
    }
    // Given up on: if it does get there later, it runs ifLate (decided under
    // the lock, so a teardown finishing right now is one or the other).
    ctx->abandoned = true;
    l.unlock();
    int stuck = s_liveReapers.load();
    if (stuck >= STUCK_TEARDOWN_RESTART_LIMIT) {
        char why[96];
        snprintf(why, sizeof(why), "%d abandoned pipeline teardowns are still stuck", stuck);
        RestartForStuckTeardowns(why);
    }
    return false;
}

// Static audio sample buffer for WLED audio-reactive effects
std::array<float, GStreamerOutput::SAMPLE_BUFFER_SIZE> GStreamerOutput::s_sampleBuffer = {};
int GStreamerOutput::s_sampleWritePos = 0;
int GStreamerOutput::s_sampleRate = 0;
std::mutex GStreamerOutput::s_sampleMutex;
uint64_t GStreamerOutput::s_sampleLastWriteMs = 0;
std::atomic<uint64_t> GStreamerOutput::s_sampleTapReadMs{ 0 };

// One-time GStreamer initialization.
//
// Every entry point that touches the GStreamer API has to come through here
// first: gst_parse_launch() against an uninitialized library dereferences the
// (still null) value table and segfaults inside gst_value_deserialize() rather
// than reporting a GError.  Media playback used to be the only such entry
// point, so a lazy init on the playback path was enough; the video input and
// output managers now build pipelines from a config reload with no media in
// sight, which on a box that had never played anything took fppd down.
//
// Guarded on gst_is_initialized() rather than a local flag so it stays correct
// alongside any other caller that reached gst_init() first, and serialized
// because the WLED overlay, the managers and the playback path can all arrive
// here from different threads.
static std::mutex s_gstInitMutex;

// Caller holds s_gstInitMutex.
static void SetGStreamerEnvLocked() {
    static bool done = false;
    if (done) {
        return;
    }
    done = true;
    // Set PipeWire env vars so pipewiresink can find the FPP PipeWire runtime.
    // Both Simple PipeWire and PipeWire Advanced share the same runtime stack.
    if (isPipeWireBackend()) {
        setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire-fpp", 1);
        setenv("XDG_RUNTIME_DIR", "/run/pipewire-fpp", 1);
        setenv("PULSE_RUNTIME_PATH", "/run/pipewire-fpp/pulse", 1);
        LogInfo(VB_MEDIAOUT, "GStreamer: Set PipeWire env (PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp)\n");
    } else {
        std::string mediaBackend = getSetting("MediaBackend");
        LogInfo(VB_MEDIAOUT, "GStreamer: MediaBackend='%s', not setting PipeWire env\n", mediaBackend.c_str());
    }
}

// videoconvert's I420 kernels, as compiled by ORC 0.4.41 for arm64 (the version
// Raspberry Pi OS trixie ships), read two bytes past the end of the frame: the
// chroma load for the last pixels of each row takes 4 bytes where 2 remain.
// Inside a frame that lands in the next row, harmlessly.  At the end of the
// last V row it lands past the buffer -- also harmless in system memory, which
// has slack after it, but a hardware decoder's frames are mmapped V4L2 buffers
// sized exactly to the image.  When the image needs no alignment padding
// (1280x384, 640x192, ...) the frame ends on a page boundary and the over-read
// faults, killing fppd on the first frame of every play.  Reproduced against
// the stock libraries with a frame placed before an inaccessible page; ORC's C
// backup code reads the same frame cleanly.
//
// So a frame that a videoconvert is going to convert is first copied into
// system memory with tail padding, which is the slack GStreamer allocates for
// exactly this kind of SIMD over-read.  Frames already in system memory
// (software decoders) and converters running in passthrough (the HDMI
// branches, which hand the decoder's buffers to kmssink untouched) are left
// alone, so zero-copy playback keeps its zero copy.
static GstPadProbeReturn CopyDeviceFrameForConvert(GstPad* pad, GstPadProbeInfo* info, gpointer) {
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf) {
        return GST_PAD_PROBE_OK;
    }
    bool systemMemory = true;
    for (guint i = 0, n = gst_buffer_n_memory(buf); i < n; i++) {
        if (!gst_memory_is_type(gst_buffer_peek_memory(buf, i), GST_ALLOCATOR_SYSMEM)) {
            systemMemory = false;
            break;
        }
    }
    if (systemMemory) {
        return GST_PAD_PROBE_OK;
    }

    // Passthrough: identical caps on both sides, so the frame is never read.
    GstElement* convert = gst_pad_get_parent_element(pad);
    if (convert) {
        bool passthrough = false;
        GstPad* src = gst_element_get_static_pad(convert, "src");
        GstCaps* inCaps = gst_pad_get_current_caps(pad);
        GstCaps* outCaps = src ? gst_pad_get_current_caps(src) : nullptr;
        if (inCaps && outCaps) {
            passthrough = gst_caps_is_equal(inCaps, outCaps);
        }
        if (inCaps) {
            gst_caps_unref(inCaps);
        }
        if (outCaps) {
            gst_caps_unref(outCaps);
        }
        if (src) {
            gst_object_unref(src);
        }
        gst_object_unref(convert);
        if (passthrough) {
            return GST_PAD_PROBE_OK;
        }
    }

    gsize size = gst_buffer_get_size(buf);
    GstAllocationParams params;
    gst_allocation_params_init(&params);
    params.align = 15;
    params.padding = 64;
    GstBuffer* copy = gst_buffer_new_allocate(nullptr, size, &params);
    if (!copy) {
        return GST_PAD_PROBE_OK;
    }
    GstMapInfo map;
    if (!gst_buffer_map(copy, &map, GST_MAP_WRITE)) {
        gst_buffer_unref(copy);
        return GST_PAD_PROBE_OK;
    }
    gst_buffer_extract(buf, 0, map.data, size);
    gst_buffer_unmap(copy, &map);
    gst_buffer_copy_into(copy, buf,
                         (GstBufferCopyFlags)(GST_BUFFER_COPY_FLAGS | GST_BUFFER_COPY_TIMESTAMPS | GST_BUFFER_COPY_META),
                         0, -1);
    // ...except that gst_buffer_copy_into() leaves out every meta tagged
    // "memory" unless the memory itself is copied too, and GstVideoMeta is
    // one: it records where the planes sit.  Its offsets are buffer-relative
    // and the copy keeps every byte where it was, so it still holds for the
    // copy -- and without it videoconvert assumes the caps' default layout.
    // That default happens to match a plain linear frame, but not a padded
    // or tiled one: the Pi 4 HEVC decoder's NV12_128C8 pads each 128-byte
    // column to 1088 rows, and read as 1080 the picture shears and the
    // chroma comes from the wrong place.  So carry it over by hand, through
    // the meta's own copy transform.  Looked up by name because libfpp does
    // not link gstreamer-video; if the type was never registered, no buffer
    // can be carrying one.
    if (GType videoMetaApi = g_type_from_name("GstVideoMetaAPI")) {
        gpointer state = nullptr;
        while (GstMeta* meta = gst_buffer_iterate_meta_filtered(buf, &state, videoMetaApi)) {
            if (meta->info->transform_func) {
                GstMetaTransformCopy whole = { FALSE, 0, (gsize)-1 };
                meta->info->transform_func(copy, meta, buf, _gst_meta_transform_copy, &whole);
            }
        }
    }
    gst_buffer_unref(buf);
    GST_PAD_PROBE_INFO_DATA(info) = copy;
    return GST_PAD_PROBE_OK;
}

// The media path goes to filesrc as a property, not spliced into the
// gst_parse_launch() description.  Inside the description a '"' in the
// filename (uploads keep them) ended the quoted value early, so the file never
// played, and a crafted name could add elements to the pipeline.
static void SetFileSourceLocation(GstElement* pipeline, const std::string& path) {
    if (GstElement* fsrc = gst_bin_get_by_name(GST_BIN(pipeline), "fsrc")) {
        g_object_set(fsrc, "location", path.c_str(), NULL);
        gst_object_unref(fsrc);
    }
}

static void GuardVideoConvert(GstElement* element) {
    GstElementFactory* factory = gst_element_get_factory(element);
    if (!factory) {
        return;
    }
    const char* name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
    if (strcmp(name, "videoconvert") != 0 && strcmp(name, "videoconvertscale") != 0) {
        return;
    }
    GstPad* sink = gst_element_get_static_pad(element, "sink");
    if (sink) {
        gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, CopyDeviceFrameForConvert, nullptr, nullptr);
        gst_object_unref(sink);
    }
}

// The stateless V4L2 H.265 decoder is skipped for a stream software decode can
// keep up with.  GStreamer 1.26.2 (what Pi OS ships) dereferences a NULL
// request in v4l2slh265dec once the driver refuses a stream's bitstream
// parameters ("Driver did not accept the bitstream parameters"), which aborts
// fppd -- and when it happens on a MultiSync remote's mid-song start, every
// restart rejoins the same song and crashes again.  Fixed upstream in 1.26.10.
// The refusal depends on the stream, so it can't be told ahead of time; what
// software costs can: a Pi 4 decodes 1080p30 several times faster than real
// time.  Streams past 1080p60 keep the hardware decoder, which software could
// not play.
static constexpr int SOFTWARE_HEVC_MAX_PIXELS_PER_SECOND = 1920 * 1080 * 60;

// How late a frame may reach a pixel overlay model's appsink and still be
// shown (GstBaseSink's max-lateness): GStreamer's own video sinks use 20 ms.
static constexpr int VIDEO_OVERLAY_MAX_LATENESS_MS = 20;

static bool SkipStatelessHevcDecoder(GstCaps* caps, GstElementFactory* factory) {
    const gchar* name = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
    if (!name || strcmp(name, "v4l2slh265dec") != 0 || !caps || gst_caps_is_empty(caps)) {
        return false;
    }
    const GstStructure* st = gst_caps_get_structure(caps, 0);
    gint w = 0, h = 0, fpsN = 0, fpsD = 1;
    if (!gst_structure_get_int(st, "width", &w) || !gst_structure_get_int(st, "height", &h) || w <= 0 || h <= 0) {
        return false;  // size unknown: leave the choice as it was
    }
    gst_structure_get_fraction(st, "framerate", &fpsN, &fpsD);
    double fps = (fpsN > 0 && fpsD > 0) ? (double)fpsN / fpsD : 30.0;
    if ((double)w * h * fps > SOFTWARE_HEVC_MAX_PIXELS_PER_SECOND) {
        return false;
    }
    LogInfo(VB_MEDIAOUT, "GStreamer: decoding %dx%d H.265 in software, not with %s (it can abort fppd when the driver refuses a stream)\n",
            w, h, name);
    return true;
}

// decodebin's "autoplug-select", asked before it makes each element: note a
// hardware video decoder on the decodebin (see PipelineHasHwVideoDecoder) and
// let it go ahead, unless the HardwareDecoding setting is off: then skip it
// and decodebin moves on to the next decoder for the stream (the software
// one).  The values are GST_AUTOPLUG_SELECT_TRY (0) and _SKIP (2), whose enum
// is not public.
// A stream software decode can keep up with also skips the stateless H.265
// decoder (SkipStatelessHevcDecoder()).
static gint OnAutoplugSelect(GstElement* decodebin, GstPad*, GstCaps* caps, GstElementFactory* factory, gpointer) {
    if (SkipStatelessHevcDecoder(caps, factory)) {
        return 2;  // GST_AUTOPLUG_SELECT_SKIP, whose enum is not public either
    }
    const gchar* klass = gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS);
    if (klass && strstr(klass, "Decoder") && strstr(klass, "Video") && strstr(klass, "Hardware")) {
        if (getSettingInt("HardwareDecoding", 1) == 0) {
            return 2;
        }
        g_object_set_data(G_OBJECT(decodebin), HW_DECODER_CHOSEN_KEY, GINT_TO_POINTER(1));
    }
    return 0;
}

// The Pi 5's H.265 decoder writes only the Broadcom SAND layout (NV12_128C8:
// 128-byte columns), which kmssink cannot show: in GStreamer 1.26 the DRM
// modifier it hands the display leaves out the column height, and the AddFB
// fails.  So every frame went through videoconvert to be untiled by the CPU,
// and at 3840x2160 that cannot keep up: a 4K60 video showed about half its
// frames, on a whole core.  The Pi 5's ISP back end (PiSP) untiles and
// converts in hardware, and pispconvert (package gstreamer1.0-pispconvert)
// drives it: every frame of the same video, for about a quarter of a core.
// It goes between the decoder and the rest of the chain, so every output gets
// linear NV12: the display takes that as it is, and the converters after it
// (pixel overlay models, PipeWire video) no longer see a tiled frame.

// The decoder's DMABuf frames, in the SAND128 layout (DRM modifier
// 0x0700000000000004, 8- or 10-bit): what pispconvert is given.  It is never
// given SAND frames in system memory -- see OfferSandToIsp().
static bool CapsAreDmaSand(const GstCaps* caps) {
    if (!caps) {
        return false;
    }
    for (guint i = 0, n = gst_caps_get_size(caps); i < n; i++) {
        const GstStructure* st = gst_caps_get_structure(caps, i);
        const gchar* format = gst_structure_get_string(st, "format");
        const gchar* drm = gst_structure_get_string(st, "drm-format");
        if (format && drm && !strcmp(format, "DMA_DRM") && g_str_has_suffix(drm, ":0x0700000000000004")) {
            return true;
        }
    }
    return false;
}

// The same layout in system memory: what the decoder writes when nothing
// answered its question for a converter (see OfferSandToIsp()).
static bool CapsAreSystemSand(const GstCaps* caps) {
    if (!caps) {
        return false;
    }
    for (guint i = 0, n = gst_caps_get_size(caps); i < n; i++) {
        const gchar* format = gst_structure_get_string(gst_caps_get_structure(caps, i), "format");
        if (format && (!strcmp(format, "NV12_128C8") || !strcmp(format, "NV12_10LE32_128C8"))) {
            return true;
        }
    }
    return false;
}

// pispconvert installed, and a PiSP back end to run it: a Pi 4 can have the
// package (the image is shared) but has no PiSP.
static bool HavePispConverter() {
    static const bool have = [] {
        GstElementFactory* factory = gst_element_factory_find("pispconvert");
        if (!factory) {
            return false;
        }
        gst_object_unref(factory);
        bool backend = false;
        if (DIR* dir = opendir("/sys/bus/media/devices")) {
            while (struct dirent* ent = readdir(dir)) {
                if (ent->d_name[0] == '.') {
                    continue;
                }
                std::string model = GetFileContents(std::string("/sys/bus/media/devices/") + ent->d_name + "/model");
                if (model.rfind("pispbe", 0) == 0) {
                    backend = true;
                    break;
                }
            }
            closedir(dir);
        }
        return backend;
    }();
    return have;
}

// pispconvert's colour conversion.  It always goes YUV -> RGB -> YUV, and in
// pispconvert 1.8.0 (libpisp 1.8.0) every limited-range colour space on the
// input side (rec709, smpte170m) wrecks the chroma -- red comes out magenta --
// while full-range BT.601 ("jpeg") in and out comes back within a level or
// two of the decoded picture (52 dB against a software decode, 8- and
// 10-bit).  That round trip is a near-identity whatever the stream's real
// colour space is, so the converter is told "jpeg" on both sides, and the
// stream's own colorimetry is put back on the caps after it, so everything
// downstream sees what it would have seen without the converter.
static const char* SAND_ISP_COLORIMETRY = "1:4:0:0";  // full range, BT.601
static const char* SAND_COLORIMETRY_KEY = "fpp-sand-colorimetry";

static GstCaps* CapsWithColorimetry(const GstCaps* caps, const char* colorimetry) {
    GstCaps* out = gst_caps_copy(caps);
    for (guint i = 0, n = gst_caps_get_size(out); i < n; i++) {
        GstStructure* st = gst_caps_get_structure(out, i);
        if (colorimetry && *colorimetry) {
            gst_structure_set(st, "colorimetry", G_TYPE_STRING, colorimetry, NULL);
        } else {
            gst_structure_remove_field(st, "colorimetry");
        }
    }
    return out;
}

static void ReplaceCapsEvent(GstPadProbeInfo* info, GstCaps* caps) {
    GstEvent* replacement = gst_event_new_caps(caps);
    gst_caps_unref(caps);
    gst_event_unref(GST_PAD_PROBE_INFO_EVENT(info));
    GST_PAD_PROBE_INFO_DATA(info) = replacement;
}

// pispconvert does not take its output size from its input: with none given
// downstream it fails ("no width property given").  So the size is pinned in
// a capsfilter after it, from each caps event the decoder sends, which also
// follows a stream that changes size.  The display can import the DMABuf
// frames as they are; a converter downstream takes system memory instead.
static void SetSandOutputCaps(GstElement* capsfilter, const GstCaps* inCaps) {
    gint w = 0, h = 0;
    const GstStructure* st = gst_caps_get_structure(inCaps, 0);
    if (!st || !gst_structure_get_int(st, "width", &w) || !gst_structure_get_int(st, "height", &h)) {
        return;
    }
    GstCaps* out = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "DMA_DRM",
                                       "drm-format", G_TYPE_STRING, "NV12",
                                       "width", G_TYPE_INT, w, "height", G_TYPE_INT, h,
                                       "colorimetry", G_TYPE_STRING, SAND_ISP_COLORIMETRY, NULL);
    gst_caps_set_features(out, 0, gst_caps_features_new("memory:DMABuf", NULL));
    gst_caps_append(out, gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "NV12",
                                             "width", G_TYPE_INT, w, "height", G_TYPE_INT, h,
                                             "colorimetry", G_TYPE_STRING, SAND_ISP_COLORIMETRY, NULL));
    g_object_set(capsfilter, "caps", out, NULL);
    gst_caps_unref(out);
}

// Into the converter: remember the stream's colorimetry, size the output, and
// hand the converter "jpeg".
static GstPadProbeReturn OnSandConverterCaps(GstPad*, GstPadProbeInfo* info, gpointer capsfilter) {
    GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
    if (!event || GST_EVENT_TYPE(event) != GST_EVENT_CAPS) {
        return GST_PAD_PROBE_OK;
    }
    GstCaps* caps = nullptr;
    gst_event_parse_caps(event, &caps);
    if (!caps || gst_caps_is_empty(caps)) {
        return GST_PAD_PROBE_OK;
    }
    const gchar* colorimetry = gst_structure_get_string(gst_caps_get_structure(caps, 0), "colorimetry");
    g_object_set_data_full(G_OBJECT(capsfilter), SAND_COLORIMETRY_KEY, g_strdup(colorimetry ? colorimetry : ""), g_free);
    SetSandOutputCaps(GST_ELEMENT(capsfilter), caps);
    ReplaceCapsEvent(info, CapsWithColorimetry(caps, SAND_ISP_COLORIMETRY));
    return GST_PAD_PROBE_OK;
}

// Out of the capsfilter: the stream's own colorimetry again.
static GstPadProbeReturn OnSandOutputCaps(GstPad*, GstPadProbeInfo* info, gpointer capsfilter) {
    GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
    if (!event || GST_EVENT_TYPE(event) != GST_EVENT_CAPS) {
        return GST_PAD_PROBE_OK;
    }
    GstCaps* caps = nullptr;
    gst_event_parse_caps(event, &caps);
    const gchar* colorimetry = (const gchar*)g_object_get_data(G_OBJECT(capsfilter), SAND_COLORIMETRY_KEY);
    if (caps && colorimetry) {
        ReplaceCapsEvent(info, CapsWithColorimetry(caps, colorimetry));
    }
    return GST_PAD_PROBE_OK;
}

// One pispconvert takes one PiSP back end for as long as it runs.  A Pi 5 has
// two, shared with the camera stack, and libpisp 1.8.0 hands only one of them
// to any one process: its device lock is a POSIX record lock, which never
// conflicts within a process, so a second converter in fppd picks the same
// back end and fails to start.  So a converter is started before anything
// depends on it, and when it cannot be, the video goes the way it went
// before: untiled by the CPU (and see OnPadAdded() for a prepared one).
static GstElement* StartPispConverter() {
    GstElement* convert = gst_element_factory_make("pispconvert", "vpisp");
    if (!convert) {
        return nullptr;
    }
    gst_object_ref_sink(convert);
    if (gst_element_set_state(convert, GST_STATE_PAUSED) == GST_STATE_CHANGE_FAILURE) {
        gst_element_set_state(convert, GST_STATE_NULL);
        gst_object_unref(convert);
        return nullptr;
    }
    return convert;
}

static void StopPispConverter(gpointer convert) {
    gst_element_set_state(GST_ELEMENT(convert), GST_STATE_NULL);
    gst_object_unref(convert);
}

// A decodebin's converter, started when its decoder asked what to produce
// and waiting for the decoder's pad (AddSandConverter()); and a mark that
// the attempt was made, so a busy ISP is not asked again for every query.
static const char* PISP_CONVERTER_KEY = "fpp-pispconvert";
static const char* PISP_TRIED_KEY = "fpp-pispconvert-tried";

// decodebin's "autoplug-query" for a decoder that can write SAND frames.  The
// decoder picks the form of its output once, before decodebin has exposed its
// pad, so before anything is linked to it, and with nothing downstream it
// picks system memory: pispconvert then copies every tiled frame in with the
// CPU, near half a core at 4K60.  Answered with what pispconvert takes, the
// decoder hands over its DMABuf frames instead, which the ISP reads in place.
// Only answered once a converter has started, because a DMABuf SAND frame is
// one that nothing else here can read.
static gboolean OfferSandToIsp(GstElement* bin, GstPad* pad, GstElement* element, GstQuery* query, gpointer) {
    if (GST_QUERY_TYPE(query) != GST_QUERY_CAPS || GST_PAD_DIRECTION(pad) != GST_PAD_SRC || !HavePispConverter()) {
        return FALSE;
    }
    // Asked for a video decoder whose output templates name the SAND formats.
    // `pad` is decodebin's own pad, whose template is ANY, so the decoder's
    // factory is what says; a demuxer's ANY template would match them too.
    GstElementFactory* factory = element ? gst_element_get_factory(element) : nullptr;
    const gchar* klass = factory ? gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS) : nullptr;
    if (!klass || !strstr(klass, "Decoder") || !strstr(klass, "Video")) {
        return FALSE;
    }
    static GstStaticCaps sandCaps = GST_STATIC_CAPS("video/x-raw, format=(string){ NV12_128C8, NV12_10LE32_128C8 }");
    GstCaps* sand = gst_static_caps_get(&sandCaps);
    bool writesSand = false;
    for (const GList* t = gst_element_factory_get_static_pad_templates(factory); t && !writesSand; t = t->next) {
        GstStaticPadTemplate* tmpl = (GstStaticPadTemplate*)t->data;
        if (tmpl->direction == GST_PAD_SRC) {
            GstCaps* caps = gst_static_caps_get(&tmpl->static_caps);
            writesSand = !gst_caps_is_any(caps) && gst_caps_can_intersect(caps, sand);
            gst_caps_unref(caps);
        }
    }
    gst_caps_unref(sand);
    if (!writesSand) {
        return FALSE;
    }
    GstElement* convert = GST_ELEMENT(g_object_get_data(G_OBJECT(bin), PISP_CONVERTER_KEY));
    if (!convert && !g_object_get_data(G_OBJECT(bin), PISP_TRIED_KEY)) {
        g_object_set_data(G_OBJECT(bin), PISP_TRIED_KEY, GINT_TO_POINTER(1));
        if ((convert = StartPispConverter())) {
            g_object_set_data_full(G_OBJECT(bin), PISP_CONVERTER_KEY, convert, StopPispConverter);
        }
    }
    if (!convert) {
        return FALSE;
    }
    GstCaps* filter = nullptr;
    gst_query_parse_caps(query, &filter);
    GstPad* sink = gst_element_get_static_pad(convert, "sink");
    GstCaps* accepted = gst_pad_query_caps(sink, filter);
    gst_object_unref(sink);
    gst_query_set_caps_result(query, accepted);
    gst_caps_unref(accepted);
    return TRUE;
}

// Whether every structure of `caps` is in system memory.
static bool CapsAreSystemMemoryOnly(const GstCaps* caps) {
    if (!caps || gst_caps_is_empty(caps) || gst_caps_is_any(caps)) {
        return false;
    }
    for (guint i = 0, n = gst_caps_get_size(caps); i < n; i++) {
        GstCapsFeatures* f = gst_caps_get_features(caps, i);
        if (f && (gst_caps_features_is_any(f) || !gst_caps_features_is_equal(f, GST_CAPS_FEATURES_MEMORY_SYSTEM_MEMORY))) {
            return false;
        }
    }
    return true;
}

// decodebin's "autoplug-query" for a hardware video decoder that can write
// DMABuf frames, when the video chain it will be linked to reads only system
// memory: a pixel overlay model's converter (videoconvertscale to RGB), or a
// branch of one.  The decoder picks the form of its output before decodebin
// has exposed its pad, with nothing linked downstream, and then picks its
// first template: DMABuf.  The Pi 4's H.264 decoder does, and a converter
// can't read DMABuf -- it can only pass it through.  Once linked, the chain
// asks the decoder to change to system memory, but by then the first frame
// may be on its way in DMABuf, and the play fails "not-negotiated" before it
// starts.  Answered with what the chain takes, the decoder picks system
// memory from the start.  A chain that does take DMABuf (the display, through
// a converter in passthrough) is left to the decoder, as before.
static gboolean OfferChainCapsToDecoder(GstElement* bin, GstPad* pad, GstElement* element, GstQuery* query) {
    if (GST_QUERY_TYPE(query) != GST_QUERY_CAPS || GST_PAD_DIRECTION(pad) != GST_PAD_SRC || !element) {
        return FALSE;
    }
    GstElementFactory* factory = gst_element_get_factory(element);
    const gchar* klass = factory ? gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS) : nullptr;
    if (!klass || !strstr(klass, "Decoder") || !strstr(klass, "Video")) {
        return FALSE;
    }
    bool writesDmaBuf = false;
    for (const GList* t = gst_element_factory_get_static_pad_templates(factory); t && !writesDmaBuf; t = t->next) {
        GstStaticPadTemplate* tmpl = (GstStaticPadTemplate*)t->data;
        if (tmpl->direction != GST_PAD_SRC) {
            continue;
        }
        GstCaps* caps = gst_static_caps_get(&tmpl->static_caps);
        for (guint i = 0, n = gst_caps_is_any(caps) ? 0 : gst_caps_get_size(caps); i < n && !writesDmaBuf; i++) {
            GstCapsFeatures* f = gst_caps_get_features(caps, i);
            writesDmaBuf = f && gst_caps_features_contains(f, "memory:DMABuf");  // GST_CAPS_FEATURE_MEMORY_DMABUF, from gstreamer-allocators
        }
        gst_caps_unref(caps);
    }
    if (!writesDmaBuf) {
        return FALSE;
    }
    // The video chain starts at the pipeline's VIDEO_CHAIN_HEAD, next to the
    // decodebin: playback's queue, or the converter after a video input's
    // decodebin (VideoInputManager).  A decodebin inside a uridecodebin
    // finds it a level up.
    GstElement* chainHead = nullptr;
    GstObject* parent = gst_object_get_parent(GST_OBJECT(bin));
    while (parent && GST_IS_BIN(parent) && !chainHead) {
        chainHead = gst_bin_get_by_name(GST_BIN(parent), GStreamerOutput::VIDEO_CHAIN_HEAD);
        GstObject* up = chainHead ? nullptr : gst_object_get_parent(parent);
        gst_object_unref(parent);
        parent = up;
    }
    if (parent) {
        gst_object_unref(parent);
    }
    if (!chainHead) {
        return FALSE;
    }
    GstCaps* filter = nullptr;
    gst_query_parse_caps(query, &filter);
    GstPad* sink = gst_element_get_static_pad(chainHead, "sink");
    GstCaps* accepted = sink ? gst_pad_query_caps(sink, filter) : nullptr;
    if (sink) {
        gst_object_unref(sink);
    }
    gst_object_unref(chainHead);
    gboolean answered = FALSE;
    if (CapsAreSystemMemoryOnly(accepted)) {
        gst_query_set_caps_result(query, accepted);
        answered = TRUE;
    }
    if (accepted) {
        gst_caps_unref(accepted);
    }
    return answered;
}

static gboolean OnAutoplugQuery(GstElement* bin, GstPad* pad, GstElement* element, GstQuery* query, gpointer data) {
    return OfferSandToIsp(bin, pad, element, query, data) || OfferChainCapsToDecoder(bin, pad, element, query);
}

#ifdef FPP_KMS_BRANCH_ISOLATION
// pispconvert (libpisp 1.8.0) writes its frames into a fixed ring of
// output-buffer-count buffers, round-robin, and hands each one downstream as
// a new DMABuf on the same memory, with nothing to tell it when downstream is
// done with one.  So it wrote frame N+4 into frame N's buffer whether or not
// frame N was still held: queued, waiting to be shown, or on the display, which
// scans a frame out of its buffer for as long as it shows it.  More than four
// are often held between the ISP and the display (a queue, the persistent
// display's hand-off, the frame on screen and the one waiting for the flip),
// and the display then showed the ISP writing the next frame over the one it
// was showing: the picture tore in the ISP's tiles.
//
// So each frame the ISP hands out is followed until every piece of memory
// holding it has been freed, and before the ISP is given a frame, it waits
// until the buffer that frame will be written into -- the one it wrote
// output-buffer-count frames ago -- is no longer held.  It waits as a full
// queue would: the frames ahead of it are shown and released in their time.
// A flush or a stop wakes it.
//
// A display keeps the frame on screen until a newer one is shown, so the wait
// for that frame's buffer ends only if one of the frames after it gets there.
// ShowLateFrames() keeps the elements in between from dropping them for being
// late; a new element after the ISP must not either.  They can still be lost,
// to a seek's flush for one, so the wait gives up in the end (IspWaitIsStuck()).
struct IspOutputRing {
    std::mutex lock;
    std::condition_variable released;
    guint count = 0;
    guint64 frames = 0;              // frames given to the ISP so far
    std::vector<ino_t> written;      // by frame % count: the buffer that frame was written into
    std::map<ino_t, int> held;       // memories alive per ISP buffer
    guint overwritten = 0;           // times the wait gave up
};

static GQuark IspHoldQuark() {
    static GQuark quark = g_quark_from_static_string("fpp-isp-output-hold");
    return quark;
}

struct IspHold {
    std::shared_ptr<IspOutputRing> ring;
    ino_t buffer;
};

static void ReleaseIspHold(gpointer data) {
    IspHold* hold = static_cast<IspHold*>(data);
    {
        std::lock_guard<std::mutex> l(hold->ring->lock);
        auto it = hold->ring->held.find(hold->buffer);
        if (it != hold->ring->held.end() && --it->second <= 0) {
            hold->ring->held.erase(it);
        }
    }
    hold->ring->released.notify_all();
    delete hold;
}

static ino_t IspBufferOf(GstMemory* mem) {
    struct stat st;
    if (!mem || !gst_is_dmabuf_memory(mem) || fstat(gst_dmabuf_memory_get_fd(mem), &st) != 0) {
        return 0;
    }
    return st.st_ino;
}

// The ISP's output: note which of its buffers the frame is in, and follow
// every memory of it until it is freed.
static GstPadProbeReturn OnIspOutput(GstPad*, GstPadProbeInfo* info, gpointer data) {
    auto ring = *static_cast<std::shared_ptr<IspOutputRing>*>(data);
    GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!buf) {
        return GST_PAD_PROBE_OK;
    }
    std::lock_guard<std::mutex> l(ring->lock);
    ino_t first = 0;
    for (guint i = 0, n = gst_buffer_n_memory(buf); i < n; i++) {
        GstMemory* mem = gst_buffer_peek_memory(buf, i);
        ino_t id = IspBufferOf(mem);
        if (!id || gst_mini_object_get_qdata(GST_MINI_OBJECT(mem), IspHoldQuark())) {
            continue;
        }
        if (!first) {
            first = id;
        }
        ring->held[id]++;
        gst_mini_object_set_qdata(GST_MINI_OBJECT(mem), IspHoldQuark(), new IspHold{ ring, id }, ReleaseIspHold);
    }
    // The frame the ISP has just written is frame `frames - 1`.
    if (ring->frames > 0 && ring->count) {
        ring->written[(ring->frames - 1) % ring->count] = first;
    }
    return GST_PAD_PROBE_OK;
}

// Whether the ISP waits for a buffer that nothing will release.  With no newer
// frame left after the ISP, that is certain.  With one, it is on its way to
// replace the frame -- unless two displays each keep a different one, so a wait
// longer than any normal gap between frames counts too (and shorter than
// STALL_TIMEOUT_MS, which ends the video).  Only the time spent playing: before
// that, a video built ahead of its start waits for as long as it takes.
static bool IspWaitIsStuck(const IspOutputRing& ring, ino_t target, std::chrono::steady_clock::duration waited,
                           std::chrono::steady_clock::duration playing) {
    for (ino_t id : ring.written) {
        if (id && id != target && ring.held.count(id)) {
            return playing >= std::chrono::seconds(3);
        }
    }
    return waited >= std::chrono::milliseconds(100);
}

static bool ParentIsPlaying(GstPad* pad) {
    GstElement* element = gst_pad_get_parent_element(pad);
    if (!element) {
        return false;
    }
    GST_OBJECT_LOCK(element);
    bool playing = GST_STATE(element) == GST_STATE_PLAYING;
    GST_OBJECT_UNLOCK(element);
    gst_object_unref(element);
    return playing;
}

// A frame for the ISP: wait until the buffer it will be written into is free.
static GstPadProbeReturn OnIspInput(GstPad* pad, GstPadProbeInfo* info, gpointer data) {
    auto ring = *static_cast<std::shared_ptr<IspOutputRing>*>(data);
    std::unique_lock<std::mutex> l(ring->lock);
    if (!ring->count) {
        return GST_PAD_PROBE_OK;
    }
    ino_t target = ring->written[ring->frames % ring->count];
    auto start = std::chrono::steady_clock::now();
    auto playingSince = start;
    bool logged = false;
    while (target && ring->held.count(target)) {
        if (GST_PAD_IS_FLUSHING(pad)) {
            return GST_PAD_PROBE_DROP;
        }
        ring->released.wait_for(l, std::chrono::milliseconds(20));
        auto now = std::chrono::steady_clock::now();
        if (!ParentIsPlaying(pad)) {
            playingSince = now;
        }
        if (ring->held.count(target) && IspWaitIsStuck(*ring, target, now - start, now - playingSince)) {
            // A torn frame, rather than a picture that stays frozen.
            if (ring->overwritten++ == 0) {
                LogWarn(VB_MEDIAOUT, "GStreamer: the Pi 5 ISP (pispconvert) got no free buffer and wrote over a frame still in use; the picture may tear for a moment\n");
            } else {
                LogDebug(VB_MEDIAOUT, "GStreamer: the Pi 5 ISP wrote over a frame still in use, %u times now\n", ring->overwritten);
            }
            break;
        }
        if (!logged && now - start > std::chrono::seconds(2)) {
            LogDebug(VB_MEDIAOUT, "GStreamer: the Pi 5 ISP has waited 2 s for a frame it wrote to be released\n");
            logged = true;
        }
    }
    ring->frames++;
    return GST_PAD_PROBE_OK;
}

static void DeleteIspRing(gpointer data) {
    delete static_cast<std::shared_ptr<IspOutputRing>*>(data);
}

static void FollowIspOutput(GstElement* convert, GstPad* sink) {
    auto ring = std::make_shared<IspOutputRing>();
    guint count = 0;
    g_object_get(convert, "output-buffer-count", &count, NULL);
    ring->count = count;
    ring->written.assign(count, 0);
    if (GstPad* src = gst_element_get_static_pad(convert, "src0")) {
        gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_BUFFER, OnIspOutput, new std::shared_ptr<IspOutputRing>(ring),
                          DeleteIspRing);
        gst_object_unref(src);
    }
    gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_BUFFER, OnIspInput, new std::shared_ptr<IspOutputRing>(ring),
                      DeleteIspRing);
}
#endif

// Puts pispconvert ! capsfilter ahead of `chainHead` for a decoder pad
// carrying SAND frames, and returns the pad the decoder should link to, or
// nullptr to link it to the chain as before.  The converter is the one
// OfferSandToIsp() started, else one started now.
static GstPad* AddSandConverter(GstElement* decodebin, GstElement* pipeline, GstElement* chainHead, GstCaps* caps) {
    GstElement* convert = GST_ELEMENT(g_object_steal_data(G_OBJECT(decodebin), PISP_CONVERTER_KEY));
    if (!pipeline || !chainHead || !CapsAreDmaSand(caps) || !HavePispConverter()) {
        if (convert) {
            StopPispConverter(convert);
        }
        return nullptr;
    }
    if (!convert && !(convert = StartPispConverter())) {
        return nullptr;
    }
    GstElement* capsfilter = gst_element_factory_make("capsfilter", "vpispcaps");
    if (!capsfilter) {
        StopPispConverter(convert);
        return nullptr;
    }
    SetSandOutputCaps(capsfilter, caps);
    GstPad* sink = gst_element_get_static_pad(convert, "sink");
    gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, OnSandConverterCaps, capsfilter, nullptr);
    if (GstPad* src = gst_element_get_static_pad(capsfilter, "src")) {
        gst_pad_add_probe(src, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, OnSandOutputCaps, capsfilter, nullptr);
        gst_object_unref(src);
    }
#ifdef FPP_KMS_BRANCH_ISOLATION
    FollowIspOutput(convert, sink);
#endif

    gst_bin_add_many(GST_BIN(pipeline), convert, capsfilter, NULL);
    gst_object_unref(convert);  // the bin has it now
    bool ok = gst_element_link_pads(convert, "src0", capsfilter, "sink") && gst_element_link(capsfilter, chainHead) &&
              gst_element_sync_state_with_parent(capsfilter) && gst_element_sync_state_with_parent(convert);
    if (!ok) {
        LogWarn(VB_MEDIAOUT, "GStreamer: could not put the Pi 5 ISP (pispconvert) in the video chain; untiling the video on the CPU\n");
        for (GstElement* e : { convert, capsfilter }) {
            gst_element_set_state(e, GST_STATE_NULL);
            gst_bin_remove(GST_BIN(pipeline), e);  // unlinks, and drops the bin's ref
        }
        gst_object_unref(sink);
        return nullptr;
    }
    LogInfo(VB_MEDIAOUT, "GStreamer: untiling the decoder's SAND frames with the Pi 5 ISP (pispconvert)\n");
    return sink;
}

// Has the displays show the ISP's frames late rather than drop them, which
// froze the picture after a few in a row (see IspOutputRing).  A transform drops
// late frames as a sink does, even one that converts nothing ("qos").  Both still
// tell the decoder about late frames, and it drops some ahead of the ISP to catch
// up.  Not the slot channel's converter: its sink gets copies, so a frame dropped
// there lets go of its ISP buffer.  `displaySink` is null when only the other
// HDMI outputs show the video; their sinks never drop late frames.
static void ShowLateFrames(GstElement* pipeline, GstElement* displaySink) {
    if (displaySink) {
        g_object_set(displaySink, "max-lateness", (gint64)-1, NULL);
    }
    GstIterator* it = gst_bin_iterate_elements(GST_BIN(pipeline));
    GValue item = G_VALUE_INIT;
    bool done = false;
    while (!done) {
        switch (gst_iterator_next(it, &item)) {
        case GST_ITERATOR_OK: {
            GstElement* element = GST_ELEMENT(g_value_get_object(&item));
            if (!GST_OBJECT_FLAG_IS_SET(element, GST_ELEMENT_FLAG_SINK) &&
                g_object_class_find_property(G_OBJECT_GET_CLASS(element), "qos") &&
                strcmp(GST_OBJECT_NAME(element), "vchconv") != 0) {
                g_object_set(element, "qos", FALSE, NULL);
            }
            g_value_reset(&item);
            break;
        }
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&item);
    gst_iterator_free(it);
}

static void WatchDecoderChoice(GstElement* element) {
    GstElementFactory* factory = gst_element_get_factory(element);
    if (factory && strcmp(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "decodebin") == 0) {
        g_signal_connect(element, "autoplug-select", G_CALLBACK(OnAutoplugSelect), nullptr);
        g_signal_connect(element, "autoplug-query", G_CALLBACK(OnAutoplugQuery), nullptr);
    }
}

static void OnDeepElementAdded(GstBin*, GstBin*, GstElement* element, gpointer) {
    GuardVideoConvert(element);
    WatchDecoderChoice(element);
}

void GStreamerOutput::GuardVideoConvertInputs(GstElement* pipeline) {
    if (!pipeline || !GST_IS_BIN(pipeline)) {
        return;
    }
    // Converters added from here on: deferred branches, and the ones
    // decodebin and friends plug for themselves.
    g_signal_connect(pipeline, "deep-element-added", G_CALLBACK(OnDeepElementAdded), nullptr);
    // ...and the ones already there.
    GstIterator* it = gst_bin_iterate_recurse(GST_BIN(pipeline));
    GValue item = G_VALUE_INIT;
    bool done = false;
    while (!done) {
        switch (gst_iterator_next(it, &item)) {
        case GST_ITERATOR_OK:
            GuardVideoConvert(GST_ELEMENT(g_value_get_object(&item)));
            WatchDecoderChoice(GST_ELEMENT(g_value_get_object(&item)));
            g_value_reset(&item);
            break;
        case GST_ITERATOR_RESYNC:
            gst_iterator_resync(it);
            break;
        default:
            done = true;
            break;
        }
    }
    g_value_unset(&item);
    gst_iterator_free(it);
}

void GStreamerOutput::EnsureGStreamerInit() {
    std::lock_guard<std::mutex> lock(s_gstInitMutex);
    if (!gst_is_initialized()) {
        LogDebug(VB_MEDIAOUT, "GStreamer: EnsureGStreamerInit() entered\n");
        SetGStreamerEnvLocked();
        LogDebug(VB_MEDIAOUT, "GStreamer: Calling gst_init()...\n");
        gst_init(nullptr, nullptr);
        LogInfo(VB_MEDIAOUT, "GStreamer initialized: %s\n", gst_version_string());
    }
}

void GStreamerOutput::PreloadAsync() {
    {
        // setenv() is not safe against a concurrent getenv() on another
        // thread, so it happens here, on the caller's, rather than on the
        // background thread below.
        std::lock_guard<std::mutex> lock(s_gstInitMutex);
        SetGStreamerEnvLocked();
    }
    std::thread([]() {
        SetThreadName("FPP-GstInit");
        EnsureGStreamerInit();
    }).detach();
}

std::string GStreamerOutput::PipeWireSinkNameForSlot(int slot) {
    std::string sinkName = getSetting("PipeWireSinkName");
    // For multi-stream slots > 1, check for a per-slot PipeWire sink setting.
    // Format: PipeWireSinkName_2, PipeWireSinkName_3, etc.
    // If not set, falls back to the global PipeWireSinkName.
    if (slot > 1) {
        std::string slotSinkName = getSetting(("PipeWireSinkName_" + std::to_string(slot)).c_str());
        if (!slotSinkName.empty()) {
            sinkName = slotSinkName;
        }
    }
    return sinkName;
}

// Pick the best available ALSA-direct audio sink element.
//
// We prefer alsasink (avoids autoaudiosink's slow pulsesink probe in
// ALSA-only mode), but the gstreamer1.0-alsa plugin is not present on
// every install — older/upgraded systems may lack it.  If alsasink is
// not registered, gst_parse_launch() / gst_element_factory_make() fail
// with "no element alsasink" and audio never starts.  Fall back to
// autoaudiosink so playback always works.  Result is cached; must be
// called after gst_init().
static const char* GetAlsaDirectSinkName() {
#ifdef PLATFORM_OSX
    // No ALSA on macOS; autoaudiosink picks osxaudiosink (the default output
    // device), and there is no slow pulsesink probe to avoid.
    return "autoaudiosink";
#endif
    static const char* cached = nullptr;
    if (!cached) {
        GstElementFactory* f = gst_element_factory_find("alsasink");
        if (f) {
            gst_object_unref(f);
            cached = "alsasink";
        } else {
            LogWarn(VB_MEDIAOUT, "GStreamer: alsasink not available "
                                 "(gstreamer1.0-alsa not installed) — "
                                 "falling back to autoaudiosink\n");
            cached = "autoaudiosink";
        }
    }
    return cached;
}

// Resolve a DRM connector name (e.g., "HDMI-A-1") to its card path, connector ID,
// connection status, and current display resolution by scanning sysfs.
// Works on all Pi models (Pi 3/4/5) and x86 — no libdrm ioctls needed.
GStreamerOutput::DrmConnectorInfo GStreamerOutput::ResolveDrmConnector(const std::string& connectorName) {
    DrmConnectorInfo info;

    // Scan /sys/class/drm/ for cardN-<connectorName>
    for (int cardNum = 0; cardNum < 8; cardNum++) {
        std::string sysBase = "/sys/class/drm/card" + std::to_string(cardNum) + "-" + connectorName;
        std::string statusPath = sysBase + "/status";
        if (!FileExists(statusPath))
            continue;

        info.cardPath = "/dev/dri/card" + std::to_string(cardNum);

        // Read connection status
        std::string status = GetFileContents(statusPath);
        info.connected = (status.find("connected") != std::string::npos &&
                          status.find("disconnected") == std::string::npos);

        // Read connector ID (available since Linux 5.x)
        std::string cidPath = sysBase + "/connector_id";
        if (FileExists(cidPath)) {
            std::string cidStr = GetFileContents(cidPath);
            info.connectorId = atoi(cidStr.c_str());
        }

        // Read display resolution from first available mode
        std::string modesPath = sysBase + "/modes";
        if (FileExists(modesPath)) {
            std::ifstream mf(modesPath);
            std::string firstMode;
            if (std::getline(mf, firstMode) && !firstMode.empty()) {
                // Format: "1920x1080" or "1280x720"
                size_t xpos = firstMode.find('x');
                if (xpos != std::string::npos) {
                    info.displayWidth = atoi(firstMode.substr(0, xpos).c_str());
                    info.displayHeight = atoi(firstMode.substr(xpos + 1).c_str());
                }
            }
        }

        LogDebug(VB_MEDIAOUT, "GStreamer DRM: %s on card%d connector_id=%d connected=%d display=%dx%d\n",
                connectorName.c_str(), cardNum, info.connectorId, info.connected,
                info.displayWidth, info.displayHeight);
        break;
    }

    return info;
}

// ──────────────────────────────────────────────────────────────────────────────
// Read the maximum per-member delay (ms) across all enabled PipeWire audio
// output groups.  This compensates the GStreamer ts-offset so that audio
// through the longest-delayed PipeWire path still lines up with video.
// ──────────────────────────────────────────────────────────────────────────────
static int GetMaxPipeWireGroupDelayMs() {
    std::string configPath = FPP_DIR_CONFIG("/pipewire-audio-groups.json");
    if (!FileExists(configPath))
        return 0;

    Json::Value root;
    if (!LoadJsonFromFile(configPath, root, JsonRoot::Object) || !root.isMember("groups"))
        return 0;

    int maxDelay = 0;
    // A value of the wrong JSON type threw from here, on every media start,
    // to std::terminate; use what could be read.
    try {
        for (const auto& group : root["groups"]) {
            if (!group.get("enabled", false).asBool())
                continue;
            for (const auto& member : group["members"]) {
                int delayMs = member.get("delayMs", 0).asInt();
                if (delayMs > maxDelay)
                    maxDelay = delayMs;
            }
        }
    } catch (const std::exception& e) {
        WarningHolder::InvalidConfigEntry("pipewire-audio-groups.json", e.what());
    }
    return maxDelay;
}

// ──────────────────────────────────────────────────────────────────────────────
// Sample rate the PipeWire graph clock is running at, or 0 if it can't be
// determined.  Every stream that arrives at a different rate is resampled by
// its client-side adapter for as long as it plays, so this is what the decode
// chain wants to line up with.
//
// The live daemon is the authority (a card can refine the configured rate
// upward, and force-rate can override it outright), so ask it; the generated
// conf is only a fallback for when the query fails.  Cached for the life of
// the process: the graph rate only changes when the PipeWire daemon restarts,
// and fppd restarts with it.
// ──────────────────────────────────────────────────────────────────────────────
static int GetPipeWireGraphRate() {
    // Atomic: media starts on several threads can ask at once.
    static std::atomic<int> cachedRate{ -1 };
    if (cachedRate >= 0)
        return cachedRate;

    // pw-metadata prints lines of the form
    //   update: id:0 key:'clock.rate' value:'44100' type:''
    auto metadataValue = [](const std::string& out, const std::string& key) -> int {
        std::string needle = "key:'" + key + "' value:'";
        size_t p = out.find(needle);
        if (p == std::string::npos)
            return 0;
        p += needle.size();
        size_t e = out.find('\'', p);
        if (e == std::string::npos)
            return 0;
        return atoi(out.substr(p, e - p).c_str());
    };

    // Bounded: this runs inside Start(), which StartMediaOutput() calls with
    // mediaOutputLock held, and pw-metadata waits forever on a PipeWire
    // daemon that is up but not answering.
    std::string dump;
    if (FILE* p = popen(FileExists("/usr/bin/timeout")
                            ? "/usr/bin/timeout -k 1 3 /usr/bin/pw-metadata -n settings 2>/dev/null"
                            : "/usr/bin/pw-metadata -n settings 2>/dev/null",
                        "r")) {
        char buf[1024];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), p)) > 0)
            dump.append(buf, r);
        pclose(p);
    }
    // force-rate pins the graph outright; clock.rate is the default it would
    // otherwise settle on.
    int rate = metadataValue(dump, "clock.force-rate");
    if (rate <= 0)
        rate = metadataValue(dump, "clock.rate");

    if (rate <= 0) {
        // Daemon unreachable — fall back to what FPP told it to run at.  The
        // per-card file is written from the rate the hardware actually clocks
        // at and sorts after the defaults, so it wins where both exist.
        static const char* confs[] = {
            "/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf",
            "/etc/pipewire/pipewire.conf.d/90-fpp.conf"
        };
        for (const char* conf : confs) {
            std::string contents = GetFileContents(conf);
            size_t p = contents.find("default.clock.rate");
            if (p == std::string::npos)
                continue;
            p = contents.find('=', p);
            if (p == std::string::npos)
                continue;
            rate = atoi(contents.c_str() + p + 1);
            if (rate > 0)
                break;
        }
    }

    cachedRate = rate > 0 ? rate : 0;
    LogDebug(VB_MEDIAOUT, "GStreamer: PipeWire graph clock rate: %d\n", cachedRate.load());
    return cachedRate;
}

// ──────────────────────────────────────────────────────────────────────────────
// Rate to pin the decode chain to before the tee, or 0 to leave it
// unconstrained and let the source's own rate flow through.
//
// A file whose rate differs from the graph's gets resampled by somebody; the
// only question is who.  Measured on a single-core AM335x feeding a 44100 Hz
// graph, 30 s of stereo audio, summing gstreamer + pipewire + wireplumber as a
// percentage of the one core:
//
//   source    pinned 48000     unpinned    pinned to graph rate
//   44.1 kHz     25.2%           18.0%           18.0%
//   48 kHz       20.9%           20.6%           24.0%
//   88.2 kHz       --            41.0%           34.5%
//   96 kHz       42.8%           41.2%           37.0%
//
// PipeWire's resampler is roughly three times cheaper than audioresample here,
// so leaving the rate alone wins whenever the two are close — including the
// 48 kHz-into-44.1 kHz case, where GStreamer converting costs more than the
// 9% extra samples it would save.  That flips once the source runs at twice
// the graph rate or more: carrying that many extra samples through volume, the
// tee, the sample tap and the sink outweighs the slower resampler, so drop the
// rate early.
//
// The old unconditional 48000 was the worst of both worlds on a 44.1 kHz
// graph, which is what an I2S cape or a 44.1 kHz USB card gives you:
// audioresample converted 44100 up to 48000 and PipeWire converted it straight
// back down.
// ──────────────────────────────────────────────────────────────────────────────
// Add every element to `pipeline` and link them head to tail.  The kmssink
// branches below vary in length -- a crop element appears only for an output
// showing a sub-region, scaling elements only for a stretched one -- and
// spelling out a gst_element_link_many() per combination does not scale past
// the second optional element.
//
// gst_bin_add() refuses an element whose name is already in the bin, and then
// drops the floating ref it was handed -- the element is freed.  Linking it
// afterwards is a use-after-free, so stop before linking anything.
static bool AddAndLinkChain(GstElement* pipeline, const std::vector<GstElement*>& chain) {
    for (GstElement* e : chain) {
        if (!gst_bin_add(GST_BIN(pipeline), e))
            return false;
    }
    for (size_t i = 1; i < chain.size(); i++) {
        if (!gst_element_link(chain[i - 1], chain[i]))
            return false;
    }
    return true;
}

// The elements an HDMI output puts between its converter and its kmssink, in
// link order.  A region crop has to come first: it selects from the source, so
// anything that rescales the frame ahead of it would make it slice up an
// already-resized picture.  Either list may be empty -- a plain fitted,
// whole-frame output gets nothing at all, which is the common case.
static std::vector<GstElement*> BuildHdmiScaleChain(const VideoCropRect& crop,
                                                    const std::string& scaling,
                                                    int displayWidth, int displayHeight,
                                                    const std::string& namePrefix) {
    std::vector<GstElement*> chain;
    if (GstElement* cropElem = VideoOutputManager::CreateCropElement(crop, namePrefix + "_crop"))
        chain.push_back(cropElem);
    for (GstElement* e : VideoOutputManager::CreateScaleElements(scaling, displayWidth,
                                                                 displayHeight, namePrefix))
        chain.push_back(e);
    return chain;
}

// decodebin's "autoplug-query": asked on behalf of an element it has plugged
// but not yet linked downstream, which is exactly when a decoder settles its
// output format.  Left alone, a decoder sees no downstream preference and takes
// the first format in its own template -- S16 for mpg123 -- and audioconvert
// then turns that straight back into the F32 the persistent PipeWire stream
// wants: two conversions of every sample where none is needed, about 2% of a
// single-core board for an mp3.  Offering F32 first lets a decoder that can
// produce it do so; one that can't still sees every other raw format.
static gboolean PreferFloatDecode(GstElement* bin, GstPad* pad, GstElement* element, GstQuery* query, gpointer userData) {
    if (GST_QUERY_TYPE(query) != GST_QUERY_CAPS || GST_PAD_DIRECTION(pad) != GST_PAD_SRC) {
        return FALSE;
    }
    static GstStaticCaps rawAudio = GST_STATIC_CAPS("audio/x-raw");
    static GstStaticCaps floatFirst = GST_STATIC_CAPS("audio/x-raw,format=F32LE,layout=interleaved; audio/x-raw");
    GstCaps* raw = gst_static_caps_get(&rawAudio);
    GstCaps* tmpl = gst_pad_get_pad_template_caps(pad);
    bool rawAudioOut = gst_caps_can_intersect(tmpl, raw);
    gst_caps_unref(tmpl);
    gst_caps_unref(raw);
    if (!rawAudioOut) {
        // A parser or demuxer, or a video decoder: not ours to answer.
        return FALSE;
    }
    GstCaps* prefer = gst_static_caps_get(&floatFirst);
    GstCaps* filter = nullptr;
    gst_query_parse_caps(query, &filter);
    if (filter) {
        GstCaps* both = gst_caps_intersect_full(prefer, filter, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref(prefer);
        prefer = both;
    }
    gst_query_set_caps_result(query, prefer);
    gst_caps_unref(prefer);
    return TRUE;
}

static int ChooseDecodeRate(int mediaRate, bool usePipeWire) {
    // Only PipeWire has a fixed graph rate to line up with.  With alsasink the
    // sink negotiates against the device directly and audioresample fills in
    // whatever conversion that needs.
    if (!usePipeWire || mediaRate <= 0)
        return 0;
    // No graph FPP configures runs below 44100, so nothing at or under 48000
    // can reach the 2x threshold — skip the query entirely for the rates
    // essentially all show media uses.
    if (mediaRate <= 48000)
        return 0;
    int graphRate = GetPipeWireGraphRate();
    if (graphRate > 0 && mediaRate >= 2 * graphRate)
        return graphRate;
    return 0;
}

// ---------------------------------------------------------------------------
// gst-pipewire channel-order quirk detection (FalconChristmas/fpp#2620)
//
// pipewiresink's caps→SPA conversion (set_default_channels() in
// gstpipewireformat.c, present through at least pipewire 1.4.2) ignores the
// GStreamer channel-mask and stamps a hard-coded PulseAudio-order position
// table onto the stream — [FL FR RL RR FC LFE SL SR] for 7.1 — while the
// samples stay in GStreamer/WAV canonical order [FL FR FC LFE RL RR SL SR].
// Every label-matched PipeWire link downstream then swaps FC/LFE with RL/RR
// (5.0/5.1 layouts are affected the same way; mono/stereo/quad tables happen
// to match; 3ch/7ch get no position table at all).
//
// Rather than keying a workaround off a version number (a distro backport
// would silently break it in either direction), probe the installed plugin
// once: connect a silent unrouted 7.1 stream and read back the channel
// positions it declares.  The verdict is cached keyed to the plugin binary's
// identity, so a plugin upgrade re-probes and a fixed plugin automatically
// disables the workaround.
static bool IsGstPipeWireChannelOrderQuirky() {
    static int cachedVerdict = -1; // -1 unknown, 0 clean, 1 quirky (per fppd run)
    if (cachedVerdict >= 0)
        return cachedVerdict == 1;
    cachedVerdict = 0; // default: no workaround unless proven needed

    // Identity of the installed gst-pipewire plugin binary
    std::string pluginSig;
    GstPlugin* plugin = gst_registry_find_plugin(gst_registry_get(), "pipewire");
    if (plugin) {
        const gchar* fn = gst_plugin_get_filename(plugin);
        if (fn) {
            struct stat st;
            if (stat(fn, &st) == 0) {
                pluginSig = std::string(fn) + ":" + std::to_string(st.st_mtime) + ":" + std::to_string(st.st_size);
            }
        }
        gst_object_unref(plugin);
    }
    if (pluginSig.empty()) {
        LogWarn(VB_MEDIAOUT, "GStreamer: cannot identify pipewire plugin; channel-order workaround disabled\n");
        return false;
    }

    // Cached verdict from a previous run for this exact plugin binary?
    const std::string cachePath = getFPPMediaDir() + "/config/gst-pipewire-quirks.json";
    if (FileExists(cachePath)) {
        Json::Value cache;
        if (LoadJsonFromFile(cachePath, cache, JsonRoot::Object)
            && cache.get("pluginSig", "").asString() == pluginSig) {
            cachedVerdict = cache.get("channelOrderQuirky", false).asBool() ? 1 : 0;
            LogInfo(VB_MEDIAOUT, "GStreamer: pipewire channel-order quirk (cached): %s\n",
                    cachedVerdict ? "PRESENT (workaround active)" : "absent");
            return cachedVerdict == 1;
        }
    }

    // Probe: silent 7.1 stream, not linked to anything (node.autoconnect=false),
    // then read the position array the plugin declared from pw-dump.
    LogInfo(VB_MEDIAOUT, "GStreamer: probing pipewire plugin for channel-order quirk...\n");
    GError* perr = nullptr;
    GstElement* probe = gst_parse_launch(
        "audiotestsrc wave=silence is-live=true ! "
        "audio/x-raw,format=S16LE,rate=48000,channels=8,channel-mask=(bitmask)0xc3f ! "
        "pipewiresink sync=false "
        "stream-properties=\"props,node.name=(string)fpp_chorder_probe,node.autoconnect=(boolean)false\"",
        &perr);
    if (!probe || perr) {
        LogWarn(VB_MEDIAOUT, "GStreamer: quirk probe pipeline failed: %s\n",
                perr ? perr->message : "unknown");
        if (perr)
            g_error_free(perr);
        if (probe)
            gst_object_unref(probe);
        return false;
    }
    gst_element_set_state(probe, GST_STATE_PLAYING);

    // Poll pw-dump for the probe node's declared EnumFormat positions
    std::vector<std::string> positions;
    for (int attempt = 0; attempt < 10 && positions.empty(); attempt++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        // Bounded for the same reason as pw-metadata in GetPipeWireGraphRate().
        FILE* p = popen(FileExists("/usr/bin/timeout")
                            ? "/usr/bin/timeout -k 1 3 /usr/bin/pw-dump 2>/dev/null"
                            : "/usr/bin/pw-dump 2>/dev/null",
                        "r");
        if (!p)
            break;
        std::string out;
        char buf[8192];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), p)) > 0)
            out.append(buf, r);
        pclose(p);
        Json::Value dump;
        if (!LoadJsonFromString(out, dump) || !dump.isArray())
            continue;
        for (const auto& obj : dump) {
            if (!obj.isObject())
                continue;
            if (obj.get("type", "").asString() != "PipeWire:Interface:Node")
                continue;
            if (obj["info"]["props"].get("node.name", "").asString() != "fpp_chorder_probe")
                continue;
            for (const auto& fmt : obj["info"]["params"]["EnumFormat"]) {
                const Json::Value& pos = fmt["position"];
                if (pos.isArray() && pos.size() == 8) {
                    for (const auto& ch : pos)
                        positions.push_back(ch.asString());
                    break;
                }
            }
        }
    }
    // pipewiresink can deadlock in its teardown (see Stop()); don't let the
    // probe hang the Start() that asked for it.
    if (!SetPipelineToNullSupervised(probe, PIPELINE_TEARDOWN_TIMEOUT_MS)) {
        LogWarn(VB_MEDIAOUT, "GStreamer: channel-order quirk probe did not stop, abandoning it\n");
    }
    gst_object_unref(probe);

    if (positions.size() != 8) {
        // PipeWire down or dump unparsable — leave workaround off, don't cache
        LogWarn(VB_MEDIAOUT, "GStreamer: channel-order quirk probe inconclusive; workaround disabled this run\n");
        return false;
    }
    int idxRL = -1, idxFC = -1;
    for (int i = 0; i < 8; i++) {
        if (positions[i] == "RL")
            idxRL = i;
        else if (positions[i] == "FC")
            idxFC = i;
    }
    bool quirky = (idxRL >= 0 && idxFC >= 0 && idxRL < idxFC);
    cachedVerdict = quirky ? 1 : 0;
    LogWarn(VB_MEDIAOUT, "GStreamer: pipewire declares 7.1 positions [%s %s %s %s %s %s %s %s] — channel-order quirk %s\n",
            positions[0].c_str(), positions[1].c_str(), positions[2].c_str(), positions[3].c_str(),
            positions[4].c_str(), positions[5].c_str(), positions[6].c_str(), positions[7].c_str(),
            quirky ? "PRESENT (pre-permute workaround active)" : "absent");

    Json::Value cache;
    cache["pluginSig"] = pluginSig;
    cache["channelOrderQuirky"] = quirky;
    cache["declaredOrder"] = Json::arrayValue;
    for (const auto& s : positions)
        cache["declaredOrder"].append(s);
    SaveJsonToFile(cache, cachePath);
    return quirky;
}

// Build the pre-permute fragment that reorders GStreamer/WAV canonical
// channel order into the PulseAudio order the quirky plugin will declare,
// so PipeWire's label-matched links route the right content.  Returns the
// extra caps to append to the rate capsfilter and the permute elements.
static void BuildChannelOrderFix(int channels, std::string& extraCaps, std::string& permuteChain) {
    struct Layout {
        int channels;
        const char* mask;
        std::vector<int> srcIdx; // pulse-order slot -> wav-order source channel
    };
    static const Layout layouts[] = {
        { 5, "0x37", { 0, 1, 3, 4, 2 } },          // [FL FR RL RR FC] <- [FL FR FC RL RR]
        { 6, "0x3f", { 0, 1, 4, 5, 2, 3 } },       // [FL FR RL RR FC LFE] <- [FL FR FC LFE RL RR]
        { 8, "0xc3f", { 0, 1, 4, 5, 2, 3, 6, 7 } } // [FL FR RL RR FC LFE SL SR] <- [FL FR FC LFE RL RR SL SR]
    };
    for (const auto& l : layouts) {
        if (l.channels != channels)
            continue;
        extraCaps = ",channels=" + std::to_string(channels) + ",channel-mask=(bitmask)" + l.mask;
        std::string matrix = "<";
        for (int row = 0; row < channels; row++) {
            matrix += (row ? ",<" : "<");
            for (int col = 0; col < channels; col++) {
                matrix += (col ? "," : "");
                matrix += (l.srcIdx[row] == col) ? "(float)1.0" : "(float)0.0";
            }
            matrix += ">";
        }
        matrix += ">";
        permuteChain = "audioconvert mix-matrix=\"" + matrix + "\" ! audio/x-raw" + extraCaps + " ! ";
        return;
    }
    extraCaps.clear();
    permuteChain.clear();
}

GStreamerOutput::GStreamerOutput(const std::string& mediaFilename, MediaOutputStatus* status, const std::string& videoOut, int streamSlot)
    : m_videoOut(videoOut), m_streamSlot(streamSlot) {
    LogDebug(VB_MEDIAOUT, "GStreamer: CTOR enter (%s, videoOut=%s, slot=%d)\n", mediaFilename.c_str(), videoOut.c_str(), streamSlot);
    m_mediaFilename = mediaFilename;
    m_mediaOutputStatus = status;
    m_allowSpeedAdjust = (getSettingInt("remoteIgnoreSync") == 0);
    // An audio-only track will play through the slot's persistent PipeWire
    // stream.  Start bringing it up now: a MultiSync remote constructs this on
    // the master's media-open packet, well before the start packet arrives.
    if (m_videoOut == "--Disabled--" || m_videoOut.empty()) {
        PipeWireOutputStream::Prewarm(m_streamSlot, PipeWireOutputStream::LINGER_MS);
    } else if (m_videoOut.starts_with("HDMI") || m_videoOut.starts_with("--HDMI") ||
               m_videoOut.starts_with("DSI-") || m_videoOut.starts_with("Composite-")) {
        // A video for a display, so for the slot's video group: build its
        // overlay and RTP members while the video's own pipeline starts,
        // rather than after.
        VideoOutputManager::Instance().Prewarm(m_streamSlot, VideoOutputManager::LINGER_MS);
    }
    EnsureGStreamerInit();
    LogDebug(VB_MEDIAOUT, "GStreamer: CTOR done (%s)\n", mediaFilename.c_str());
}

GStreamerOutput::~GStreamerOutput() {
    Close();
}

int GStreamerOutput::Start(int msTime) {
    LogDebug(VB_MEDIAOUT, "GStreamer: Start(%d) enter - %s\n", msTime, m_mediaFilename.c_str());
    std::lock_guard<std::recursive_mutex> opLock(m_opMutex);

    if (m_prepared) {
        m_prepared = false;
        if (msTime == 0 && m_pipeline && !m_pipelineFailed && !m_teardownComplete) {
            return StartPrepared();
        }
        // Started part-way in, or it failed while waiting: build it again
        // (the m_pipeline check below closes the prepared one first).
        LogDebug(VB_MEDIAOUT, "GStreamer: not using the prepared pipeline for %s (%s)\n", m_mediaFilename.c_str(),
                 msTime ? "starting part-way in" : "it failed");
    }
    // A start adjustment is a prepared start's (see m_startAdjustMs); a
    // prepare below takes it afresh.
    m_startAdjustMs = 0;
    m_startSeekAdjMs = 0;
    m_startErrPending = false;
    m_preparedSeek.reset();

    // Off the slot table until SetActiveOutput() at the end, as in Close():
    // an output started again below is still registered from its last run,
    // and the slot manager's calls into it (SetVolume() from Set Slot Volume
    // on an HTTP thread) would meet the guard, m_volume and the pipeline
    // being rebuilt here without the guard lock.  Waits out any such call in
    // progress.  m_opMutex before the slot manager's lock, as documented on
    // m_opMutex.  The manager's pump try-locks m_opMutex under its own lock,
    // but a Process() it runs can go on to Stop() (and so into the slot
    // manager again) on the same thread; no path does that while another
    // thread sits here, but it is the exception to the order.
    StreamSlotManager::Instance().DetachOutput(m_streamSlot, this);

    // An output can be started again once its media has ended (a remote that
    // missed the stop and open packets is handed the same file again).  That
    // run's pipeline, bus, guard and slot registration are all still here and
    // would be overwritten below, leaking the pipeline with its PipeWire node
    // and DRM resources and leaving its callbacks pointed at this object.
#ifdef HAS_VIDEO_DISPLAY
    // A pipeline closed here is rebuilt below on the same display: a
    // prepared one that can't be used (started part-way in, or it failed),
    // or a remote starting the same file again.  It may be the display's
    // only user -- the track before has let go -- so it would close, and
    // the console come up, before the rebuild took it again.  Held until
    // Start() returns, by when the rebuild holds it itself.
    struct DisplayHold {
        std::shared_ptr<VideoDisplay> display;
        ~DisplayHold() {
            if (display) {
                display->Release();
            }
        }
    } displayHold;
#endif
    if (m_pipeline) {
        LogDebug(VB_MEDIAOUT, "GStreamer: Start() on an output that already ran, closing the old pipeline first\n");
#ifdef HAS_VIDEO_DISPLAY
        if (m_display) {
            displayHold.display = m_display;
            displayHold.display->AddUser();
        }
#endif
        Close();
    }
    // Per-run state the watchdogs and the preroll guards key off.
    m_wallStartMs = 0;
    m_playStartMs = 0;
    m_lastPosition = -1;
    m_stallStartMs = 0;
    m_pendingSeekNs = -1;
    m_stopRequested = false;
    m_reportedFailure = false;
    m_reportedNoAudio = false;
    m_sawAudioPad = false;
    m_dkmsConnectorNames.clear();
    m_dkmsCardPaths.clear();
    m_pipelineFailed = false;
    m_preparedTotalSecs = -1;
    if (!m_preparing) {
        // Before anything below writes the slot's status.
        StreamSlotManager::Instance().ClaimSlot(m_streamSlot, this);
        m_claimedSlot = true;
        m_soundEndMs = 0;

        // Flush PipeWire filter-chain delay ring-buffers EARLY in Start().
        // This runs as a fire-and-forget thread (pw-cli calls take ~200ms+).
        // By calling it here instead of right before set_state(PLAYING),
        // the flush has the entire pipeline-build time (~50-100ms) to complete
        // before audio actually starts flowing.  Not for a track that will
        // carry on the output stream's timeline (see StartFlushes()).
        m_flushesDeferred = PipeWireOutputStream::SlotMayCarryOn(m_streamSlot);
        if (!m_flushesDeferred) {
            FlushPipeWireDelayBuffers();
        }
    }

    // Fresh pipeline — allow Stop()'s teardown to run for this track
    m_teardownComplete = false;
    m_audible = false;

    // Fresh lifetime guard for this pipeline's decodebin pad callbacks.  Any
    // connection left over from a previous pipeline holds the previous guard,
    // which Close() already cleared, so it can never reach this object again.
    auto cbGuard = std::make_shared<CallbackGuard>();
    cbGuard->self = this;
    m_cbGuard.store(cbGuard);

    // Reset MultiSync rate-matching state for the new track
    m_currentRate = 1.0f;
    m_diffsSize = 0;
    m_diffIdx = 0;
    m_diffSum = 0;
    m_rateSum = 0.0f;
    m_lastDiff = -1;
    m_rateDiff = 0;
    m_lastRates.clear();
    m_lastRatesSum = 0.0f;

    // Build full path — check music dir, then video dir (mirrors SDLOutput)
    std::string fullPath = m_mediaFilename;
    if (!FileExists(fullPath)) {
        fullPath = FPP_DIR_MUSIC("/" + m_mediaFilename);
    }
    if (!FileExists(fullPath)) {
        fullPath = FPP_DIR_VIDEO("/" + m_mediaFilename);
    }
    if (!FileExists(fullPath)) {
        LogErr(VB_MEDIAOUT, "GStreamer: media file not found: %s\n", m_mediaFilename.c_str());
        WarningHolder::AddWarningTimeout(60, 30, "Media file not found: " + m_mediaFilename);
        return 0;
    }
    m_fileGain = LookupNormalizeGain(fullPath);

    // Pre-populate duration from file metadata so that
    // PlaylistEntryMedia::GetLengthInMS() returns a valid value immediately.
    // Without this, the playlist status polls GetElapsedMS() before GStreamer
    // has queried the duration, causing m_duration to track elapsed time
    // and seconds_remaining to always report 0.
    int mediaChannels = 0; // used by the pipewire channel-order workaround below
    int mediaRate = 0;     // used by the decode-rate choice below
    {
        MediaDetails details;
        details.ParseMedia(fullPath.c_str());
        mediaChannels = details.channels;
        mediaRate = details.sampleRate;
        if (details.lengthMS > 0) {
            int totalSecs = details.lengthMS / 1000;
            m_maxDuration = (gint64)details.lengthMS * GST_MSECOND;
            if (m_preparing) {
                // The slot's status is the playing track's until this starts.
                m_preparedTotalSecs = totalSecs;
            } else {
                std::lock_guard<std::mutex> lock(MediaOutputStatus::FieldsLock());
                m_mediaOutputStatus->minutesTotal = totalSecs / 60;
                m_mediaOutputStatus->secondsTotal = totalSecs % 60;
                LogDebug(VB_MEDIAOUT, "GStreamer: pre-set duration from metadata: %d:%02d (%d ms)\n",
                        m_mediaOutputStatus->minutesTotal, m_mediaOutputStatus->secondsTotal, details.lengthMS);
            }
        }
    }

    // Read PipeWire video routing setting early — it affects whether we
    // still need a video pipeline even when the primary HDMI is disconnected.
    // Only honour it when PipeWire is actually the audio backend; in ALSA-only
    // mode PipeWire isn't running so pipewiresink would fail to connect and
    // block the pipeline (causing audio stall / playback abort).
    bool usePipeWireBackendLocal = isPipeWireBackend();
    if (usePipeWireBackendLocal) {
        m_pwVideoSinkName = getSetting("PipeWireVideoSinkName");
        if (m_streamSlot > 1) {
            std::string slotSetting = "PipeWireVideoSinkName_" + std::to_string(m_streamSlot);
            std::string slotVideoSinkName = getSetting(slotSetting.c_str());
            if (!slotVideoSinkName.empty()) {
                m_pwVideoSinkName = slotVideoSinkName;
            }
        }
    } else {
        m_pwVideoSinkName.clear();
    }
    if (!m_pwVideoSinkName.empty()) {
        LogDebug(VB_MEDIAOUT, "GStreamer: PipeWireVideoSinkName='%s' (slot %d) — video will route through PipeWire\n",
                m_pwVideoSinkName.c_str(), m_streamSlot);
    }

    // Determine if we need a video overlay branch or HDMI output
    bool wantVideo = false;  // PixelOverlay mode
    bool wantHDMI = false;   // DRM/KMS HDMI mode

    if (m_videoOut != "--Disabled--" && !m_videoOut.empty()) {
        // Check if this is an HDMI/DRM output connector
        if (m_videoOut.starts_with("HDMI-") || m_videoOut.starts_with("DSI-") ||
            m_videoOut.starts_with("Composite-") ||
            m_videoOut == "--HDMI--" || m_videoOut == "--hdmi--" || m_videoOut == "HDMI") {
#ifdef PLATFORM_OSX
            // A Mac has no connectors to resolve: every display target is the
            // slot's video window. It stands in for the primary HDMI output,
            // as connector 0, so the rest of the HDMI path - its pacing, its
            // position queries, its synchronous teardown - applies unchanged.
            if (MacOSAppActive()) {
                m_wantHDMI = true;
                wantHDMI = true;
                m_macVideoWindow = true;
                m_hdmiConnectorId = 0;
                m_hdmiCardPath.clear();
                LogDebug(VB_MEDIAOUT, "GStreamer: %s -> macOS video window (slot %d)\n", m_videoOut.c_str(), m_streamSlot);
            } else {
                LogWarn(VB_MEDIAOUT, "GStreamer: no GUI session, so no video window for %s; playing audio only\n", m_videoOut.c_str());
            }
#else
            // Resolve the connector name
            std::string connectorName = m_videoOut;
            if (connectorName == "--HDMI--" || connectorName == "--hdmi--" || connectorName == "HDMI") {
                connectorName = "HDMI-A-1";
            }
            DrmConnectorInfo drmInfo = ResolveDrmConnector(connectorName);
            if (drmInfo.connected && drmInfo.connectorId >= 0) {
                if (!m_pwVideoSinkName.empty()) {
                    // PipeWire video routing is active — VideoOutput is a legacy
                    // setting that shouldn't drive a direct kmssink when PipeWire
                    // groups define all outputs.  Build the video pipeline (so the
                    // pipewiresink receives decoded frames) but don't create a
                    // primary kmssink; consumer kmssinks in VideoOutputManager
                    // (one per group member) own every HDMI connector.
                    wantHDMI = true;
                    LogDebug(VB_MEDIAOUT, "GStreamer: PipeWire video routing active — ignoring VideoOutput=%s for direct kmssink, consumers handle HDMI\n",
                            connectorName.c_str());
                } else {
                    m_wantHDMI = true;
                    wantHDMI = true;
                    m_hdmiConnectorId = drmInfo.connectorId;
                    m_hdmiCardPath = drmInfo.cardPath;
                    m_hdmiDisplayWidth = drmInfo.displayWidth;
                    m_hdmiDisplayHeight = drmInfo.displayHeight;
                    LogDebug(VB_MEDIAOUT, "GStreamer HDMI output: connector=%s id=%d card=%s resolution=%dx%d\n",
                            connectorName.c_str(), m_hdmiConnectorId, m_hdmiCardPath.c_str(),
                            m_hdmiDisplayWidth, m_hdmiDisplayHeight);
                }
            } else if (!drmInfo.connected) {
                // Configured connector not connected — do NOT fall back to
                // another connector.  Each HDMI output is independently
                // configured; stealing a different connector would conflict
                // with whatever that connector is supposed to display.
                if (!m_pwVideoSinkName.empty()) {
                    // PipeWire video routing is active — still build the
                    // video pipeline (without kmssink) so consumers on
                    // other connectors can display the stream.
                    // Don't set m_hdmiDisplayWidth/Height — without a local
                    // kmssink there's no need to software-scale in the main
                    // pipeline.  Consumer kmssinks do DRM hardware scaling.
                    wantHDMI = true;
                    LogWarn(VB_MEDIAOUT, "GStreamer: %s is not connected — building video pipeline without kmssink (PipeWire consumers will handle output)\n", connectorName.c_str());
                } else {
                    LogWarn(VB_MEDIAOUT, "GStreamer: %s is not connected, disabling video\n", connectorName.c_str());
                }
            } else {
                LogWarn(VB_MEDIAOUT, "GStreamer: could not resolve connector ID for %s\n", connectorName.c_str());
            }
#endif
        } else {
            // PixelOverlay model name
            wantVideo = true;
        }
    }

    if (m_preparing) {
        // Only a video to the persistent display, or sound alone, is
        // prepared: their builds touch nothing the playing track uses.  The
        // other shapes claim a model, a PipeWire video node, AES67 branches or
        // the macOS window as they are built.  (Sound alone still has to go
        // to the output stream: see below.)
        bool aes67 = false;
#ifdef HAS_AES67_GSTREAMER
        aes67 = AES67Manager::INSTANCE.IsActive();
#endif
        if (wantVideo || !m_pwVideoSinkName.empty() || m_macVideoWindow || aes67) {
            LogDebug(VB_MEDIAOUT, "GStreamer: %s is not a video to the display or sound alone; not preparing it\n",
                     m_mediaFilename.c_str());
            return 0;
        }
    }

    if (wantVideo) {
        // Register listener and get model
        PixelOverlayManager::INSTANCE.addModelListener(m_videoOut, OverlayListenerId(),
            [this](PixelOverlayModel* m) {
                std::lock_guard<std::mutex> lock(m_videoOverlayModelLock);
                m_videoOverlayModel = m;
            });
        PixelOverlayModel* model = PixelOverlayManager::INSTANCE.getModel(m_videoOut);
        {
            // The listener above and the channel output thread use it too.
            std::lock_guard<std::mutex> lock(m_videoOverlayModelLock);
            m_videoOverlayModel = model;
        }
        if (model) {
            model->getSize(m_videoOverlayWidth, m_videoOverlayHeight);
            LogDebug(VB_MEDIAOUT, "GStreamer video overlay: model=%s size=%dx%d\n",
                    m_videoOut.c_str(), m_videoOverlayWidth, m_videoOverlayHeight);
            {
                std::lock_guard<std::mutex> lock(m_overlayOutputsLock);
                if (std::find(m_overlayOutputs.begin(), m_overlayOutputs.end(), this) == m_overlayOutputs.end()) {
                    m_overlayOutputs.push_back(this);
                }
            }
        } else {
            LogWarn(VB_MEDIAOUT, "GStreamer: PixelOverlay model '%s' not found, skipping video\n",
                    m_videoOut.c_str());
            wantVideo = false;
        }
    }

    // Build the pipeline
    // Audio: filesrc ! decodebin ! audioconvert ! audioresample ! tee name=t
    //   t. ! queue ! volume ! pipewiresink
    //   t. ! queue ! audioconvert ! F32LE,1ch ! appsink (WLED tap)
    // Video (when overlay model available):
    //   decodebin pad-added -> videoconvert ! videoscale ! capsfilter(RGB,WxH) ! appsink
    //
    // When video is needed, we must use decodebin's pad-added signal for dynamic linking,
    // since decodebin creates pads on-the-fly for each stream type.
    // We still use gst_parse_launch for the audio chain and manually add the video chain.

    LogDebug(VB_MEDIAOUT, "GStreamer: Start() building pipeline...\n");

    bool usePipeWire = usePipeWireBackendLocal;

    // Rate to hand the sink, or 0 to pass the file's own rate straight through
    // (see ChooseDecodeRate).  Shared by all three pipeline shapes below.
    int decodeRate = ChooseDecodeRate(mediaRate, usePipeWire);
    if (decodeRate) {
        LogDebug(VB_MEDIAOUT, "GStreamer: media rate %d Hz, resampling to the %d Hz graph rate\n",
                 mediaRate, decodeRate);
    } else {
        LogDebug(VB_MEDIAOUT, "GStreamer: media rate %d Hz passed through unconstrained\n", mediaRate);
    }

    std::string pipelineSinkName;
    if (usePipeWire) {
        pipelineSinkName = PipeWireSinkNameForSlot(m_streamSlot);
    }
    LogDebug(VB_MEDIAOUT, "GStreamer: PipeWireSinkName='%s' (slot %d, backend=%s)\n",
            pipelineSinkName.c_str(), m_streamSlot, usePipeWire ? "pipewire" : "non-pipewire");

    // Log PipeWire group delay for reference (handled natively by PipeWire
    // filter-chain delay nodes, not by GStreamer ts-offset).
    int maxGroupDelayMs = GetMaxPipeWireGroupDelayMs();
    LogDebug(VB_MEDIAOUT, "GStreamer: PipeWire maxGroupDelay=%dms (handled by PipeWire filter-chain)\n",
            maxGroupDelayMs);

    // PipeWireVideoSinkName was already read above (before connector check)

    // Stream identity: use slot number for PipeWire node naming
    std::string streamNodeName = StreamSlotManager::GetNodeName(m_streamSlot);
    std::string streamNodeDesc = StreamSlotManager::GetNodeDescription(m_streamSlot);
    // The slot's persistent output stream carries the same node.name, so a
    // pipewiresink of this pipeline's own is also tagged with an id of its
    // own, by which ApplyRate() finds its node.
    static std::atomic<uint64_t> nextStreamId{ 1 };
    const std::string pwSinkStreamId = std::to_string(nextStreamId++);
    m_pwSinkStreamId.clear();

    std::string sinkStr;
    if (!pipelineSinkName.empty()) {
        // stream-properties cannot be set inline in gst_parse_launch (GstStructure
        // values with spaces break the parser).  Set it post-launch instead.
        // target-object is set post-launch too (below), never pasted in: it
        // comes from the PipeWireSinkName setting, and in the description a
        // crafted value added elements that read or wrote files as root.
        sinkStr = "pipewiresink name=pwsink sync=true";
    } else if (usePipeWire) {
        // PipeWire backend with no specific sink configured — use pipewiresink
        // and let PipeWire route to the default output.
        sinkStr = "pipewiresink name=pwsink sync=true";
    } else {
        // Prefer alsasink directly — autoaudiosink probes pulsesink first
        // which fails slowly in ALSA-only mode, causing startup delay.
        // buffer-time=500000 (500ms) gives USB audio devices adequate ring
        // buffer headroom to avoid underruns during initial isochronous
        // scheduling.  Falls back to autoaudiosink if the gstreamer1.0-alsa
        // plugin is not installed (otherwise the pipeline fails to build).
        const char* alsaSink = GetAlsaDirectSinkName();
        if (strcmp(alsaSink, "alsasink") == 0) {
            sinkStr = "alsasink buffer-time=500000";
        } else {
            sinkStr = alsaSink;
        }
    }

    GError* error = nullptr;

    // A video's sound (one or two channels) plays through the slot's
    // persistent output stream, as an audio file's does, not a pipewiresink of
    // its own: that per-track stream ran on the system clock, so the sound
    // drifted off the card's own rate; it lost the head of every track to the
    // stream coming up; it sat behind the picture and the lights by the
    // card's queue, which nothing corrected; and on a MultiSync remote each
    // rate change queued sound it then played late (~180 ms on a Pi 5).  Run
    // on the stream's feed clock, the picture keeps time with the sound -- and
    // a remote steers both (AdjustFeedSpeed()).  A video with no sound, or
    // more than two channels, keeps the old sink.
    PipeWireOutputStream* videoPwStream = (usePipeWire && mediaChannels >= 1 && mediaChannels <= 2)
                                              ? PipeWireOutputStream::ForSlot(m_streamSlot)
                                              : nullptr;

    // A prepared pipeline must never have an audio sink of its own: waiting
    // in PAUSED next to the playing track's, a second pipewiresink on the
    // slot held that track short of its end and then wedged its teardown,
    // and an alsasink would open the card the playing track holds.  Where the
    // file's channel count is unknown (taglib reads none from Matroska), the
    // sound goes to the output stream for now, and OnPadAdded() checks the
    // decoded caps: one or two channels is the case the stream is meant for,
    // and anything else leaves the prepared pipeline to be built again.
    m_prepareCheckChannels = false;
    if (m_preparing) {
        if (!videoPwStream && usePipeWire && mediaChannels == 0) {
            videoPwStream = PipeWireOutputStream::ForSlot(m_streamSlot);
            m_prepareCheckChannels = videoPwStream != nullptr;
        }
        if (!videoPwStream) {
            LogDebug(VB_MEDIAOUT, "GStreamer: %s would have an audio sink of its own; not preparing it\n",
                     m_mediaFilename.c_str());
            return 0;
        }
    }

    if (wantVideo) {
        // Build pipeline with decodebin pad-added for dynamic audio+video linking
        std::string pipelineStr =
            "filesrc name=fsrc ! decodebin name=decoder";

        LogDebug(VB_MEDIAOUT, "GStreamer pipeline (video): %s\n", pipelineStr.c_str());
        m_pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
        if (error) {
            LogErr(VB_MEDIAOUT, "GStreamer pipeline error: %s\n", error->message);
            g_error_free(error);
            return 0;
        }
        SetFileSourceLocation(m_pipeline, fullPath);
        GuardVideoConvertInputs(m_pipeline);

        // Build audio sub-chain: audioconvert ! audioresample ! tee ! ...
        GstElement* audioconvert = gst_element_factory_make("audioconvert", "aconv");
        GstElement* audioresample = gst_element_factory_make("audioresample", "aresample");
        GstElement* tee = gst_element_factory_make("tee", "t");
        GstElement* queue1 = gst_element_factory_make("queue", "q1");
        // Generous buffer for PipeWire connection startup.
        g_object_set(queue1, "max-size-time", (guint64)(5 * GST_SECOND),
                     "max-size-buffers", 0, "max-size-bytes", 0, NULL);
        m_volume = gst_element_factory_make("volume", "vol");
        GstElement* sink = nullptr;
        if (videoPwStream) {
            sink = gst_element_factory_make("appsink", "pwfeed");
            if (sink) {
                g_object_set(sink, "sync", TRUE, "enable-last-sample", FALSE, NULL);
            }
        } else if (!pipelineSinkName.empty()) {
            sink = gst_element_factory_make("pipewiresink", "pwsink");
            g_object_set(sink, "target-object", pipelineSinkName.c_str(), NULL);
            // sync=TRUE: gate audio buffer delivery by PTS against
            // GstSystemClock (the pipeline clock we force above).
            // Both pipewiresink and kmssink sync against the same system
            // clock, so A/V stay aligned.  No ts-offset needed — PipeWire
            // filter-chain delay nodes handle inter-member alignment,
            // and PipeWire quantum latency (~21ms) ≈ DRM vsync (~16ms).
            g_object_set(sink, "sync", TRUE, NULL);
            // Name the stream.  It is left to PipeWire's channel mixer: with
            // stream.dont-remix a 5.1 file on a stereo sink lost its centre,
            // LFE and rear channels, and a stereo file on a mono sink its
            // right channel.  Channel order on a surround sink is kept by
            // the pre-permute (IsGstPipeWireChannelOrderQuirky()).
            GstStructure* props = gst_structure_new("props",
                "node.name", G_TYPE_STRING, streamNodeName.c_str(),
                "node.description", G_TYPE_STRING, streamNodeDesc.c_str(),
                "fpp.stream.id", G_TYPE_STRING, pwSinkStreamId.c_str(),
                NULL);
            g_object_set(sink, "stream-properties", props, NULL);
            m_pwSinkStreamId = pwSinkStreamId;
            gst_structure_free(props);
        } else {
            // Prefer alsasink directly — avoids autoaudiosink probe delay.
            // Fall back to autoaudiosink if gstreamer1.0-alsa is missing.
            const char* alsaSinkName = GetAlsaDirectSinkName();
            sink = gst_element_factory_make(alsaSinkName, "audiosink");
            if (sink && strcmp(alsaSinkName, "alsasink") == 0) {
                g_object_set(sink, "buffer-time", (gint64)500000, NULL);
            }
        }
        GstElement* queue2 = gst_element_factory_make("queue", "q2");
        GstElement* audioconvert2 = gst_element_factory_make("audioconvert", "aconv2");
        GstElement* capsfilterAudio = gst_element_factory_make("capsfilter", "acapsf");
        m_appsink = gst_element_factory_make("appsink", "sampletap");

        // Set audio tap caps: F32LE mono
        GstCaps* audioCaps = gst_caps_new_simple("audio/x-raw",
            "format", G_TYPE_STRING, "F32LE",
            "channels", G_TYPE_INT, 1, NULL);
        g_object_set(capsfilterAudio, "caps", audioCaps, NULL);
        gst_caps_unref(audioCaps);

        // Configure queues
        g_object_set(queue2, "max-size-buffers", 3, "leaky", 2 /* downstream */, NULL);

        // Configure audio appsink
        g_object_set(m_appsink, "emit-signals", TRUE, "sync", FALSE,
                     "max-buffers", 3, "drop", TRUE, NULL);

        GstElement* rateCapsfilter = gst_element_factory_make("capsfilter", "ratecaps");
        // Feeding the output stream, the sound must arrive in its one fixed
        // format (see PipeWireOutputStream::CapsFields()).
        GstCaps* rateCaps = videoPwStream ? gst_caps_from_string(("audio/x-raw" + PipeWireOutputStream::CapsFields()).c_str())
                            : decodeRate  ? gst_caps_new_simple("audio/x-raw", "rate", G_TYPE_INT, decodeRate, NULL)
                                          : gst_caps_new_empty_simple("audio/x-raw");
        g_object_set(rateCapsfilter, "caps", rateCaps, NULL);
        gst_caps_unref(rateCaps);

        // Add audio elements to pipeline
        // gst_bin_add_many() stops at the first NULL, taking it for the end
        // of the list: an element that couldn't be made (no pipewiresink, no
        // ALSA sink plugin) left the rest of the chain out of the pipeline,
        // floating, and every link after it failed.
        {
            GstElement* parts[] = { audioconvert, audioresample, rateCapsfilter, tee, queue1, m_volume, sink,
                                    queue2, audioconvert2, capsfilterAudio, m_appsink };
            bool missing = false;
            for (GstElement* e : parts) {
                missing |= (e == nullptr);
            }
            if (missing) {
                LogErr(VB_MEDIAOUT, "GStreamer: could not create the audio chain (a GStreamer plugin is missing)\n");
                for (GstElement* e : parts) {
                    if (e) {
                        gst_object_unref(gst_object_ref_sink(e));
                    }
                }
                m_volume = nullptr;
                m_appsink = nullptr;
                gst_object_unref(m_pipeline);
                m_pipeline = nullptr;
                return 0;
            }
        }
        gst_bin_add_many(GST_BIN(m_pipeline), audioconvert, audioresample, rateCapsfilter, tee,
                         queue1, m_volume, sink,
                         queue2, audioconvert2, capsfilterAudio, m_appsink, NULL);

        // Take our own refs on elements we keep pointers to.
        // gst_bin_add sinks the floating ref; we need our own ref so Close() can safely unref.
        gst_object_ref(m_volume);
        gst_object_ref(m_appsink);
        if (videoPwStream) {
            m_pwFeed = GST_ELEMENT(gst_object_ref(sink));
            m_pwStream = videoPwStream;
        }

        // Link audio chain
        if (!gst_element_link_many(audioconvert, audioresample, rateCapsfilter, tee, NULL)) {
            LogErr(VB_MEDIAOUT, "GStreamer: Failed to link audioconvert->audioresample->ratecaps->tee\n");
        }
        if (!gst_element_link_many(queue1, m_volume, sink, NULL)) {
            LogErr(VB_MEDIAOUT, "GStreamer: Failed to link queue1->volume->sink\n");
        }
        if (!gst_element_link_many(queue2, audioconvert2, capsfilterAudio, m_appsink, NULL)) {
            LogErr(VB_MEDIAOUT, "GStreamer: Failed to link queue2->audioconvert2->capsfilter->appsink\n");
        }

        // Link tee to both queues
        GstPad* teeSrc1 = gst_element_request_pad_simple(tee, "src_%u");
        GstPad* q1Sink = gst_element_get_static_pad(queue1, "sink");
        gst_pad_link(teeSrc1, q1Sink);
        gst_object_unref(teeSrc1);
        gst_object_unref(q1Sink);

        GstPad* teeSrc2 = gst_element_request_pad_simple(tee, "src_%u");
        GstPad* q2Sink = gst_element_get_static_pad(queue2, "sink");
        gst_pad_link(teeSrc2, q2Sink);
        gst_object_unref(teeSrc2);
        gst_object_unref(q2Sink);

        // Remember the audio chain entry point for pad-added linkage
        m_audioChain = audioconvert;

        // Attach AES67 zero-hop RTP branches if any send instances are active
#ifdef HAS_AES67_GSTREAMER
        AttachAES67Branches(tee);
#endif

        // Build video sub-chain: videoconvertscale ! capsfilter(RGB,WxH) ! appsink
        //
        // One videoconvertscale, not videoconvert ! videoscale: the caps
        // pin RGB, so videoscale would scale RGB and videoconvert had to
        // convert each whole decoded frame to RGB before the scale threw
        // nearly all of it away.  videoconvertscale scales the decoder's
        // frame first and converts only the model-sized result: a 1080p60
        // file to a 384x192 model took 183 s of one Pi 5 core at 1.5 GHz
        // per 180 s of video, and takes 78.  It takes the same formats as
        // videoconvert (a Pi 4 decoder's NV12_128C8 included), and
        // GuardVideoConvert() guards it the same way.  GStreamer before
        // 1.22 doesn't have it, and keeps the pair.
        GstElement* videoconvert = gst_element_factory_make("videoconvertscale", "vconv");
        GstElement* videoscale = nullptr;
        if (!videoconvert) {
            videoconvert = gst_element_factory_make("videoconvert", "vconv");
            videoscale = gst_element_factory_make("videoscale", "vscale");
        }
        GstElement* capsfilterVideo = gst_element_factory_make("capsfilter", "vcapsf");
        GstElement* videoQueue = gst_element_factory_make("queue", VIDEO_CHAIN_HEAD);
        m_videoAppsink = gst_element_factory_make("appsink", "videosink");

        // Set video caps: RGB at overlay model dimensions
        GstCaps* videoCaps = gst_caps_new_simple("video/x-raw",
            "format", G_TYPE_STRING, "RGB",
            "width", G_TYPE_INT, m_videoOverlayWidth,
            "height", G_TYPE_INT, m_videoOverlayHeight, NULL);
        g_object_set(capsfilterVideo, "caps", videoCaps, NULL);
        gst_caps_unref(videoCaps);

        // Configure video appsink: emit signals, sync=TRUE to pace delivery at real-time speed.
        // Without sync=TRUE, all frames are consumed immediately and position jumps to EOF,
        // falsely triggering stall detection (especially for video-only files).
        // drop=TRUE ensures old frames are discarded if ProcessVideoOverlay can't keep up.
        //
        // qos + max-lateness: a frame that reaches the sink later than that
        // is dropped, and the QoS events that go upstream let the converter
        // and the decoder skip the frames that would only be late too.  An
        // appsink renders late frames by default, so a box that couldn't
        // decode and convert the video in real time showed every frame
        // late: the full queue held up the demuxer, which starved the sound,
        // and picture, sound and the lights following them all fell behind
        // the clock for good -- seconds over a song.  Dropping keeps them on
        // time and shows what the box can manage.
        g_object_set(m_videoAppsink, "emit-signals", TRUE, "sync", TRUE,
                     "max-buffers", 2, "drop", TRUE,
                     "qos", TRUE, "max-lateness", (gint64)(VIDEO_OVERLAY_MAX_LATENESS_MS * GST_MSECOND), NULL);

        // Add video elements to pipeline
        gst_bin_add_many(GST_BIN(m_pipeline), videoQueue, videoconvert,
                         capsfilterVideo, m_videoAppsink, NULL);
        if (videoscale) {
            gst_bin_add(GST_BIN(m_pipeline), videoscale);
        }

        // Take our own ref on the video appsink pointer
        gst_object_ref(m_videoAppsink);

        // Link video chain
        bool linked = videoscale ? gst_element_link_many(videoQueue, videoconvert, videoscale, capsfilterVideo,
                                                         m_videoAppsink, NULL)
                                 : gst_element_link_many(videoQueue, videoconvert, capsfilterVideo,
                                                         m_videoAppsink, NULL);
        if (!linked) {
            LogErr(VB_MEDIAOUT, "GStreamer: Failed to link video chain\n");
        }

        // Remember the video chain entry point for pad-added linkage
        m_videoChain = videoQueue;

        // Connect decodebin pad-added signal for dynamic linking
        GstElement* decoder = gst_bin_get_by_name(GST_BIN(m_pipeline), "decoder");
        ConnectPadSignals(decoder, true);
        gst_object_unref(decoder);

    } else if (wantHDMI) {
        // ---------------------------------------------------------------
        // HDMI/DRM video output via kmssink (Phase 4)
        // Pipeline: filesrc ! decodebin name=decoder
        //   Audio: pad-added -> audioconvert ! audioresample ! tee
        //     tee -> queue ! volume ! pipewiresink
        //     tee -> queue ! audioconvert ! F32LE,1ch ! appsink (WLED tap)
        //   Video: pad-added -> queue ! videoconvert ! videoscale ! capsfilter ! kmssink
        //
        // decodebin auto-selects the best available decoder:
        //   Pi 5: v4l2slh265dec for H.265, avdec_h264 for H.264
        //   Pi 4: v4l2 stateless H.264 if kernel supports, else avdec_h264
        //   Pi 3/Zero2: avdec_h264 software decode
        //   All platforms: avdec_h264 from gstreamer1.0-libav as universal fallback
        // ---------------------------------------------------------------
        std::string pipelineStr =
            "filesrc name=fsrc ! decodebin name=decoder";

        LogDebug(VB_MEDIAOUT, "GStreamer pipeline (HDMI): %s  connector-id=%d card=%s\n",
                 pipelineStr.c_str(), m_hdmiConnectorId, m_hdmiCardPath.c_str());
        m_pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
        if (error) {
            LogErr(VB_MEDIAOUT, "GStreamer HDMI pipeline error: %s\n", error->message);
            g_error_free(error);
            return 0;
        }
        SetFileSourceLocation(m_pipeline, fullPath);
        GuardVideoConvertInputs(m_pipeline);

        // Build audio sub-chain (same as overlay mode)
        GstElement* audioconvert = gst_element_factory_make("audioconvert", "aconv");
        GstElement* audioresample = gst_element_factory_make("audioresample", "aresample");
        GstElement* tee = gst_element_factory_make("tee", "t");
        GstElement* queue1 = gst_element_factory_make("queue", "q1");
        // Generous buffer for PipeWire connection startup.
        g_object_set(queue1, "max-size-time", (guint64)(5 * GST_SECOND),
                     "max-size-buffers", 0, "max-size-bytes", 0, NULL);
        m_volume = gst_element_factory_make("volume", "vol");
        GstElement* sink = nullptr;
        if (videoPwStream) {
            sink = gst_element_factory_make("appsink", "pwfeed");
            if (sink) {
                g_object_set(sink, "sync", TRUE, "enable-last-sample", FALSE, NULL);
            }
        } else if (!pipelineSinkName.empty()) {
            sink = gst_element_factory_make("pipewiresink", "pwsink");
            g_object_set(sink, "target-object", pipelineSinkName.c_str(), NULL);
            // sync=TRUE: same rationale as the wantVideo branch above.
            g_object_set(sink, "sync", TRUE, NULL);
            // Name the stream; remixing stays on (see the wantVideo branch).
            GstStructure* props = gst_structure_new("props",
                "node.name", G_TYPE_STRING, streamNodeName.c_str(),
                "node.description", G_TYPE_STRING, streamNodeDesc.c_str(),
                "fpp.stream.id", G_TYPE_STRING, pwSinkStreamId.c_str(),
                NULL);
            g_object_set(sink, "stream-properties", props, NULL);
            m_pwSinkStreamId = pwSinkStreamId;
            gst_structure_free(props);
        } else {
            // Prefer alsasink directly — avoids autoaudiosink probe delay.
            // Fall back to autoaudiosink if gstreamer1.0-alsa is missing.
            const char* alsaSinkName = GetAlsaDirectSinkName();
            sink = gst_element_factory_make(alsaSinkName, "audiosink");
            if (sink && strcmp(alsaSinkName, "alsasink") == 0) {
                g_object_set(sink, "buffer-time", (gint64)500000, NULL);
            }
        }
        GstElement* queue2 = gst_element_factory_make("queue", "q2");
        GstElement* audioconvert2 = gst_element_factory_make("audioconvert", "aconv2");
        GstElement* capsfilterAudio = gst_element_factory_make("capsfilter", "acapsf");
        m_appsink = gst_element_factory_make("appsink", "sampletap");

        // Set audio tap caps: F32LE mono
        GstCaps* audioCaps = gst_caps_new_simple("audio/x-raw",
            "format", G_TYPE_STRING, "F32LE",
            "channels", G_TYPE_INT, 1, NULL);
        g_object_set(capsfilterAudio, "caps", audioCaps, NULL);
        gst_caps_unref(audioCaps);

        g_object_set(queue2, "max-size-buffers", 3, "leaky", 2 /* downstream */, NULL);
        g_object_set(m_appsink, "emit-signals", TRUE, "sync", FALSE,
                     "max-buffers", 3, "drop", TRUE, NULL);

        GstElement* rateCapsfilter = gst_element_factory_make("capsfilter", "ratecaps");
        // Feeding the output stream, the sound must arrive in its one fixed
        // format (see PipeWireOutputStream::CapsFields()).
        GstCaps* rateCaps = videoPwStream ? gst_caps_from_string(("audio/x-raw" + PipeWireOutputStream::CapsFields()).c_str())
                            : decodeRate  ? gst_caps_new_simple("audio/x-raw", "rate", G_TYPE_INT, decodeRate, NULL)
                                          : gst_caps_new_empty_simple("audio/x-raw");
        g_object_set(rateCapsfilter, "caps", rateCaps, NULL);
        gst_caps_unref(rateCaps);

        // gst_bin_add_many() stops at the first NULL, taking it for the end
        // of the list: an element that couldn't be made (no pipewiresink, no
        // ALSA sink plugin) left the rest of the chain out of the pipeline,
        // floating, and every link after it failed.
        {
            GstElement* parts[] = { audioconvert, audioresample, rateCapsfilter, tee, queue1, m_volume, sink,
                                    queue2, audioconvert2, capsfilterAudio, m_appsink };
            bool missing = false;
            for (GstElement* e : parts) {
                missing |= (e == nullptr);
            }
            if (missing) {
                LogErr(VB_MEDIAOUT, "GStreamer: could not create the audio chain (a GStreamer plugin is missing)\n");
                for (GstElement* e : parts) {
                    if (e) {
                        gst_object_unref(gst_object_ref_sink(e));
                    }
                }
                m_volume = nullptr;
                m_appsink = nullptr;
                gst_object_unref(m_pipeline);
                m_pipeline = nullptr;
                return 0;
            }
        }
        gst_bin_add_many(GST_BIN(m_pipeline), audioconvert, audioresample, rateCapsfilter, tee,
                         queue1, m_volume, sink,
                         queue2, audioconvert2, capsfilterAudio, m_appsink, NULL);

        gst_object_ref(m_volume);
        gst_object_ref(m_appsink);
        if (videoPwStream) {
            m_pwFeed = GST_ELEMENT(gst_object_ref(sink));
            m_pwStream = videoPwStream;
        }

        if (!gst_element_link_many(audioconvert, audioresample, rateCapsfilter, tee, NULL)) {
            LogErr(VB_MEDIAOUT, "GStreamer HDMI: Failed to link audioconvert->audioresample->ratecaps->tee\n");
        }
        if (!gst_element_link_many(queue1, m_volume, sink, NULL)) {
            LogErr(VB_MEDIAOUT, "GStreamer HDMI: Failed to link queue1->volume->sink\n");
        }
        if (!gst_element_link_many(queue2, audioconvert2, capsfilterAudio, m_appsink, NULL)) {
            LogErr(VB_MEDIAOUT, "GStreamer HDMI: Failed to link audio appsink chain\n");
        }

        GstPad* teeSrc1 = gst_element_request_pad_simple(tee, "src_%u");
        GstPad* q1Sink = gst_element_get_static_pad(queue1, "sink");
        gst_pad_link(teeSrc1, q1Sink);
        gst_object_unref(teeSrc1);
        gst_object_unref(q1Sink);

        GstPad* teeSrc2 = gst_element_request_pad_simple(tee, "src_%u");
        GstPad* q2Sink = gst_element_get_static_pad(queue2, "sink");
        gst_pad_link(teeSrc2, q2Sink);
        gst_object_unref(teeSrc2);
        gst_object_unref(q2Sink);

        m_audioChain = audioconvert;

        // Attach AES67 zero-hop RTP branches if any send instances are active
#ifdef HAS_AES67_GSTREAMER
        AttachAES67Branches(tee);
#endif

        // Build video sub-chain: queue ! videoconvert ! videoscale ! capsfilter ! kmssink
        // When PipeWire video routing is active, a tee is inserted before kmssink
        // so a deferred pipewiresink can expose the stream in the PipeWire graph.
        // Each kmssink runs on its own DRM lease (DrmCards::AcquireLease())
        // so multiple HDMI outputs on the same card work simultaneously.
        bool haveHdmiConnector = (m_hdmiConnectorId >= 0);
        GstElement* videoQueue = gst_element_factory_make("queue", VIDEO_CHAIN_HEAD);

        if (haveHdmiConnector) {
#ifdef HAS_VIDEO_DISPLAY
            // Without PipeWire video routing the display has nothing else
            // hanging off it, so it runs on its own pipeline, which outlives
            // this one: between tracks it holds the last frame instead of
            // dropping to the console (see VideoDisplay.h).  The routed
            // shape keeps its kmssink here, on the tee.
            if (m_pwVideoSinkName.empty()) {
                VideoDisplay::Config cfg;
                cfg.cardPath = m_hdmiCardPath;
                cfg.connectorId = m_hdmiConnectorId;
                cfg.connectorName = m_videoOut;
                if (cfg.connectorName == "--HDMI--" || cfg.connectorName == "--hdmi--" || cfg.connectorName == "HDMI") {
                    cfg.connectorName = "HDMI-A-1";
                }
                cfg.width = m_hdmiDisplayWidth;
                cfg.height = m_hdmiDisplayHeight;
                cfg.crop = VideoOutputManager::Instance().GetHdmiCropForConnector(m_streamSlot, m_hdmiConnectorId);
                cfg.scaling = VideoOutputManager::Instance().GetHdmiScalingForConnector(m_streamSlot, m_hdmiConnectorId);
                // Prepared, it only joins the display a video is already
                // showing on: built now, it would take the connector from
                // whatever is there until this one plays.
                m_display = m_preparing ? VideoDisplay::AcquireRunning(cfg) : VideoDisplay::Acquire(cfg);
                if (m_display) {
                    m_kmssink = gst_element_factory_make("appsink", "displayfeed");
                    if (m_kmssink) {
                        m_displayFeedToken = m_display->AttachFeed(m_kmssink, !m_preparing);
                    } else {
                        ReleaseDisplay();
                    }
                } else {
                    LogWarn(VB_MEDIAOUT, "GStreamer: could not open the persistent display on %s; using a kmssink of this track's own\n",
                            cfg.connectorName.c_str());
                }
            }
            if (!m_display && m_preparing) {
                // No video showing there now, so nothing to keep up; and a
                // kmssink of its own would take the display from what is.
                if (m_volume) {
                    gst_object_unref(m_volume);
                    m_volume = nullptr;
                }
                if (m_appsink) {
                    gst_object_unref(m_appsink);
                    m_appsink = nullptr;
                }
                gst_object_unref(m_pipeline);
                m_pipeline = nullptr;
                return 0;
            }
            if (!m_display) {
#endif
#ifdef PLATFORM_OSX
            // The "kmssink" slot holds whatever drives the primary display;
            // here that is glimagesink drawing into the slot's window. The
            // view is fetched now, before the pipeline starts, and handed over
            // directly - see MacOSShowVideoWindow() for why it must not wait
            // for the sink's prepare-window-handle message.
            m_kmssink = gst_element_factory_make("glimagesink", "kmsvideosink");
            void* view = m_kmssink ? MacOSShowVideoWindow(m_streamSlot) : nullptr;
            if (view) {
                gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(m_kmssink), (guintptr)view);
            } else {
                LogWarn(VB_MEDIAOUT, "GStreamer: could not open the macOS video window; video will open in its own window\n");
            }
#else
            m_kmssink = gst_element_factory_make("kmssink", "kmsvideosink");
#endif
            if (!m_kmssink) {
                LogErr(VB_MEDIAOUT, "GStreamer: kmssink element not available — is gstreamer1.0-plugins-bad installed?\n");
                // Permanent: the element appears only with a package install and a restart.
                WarningHolder::AddWarning(31, "Video output unavailable: kmssink element missing (install gstreamer1.0-plugins-bad)");
                // Release the extra refs taken above (~827-828) before discarding
                // the pipeline.  Close() only unrefs m_volume/m_appsink when
                // m_pipeline is still set, and we're about to null it out below,
                // so without this those two refs leak every time kmssink is
                // unavailable.
                if (m_volume) {
                    gst_object_unref(m_volume);
                    m_volume = nullptr;
                }
                if (m_appsink) {
                    gst_object_unref(m_appsink);
                    m_appsink = nullptr;
                }
                gst_object_unref(m_pipeline);
                m_pipeline = nullptr;
                return 0;
            }
#ifndef PLATFORM_OSX
            // A persistent consumer on this connector (a camera group) stands
            // aside until the video is over.  Then a lease on the connector,
            // so the KMS framebuffer outputs on the card keep their DRM
            // master (see DrmCards.h).
            VideoOutputManager::Instance().ClaimConnectorForMedia(m_hdmiConnectorId);
            m_mediaConnectors.push_back(m_hdmiConnectorId);
            DrmCards::Lease lease = DrmCards::AcquireLease(m_hdmiCardPath, m_hdmiConnectorId);
            if (lease.fd >= 0) {
                g_object_set(m_kmssink,
                             "fd", lease.fd,
                             "connector-id", m_hdmiConnectorId,
                             "restore-crtc", TRUE,
                             "skip-vsync", TRUE,
                             NULL);
                if (lease.planeId >= 0) {
                    g_object_set(m_kmssink, "plane-id", lease.planeId, NULL);
                }
                m_drmLeases.push_back(lease);
            } else {
                g_object_set(m_kmssink,
                             "driver-name", "vc4",
                             "connector-id", m_hdmiConnectorId,
                             "restore-crtc", TRUE,
                             "skip-vsync", TRUE,
                             NULL);
            }
#endif
#ifdef HAS_VIDEO_DISPLAY
            }
#endif
        }

        // kmssink handles format conversion + scaling in hardware.
        // No capsfilter needed — let sinks negotiate with the decoder directly.

        if (!m_pwVideoSinkName.empty()) {
            // ── PipeWire video routing (tee + deferred pipewiresink) ──
            // When HDMI is connected, the primary pipeline drives it via kmssink.
            // When HDMI is not connected, vtee routes only to pipewiresink.
            // In both cases a tee exposes the stream in the PipeWire graph for
            // overlay consumers and secondary HDMI outputs.
            m_videoPipeWireRouting = true;

            GstElement* vtee = gst_element_factory_make("tee", "vtee");
            g_object_set(vtee, "allow-not-linked", TRUE, NULL);
            // Each kmssink branch's first element, for IsolateKmsBranches().
            std::vector<std::pair<GstElement*, std::string>> kmsBranches;

            // Link videoQueue directly to vtee — skip videoconvert/videoscale.
            // kmssink accepts the HW decoder's native output (NV12 DMA buffers)
            // and handles format conversion + scaling in hardware.  Putting
            // videoconvert/videoscale before the tee forces CPU-side conversion
            // of every frame (~100% CPU on Pi4).  Paths that need specific
            // formats (e.g., pipewiresink) include their own converter.
            gst_bin_add_many(GST_BIN(m_pipeline), videoQueue, vtee, NULL);
            if (!gst_element_link_many(videoQueue, vtee, NULL)) {
                LogErr(VB_MEDIAOUT, "GStreamer video: Failed to link vq → vtee\n");
            }

            if (haveHdmiConnector) {
                // Link tee → kmsQueue → kmssink via request pad
                GstElement* kmsQueue = gst_element_factory_make("queue", "vkmsq");
                // Passthrough for HW-decoded NV12/DMA; required for software
                // decode (I420 won't negotiate against the DRM plane).
                GstElement* teeKmsConvert = gst_element_factory_make("videoconvert", "vteekmsconv");
                // The primary display is a configured output like any other:
                // it can be one half of a split, and it has its own scaling
                // mode, both read from the same config the consumers use.
                std::vector<GstElement*> kmsChain = { kmsQueue, teeKmsConvert };
                for (GstElement* e : BuildHdmiScaleChain(
                         VideoOutputManager::Instance().GetHdmiCropForConnector(m_streamSlot, m_hdmiConnectorId),
                         VideoOutputManager::Instance().GetHdmiScalingForConnector(m_streamSlot, m_hdmiConnectorId),
                         m_hdmiDisplayWidth, m_hdmiDisplayHeight, "vkms"))
                    kmsChain.push_back(e);
                kmsChain.push_back(m_kmssink);

                if (!AddAndLinkChain(m_pipeline, kmsChain)) {
                    LogErr(VB_MEDIAOUT, "GStreamer: Failed to link primary kmssink chain\n");
                }
                kmsBranches.emplace_back(kmsQueue, "primary-" + std::to_string(m_hdmiConnectorId));
                GstPad* teeSrc = gst_element_request_pad_simple(vtee, "src_%u");
                GstPad* kmsQSink = gst_element_get_static_pad(kmsQueue, "sink");
                gst_pad_link(teeSrc, kmsQSink);
                gst_object_unref(teeSrc);
                gst_object_unref(kmsQSink);
                LogDebug(VB_MEDIAOUT, "GStreamer: video tee active — kmssink direct, pipewiresink deferred\n");
            } else {
                // No primary HDMI — vtee routes to deferred pipewiresink
                // and direct consumer kmssinks linked below.
                LogDebug(VB_MEDIAOUT, "GStreamer: video tee active — no primary kmssink (HDMI disconnected)\n");
            }

            // ── Consumer direct kmssink branches ──
            // Added to pipeline BEFORE PLAYING so video renders from frame 0.
            // Previously these were in the deferred thread, but that caused
            // a ~500ms-1s gap where vtee dropped all frames (decoder raced
            // ahead and the first rendered frame was already ~1 second in).
            {
                std::set<int> excludeConnectors;
                if (m_hdmiConnectorId >= 0)
                    excludeConnectors.insert(m_hdmiConnectorId);

                auto hdmiConsumers = VideoOutputManager::Instance().GetHdmiConsumers(
                    m_streamSlot, excludeConnectors);

                for (const auto& hc : hdmiConsumers) {
                    // Resolve the DRM connector live from sysfs — the config
                    // may have a stale cardPath (e.g. card1 when HDMI is card0).
                    std::string resolvedCard;
                    int resolvedConnId = hc.connectorId;
                    if (!hc.connector.empty()) {
                        auto drmCheck = ResolveDrmConnector(hc.connector);
                        if (!drmCheck.connected) {
                            LogDebug(VB_MEDIAOUT, "GStreamer: skipping direct kmssink for connector %d (%s) — not connected\n",
                                    hc.connectorId, hc.connector.c_str());
                            continue;
                        }
                        resolvedCard = drmCheck.cardPath;
                        if (drmCheck.connectorId > 0)
                            resolvedConnId = drmCheck.connectorId;
                    }

                    std::string sinkName = "dkms_" + std::to_string(resolvedConnId);
                    GstElement* dkmsSink = gst_element_factory_make("kmssink", sinkName.c_str());
                    if (!dkmsSink) {
                        LogWarn(VB_MEDIAOUT, "GStreamer: kmssink not available for connector %d\n", resolvedConnId);
                        continue;
                    }
                    m_dkmsConnectorNames[resolvedConnId] = hc.connector;

                    // sync=TRUE: pace video rendering to PTS timestamps via
                    // the PipeWire pipeline clock, keeping A/V in sync.
                    // max-lateness=-1: NEVER drop frames as "too late".
                    // On cold start the PipeWire clock can have a startup
                    // offset (0.91x ratio in logs) causing frames to appear
                    // late to kmssink.  The default max-lateness (5ms) would
                    // silently drop them → blank screen.  With -1, late frames
                    // are rendered immediately instead of dropped, while early
                    // frames still wait for their PTS — correct pacing with
                    // no blanking.
                    // skip-vsync=TRUE: required for vc4 atomic modesetting
                    // to avoid double-vsync wait (kmssink + kernel).
                    // Prefer the live-resolved card path over the config value.
                    std::string cardForDkms = !resolvedCard.empty() ? resolvedCard
                                            : !hc.cardPath.empty() ? hc.cardPath
                                            : m_hdmiCardPath;
                    m_dkmsCardPaths[resolvedConnId] = cardForDkms;
                    DrmCards::Lease lease;
                    if (!cardForDkms.empty()) {
                        VideoOutputManager::Instance().ClaimConnectorForMedia(resolvedConnId);
                        m_mediaConnectors.push_back(resolvedConnId);
                        lease = DrmCards::AcquireLease(cardForDkms, resolvedConnId);
                    }
                    int drmFd = lease.fd;
                    LogDebug(VB_MEDIAOUT, "GStreamer: dkms_%d cardPath='%s' fd=%d lease=%d\n",
                            resolvedConnId, cardForDkms.c_str(), drmFd, lease.isLease);
                    if (drmFd >= 0) {
                        m_drmLeases.push_back(lease);
                        g_object_set(dkmsSink,
                                     "fd", drmFd,
                                     "connector-id", resolvedConnId,
                                     "sync", TRUE,
                                     "max-lateness", (gint64)-1,
                                     "skip-vsync", TRUE,
                                     NULL);
                        int planeId = lease.planeId;
                        if (planeId >= 0) {
                            g_object_set(dkmsSink, "plane-id", planeId, NULL);
                        }
                        // Verify the fd was accepted by kmssink
                        gint readbackFd = -1;
                        g_object_get(dkmsSink, "fd", &readbackFd, NULL);
                        LogDebug(VB_MEDIAOUT, "GStreamer: dkms_%d fd=%d plane=%d\n",
                                resolvedConnId, readbackFd, planeId);
                    } else {
                        g_object_set(dkmsSink,
                                     "driver-name", "vc4",
                                     "connector-id", resolvedConnId,
                                     "sync", TRUE,
                                     "max-lateness", (gint64)-1,
                                     "skip-vsync", TRUE,
                                     NULL);
                    }

                    GstElement* dQueue = gst_element_factory_make("queue", nullptr);
                    g_object_set(dQueue,
                                 "max-size-buffers", 3,
                                 "max-size-bytes", 0,
                                 "max-size-time", (guint64)0,
                                 NULL);

                    // videoconvert negotiates to passthrough for a HW decoder's
                    // native NV12/DMA (no CPU cost), but is required when the
                    // decode happened in software -- I420 will not negotiate
                    // against the DRM plane and the pipeline would fail with
                    // "not-negotiated".  See the direct-kmssink path below.
                    // Not to drop late frames from the Pi 5's ISP: ShowLateFrames().
                    GstElement* dConvert = gst_element_factory_make("videoconvert", nullptr);

                    // Crop and scaling for this output.  With nothing but a
                    // crop it sits last before the sink, so kmssink takes it as
                    // the DRM plane's source rectangle (metadata only, no
                    // per-frame copy) -- that is what lets one decode of a
                    // double-wide file feed a different half to each display,
                    // and what makes "fill" free.  "stretch" adds a videoscale
                    // behind it and does cost a copy.
                    std::vector<GstElement*> dChain;
                    if (GstElement* guard = MakeBranchErrorGuard())
                        dChain.push_back(guard);
                    dChain.push_back(dQueue);
                    dChain.push_back(dConvert);
                    for (GstElement* e : BuildHdmiScaleChain(
                             hc.crop, hc.scaling, hc.width, hc.height,
                             "d_" + std::to_string(resolvedConnId)))
                        dChain.push_back(e);
                    dChain.push_back(dkmsSink);

                    if (!AddAndLinkChain(m_pipeline, dChain)) {
                        LogWarn(VB_MEDIAOUT, "GStreamer: failed to link kmssink chain for connector %d\n",
                                resolvedConnId);
                        continue;
                    }

                    GstPad* teeSrc = gst_element_request_pad_simple(vtee, "src_%u");
                    GstPad* dQSink = gst_element_get_static_pad(dChain.front(), "sink");
                    GstPadLinkReturn lr = gst_pad_link(teeSrc, dQSink);
                    gst_object_unref(teeSrc);
                    gst_object_unref(dQSink);

                    if (lr == GST_PAD_LINK_OK) {
                        kmsBranches.emplace_back(dQueue, std::to_string(resolvedConnId));
                        m_directConnectorIds.insert(resolvedConnId);
                        LogDebug(VB_MEDIAOUT, "GStreamer: direct kmssink for connector %d (%dx%d) linked to vtee (pre-PLAYING)\n",
                                resolvedConnId, hc.width, hc.height);
                    } else {
                        LogWarn(VB_MEDIAOUT, "GStreamer: failed to link vtee → kmssink for connector %d (ret=%d)\n",
                                resolvedConnId, lr);
                    }
                }
            }

            IsolateKmsBranches(kmsBranches);

            // ── Slot channel for the other consumers ──
            // Overlay and RTP members of a playback group, and RTSP streams
            // aimed at this slot, read the slot's intervideo channel.  Nothing
            // published it -- the pipewiresink branch below is only for the
            // PipeWire graph -- so they never got a frame.  Only built when one
            // of them exists: HDMI members are fed directly above, and the
            // conversion costs CPU on every frame.  Converting here, in this
            // pipeline, also keeps hardware-decoded frames (and their device
            // memory) out of the consumers' pipelines: this videoconvert has
            // the copy guard every converter in this pipeline gets.
            bool slotChannelWanted = VideoOutputManager::Instance().HasSlotChannelConsumers(m_streamSlot);
            bool rtspWanted = false;
#ifdef HAS_RTSP_OUTPUT_GSTREAMER
            rtspWanted = RTSPOutputManager::INSTANCE.ServesStreamSlot(m_streamSlot);
            slotChannelWanted = slotChannelWanted || rtspWanted;
#endif
            if (slotChannelWanted) {
                std::string channel = StreamSlotManager::GetVideoNodeName(m_streamSlot);
                // When only pixel overlay members read the channel, publish it
                // already scaled to fit twice the box that holds their models:
                // converting every frame at full size starved an HDMI display
                // on the same video (Pi 3B+, 1080p30: about 64 frames in 600).
                // Twice, because I420 has one colour sample per 2x2 pixels;
                // each member's own videoscale fits the frame to its model and
                // adds the borders.  Other readers (RTP, RTSP, an HDMI member)
                // keep the full-size frame.  The size is fixed for the video: a
                // reader that starts mid-video (a new member, an RTSP mount, a
                // display plugged in) gets the small frame until the next video.
                int boxW = 0;
                int boxH = 0;
                bool scaled = !rtspWanted &&
                              VideoOutputManager::Instance().GetSlotChannelOverlaySize(m_streamSlot, boxW, boxH);
                GstElement* chQueue = gst_element_factory_make("queue", "vchq");
                // One videoconvertscale scales the decoded frame as it converts
                // it, behind the copy guard every converter here gets.  Without
                // it (GStreamer before 1.22) the channel stays full size.
                GstElement* chConvert = scaled ? gst_element_factory_make("videoconvertscale", "vchconv") : nullptr;
                if (chConvert) {
                    // The caps already keep the source's shape: no black edge
                    // where a size rounds.
                    g_object_set(chConvert, "add-borders", FALSE, NULL);
                } else {
                    scaled = false;
                    chConvert = gst_element_factory_make("videoconvert", "vchconv");
                }
                GstElement* chCaps = gst_element_factory_make("capsfilter", "vchcaps");
                GstElement* chSink = gst_element_factory_make("intervideosink", "vchsink");
                if (chQueue && chConvert && chCaps && chSink) {
                    g_object_set(chQueue, "max-size-buffers", 2,
                                 "max-size-bytes", 0, "max-size-time", (guint64)0, NULL);
                    // With a display, its kmssink holds the video to the clock,
                    // and the leaky queue keeps this branch's conversion from
                    // ever holding that display up.  With none, this sink is
                    // all that holds the video back -- the sound holds it only
                    // once the audio queues have filled, seconds ahead -- and a
                    // leaky queue would drop every frame decoded ahead of it.
                    if (!kmsBranches.empty()) {
                        g_object_set(chQueue, "leaky", 2, NULL);
                    }
                    GstCaps* formatCaps = scaled ? gst_caps_new_simple("video/x-raw",
                                                                 "format", G_TYPE_STRING, "I420",
                                                                 "width", GST_TYPE_INT_RANGE, 1, 2 * boxW,
                                                                 "height", GST_TYPE_INT_RANGE, 1, 2 * boxH,
                                                                 "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL)
                                                 : gst_caps_from_string("video/x-raw,format=I420");
                    g_object_set(chCaps, "caps", formatCaps, NULL);
                    gst_caps_unref(formatCaps);
                    // sync: with no display there is no kmssink, and a file with
                    // no audio track loses the audio sink too, so this may be the
                    // only sink left to hold playback to the clock; without it the
                    // file decodes as fast as it can and is over before a consumer
                    // has started.
                    g_object_set(chSink, "channel", channel.c_str(), "sync", TRUE, NULL);
                    std::vector<GstElement*> chain = { chQueue, chConvert, chCaps, chSink };
                    GstPad* teeSrc = nullptr;
                    GstPad* qSink = nullptr;
                    if (AddAndLinkChain(m_pipeline, chain) &&
                        (teeSrc = gst_element_request_pad_simple(vtee, "src_%u")) &&
                        (qSink = gst_element_get_static_pad(chQueue, "sink")) &&
                        gst_pad_link(teeSrc, qSink) == GST_PAD_LINK_OK) {
                        if (scaled) {
                            LogDebug(VB_MEDIAOUT, "GStreamer: video published on channel %s, scaled to fit %dx%d\n",
                                     channel.c_str(), 2 * boxW, 2 * boxH);
                        } else {
                            LogDebug(VB_MEDIAOUT, "GStreamer: video published on channel %s\n", channel.c_str());
                        }
                    } else {
                        LogWarn(VB_MEDIAOUT, "GStreamer: could not publish video on channel %s\n", channel.c_str());
                    }
                    if (teeSrc) gst_object_unref(teeSrc);
                    if (qSink) gst_object_unref(qSink);
                } else {
                    LogWarn(VB_MEDIAOUT, "GStreamer: intervideosink unavailable, video groups' overlay/RTP/RTSP outputs get no video\n");
                    for (GstElement* e : { chQueue, chConvert, chCaps, chSink }) {
                        if (e) gst_object_unref(e);
                    }
                }
            }
        } else if (haveHdmiConnector) {
            // ── Direct kmssink (no PipeWire video routing) ──
            // videoQueue → videoconvert → kmssink.  A hardware decoder hands us
            // NV12/DMA that kmssink takes directly, and in that case videoconvert
            // negotiates to passthrough and costs nothing -- so this keeps the
            // "no CPU-side conversion" property that matters on a Pi4.  But when
            // the decode is in SOFTWARE the format is typically I420, which the
            // DRM plane will not accept, and without a converter the whole
            // pipeline dies with "not-negotiated".  That is not hypothetical: a
            // Pi5 has no hardware H.264 decoder at all, so every H.264 video
            // takes the software path and HDMI output failed outright.
            GstElement* kmsConvert = gst_element_factory_make("videoconvert", "vkmsconv");
            // The crop and scaling configured for this display still apply with
            // no PipeWire routing -- a single-output split (one half shown, the
            // other discarded) is legitimate, and neither setting should
            // silently do nothing just because nothing else is consuming the
            // stream.
            std::vector<GstElement*> kmsChain = { videoQueue, kmsConvert };
            // The persistent display applies them itself, ahead of its sink.
            if (!m_display) {
                for (GstElement* e : BuildHdmiScaleChain(
                         VideoOutputManager::Instance().GetHdmiCropForConnector(m_streamSlot, m_hdmiConnectorId),
                         VideoOutputManager::Instance().GetHdmiScalingForConnector(m_streamSlot, m_hdmiConnectorId),
                         m_hdmiDisplayWidth, m_hdmiDisplayHeight, "vkms"))
                    kmsChain.push_back(e);
            }
            kmsChain.push_back(m_kmssink);

            if (!AddAndLinkChain(m_pipeline, kmsChain)) {
                LogErr(VB_MEDIAOUT, "GStreamer HDMI: Failed to link video chain\n");
            }
        }

        m_videoChain = videoQueue;
        m_hasVideoStream = true;  // expect video stream from decodebin

        // Connect decodebin pad-added signal for dynamic linking
        GstElement* decoder = gst_bin_get_by_name(GST_BIN(m_pipeline), "decoder");
        ConnectPadSignals(decoder, true);
        gst_object_unref(decoder);

    } else {
        // Audio-only pipeline (original gst_parse_launch approach)
        LogDebug(VB_MEDIAOUT, "GStreamer: Building audio-only pipeline\n");
        // expose-all-streams=false + audio caps makes decodebin discard any
        // video stream instead of auto-plugging a decoder for it.  Without
        // this, playing an mp4 audio-only still spins up the bcm2835 hardware
        // H.264 decoder for a video branch nothing consumes; tearing that down
        // leaves vb2 buffers active and sprays kernel WARN stack dumps
        // (videobuf2-core "driver bug: stop_streaming...") on every stop.
        // Multichannel + quirky gst-pipewire plugin: pin the layout and
        // pre-permute the samples into the (wrong) PulseAudio channel order
        // the plugin will declare, so the labels PipeWire routes by actually
        // match the content.  Self-disabling: once a fixed plugin is
        // installed the probe returns false and no permute is inserted.
        std::string chOrderCaps, chOrderPermute;
        if (usePipeWire && (mediaChannels == 5 || mediaChannels == 6 || mediaChannels == 8)
            && IsGstPipeWireChannelOrderQuirky()) {
            BuildChannelOrderFix(mediaChannels, chOrderCaps, chOrderPermute);
            LogWarn(VB_MEDIAOUT, "GStreamer: applying %dch channel-order workaround for quirky gst-pipewire plugin\n",
                    mediaChannels);
        }
        std::string rateCaps = decodeRate ? ",rate=" + std::to_string(decodeRate) : "";
        // On PipeWire, play through the slot's persistent output stream rather
        // than a pipewiresink of our own: a new PipeWire stream per track is
        // most of a second of silence on slow boards (see
        // PipeWireOutputStream.h).  The appsink syncs, so this pipeline still
        // paces the audio.
        //
        // That stream's format is fixed for its lifetime (pipewiresink never
        // renegotiates a connected stream -- new caps are taken as a relabel,
        // so 16-bit samples would play as floats: full-scale noise), so this
        // pipeline converts to it.  Files with more than two channels keep a
        // pipewiresink of their own, where the channel-order workaround above
        // applies.
        PipeWireOutputStream* pwStream = (usePipeWire && mediaChannels <= 2)
                                             ? PipeWireOutputStream::ForSlot(m_streamSlot)
                                             : nullptr;
        if (pwStream) {
            rateCaps = PipeWireOutputStream::CapsFields();
        }
        std::string audioSinkStr = pwStream ? std::string("appsink name=pwfeed sync=true enable-last-sample=false") : sinkStr;
        std::string pipelineStr =
            "filesrc name=fsrc ! decodebin name=decoder expose-all-streams=false caps=\"audio/x-raw\" ! audioconvert ! audioresample ! "
            "audio/x-raw" + rateCaps + chOrderCaps + " ! " + chOrderPermute +
            "tee name=t "
            "t. ! queue ! volume name=vol ! " + audioSinkStr + " "
            "t. ! queue name=q2 max-size-buffers=3 leaky=downstream ! "
            "audioconvert ! audio/x-raw,format=F32LE,channels=1 ! "
            "appsink name=sampletap emit-signals=true sync=false max-buffers=3 drop=true";

        LogDebug(VB_MEDIAOUT, "GStreamer pipeline: %s\n", pipelineStr.c_str());

        LogDebug(VB_MEDIAOUT, "GStreamer: Calling gst_parse_launch()...\n");
        m_pipeline = gst_parse_launch(pipelineStr.c_str(), &error);
        LogDebug(VB_MEDIAOUT, "GStreamer: gst_parse_launch() returned (pipeline=%p, error=%p)\n", m_pipeline, error);
        if (error) {
            LogErr(VB_MEDIAOUT, "GStreamer pipeline error: %s\n", error->message);
            g_error_free(error);
            return 0;
        }
        SetFileSourceLocation(m_pipeline, fullPath);

        // This pipeline's only sink is audio, so a file with nothing decodable
        // to feed it cannot play at all -- and the caps filter above turns that
        // into an autoplug failure decodebin reports as a missing plug-in, which
        // sends people off installing packages that were never the problem.
        // Watch the pads so the real reason can be given instead; the linking
        // itself stays with gst_parse_launch's own delayed-link handler.
        m_audioOnlyPipeline = true;
        if (GstElement* fbDecoder = gst_bin_get_by_name(GST_BIN(m_pipeline), "decoder")) {
            ConnectPadSignals(fbDecoder, false);
            if (pwStream) {
                g_signal_connect(fbDecoder, "autoplug-query", G_CALLBACK(PreferFloatDecode), nullptr);
            }
            gst_object_unref(fbDecoder);
        }

        // Get the volume element for later control
        m_volume = gst_bin_get_by_name(GST_BIN(m_pipeline), "vol");

        // Get the appsink
        m_appsink = gst_bin_get_by_name(GST_BIN(m_pipeline), "sampletap");

        if (pwStream) {
            m_pwFeed = gst_bin_get_by_name(GST_BIN(m_pipeline), "pwfeed");
            if (m_pwFeed) {
                m_pwStream = pwStream;
            }
        }

        // Set stream-properties on pipewiresink (must be done post-launch;
        // gst_parse_launch can't deserialize GstStructure with spaced values).
        // Always set when using PipeWire backend, to name the stream.
        if (usePipeWire || !pipelineSinkName.empty()) {
            GstElement* pwsink = gst_bin_get_by_name(GST_BIN(m_pipeline), "pwsink");
            if (pwsink) {
                if (!pipelineSinkName.empty()) {
                    g_object_set(pwsink, "target-object", pipelineSinkName.c_str(), NULL);
                }
                GstStructure* props = gst_structure_new("props",
                    "node.name", G_TYPE_STRING, streamNodeName.c_str(),
                    "node.description", G_TYPE_STRING, streamNodeDesc.c_str(),
                    "fpp.stream.id", G_TYPE_STRING, pwSinkStreamId.c_str(),
                    NULL);
                g_object_set(pwsink, "stream-properties", props, NULL);
                m_pwSinkStreamId = pwSinkStreamId;
                gst_structure_free(props);
                gst_object_unref(pwsink);
            }
        }

        // Attach AES67 zero-hop RTP branches to the audio tee
#ifdef HAS_AES67_GSTREAMER
        {
            GstElement* tee = gst_bin_get_by_name(GST_BIN(m_pipeline), "t");
            if (tee) {
                AttachAES67Branches(tee);
                gst_object_unref(tee);
            }
        }
#endif
    }

    if (!m_pipeline) {
        LogErr(VB_MEDIAOUT, "Failed to create GStreamer pipeline\n");
        // Per track: the next one tries again.
        WarningHolder::AddWarningTimeout(60, 31, "Failed to create GStreamer media pipeline");
        return 0;
    }

    // Connect audio appsink callback
    m_shutdownFlag.store(false);
    if (m_appsink) {
        m_appsinkSignalId = g_signal_connect(m_appsink, "new-sample", G_CALLBACK(OnNewSample), this);
        // Only WLED's audio-reactive effects read the tap, and most shows run
        // none, yet the branch costs a thread, a downmix and a copy of every
        // buffer -- a few percent of a single-core board.  Drop its buffers at
        // the branch's queue unless something has read recently.  The sink
        // then may never see a buffer, so it must not hold up preroll.
        g_object_set(m_appsink, "async", FALSE, NULL);
        if (GstElement* tapQueue = gst_bin_get_by_name(GST_BIN(m_pipeline), "q2")) {
            if (GstPad* tapIn = gst_element_get_static_pad(tapQueue, "sink")) {
                gst_pad_add_probe(tapIn, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST),
                                  GateSampleTap, nullptr, nullptr);
                gst_object_unref(tapIn);
            }
            gst_object_unref(tapQueue);
        }
        LogDebug(VB_MEDIAOUT, "GStreamer audio sample tap connected\n");
    } else {
        m_appsinkSignalId = 0;
        LogWarn(VB_MEDIAOUT, "GStreamer: could not find sampletap appsink element\n");
    }

    // Connect video appsink callback
    if (m_videoAppsink) {
        m_videoAppsinkSignalId = g_signal_connect(m_videoAppsink, "new-sample",
                                                   G_CALLBACK(OnNewVideoSample), this);
        m_hasVideoStream = true;
        LogDebug(VB_MEDIAOUT, "GStreamer video appsink connected\n");
    } else {
        m_videoAppsinkSignalId = 0;
    }

    m_slotVolume = 100; // SetActiveOutput() sets the slot's
    double targetVolume = UpdateLevel();

    // Start muted — the background thread will ramp up to m_level
    // after the pipeline reaches PLAYING.  This eliminates audible clicks
    // caused by USB/ALSA/PipeWire sink initialisation transients.
    //
    // Not when feeding the persistent output stream: it is already running,
    // so there is no sink start-up to hide -- and the ramp is timed by the
    // wall clock, not the audio, so it mutes whatever the pipeline prerolled.
    // A cold start prerolls while it waits for the stream, and that first
    // decoded buffer (~90 ms of the song) went out silent.
    if (m_volume) {
        g_object_set(m_volume, "volume", m_pwStream ? targetVolume : 0.0, NULL);
    }

    // Get the bus for message handling
    LogDebug(VB_MEDIAOUT, "GStreamer: Getting bus and setting sync handler...\n");
    m_bus = gst_element_get_bus(m_pipeline);

    // Install sync handler for autonomous bus message processing
    // This allows GStreamer playback to work without external Process() calls.
    // It runs on streaming threads, so it gets the lifetime guard rather than
    // `this`; the bus drops that reference once no call is in flight.
    gst_bus_set_sync_handler(m_bus, BusSyncHandler,
                             new std::shared_ptr<CallbackGuard>(m_cbGuard.load()),
                             ReleaseBusCallbackGuard);

    // Force the pipeline to use GstSystemClock instead of auto-selecting
    // the PipeWire clock.  The PipeWire clock (provided by the audio
    // pipewiresink) is frozen at 0 on cold start — it does not begin
    // ticking until PipeWire's graph processes the first audio quantum,
    // which can be delayed hundreds of milliseconds.  During that window
    // kmssink's sync=TRUE blocks forever in gst_clock_id_wait() because
    // every frame PTS is "in the future" relative to clock time 0.
    // Diagnostics confirmed: rendered=3 (preroll only) across 160 s of
    // playback, clock_time=0 at first Process(), dkms_43 state=PAUSED.
    //
    // With GstSystemClock the system monotonic clock drives sync:
    //  - Video kmssink paces frames correctly from the first frame.
    //  - Audio pipewiresink (sync=TRUE) delivers buffers at wall-clock
    //    rate; PipeWire's internal quantum scheduling handles actual HW
    //    playout timing, so audio stays correct.
    //  - Any drift between the system clock and PipeWire's graph clock
    //    is negligible over typical media durations (sub-ms per minute).
    //
    // Audio-only pipelines are excluded, because there the trade is all cost
    // and no benefit: with no kmssink there is nothing to wedge, and a running
    // wall clock costs the head of every file.  base_time is latched when the
    // pipeline reaches PLAYING, but pipewiresink prerolls before its PipeWire
    // stream is actually streaming, so everything the sink renders during that
    // gap is already late and never reaches the graph.  Measured on a BBB with
    // an I2S cape, playing a 10 s chirp and capturing the sink monitor: 240 ms
    // to 760 ms of the start missing, run to run.  Leaving pipewiresink's own
    // clock in place -- it does not advance until the stream runs, so no buffer
    // is ever late -- brings that down to one quantum (~20 ms).
    //
    // A pipeline feeding the persistent output stream has no pipewiresink of
    // its own.  It runs on the stream's card clock: a monotonic clock like the
    // system's, but held to the rate the card actually plays at, so the feed
    // delivers exactly what the card takes (the "sub-ms per minute" above is
    // not true of real cards -- see PipeWireOutputStream::DisciplineClock()).
    // Video in the same pipeline then keeps time with its own sound.  (It is
    // the stream's feed clock: the card clock, unless a MultiSync remote
    // steers this track's speed -- see AdjustFeedSpeed().)
    if (m_pwStream) {
        GstClock* cardClock = m_pwStream->FeedClock();
        gst_pipeline_use_clock(GST_PIPELINE(m_pipeline), cardClock);
        gst_object_unref(cardClock);
        LogDebug(VB_MEDIAOUT, "GStreamer: pipeline clock is the output stream's card clock\n");
    } else if (wantVideo || wantHDMI) {
        // A monotonic system clock of its own, not the process-wide one:
        // ApplyRate() recalibrates the pipeline's clock.
        GstClock* sysClock = GST_CLOCK(gst_object_ref_sink(
            g_object_new(GST_TYPE_SYSTEM_CLOCK, "clock-type", GST_CLOCK_TYPE_MONOTONIC, NULL)));
        gst_pipeline_use_clock(GST_PIPELINE(m_pipeline), sysClock);
        gst_object_unref(sysClock);
        LogDebug(VB_MEDIAOUT, "GStreamer: forced pipeline clock to GstSystemClock\n");
    }

    // Flush AES67 send pipelines just before PLAYING so the drop probe
    // catches any PipeWire graph transition artifacts (combine-stream
    // gaining a new source).  The Close()-time flush is consumed by
    // silence buffers during idle, so this Start()-time flush is the
    // one that actually protects the AES67 receivers.
#ifdef HAS_AES67_GSTREAMER
    // Not while preparing (the playing track's sends), nor for a track that
    // carries on the stream's timeline: its sound runs on behind the last
    // one's with no transition to hide (StartPrepared() and the start thread
    // see to those).
    if (!m_preparing && !m_flushesDeferred && AES67Manager::INSTANCE.IsActive()) {
        AES67Manager::INSTANCE.FlushSendPipelines();
    }
#endif

    if (m_preparing) {
        // Decode up to the first frame now; StartPrepared() does the rest.
        // The thread holds its own ref, as Go()'s does, and puts a cancelled
        // pipeline back to NULL itself (see the RefGuard there).
        m_preparedSinkName = pipelineSinkName;
        m_prepared = true;  // before the bus can carry an error
        m_startThreadCancel = std::make_shared<std::atomic<bool>>(false);
        std::shared_ptr<std::atomic<bool>> cancel = m_startThreadCancel;
        GstElement* pipeline = GST_ELEMENT(gst_object_ref(m_pipeline));
        std::string name = m_mediaFilename;
        uint64_t t0 = GetMonotonicTimeMS();
        // On a remote, how far this track is to start in or held (see
        // m_startAdjustMs).  Only a remote ever learns one (AdjustFeedSpeed()),
        // and only for tracks that start prepared: the same path each time,
        // so the same start-up delay, and a sound through the slot's stream
        // to measure it by.
        m_startAdjustMs = 0;
        m_startSeekAdjMs = 0;
        m_startErrPending = false;
        m_preparedSeek.reset();
        if (m_pwFeed && m_streamSlot >= 1 && m_streamSlot <= StreamSlotManager::MAX_SLOTS) {
            m_startAdjustMs = s_remoteStartAdjustMs[m_streamSlot].load();
            m_startErrPending = true;
            if (m_startAdjustMs > 0) {
                m_preparedSeek = std::make_shared<PreparedSeek>();
            }
        }
        std::shared_ptr<PreparedSeek> preparedSeek = m_preparedSeek;
        int prepSeekMs = m_startAdjustMs;
        // Here, before Prepare() returns, not on the thread below: a claim
        // can come at once (an insert in an entry's last moments, a remote's
        // Open right behind its Prepare), and Go()'s thread could then reach
        // PLAYING first, for this to put the pipeline back to PAUSED, frozen.
        // (Prepare() runs on its own thread, and PAUSED returns at once;
        // only waiting for the preroll takes time.)
        gst_element_set_state(m_pipeline, GST_STATE_PAUSED);
        std::thread([pipeline, cancel, name, t0, preparedSeek, prepSeekMs]() {
            SetThreadName("FPP-GstPrepare");
            GstState state = GST_STATE_NULL;
            gst_element_get_state(pipeline, &state, nullptr, (GstClockTime)PREROLL_TIMEOUT_MS * GST_MSECOND);
            LogDebug(VB_MEDIAOUT, "GStreamer: prepared %s in %d ms (%s)\n", name.c_str(),
                     (int)(GetMonotonicTimeMS() - t0), gst_element_state_get_name(state));
            if (preparedSeek && state == GST_STATE_PAUSED && !cancel->load()) {
                // Held only while the seek is sent (its preroll runs on after,
                // and Go() waits for a preroll anyway): a claim meanwhile
                // either finds it made or makes it itself, never both.
                bool sought = false;
                {
                    std::lock_guard<std::mutex> seekLock(preparedSeek->lock);
                    if (preparedSeek->state == PreparedSeek::Pending &&
                        gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                                (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                                                (gint64)prepSeekMs * GST_MSECOND)) {
                        preparedSeek->state = PreparedSeek::Done;
                        sought = true;
                    }
                }
                if (sought) {
                    gst_element_get_state(pipeline, nullptr, nullptr, (GstClockTime)PREROLL_TIMEOUT_MS * GST_MSECOND);
                    LogDebug(VB_MEDIAOUT, "GStreamer: %s will start %d ms in, as the last track's sound was behind the master\n",
                             name.c_str(), prepSeekMs);
                }
            }
            if (cancel->load() && !SetPipelineToNullSupervised(pipeline, PIPELINE_TEARDOWN_TIMEOUT_MS)) {
                LogWarn(VB_MEDIAOUT, "GStreamer: cancelled prepare could not return its pipeline to NULL, abandoning it\n");
            }
            gst_object_unref(pipeline);
        }).detach();
        return 1;
    }
    return Go(msTime, pipelineSinkName);
}

// What Prepare() set aside, now that the prepared output is to play.
int GStreamerOutput::StartPrepared() {
    LogDebug(VB_MEDIAOUT, "GStreamer: starting %s, prepared\n", m_mediaFilename.c_str());
    StreamSlotManager::Instance().DetachOutput(m_streamSlot, this);
    m_stopRequested = false;
    StreamSlotManager::Instance().ClaimSlot(m_streamSlot, this);
    m_claimedSlot = true;
    m_soundEndMs = 0;
    m_flushesDeferred = PipeWireOutputStream::SlotMayCarryOn(m_streamSlot);
    if (!m_flushesDeferred) {
        StartFlushes();
    }
    if (m_preparedTotalSecs >= 0) {
        std::lock_guard<std::mutex> lock(MediaOutputStatus::FieldsLock());
        m_mediaOutputStatus->minutesTotal = m_preparedTotalSecs / 60;
        m_mediaOutputStatus->secondsTotal = m_preparedTotalSecs % 60;
    }
#ifdef HAS_VIDEO_DISPLAY
    if (m_releaseDisplayPending.exchange(false)) {
        ReleaseDisplay();  // it turned out to have no picture
    }
    if (m_display) {
        m_display->ActivateFeed(m_displayFeedToken);
    }
#endif
    // The start adjustment Prepare() took (m_startAdjustMs): a seek the
    // prepare thread hasn't made yet is Go()'s to make.
    m_startSeekAdjMs = 0;
    if (m_preparedSeek) {
        std::lock_guard<std::mutex> seekLock(m_preparedSeek->lock);
        if (m_preparedSeek->state != PreparedSeek::Done) {
            m_preparedSeek->state = PreparedSeek::Taken;
            m_startSeekAdjMs = m_startAdjustMs;
        }
    }
    if (m_startAdjustMs < 0) {
        LogDebug(VB_MEDIAOUT, "GStreamer: %s starts %d ms late, as the last track's sound was ahead of the master\n",
                 m_mediaFilename.c_str(), -m_startAdjustMs);
    }
    return Go(0, m_preparedSinkName);
}

bool GStreamerOutput::Prepare() {
#ifdef HAS_VIDEO_DISPLAY
    std::lock_guard<std::recursive_mutex> opLock(m_opMutex);
    if (m_pipeline) {
        return m_prepared;
    }
    m_preparing = true;
    int ok = Start(0);
    m_preparing = false;
    if (!ok) {
        Close();
        return false;
    }
    return true;
#else
    return false;
#endif
}

int GStreamerOutput::Go(int msTime, const std::string& pipelineSinkName) {
    // A prepared pipeline has prerolled, so it knows already when the file
    // has no sound (no-more-pads found none): nothing to feed the stream,
    // and no reason to wait for it to open and drain before playing.
    if (m_pwStream && m_pwFeedOrphaned.exchange(false)) {
        LogDebug(VB_MEDIAOUT, "GStreamer: %s has no sound; not using the output stream\n", m_mediaFilename.c_str());
        ReleasePipeWireStream();  // not acquired yet: only drops our refs
    }
    if (m_pwStream) {
        m_pwStream->Acquire(pipelineSinkName);
        m_pwStream->AttachFeed(m_pwFeed);
        m_pwStreamAcquired = true;
    }
    m_feedsStream = m_pwStream != nullptr;

    // Move the potentially-blocking state transition to a background thread.
    // pipewiresink's READY→PAUSED blocks in pw_thread_loop_wait if its
    // target PipeWire node doesn't exist yet, which would hang the calling
    // HTTP handler thread and make the entire fppd API unresponsive.
    m_playing = true;
    // Anchor the preroll watchdog (Process()): if the pipeline never reaches a
    // playing position, this is the reference point for declaring it wedged.
    m_playStartMs = GetMonotonicTimeMS();

    {
        // A remote's learnt start adjustment (m_startAdjustMs): started that
        // far in (if the prepare thread hasn't sought there already), or held
        // that long before it plays.
        int seekMs = msTime + m_startSeekAdjMs;
        int holdMs = std::max(-m_startAdjustMs, 0);
        bool videoPW = m_videoPipeWireRouting;
        int streamSlot = m_streamSlot;

        // The thread must NOT capture `this`: it may still be running (blocked in
        // gst_element_set_state / pipewiresink) when this GStreamerOutput is torn
        // down and freed, and any `this->member` access would be a use-after-free.
        // Capture owning refs on the GStreamer objects we touch (pipeline already
        // ref'd above; volume ref'd here) plus a shared cancellation token; Stop()
        // sets the token so a fast stop aborts the ramp/attach early.
        // A prepared output keeps its prepare thread's token, so that a Stop()
        // cancels both threads.
        if (!m_startThreadCancel || m_startThreadCancel->load()) {
            m_startThreadCancel = std::make_shared<std::atomic<bool>>(false);
        }
        std::shared_ptr<std::atomic<bool>> cancel = m_startThreadCancel;
        m_startSeekPending = std::make_shared<std::atomic<bool>>(seekMs > 0);
        std::shared_ptr<std::atomic<bool>> seekPending = m_startSeekPending;
        GstElement* pipeline = m_pipeline;
        gst_object_ref(pipeline);
        GstElement* volume = m_volume ? GST_ELEMENT(gst_object_ref(m_volume)) : nullptr;
        std::shared_ptr<std::atomic<double>> level = m_level;
        // A per-slot singleton that is never freed, so safe to capture.
        PipeWireOutputStream* pwStream = m_pwStream;
        // Only a pipeline whose clocked sinks are the stream's feed and the
        // persistent display may carry on the stream's timeline: the start
        // thread shifts exactly those (see m_timelineShiftNs).
        m_timelineShiftNs = std::make_shared<std::atomic<int64_t>>(0);
        std::shared_ptr<std::atomic<int64_t>> timelineShift = m_timelineShiftNs;
        m_timelineHandover = std::make_shared<TimelineHandover>();
        std::shared_ptr<TimelineHandover> handover = m_timelineHandover;
        bool mayContinue = m_pwFeed && !m_videoPipeWireRouting && !m_videoAppsink && m_directConnectorIds.empty();
        GstElement* displayFeed = nullptr;
        {
            // OnNoMorePads() can remove the kmssink on a streaming thread.
            std::shared_ptr<CallbackGuard> guard = m_cbGuard.load();
            std::unique_lock<std::recursive_mutex> guardLock;
            if (guard) {
                guardLock = std::unique_lock<std::recursive_mutex>(guard->mtx);
            }
            if (m_kmssink) {
#ifdef HAS_VIDEO_DISPLAY
                if (m_display) {
                    displayFeed = GST_ELEMENT(gst_object_ref(m_kmssink));
                    // Behind its sound from the first frame, by what the last
                    // track's was (the start thread adds a carry-on's shift).
                    int64_t base = (m_streamSlot >= 1 && m_streamSlot <= StreamSlotManager::MAX_SLOTS)
                                       ? s_pictureDelayBaseNs[m_streamSlot].load() : 0;
                    if (base > 0 && m_pwFeed) {
                        g_object_set(m_kmssink, "ts-offset", (gint64)base, NULL);
                        m_pictureDelayNs = base;
                    }
                } else
#endif
                {
                    mayContinue = false;
                }
            }
        }
        GstElement* pwFeed = mayContinue ? GST_ELEMENT(gst_object_ref(m_pwFeed)) : nullptr;
        bool flushesDeferred = m_flushesDeferred;
        m_flushesDeferred = false;
        // See VideoOutputManager::ProducerGeneration(): consumers are started
        // from this thread, possibly after this output has been stopped.
        const uint64_t producerGeneration = VideoOutputManager::Instance().ProducerGeneration();
        std::thread([pipeline, volume, cancel, seekPending, seekMs, holdMs, videoPW, level,
                     streamSlot, pwStream, timelineShift, handover, pwFeed, displayFeed,
                     producerGeneration, flushesDeferred]() {
            // Releases our owning refs on exit no matter which path we return on.
            //
            // A pipeline must never lose its last ref above NULL: disposing it
            // with streaming threads still running frees decodebin's elements
            // under them.  Stop() takes the pipeline to NULL and drops its own
            // refs, but nothing stops this thread from raising the state again
            // afterwards -- it checks `cancel` and then calls set_state(), and
            // Stop() can land in between.  When that happens this ref is the
            // last one, so a cancelled start puts the pipeline back to NULL
            // itself before letting go.
            struct RefGuard {
                GstElement* pipeline;
                GstElement* volume;
                GstElement* pwFeed;
                GstElement* displayFeed;
                std::shared_ptr<std::atomic<bool>> cancel;
                ~RefGuard() {
                    if (cancel->load() &&
                        !SetPipelineToNullSupervised(pipeline, PIPELINE_TEARDOWN_TIMEOUT_MS)) {
                        LogWarn(VB_MEDIAOUT, "GStreamer: cancelled start could not return its pipeline to NULL, abandoning it\n");
                    }
                    if (volume) gst_object_unref(volume);
                    if (pwFeed) gst_object_unref(pwFeed);
                    if (displayFeed) gst_object_unref(displayFeed);
                    gst_object_unref(pipeline);
                }
            } refGuard{pipeline, volume, pwFeed, displayFeed, cancel};

            // Starting part-way in (a playlist entry resuming after Insert
            // Playlist Immediate) needs the seek to land before playback
            // starts.  A seek sent while the PLAYING transition is still
            // ASYNC is dropped: it travels upstream from the sinks, and the
            // audio chain is not linked to decodebin until its pad-added
            // fires, so gst_element_seek_simple() returns FALSE.  The media
            // then played from 0 while the sequence resumed at the paused
            // frame, and the channel output servo, seeing the lights minutes
            // ahead of the audio, slowed output to a standstill until the
            // audio caught up.  Preroll in PAUSED (decodebin is linked by
            // then), seek, and only then go to PLAYING.
            if (seekMs > 0) {
                LogDebug(VB_MEDIAOUT, "GStreamer: Prerolling to start at %dms...\n", seekMs);
                GstStateChangeReturn pret = gst_element_set_state(pipeline, GST_STATE_PAUSED);
                if (pret != GST_STATE_CHANGE_FAILURE) {
                    gst_element_get_state(pipeline, nullptr, nullptr,
                                          (GstClockTime)PREROLL_TIMEOUT_MS * GST_MSECOND);
                }
                if (cancel->load()) {
                    seekPending->store(false);
                    return;
                }
                if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                             (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                                             (gint64)seekMs * GST_MSECOND)) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: seek to %dms failed, media will play from the start\n", seekMs);
                }
                seekPending->store(false);
            }

            bool continued = false;
            if (pwStream) {
                // Preroll (decoder start-up) while the output stream comes up.
                // Nothing may go to PLAYING before the stream reaches the
                // card: PipeWire runs a freshly linked chain on a placeholder
                // driver while the ALSA node is still opening, and anything
                // played then is lost.
                gst_element_set_state(pipeline, GST_STATE_PAUSED);
                uint64_t waitStart = GetMonotonicTimeMS();
                if (!pwStream->WaitReady(PW_STREAM_READY_TIMEOUT_MS)) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: PipeWire output stream %d not ready after %d ms, starting anyway\n",
                            streamSlot, PW_STREAM_READY_TIMEOUT_MS);
                } else if (GetMonotonicTimeMS() - waitStart > 5) {
                    LogDebug(VB_MEDIAOUT, "GStreamer: waited %d ms for PipeWire output stream %d\n",
                             (int)(GetMonotonicTimeMS() - waitStart), streamSlot);
                }
                // A track starting right behind another carries on the
                // stream's timeline where it can: its clock's base time is
                // where the queue ends, so its first sample plays right after
                // the last one queued, and its position maps onto the sound
                // exactly as the last track's did.  It must have prerolled
                // first, to hand over its first buffer on time.
                //
                // Otherwise it queues behind what that one left in the stream;
                // start the clock only once that has played, or the position
                // leads the sound by that much.
                GstState prerolled = GST_STATE_NULL;
                if (pwFeed &&
                    gst_element_get_state(pipeline, &prerolled, nullptr,
                                          (GstClockTime)PW_STREAM_PREROLL_WAIT_MS * GST_MSECOND) == GST_STATE_CHANGE_SUCCESS &&
                    prerolled == GST_STATE_PAUSED && !cancel->load()) {
                    GstClockTime base = GST_CLOCK_TIME_NONE;
                    int64_t early = 0;
                    std::unique_lock<std::mutex> handoverLock(handover->lock);
                    if (!handover->ended && pwStream->ContinueTimeline(&base, &early)) {
                        // The first sample is due at `base`, and is handed
                        // over `early` before it: a base that much earlier,
                        // and the feed's ts-offset that much less negative
                        // (see m_timelineShiftNs).  The picture is held back
                        // by the same to match.
                        int64_t lead = PipeWireOutputStream::FeedLeadNs();
                        gst_element_set_start_time(pipeline, GST_CLOCK_TIME_NONE);
                        gst_element_set_base_time(pipeline, base - early + (GstClockTime)holdMs * GST_MSECOND);
                        g_object_set(pwFeed, "ts-offset", (gint64)(early - lead), NULL);
                        if (displayFeed) {
                            gint64 held = 0;
                            g_object_get(displayFeed, "ts-offset", &held, NULL);
                            g_object_set(displayFeed, "ts-offset", (gint64)(held + early), NULL);
                        }
                        timelineShift->store(early);
                        continued = true;
                    }
                }
                if (!continued) {
                    if (flushesDeferred) {
                        // Expected to carry on, and didn't: between drained
                        // tracks after all.
                        StartFlushes();
                    }
                    pwStream->WaitDrained(PW_STREAM_DRAIN_MAX_MS);
                }
                if (cancel->load()) {
                    return;
                }
            }
            if (holdMs > 0 && !continued) {
                uint64_t until = GetMonotonicTimeMS() + holdMs;
                while (!cancel->load() && GetMonotonicTimeMS() < until) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                if (cancel->load()) {
                    return;
                }
            }

            LogDebug(VB_MEDIAOUT, "GStreamer: Setting pipeline to PLAYING...\n");
            GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
            LogDebug(VB_MEDIAOUT, "GStreamer: set_state returned %d\n", ret);
            if (continued) {
                // Once it is PLAYING, the pipeline keeps its own time again:
                // a pause or a flushing seek works out a new base time as
                // usual.  With no start time it would keep this one, and its
                // position would jump by however long it was paused.
                if (ret == GST_STATE_CHANGE_ASYNC) {
                    gst_element_get_state(pipeline, nullptr, nullptr, (GstClockTime)PREROLL_TIMEOUT_MS * GST_MSECOND);
                }
                gst_element_set_start_time(pipeline, 0);
            }
            if (ret == GST_STATE_CHANGE_FAILURE) {
                // Don't touch the (possibly freed) object — failure is reported
                // to the rest of FPP via the GStreamer bus ERROR message
                // (ProcessMessages clears m_playing) and the stall watchdog.
                LogErr(VB_MEDIAOUT, "Failed to set GStreamer pipeline to PLAYING\n");
                WarningHolder::AddWarningTimeout(60, 30, "Could not start media playback (pipeline failed to start)");
                return;
            }

            // Fade volume from 0 to its level over ~50ms to eliminate startup
            // clicks from sink initialisation transients.  (Not needed, and
            // harmful, when feeding the persistent stream -- see Start().)
            // The level is read at each step: the slot's volume is only set
            // once this thread is running (SetActiveOutput()), and can change
            // at any time after.
            if (volume && !pwStream && !cancel->load()) {
                constexpr int kRampSteps = 10;
                constexpr int kRampStepUs = 5000; // 5ms per step = 50ms total
                for (int i = 1; i <= kRampSteps && !cancel->load(); i++) {
                    double v = level->load() * ((double)i / kRampSteps);
                    g_object_set(volume, "volume", v, NULL);
                    std::this_thread::sleep_for(std::chrono::microseconds(kRampStepUs));
                }
                // Again if TrySetVolume() stored a new one meanwhile: its
                // write to the element may have come before this one.
                double v = -1.0;
                while (!cancel->load() && v != level->load()) {
                    v = level->load();
                    g_object_set(volume, "volume", v, NULL);
                }
            }

            // Confirm the async transition actually completed.  ASYNC only means
            // "in progress": if a sink never prerolls, the pipeline sits in
            // PAUSED forever, produces silence, and posts NOTHING on the bus, so
            // nothing above notices.  That is exactly what a PipeWire daemon
            // restart under a live fppd leaves behind -- the GStreamer PipeWire
            // plugin caches its daemon connection process-wide, so every later
            // pipewiresink reuses a dead one.  Process()'s preroll watchdog,
            // which the playlist and the slot pump (Play Media) both run, has
            // the same timeout and usually gets there first: it stops the
            // output, which cancels this wait, so it raises the same warning.
            if (!cancel->load()) {
                GstState startedState = GST_STATE_NULL;
                GstStateChangeReturn scr = gst_element_get_state(pipeline, &startedState, nullptr,
                                                                 (GstClockTime)PREROLL_TIMEOUT_MS * GST_MSECOND);
                if (scr != GST_STATE_CHANGE_SUCCESS || startedState != GST_STATE_PLAYING) {
                    if (!cancel->load()) {
                        // FAILURE and "still not there after the timeout" are
                        // different faults and want different advice, but this
                        // reported both as the stale-PipeWire-connection case.
                        // An element that errors out returns FAILURE straight
                        // away, so the message claimed a 15-second timeout it
                        // had not waited for and blamed a PipeWire restart that
                        // had not happened -- for any failure at all, including
                        // a media file the pipeline simply could not play.  The
                        // bus error handler has already logged the real cause in
                        // that case, so say nothing more than the outcome here.
                        if (scr == GST_STATE_CHANGE_FAILURE) {
                            LogErr(VB_MEDIAOUT,
                                   "GStreamer: pipeline failed to start (state=%s) — see the error logged above "
                                   "for the cause.\n",
                                   gst_element_state_get_name(startedState));
                        } else {
                            LogErr(VB_MEDIAOUT,
                                   "GStreamer: pipeline never reached PLAYING within %dms (state=%s) — output will "
                                   "be silent. A PipeWire restart under a running fppd does this; fppd must be "
                                   "restarted to reconnect.\n",
                                   PREROLL_TIMEOUT_MS, gst_element_state_get_name(startedState));
                            WarningHolder::AddWarningTimeout(60, 30, kMediaDidNotStartWarning);
                        }
                    }
                }
            }

            // Deferred: attach pipewiresink to video tee and start consumer
            // pipelines.  Pipewiresink must be added AFTER the pipeline has
            // fully reached PLAYING because gst_element_sync_state_with_parent
            // on a new element during a pending state transition can stall.
            if (videoPW) {
                GstState state;
                gst_element_get_state(pipeline, &state, nullptr, 10 * GST_SECOND);
                if (state < GST_STATE_PLAYING || cancel->load()) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: Pipeline not PLAYING (state=%d), skipping pipewiresink\n", state);
                    return;
                }

                // The consumers read the slot's intervideo channel, which the
                // pipeline has published since before PLAYING; none of them
                // reads the PipeWire node attached below.  Start them now:
                // waiting for that node (2 s for a sink that nothing links,
                // so never prerolls) left the first seconds of every video
                // out of the overlay and RTP members.
                std::string videoNodeName = StreamSlotManager::GetVideoNodeName(streamSlot);
                VideoOutputManager::Instance().StartConsumers(videoNodeName, producerGeneration);

                GstElement* vtee = gst_bin_get_by_name(GST_BIN(pipeline), "vtee");
                if (!vtee) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: vtee not found, cannot attach pipewiresink\n");
                    return;
                }

                GstElement* pwvideosink = gst_element_factory_make("pipewiresink", "pwvideosink");
                if (!pwvideosink) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: pipewiresink not available\n");
                    gst_object_unref(vtee);
                    return;
                }

                std::string videoNodeDesc = StreamSlotManager::GetVideoNodeDescription(streamSlot);
                GstStructure* vprops = gst_structure_new("props",
                    "media.class", G_TYPE_STRING, "Stream/Output/Video",
                    "node.name", G_TYPE_STRING, videoNodeName.c_str(),
                    "node.description", G_TYPE_STRING, videoNodeDesc.c_str(),
                    "node.autoconnect", G_TYPE_BOOLEAN, FALSE,
                    "node.always-process", G_TYPE_BOOLEAN, TRUE,
                    NULL);
                g_object_set(pwvideosink, "stream-properties", vprops, NULL);
                gst_structure_free(vprops);

                g_object_set(pwvideosink, "async", FALSE, "sync", FALSE, NULL);
                // Nothing links this node, so it never negotiates a format and
                // never leaves READY.  A bin waits for EOS from every element
                // flagged as a sink, and it never posts one: playback ran past
                // the end of the file until the "media reached end" watchdog
                // stopped it, 5-10 s later.  It is a tap for the PipeWire
                // graph, not an output, so the pipeline doesn't count it.
                GST_OBJECT_FLAG_UNSET(pwvideosink, GST_ELEMENT_FLAG_SINK);

                GstElement* pwQueue = gst_element_factory_make("queue", "vpwq");
                g_object_set(pwQueue,
                             "leaky", 2,
                             "max-size-buffers", 2,
                             "max-size-bytes", 0,
                             "max-size-time", (guint64)0,
                             NULL);

                gst_bin_add_many(GST_BIN(pipeline), pwQueue, pwvideosink, NULL);
                if (!gst_element_link(pwQueue, pwvideosink)) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: failed to link vpwq → pwvideosink\n");
                }
                GstElement* pwHead = pwQueue;
                if (GstElement* guard = MakeBranchErrorGuard()) {
                    gst_bin_add(GST_BIN(pipeline), guard);
                    if (gst_element_link(guard, pwQueue)) {
                        pwHead = guard;
                    } else {
                        gst_bin_remove(GST_BIN(pipeline), guard);
                    }
                }

                if (pwHead != pwQueue) {
                    gst_element_sync_state_with_parent(pwHead);
                }
                gboolean qSync = gst_element_sync_state_with_parent(pwQueue);
                gboolean pwSync = gst_element_sync_state_with_parent(pwvideosink);
                LogDebug(VB_MEDIAOUT, "GStreamer: deferred state sync — queue=%d pipewiresink=%d\n",
                        qSync, pwSync);

                GstPad* teeSrc = gst_element_request_pad_simple(vtee, "src_%u");
                GstPad* pwQSink = gst_element_get_static_pad(pwHead, "sink");
                GstPadLinkReturn linkRet = gst_pad_link(teeSrc, pwQSink);
                if (linkRet != GST_PAD_LINK_OK) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: vtee→vpwq pad link failed: %d\n", linkRet);
                }
                gst_object_unref(teeSrc);
                gst_object_unref(pwQSink);

                GstState pwState, pwPending;
                gst_element_get_state(pwvideosink, &pwState, &pwPending, 2 * GST_SECOND);
                LogDebug(VB_MEDIAOUT, "GStreamer: pipewiresink state=%d pending=%d after attach\n",
                        pwState, pwPending);

                LogDebug(VB_MEDIAOUT, "GStreamer: pipewiresink attached to vtee (node=%s)\n",
                        videoNodeName.c_str());

                gst_object_unref(vtee);
            }
            // Owning refs on pipeline/volume released by refGuard on scope exit.
        }).detach();
    }

    // m_currentInstance owns the WLED audio-reactive tap.  Slot 1 (primary)
    // always takes priority; secondary slots only claim it if no other
    // instance is active.
    {
        std::lock_guard<std::mutex> lock(s_sampleMutex);
        if (m_streamSlot == 1 || m_currentInstance == nullptr) {
            SetSampleTapOwnerLocked(this);
        }
    }

    // Register with StreamSlotManager
    StreamSlotManager::Instance().SetActiveOutput(m_streamSlot, this);

#ifdef HAS_AES67_GSTREAMER
    // AES67 send pipelines run continuously (always sending to multicast).
    // No resume needed — filter-chain outputs silence when idle.
#endif

    if (m_mediaOutputStatus) {
        m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_PLAYING;
    }

    // Ensure channel output thread is running so ProcessVideoOverlay gets called
    // (same as SDLOutput behavior)
    bool haveModel;
    {
        std::lock_guard<std::mutex> lock(m_videoOverlayModelLock);
        haveModel = m_videoOverlayModel != nullptr;
    }
    if (haveModel) {
        StartChannelOutputThread();
    }

    Starting();
    LogDebug(VB_MEDIAOUT, "GStreamer started playing: %s\n", m_mediaFilename.c_str());
    return 1;
}

int GStreamerOutput::Stop(void) {
    LogDebug(VB_MEDIAOUT, "GStreamerOutput::Stop()\n");
    std::unique_lock<std::recursive_mutex> opLock(m_opMutex);
    // Idempotency guard: Stop() is invoked both directly (e.g. from
    // CloseMediaOutput() when the media is still playing) and again via the
    // destructor's Close().  The teardown below includes a 250ms audio-silence
    // flush and a 150ms DRM-release sleep; running it twice adds ~400ms of
    // dead time to every clip transition, which on a multisync remote pushes
    // playback progressively behind the master.  Run the teardown once only.
    if (m_pipeline && !m_teardownComplete) {
        // Nothing below may race decodebin's no-more-pads handler, which
        // removes and unrefs m_appsink, m_volume and m_videoAppsink on a
        // streaming thread, or a bus handler still running for this pipeline.
        DetachCallbacks();

        // Detach AES67 zero-hop RTP branches BEFORE pipeline goes NULL —
        // this resumes the standalone send pipeline so AES67 keeps working
        // between tracks.
#ifdef HAS_AES67_GSTREAMER
        DetachAES67Branches();
#endif

        // Set shutdown flag to prevent appsink callbacks from doing work
        // during teardown — without this, the streaming thread can deadlock
        // with gst_element_set_state(NULL) due to malloc arena locks.
        m_shutdownFlag.store(true);

        // Nothing from the teardown reaches the screen: the display keeps the
        // last frame shown for the next track to replace.
#ifdef HAS_VIDEO_DISPLAY
        if (m_display) {
            m_display->DetachFeed(m_displayFeedToken);
        }
#endif

        // Tell the detached Start() PLAYING-transition thread (if still running)
        // to abort its volume ramp / deferred pipewiresink attach.  It captures
        // only this token plus owning GStreamer refs, so it is safe even after
        // this object is freed.
        if (m_startThreadCancel) {
            m_startThreadCancel->store(true);
        }

        // Stop feeding the persistent output stream before anything else, so
        // nothing from this track's teardown reaches it.  The stream stays open
        // for the next track.
        bool fedPipeWireStream = m_pwStream != nullptr;
        ReleasePipeWireStream();

        // Disconnect appsink signals BEFORE state change to prevent
        // callbacks firing during pipeline teardown.
        if (m_appsink) {
            if (m_appsinkSignalId > 0) {
                g_signal_handler_disconnect(m_appsink, m_appsinkSignalId);
                m_appsinkSignalId = 0;
            }
            g_object_set(m_appsink, "emit-signals", FALSE, NULL);
        }
        if (m_videoAppsink) {
            if (m_videoAppsinkSignalId > 0) {
                g_signal_handler_disconnect(m_videoAppsink, m_videoAppsinkSignalId);
                m_videoAppsinkSignalId = 0;
            }
            g_object_set(m_videoAppsink, "emit-signals", FALSE, NULL);
            LogVideoOverlayDrops();
        }

        // Remove bus sync handler before state change
        if (m_bus) {
            gst_bus_set_sync_handler(m_bus, nullptr, nullptr, nullptr);
        }

        // Stop video output consumers BEFORE tearing down the producer pipeline
        // to avoid pipewiresrc crash from disappearing PipeWire producer node
        if (m_videoPipeWireRouting) {
            VideoOutputManager::Instance().StopConsumers();
        }

        // NOTE: Do NOT pre-disconnect pipewiresink elements here.
        // Any operation that triggers gst_pipewire_sink_change_state or
        // gst_pipewire_sink_event will call pw_thread_loop_lock, which
        // deadlocks if the PipeWire callback thread is inside
        // on_param_changed.  The 200ms delay before StartConsumers in
        // the deferred-attach thread ensures the buffer pool is active so
        // on_param_changed never blocks, and the pipeline NULL below can
        // proceed normally.

        // For pipelines with no DRM/KMS involvement (audio-only), the rest of
        // the teardown - the 250ms silence flush and the pipeline state
        // change to NULL - has no ordering dependency on anything the next
        // track needs: PipeWire mixes concurrent streams, and the next
        // pipeline uses its own stream node.  Run that slow tail on a
        // detached thread so a track transition (or a looping playlist wrap)
        // doesn't spend ~0.5s of lights-frozen time on it.  Pipelines that
        // touch DRM (kmssink, direct connectors, reserved planes, shared DRM
        // fds) keep the fully synchronous path below: their kernel resources
        // must be released before the next pipeline may claim them.
        bool asyncTeardownEligible = !m_hasVideoStream && !m_kmssink &&
                                     m_directConnectorIds.empty() &&
                                     !m_videoPipeWireRouting &&
                                     m_drmLeases.empty() && m_mediaConnectors.empty();
        if (asyncTeardownEligible) {
            // These are what Close() would run inside its m_pipeline guard;
            // that guard will be skipped because we null the members here.
            // (And on the same terms: see Close().)
            if (m_claimedSlot && !(fedPipeWireStream && PipeWireOutputStream::SlotMayCarryOn(m_streamSlot))) {
                FlushPipeWireDelayBuffers();
#ifdef HAS_AES67_GSTREAMER
                if (AES67Manager::INSTANCE.IsActive()) {
                    AES67Manager::INSTANCE.FlushSendPipelines();
                }
#endif
            }
            Stopping();

            // The detached thread takes over this object's refs; it must not
            // touch `this` (the object is typically destroyed right after).
            std::thread([pipeline = m_pipeline, volume = m_volume, bus = m_bus,
                         appsink = m_appsink, videoAppsink = m_videoAppsink,
                         flushSilence = !fedPipeWireStream]() {
                SetThreadName("FPP-GstTeardown");
                // A track that fed the persistent stream has nothing to flush:
                // its feed is already detached, and the stream plays silence
                // on its own once nothing feeds it.
                if (volume && flushSilence) {
                    // Silence flush: push zeros through the PipeWire chain so
                    // stale buffer contents can't replay as a click when the
                    // next track starts (see comment on the synchronous path).
                    g_object_set(volume, "volume", 0.0, NULL);
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                }
                const bool hwDecoder = PipelineHasHwVideoDecoder(pipeline);
                if (!SetPipelineToNullSupervised(pipeline, PIPELINE_TEARDOWN_TIMEOUT_MS)) {
                    // Reaper keeps its own refs to a wedged pipeline; drop
                    // ours below either way (mirrors Close()'s behavior).
                    RecordWedgeEventAndMaybeRestart("async pipeline teardown wedged, abandoning pipeline", hwDecoder);
                }
                if (appsink)
                    gst_object_unref(appsink);
                if (videoAppsink)
                    gst_object_unref(videoAppsink);
                if (volume)
                    gst_object_unref(volume);
                if (bus)
                    gst_object_unref(bus);
                gst_object_unref(pipeline);
            }).detach();

            m_pipeline = nullptr;
            m_volume = nullptr;
            m_bus = nullptr;
            m_appsink = nullptr;
            m_videoAppsink = nullptr;
            ReleaseDisplay();

            m_playing = false;
            if (m_mediaOutputStatus && OwnsSlotStatus()) {
                m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
            }
            // Last touch of `this`: Stopped() may hand the object to a
            // deferred delete (Play Media's runningCommandMedia), so nothing
            // may be written after it -- the lock included.
            m_teardownComplete = true;
            opLock.unlock();
            Stopped();
            return 1;
        }

        // Flush silence through the PipeWire graph before tearing down.
        // When the pipeline stops, PipeWire combine-stream and filter-chain
        // nodes go IDLE with whatever audio was last in their buffers.  If a
        // new track starts before WirePlumber suspends those nodes (~5s),
        // the stale buffer contents replay as an audible click.
        // Setting GStreamer volume to 0 while the pipeline is still PLAYING
        // pushes silence through the entire chain (filter-chain delay buffers,
        // combine-stream mixers, ALSA ring buffers), overwriting stale data.
        // 250ms covers the longest configured delay (206ms) plus a few
        // PipeWire quanta for propagation.
        //
        // Not for a track that fed the persistent output stream, as on the
        // asynchronous path above: its feed is detached already, so the
        // zeros would go nowhere, and the stream plays silence on its own.
        // Every video with sound takes this path, and the wait was 250 ms
        // of a frozen picture at each track change.
        if (m_volume && !fedPipeWireStream) {
            g_object_set(m_volume, "volume", 0.0, NULL);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        Stopping();
        LogDebug(VB_MEDIAOUT, "GStreamerOutput::Stop() - setting pipeline to NULL\n");
        // Supervised: a wedged V4L2 decoder (issue #2695) makes this state
        // change block forever — on the 2026-07-03 soak it hung the playlist
        // thread for 2h25m and ended in SIGBUS.  On timeout the pipeline is
        // abandoned (reaper thread keeps the ref) so playback can continue.
        const bool hwDecoder = PipelineHasHwVideoDecoder(m_pipeline);
        // If an abandoned pipeline does stop after all, its decoder has let
        // go of the display's frames: give back the use of the display that
        // ReleaseDisplay() keeps for it, and the display can close.
        std::function<void()> ifLate;
#ifdef HAS_VIDEO_DISPLAY
        if (m_display) {
            ifLate = [display = m_display]() {
                LogInfo(VB_MEDIAOUT, "GStreamer: giving back the display an abandoned pipeline held\n");
                display->Release();
            };
        }
#endif
        if (SetPipelineToNullSupervised(m_pipeline, PIPELINE_TEARDOWN_TIMEOUT_MS, std::move(ifLate))) {
            LogDebug(VB_MEDIAOUT, "GStreamerOutput::Stop() - pipeline NULL complete\n");
        } else {
            m_teardownAbandoned = true;
            RecordWedgeEventAndMaybeRestart("pipeline teardown wedged, abandoning pipeline", hwDecoder);
        }

        // On Raspberry Pi's vc4/v3d DRM driver, the kernel needs time to
        // fully release CRTC/plane resources after kmssink's DRM fd is
        // closed.  Without this delay, a subsequent Start() may fail with
        // "general resource error" from kmssink because the connector is
        // still held by the kernel.  150ms covers the observed ~100-120ms
        // release window on Pi 5 hardware.
        // Only needed when kmssink is in the primary pipeline (not when
        // PipeWire routing sends HDMI through a consumer pipeline), and
        // pointless after an abandoned teardown (nothing was released).
        if (!m_teardownAbandoned && !m_macVideoWindow && ((m_kmssink && !m_display) || !m_directConnectorIds.empty())) {
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            LogDebug(VB_MEDIAOUT, "GStreamerOutput::Stop() - DRM release delay complete\n");
        }
        ReleaseDisplay();

        m_playing = false;
        if (m_mediaOutputStatus && OwnsSlotStatus()) {
            m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
        }
        // Last touch of `this` - see the async path above.
        m_teardownComplete = true;
        opLock.unlock();
        Stopped();
    }
    return 1;
}

void GStreamerOutput::DetachCallbacks() {
    // Start() hands an owning pipeline ref to a detached thread that calls
    // set_state(PLAYING), so decodebin can still be exposing pads after the
    // teardown nulls m_audioChain/m_videoChain and drops our pipeline ref --
    // and after ~GStreamerOutput frees the object outright.  Clearing `self`
    // under the guard lock both blocks until any in-flight callback finishes
    // and makes every later one a no-op.  The bus sync handler doesn't hold
    // the lock while it runs, so wait for it separately.  Never call this from
    // a streaming thread: it waits for the handlers running on them.
    if (auto guard = m_cbGuard.load()) {
        {
            std::unique_lock<std::recursive_mutex> lock(guard->mtx);
            guard->self = nullptr;
            guard->busIdle.wait(lock, [&guard] { return guard->busInFlight == 0; });
        }
        m_cbGuard.store(nullptr);
    }
}

// Per output: two outputs on one model (a Play Media restarted on it, whose
// old output closes after the new one starts) used to share one id, and the
// old one's Close() removed the new one's listener -- leaving it holding a
// model pointer nothing would clear when the model was deleted.
std::string GStreamerOutput::OverlayListenerId() const {
    char id[48];
    snprintf(id, sizeof(id), "GStreamerOut_%p", (const void*)this);
    return id;
}

bool GStreamerOutput::SetPipelineToNullBounded(GstElement* pipeline, int timeoutMs) {
    return SetPipelineToNullSupervised(pipeline, timeoutMs);
}

// A video played to a pixel overlay model drops the frames it can't show on
// time (see the video appsink's max-lateness).  A box that drops many can't
// decode and scale the file in real time; say so once per track, so a report
// of a choppy matrix comes with the reason.
void GStreamerOutput::LogVideoOverlayDrops() {
    GstStructure* stats = nullptr;
    g_object_get(m_videoAppsink, "stats", &stats, NULL);
    if (!stats) {
        return;
    }
    guint64 rendered = 0, dropped = 0;
    gst_structure_get_uint64(stats, "rendered", &rendered);
    gst_structure_get_uint64(stats, "dropped", &dropped);
    gst_structure_free(stats);
    // The decoder skips frames for the QoS events too, and those never reach
    // the sink, so its counts are a floor on what was lost, not a share of
    // the file.
    if (dropped * 20 > rendered + dropped) {
        LogInfo(VB_MEDIAOUT, "GStreamer: %s showed %" G_GUINT64_FORMAT " video frames on %s and dropped %" G_GUINT64_FORMAT
                             " that came late (the decoder may have skipped more): this box can't decode and scale it in "
                             "real time; a lower resolution or frame rate would play whole\n",
                m_mediaFilename.c_str(), rendered, m_videoOut.c_str(), dropped);
    } else {
        LogDebug(VB_MEDIAOUT, "GStreamer: %s showed %" G_GUINT64_FORMAT " video frames on %s, dropped %" G_GUINT64_FORMAT " late\n",
                 m_mediaFilename.c_str(), rendered, m_videoOut.c_str(), dropped);
    }
}

// A video whose sound feeds the output stream shows each frame when the feed
// clock reaches it; the sound of that moment leaves the card a card's queue
// later.  Hold the picture back by that queue (a sink's ts-offset), so picture,
// sound and the lights, which follow the sound, all meet.  Re-applied only as
// the queue's average moves.
void GStreamerOutput::AlignPictureToSound(int64_t latNs) {
    if (latNs <= 0 || std::llabs(latNs - m_pictureDelayNs) < 2 * GST_MSECOND) {
        return;
    }
    m_pictureDelayNs = latNs;
    std::vector<GstElement*> sinks;
    {
        // OnNoMorePads() can remove the kmssink on a streaming thread.
        std::shared_ptr<CallbackGuard> guard = m_cbGuard.load();
        std::unique_lock<std::recursive_mutex> lock;
        if (guard) {
            lock = std::unique_lock<std::recursive_mutex>(guard->mtx);
        }
        if (m_kmssink) {
            sinks.push_back(GST_ELEMENT(gst_object_ref(m_kmssink)));
        }
        if (m_videoAppsink) {
            sinks.push_back(GST_ELEMENT(gst_object_ref(m_videoAppsink)));
        }
    }
    for (int cid : m_directConnectorIds) {
        std::string name = "dkms_" + std::to_string(cid);
        if (GstElement* dkms = gst_bin_get_by_name(GST_BIN(m_pipeline), name.c_str())) {
            sinks.push_back(dkms);
        }
    }
    // The slot channel, for the groups' overlay, RTP and RTSP members: held
    // back with the rest, or a matrix fed from it shows each frame that much
    // before it is heard.
    if (GstElement* vch = gst_bin_get_by_name(GST_BIN(m_pipeline), "vchsink")) {
        sinks.push_back(vch);
    }
    std::string names;
    for (GstElement* sink : sinks) {
        g_object_set(sink, "ts-offset", (gint64)latNs, NULL);
        names += (names.empty() ? "" : ", ") + std::string(GST_OBJECT_NAME(sink));
        gst_object_unref(sink);
    }
    LogDebug(VB_MEDIAOUT, "GStreamer: picture held back %.1f ms to meet the sound (%s)\n",
             latNs / 1e6, names.empty() ? "no video sink" : names.c_str());
}

void GStreamerOutput::EndTimelineShift() {
    // A seek in the moment the start thread runs a carried-on pipeline on
    // the timeline's base time with no start time (before it sets one again
    // once PLAYING) would keep that base time; with a start time the flushing
    // seek works out a new one.  Under the handover's lock, so that the start
    // thread can't put the timeline's base time back after it (it starts the
    // track drained instead).
    std::unique_lock<std::mutex> handoverLock;
    if (m_timelineHandover) {
        handoverLock = std::unique_lock<std::mutex>(m_timelineHandover->lock);
        m_timelineHandover->ended = true;
    }
    if (m_pipeline) {
        gst_element_set_start_time(m_pipeline, 0);
    }
    if (!m_timelineShiftNs || m_timelineShiftNs->exchange(0) == 0) {
        return;
    }
    if (m_pwFeed) {
        g_object_set(m_pwFeed, "ts-offset", (gint64)-PipeWireOutputStream::FeedLeadNs(), NULL);
    }
    // The picture follows at the next AlignPictureToSound().
}

void GStreamerOutput::ReleaseDisplay() {
#ifdef HAS_VIDEO_DISPLAY
    if (m_display) {
        m_display->DetachFeed(m_displayFeedToken);
        if (m_teardownAbandoned) {
            // The pipeline was abandoned still running (a wedged decoder),
            // and its decoder may still hold frames from the display's pool,
            // on the display's DRM lease.  Keep this track's use of the
            // display, so it never closes the lease under them; it shows the
            // next track as before.  The teardown gives it back if it does
            // finish (Stop()), else the restart that wedged teardowns lead to
            // (STUCK_TEARDOWN_RESTART_LIMIT).
            LogWarn(VB_MEDIAOUT, "GStreamer: keeping the display's lease for an abandoned pipeline\n");
        } else {
            m_display->Release();
        }
        m_display.reset();
        m_displayFeedToken = 0;
    }
#endif
}

void GStreamerOutput::ReleasePipeWireStream() {
    if (m_pwStream) {
        if (m_pwStreamAcquired) {
            m_pwStream->Release(m_pwFeed);
        }
        m_pwStream = nullptr;
        m_pwStreamAcquired = false;
    }
    if (m_pwFeed) {
        gst_object_unref(m_pwFeed);
        m_pwFeed = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Audio sink latency
//
// gst_element_query_position() on pipewiresink reports what the sink has
// rendered into the PipeWire graph, not what has left the card, and
// pipewiresink adds nothing of its own to the GStreamer LATENCY query -- it
// answers min = upstream + processing-deadline + render-delay with render-delay
// at 0, identically no matter which node it targets, so it never asks PipeWire
// how far the data still has to travel.  Everything queued downstream is
// therefore invisible to mediaSeconds, and the sequence -- which
// CalculateNewChannelOutputDelay() servos to exactly that number -- runs ahead
// of the sound by the whole downstream depth.
//
// Measured with the sequence's own frame index captured off the wire against a
// sample-accurate audio reference: lights ahead by 22 ms on an AM62x I2S cape,
// 56 ms on a Pi 5 I2S cape, and 160 ms on a BeagleBone with a full-speed USB
// dongle.  It is a per-platform constant, which is why it cannot be a setting.
//
// The USB figure is not fixed for all time: it is dominated by that card's
// api.alsa.headroom, and a USB card that is the sole sink in its audio group is
// now given a quarter of what it used to get (see kUsbHeadroomSoleSink in
// FPPINIT_Audio.cpp), which took the same BeagleBone from 160 ms to ~80 ms.
// Nothing below needs changing for that -- the queue depth is read live and
// scaled by the card's own rate, so the correction simply gets smaller -- but do
// not treat the numbers above as the values a current box will report.
//
// The card's own delay figure is the closest estimate obtainable without a new
// library or a patched GStreamer plugin: /proc/asound/cardN/pcmMp/sub0/status
// reports `delay` in frames -- the distance from PipeWire's write pointer to
// the DAC.  It matched the measured offset to within 3 ms on the two platforms
// where both could be cross-checked (157 vs 160 ms, 21 vs 22 ms).  PipeWire's
// own declared SPA_PARAM_Latency was tried and is worse: it is the nominal
// quantum + headroom + period, which under-reports the live queue by 30 ms on
// the USB box.
//
// This corrects the *reported position*.  It deliberately does not touch
// mediaOffset, which stays a user knob applied on top in setMediaElapsed().
// ---------------------------------------------------------------------------

static int AlsaCardNumber(const std::string& cardId) {
    if (cardId.empty()) {
        return -1;
    }
    std::istringstream iss(GetFileContents("/proc/asound/cards"));
    std::string line;
    while (std::getline(iss, line)) {
        // " 2 [KulpLightsHIFI ]: simple-card - ..."
        std::size_t lb = line.find('[');
        std::size_t rb = line.find(']');
        if (lb == std::string::npos || rb == std::string::npos || rb < lb) {
            continue;
        }
        std::string id = line.substr(lb + 1, rb - lb - 1);
        while (!id.empty() && id.back() == ' ') {
            id.pop_back();
        }
        if (id == cardId) {
            return std::atoi(line.c_str());
        }
    }
    return -1;
}

// Card the running graph actually feeds.
//
// Taken from the adapters FPP generated rather than trusting AudioOutput
// outright -- the setting can name a card that has since been unplugged, and
// the queue depth is only readable for a card the graph really holds.  But the
// conf declares an adapter for EVERY playback-capable card, emitted in
// card-number order, so simply reading its first api.alsa.path yields card 0
// whether or not that is the output.  On a box with three USB cards and
// AudioOutput=ICUSBAUDIO7D (card 2) that read card 0, found its PCM 'closed'
// (idle cards suspend), and so applied no correction at all -- the sequence
// stayed ahead of the sound, which is the whole defect this is here to remove.
//
// The order of preference is what the graph feeds, then what the setting says,
// then anything at all:
//
//   1. a card the group config actually targets, matching AudioOutput
//   2. any card the group config targets
//   3. a declared adapter matching AudioOutput
//   4. the first declared adapter
//
// Steps 1 and 2 exist because AudioOutput can legitimately disagree with the
// running graph.  The setting is flagged reboot-required, so between changing
// the output card and rebooting, the setting names the new card while the graph
// still feeds the old one -- reading the setting there picks a card that is not
// playing, whose PCM is closed, and applies no correction at all.  The group
// config is what PipeWire actually loaded, so it is the better authority; this
// is what the original code was reaching for by reading the conf rather than the
// setting, before it settled on "first adapter in the file" and got card 0.
//
// Both generated confs have to be searched, not just the boot-time one.  The
// boot probe deliberately skips a card it cannot drive directly -- an
// IEC958-only vc4-hdmi is the common one ("no standard PCM format") -- and the
// group config then creates that card's adapter itself, through sysdefault:
// rather than hw:.  A Pi playing audio over HDMI therefore has its only sink
// adapter in 97-fpp-audio-groups.conf and none in the 95 conf, so searching the
// 95 conf alone finds either the wrong card or no card, and silently applies no
// correction at all.  That configuration is Simple mode's default on a board
// with no other sound card, which is most of them.
static int AlsaSinkCardNumber() {
    // 95 first: where a card FPP can drive directly is declared.  97 second: the
    // group config's own adapters, for the cards 95 had to skip.
    const std::string groupsConf = GetFileContents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf");
    const std::string confs[] = {
        GetFileContents("/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf"),
        groupsConf
    };
    // Reads the value of `key = "..."` at or after `from`, or "" if absent.
    auto quotedValue = [](const std::string& s, const std::string& key, std::size_t from) {
        std::size_t k = s.find(key, from);
        if (k == std::string::npos) {
            return std::string();
        }
        std::size_t a = s.find('"', k + key.size());
        if (a == std::string::npos) {
            return std::string();
        }
        std::size_t b = s.find('"', a + 1);
        if (b == std::string::npos) {
            return std::string();
        }
        return s.substr(a + 1, b - a - 1);
    };

    // Adapters the group config's filter chains actually play into.  Only
    // fpp_alsa_* targets count: the combine streams carry node.target too, but
    // theirs name the fpp_fx_* filter chains rather than a card.
    std::set<std::string> graphTargets;
    for (std::size_t t = groupsConf.find("node.target"); t != std::string::npos;
         t = groupsConf.find("node.target", t + 1)) {
        std::string target = quotedValue(groupsConf, "node.target", t);
        if (startsWith(target, "fpp_alsa_")) {
            graphTargets.insert(target);
        }
    }

    // AudioOutput is a stable ALSA card ID on current installs, a bare card
    // number on older ones; resolveAudioOutputCardNum() accepts both, so match
    // its handling here rather than assuming either spelling.
    std::string wanted = GetEffectiveAudioOutput();
    TrimWhiteSpace(wanted);
    int wantedCard = -1;
    if (!wanted.empty()) {
        wantedCard = (wanted.find_first_not_of("0123456789") == std::string::npos)
                         ? std::atoi(wanted.c_str())
                         : AlsaCardNumber(wanted);
    }

    int targetedCard = -1; // first adapter the graph plays into
    int settingCard = -1;  // first adapter matching AudioOutput
    int firstCard = -1;    // first adapter of any kind
    // Sink adapters only -- the capture adapters FPP also declares are named
    // fpp_alsain_, which this needle does not match.
    const std::string nameKey = "node.name = \"fpp_alsa_";
    for (const std::string& conf : confs) {
        for (std::size_t n = conf.find(nameKey); n != std::string::npos; n = conf.find(nameKey, n + 1)) {
            std::string nodeName = quotedValue(conf, "node.name", n);
            // "hw:CardId", or "sysdefault:CardId" for a card reached through the
            // ALSA plug layer -- the card ID is what follows the colon either way.
            std::string path = quotedValue(conf, "api.alsa.path", n);
            std::size_t colon = path.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            int card = AlsaCardNumber(path.substr(colon + 1));
            if (card < 0) {
                continue;
            }
            const bool targeted = graphTargets.count(nodeName) > 0;
            if (targeted && card == wantedCard) {
                return card; // the graph feeds it and the setting names it
            }
            if (targeted && targetedCard < 0) {
                targetedCard = card;
            }
            if (card == wantedCard && settingCard < 0) {
                settingCard = card;
            }
            if (firstCard < 0) {
                firstCard = card;
            }
        }
    }
    if (targetedCard >= 0) {
        return targetedCard;
    }
    if (settingCard >= 0) {
        return settingCard;
    }
    return firstCard;
}

// First playback substream of the card; the device index is not always 0.
static std::string AlsaPlaybackStatusPath(int card) {
    std::string base = "/proc/asound/card" + std::to_string(card);
    DIR* d = opendir(base.c_str());
    if (!d) {
        return "";
    }
    std::vector<std::string> devs;
    while (struct dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() > 4 && n.compare(0, 3, "pcm") == 0 && n.back() == 'p') {
            devs.push_back(n);
        }
    }
    closedir(d);
    if (devs.empty()) {
        return "";
    }
    std::sort(devs.begin(), devs.end());
    return base + "/" + devs[0] + "/sub0/status";
}

// Value of every `key = "..."` in [from, to) of `s`.
static std::vector<std::string> QuotedValues(const std::string& s, const std::string& key,
                                             std::size_t from, std::size_t to) {
    std::vector<std::string> out;
    for (std::size_t k = s.find(key, from); k != std::string::npos && k < to; k = s.find(key, k + key.size())) {
        std::size_t a = s.find('"', k + key.size());
        std::size_t eol = s.find('\n', k);
        if (a == std::string::npos || a > eol) {
            continue;
        }
        std::size_t b = s.find('"', a + 1);
        if (b == std::string::npos) {
            break;
        }
        out.push_back(s.substr(a + 1, b - a - 1));
    }
    return out;
}

// Cards a PipeWire sink ultimately plays into, following FPP's generated
// configs: an input mix bus (96) targets an output group, the group's
// combine-stream (97) targets one filter chain per member, and each filter
// chain targets that member's sink -- an fpp_alsa_* adapter for a card, or a
// network sender (AES67, Opus RTP) for anything else.  Within one module block
// every node.name is treated as feeding every node.target, which is exactly
// right for all of these block shapes.  A sink that reaches no adapter, e.g. a
// group whose only member is an AES67 sender, yields no cards.
static std::vector<int> AlsaCardsFedBy(const std::string& sinkName) {
    const std::string conf95 = GetFileContents("/etc/pipewire/pipewire.conf.d/95-fpp-alsa-sink.conf");
    const std::string conf97 = GetFileContents("/etc/pipewire/pipewire.conf.d/97-fpp-audio-groups.conf");
    const std::string conf96 = GetFileContents("/etc/pipewire/pipewire.conf.d/96-fpp-input-groups.conf");

    std::map<std::string, std::set<std::string>> edges;
    const std::string blockKey = "name = libpipewire-module-";
    for (const std::string* conf : { &conf96, &conf97 }) {
        std::vector<std::size_t> starts;
        for (std::size_t b = conf->find(blockKey); b != std::string::npos; b = conf->find(blockKey, b + 1)) {
            starts.push_back(b);
        }
        for (std::size_t i = 0; i < starts.size(); i++) {
            std::size_t end = (i + 1 < starts.size()) ? starts[i + 1] : conf->size();
            std::vector<std::string> names = QuotedValues(*conf, "node.name", starts[i], end);
            std::vector<std::string> targets = QuotedValues(*conf, "node.target", starts[i], end);
            for (const auto& n : names) {
                edges[n].insert(targets.begin(), targets.end());
            }
        }
    }

    // fpp_alsa_* adapter -> card, from whichever conf declared it.
    std::map<std::string, int> adapterCard;
    for (const std::string* conf : { &conf95, &conf97 }) {
        const std::string nameKey = "node.name = \"fpp_alsa_";
        for (std::size_t n = conf->find(nameKey); n != std::string::npos; n = conf->find(nameKey, n + 1)) {
            std::size_t next = conf->find(nameKey, n + 1);
            std::vector<std::string> name = QuotedValues(*conf, "node.name", n, n + nameKey.size() + 128);
            std::vector<std::string> path = QuotedValues(*conf, "api.alsa.path", n, next == std::string::npos ? conf->size() : next);
            if (name.empty() || path.empty()) {
                continue;
            }
            std::size_t colon = path[0].find(':');
            int card = colon == std::string::npos ? -1 : AlsaCardNumber(path[0].substr(colon + 1));
            if (card >= 0 && !adapterCard.count(name[0])) {
                adapterCard[name[0]] = card;
            }
        }
    }

    std::vector<int> cards;
    std::set<std::string> seen;
    std::vector<std::string> todo{ sinkName };
    while (!todo.empty()) {
        std::string node = todo.back();
        todo.pop_back();
        if (!seen.insert(node).second) {
            continue;
        }
        auto ac = adapterCard.find(node);
        if (ac != adapterCard.end()) {
            if (std::find(cards.begin(), cards.end(), ac->second) == cards.end()) {
                cards.push_back(ac->second);
            }
            continue;
        }
        auto e = edges.find(node);
        if (e != edges.end()) {
            todo.insert(todo.end(), e->second.begin(), e->second.end());
        }
    }
    return cards;
}

int GStreamerOutput::PipeWireGraphRate() {
    int rate = GetPipeWireGraphRate();
    return rate > 0 ? rate : 48000;
}

std::string GStreamerOutput::AlsaSinkStatusPath(const std::string& sinkName) {
    if (sinkName.empty()) {
        // PipeWire's default sink: nothing in FPP's configs says which card.
        return std::string();
    }
    std::vector<int> cards = AlsaCardsFedBy(sinkName);
    return cards.empty() ? std::string() : AlsaPlaybackStatusPath(cards[0]);
}

static int ReadIntField(const std::string& text, const char* key) {
    std::size_t k = text.find(key);
    if (k == std::string::npos) {
        return -1;
    }
    std::size_t c = text.find(':', k);
    if (c == std::string::npos) {
        return -1;
    }
    return std::atoi(text.c_str() + c + 1);
}

// Say once that the position is going out uncorrected and why: once per
// media at most, and once per reason for the whole run -- each pass of a
// looping clip is a new media output, and a board with no usable sink would
// otherwise log it at every pass.  Deliberately not a WarningHolder banner:
// the condition is a tuning shortfall rather than a fault the user must act
// on immediately.
void GStreamerOutput::NoteNoSinkLatency(const std::string& why) {
    if (m_warnedNoSinkLatency) {
        return;
    }
    m_warnedNoSinkLatency = true;
    static std::mutex saidLock;
    static std::set<std::string> said;
    {
        std::lock_guard<std::mutex> lock(saidLock);
        if (!said.insert(why).second) {
            LogDebug(VB_MEDIAOUT, "GStreamer: no audio sink latency available (%s)\n", why.c_str());
            return;
        }
    }
    LogWarn(VB_MEDIAOUT,
            "GStreamer: no audio sink latency available (%s) — reported position is not "
            "corrected for the card's queue, so the sequence may lead the audio by tens of ms\n",
            why.c_str());
}

// The card's queue depth as last read, by status path.  It belongs to the
// card, not to the track: every track has its own GStreamerOutput, and while
// the reading was kept per track each one started from no reading at all.
// The first track after the card had suspended (the default between songs)
// then found the card still waking, took that as "no correction" for 250 ms,
// and reported a position the whole queue (50-80 ms) ahead of the sound until
// the first real reading snapped it back (GH #3212).
static std::mutex s_cardLatencyLock;
static std::map<std::string, int64_t> s_cardLatencyNs;

int64_t GStreamerOutput::AudioSinkLatencyNs(bool* notRunning) {
    if (notRunning) {
        *notRunning = false;
    }
    // The queue depth is essentially constant while a track plays; re-reading
    // it on every Process() would put a /proc read in the main loop at frame
    // rate for no benefit.
    uint64_t now = GetMonotonicTimeMS();
    if (m_sinkLatencyCheckedMs != 0 && (now - m_sinkLatencyCheckedMs) < 250) {
        return m_sinkLatencyNs;
    }

    if (m_alsaStatusPath.empty()) {
        m_sinkLatencyCheckedMs = now;
        int card = AlsaSinkCardNumber();
        if (card < 0) {
            // Nothing to read means no correction, which is not a small thing:
            // uncorrected, the sequence leads the sound by the whole ALSA queue
            // depth -- 22 to 160 ms on the boards this was measured on.  That is
            // audible and looks exactly like a misconfigured show, so say so
            // once rather than leaving the user to find it by ear.
            NoteNoSinkLatency("no FPP ALSA sink adapter matches the configured audio output");
            m_sinkLatencyNs = 0;
            return 0;
        }
        m_alsaStatusPath = AlsaPlaybackStatusPath(card);
        m_alsaHwParamsPath = m_alsaStatusPath;
        std::size_t s = m_alsaHwParamsPath.rfind("/status");
        if (s != std::string::npos) {
            m_alsaHwParamsPath.replace(s, 7, "/hw_params");
        }
        if (m_alsaStatusPath.empty()) {
            NoteNoSinkLatency("card " + std::to_string(card) + " exposes no playback substream status");
            m_sinkLatencyNs = 0;
            return 0;
        }
        std::lock_guard<std::mutex> lock(s_cardLatencyLock);
        auto it = s_cardLatencyNs.find(m_alsaStatusPath);
        m_sinkLatencyNs = it == s_cardLatencyNs.end() ? 0 : it->second;
    }

    std::string status = GetFileContents(m_alsaStatusPath);
    int delayFrames = status.find("state: RUNNING") == std::string::npos ? 0 : ReadIntField(status, "delay");
    if (delayFrames <= 0) {
        // Not playing.  Before it has played any of this track (opening, or
        // waking from suspend) nothing of it is heard yet; later on (an xrun)
        // the position carries on as it was.  Not cached, so the first
        // reading once it runs is taken at the next call rather than up to
        // 250 ms later.  What it queued last time is still the best guess at
        // what it will queue now.
        if (notRunning && !m_sinkSeenRunning) {
            if (m_pwFeed && m_pwStream && m_pwStream->Failed()) {
                // The output stream has given up on the card, so none of this
                // track will ever be heard.  Held at the start for the rest of
                // it, the position slowed the sequence down and stopped the
                // remotes' media sync: run on without the sound.
                m_sinkSeenRunning = true;
            } else {
                *notRunning = true;
            }
        }
        return m_sinkLatencyNs;
    }
    m_sinkLatencyCheckedMs = now;
    m_sinkSeenRunning = true;
    if (m_alsaRate <= 0) {
        m_alsaRate = ReadIntField(GetFileContents(m_alsaHwParamsPath), "rate");
    }
    if (m_alsaRate <= 0) {
        NoteNoSinkLatency("could not read the card's rate from hw_params");
        m_sinkLatencyNs = 0;
        return 0;
    }
    int64_t ns = (int64_t)delayFrames * 1000000000LL / m_alsaRate;
    // A sane sink is a few ms to a few hundred; anything past a second means
    // the field was misread (dmix, for one, leaves appl_ptr at 0 and reports a
    // hugely negative delay) and is not worth trusting.
    if (ns < 0 || ns > 1000000000LL) {
        NoteNoSinkLatency("card reports an implausible queue depth (" +
                          std::to_string(delayFrames) + " frames at " +
                          std::to_string(m_alsaRate) + " Hz)");
        m_sinkLatencyNs = 0;
        return 0;
    }
    // The queue saw-tooths through a whole graph quantum (~21 ms) as PipeWire
    // refills it, and each reading lands anywhere on the tooth.  What the
    // sound is behind by on average is the mean, so average the readings
    // (~2 s at one every 250 ms): taken raw, they moved the position, and the
    // lights with it, by up to a quantum every quarter second.
    m_sinkLatencyNs = m_sinkLatencyNs > 0 ? m_sinkLatencyNs + (ns - m_sinkLatencyNs) / 8 : ns;
    std::lock_guard<std::mutex> lock(s_cardLatencyLock);
    s_cardLatencyNs[m_alsaStatusPath] = m_sinkLatencyNs;
    return m_sinkLatencyNs;
}

int GStreamerOutput::Process(void) {
    // Busy being started or stopped on another thread: skip this tick rather
    // than wait for it (see m_opMutex).
    std::unique_lock<std::recursive_mutex> opLock(m_opMutex, std::try_to_lock);
    if (!opLock.owns_lock()) {
        return 1;
    }
#ifdef HAS_VIDEO_DISPLAY
    if (m_releaseDisplayPending.exchange(false)) {
        ReleaseDisplay();  // the file turned out to have no picture (OnNoMorePads())
    }
#endif
    if (m_stopRequested.exchange(false) && m_pipeline && !m_teardownComplete) {
        LogInfo(VB_MEDIAOUT, "GStreamer: stopping %s on request\n", m_mediaFilename.c_str());
        opLock.unlock();
        Stop();
        return 1;
    }
    if (!m_pipeline || !m_bus) {
        return 0;
    }
    if (m_pwFeedOrphaned.exchange(false)) {
        LogDebug(VB_MEDIAOUT, "GStreamer: %s has no sound; releasing its output stream\n", m_mediaFilename.c_str());
        ReleasePipeWireStream();
    }
    if (m_haveFailedBranches.load(std::memory_order_acquire) && !m_teardownComplete &&
        !m_shutdownFlag.load(std::memory_order_acquire)) {
        SetMainLoopPhase("GStreamer remove failed branch");
        RemoveFailedBranches();
    }
    // Sub-phases for the main-loop stall watchdog (issue #2727): everything
    // below runs on the main loop and calls into GStreamer, which takes both
    // element locks and (via pipewiresink) PipeWire's thread-loop lock, so a
    // sink that is stuck in preroll can park the main loop right here.
    SetMainLoopPhase("GStreamer ProcessMessages");
    ProcessMessages();

    // Update position
    if (m_playing) {
        gint64 pos = 0, dur = 0;
        // Query position from a sync'd sink, NOT the pipeline.
        // Pipeline-level queries return the demuxer's read-ahead position,
        // which races far ahead when sinks use leaky queues or async=FALSE.
        // Prefer kmssink (sync=TRUE, video playout position), then a
        // consumer direct-kmssink (sync=TRUE), then audio pipewiresink
        // (sync=TRUE), then the pipeline as fallback.
        GstElement* posSource = nullptr;
        bool ownPosSource = false;
        {
            // OnNoMorePads() removes the kmssink of a file that turned out to
            // have no video, on a streaming thread, under the callback guard;
            // the bin's was the only reference, so take our own under it.
            std::shared_ptr<CallbackGuard> guard = m_cbGuard.load();
            std::unique_lock<std::recursive_mutex> lock;
            if (guard) {
                lock = std::unique_lock<std::recursive_mutex>(guard->mtx);
            }
            // A video whose sound feeds the output stream follows the sound
            // (below), and its picture is held back to match (see
            // AlignPictureToSound()).
            if (m_kmssink && !m_pwFeed) {
                posSource = GST_ELEMENT(gst_object_ref(m_kmssink));
                ownPosSource = true;
            }
        }
        if (!posSource && !m_pwFeed && !m_directConnectorIds.empty()) {
            std::string name = "dkms_" + std::to_string(*m_directConnectorIds.begin());
            posSource = gst_bin_get_by_name(GST_BIN(m_pipeline), name.c_str());
            if (posSource) ownPosSource = true;
        }
        // Only the audio sink's position gets the ALSA-queue correction below;
        // a kmssink is reporting video playout, which is a different path.
        bool posFromAudioSink = false;
        if (!posSource && m_pwFeed) {
            // Feeding the persistent output stream: the feed is the synced
            // sink, and what it has rendered has only just entered the stream.
            posSource = GST_ELEMENT(gst_object_ref(m_pwFeed));
            ownPosSource = true;
            posFromAudioSink = true;
        }
        if (!posSource) {
            SetMainLoopPhase("GStreamer get pwsink");
            posSource = gst_bin_get_by_name(GST_BIN(m_pipeline), "pwsink");
            if (posSource) {
                ownPosSource = true;
                posFromAudioSink = true;
            }
        }
        if (!posSource) posSource = m_pipeline;
        SetMainLoopPhase("GStreamer query position");
        bool havePos = gst_element_query_position(posSource, GST_FORMAT_TIME, &pos);
        if (havePos && m_startSeekPending && m_startSeekPending->load()) {
            // Prerolled at 0 and not yet seeked to the start position (see
            // Start()).  Reporting 0 now would drag the sequence back to it.
            havePos = false;
        }
        // The duration only moves as a VBR estimate is refined, but a
        // pipeline-wide query is anything but cheap: the bin asks every sink,
        // and each one walks back through the tee and the decoder to the
        // parser, which converts filesrc's size (an fstat apiece).  Once a
        // second is plenty; at the main loop's 100 Hz it was most of its
        // CPU on a single-core board.
        bool haveDur = false;
        uint64_t nowMs = GetMonotonicTimeMS();
        if (m_maxDuration <= 0 || nowMs - m_durationQueriedMs >= 1000) {
            m_durationQueriedMs = nowMs;
            SetMainLoopPhase("GStreamer query duration");
            haveDur = gst_element_query_duration(m_pipeline, GST_FORMAT_TIME, &dur);
        }
        SetMainLoopPhase("GStreamer position post-processing");
        if (ownPosSource) gst_object_unref(posSource);

        // One-shot: log pipeline clock and sink sync state on first position update
        if (havePos && m_wallStartMs == 0) {
            m_wallStartMs = GetMonotonicTimeMS();  // record wall time at first pos (also used by preroll watchdog)
            // A valid position means the pipeline prerolled and the decoder
            // is producing — clear the consecutive-wedge escalation counter.
            s_consecutiveWedgeEvents = 0;
            if (m_pendingSeekNs >= 0) {
                gint64 seekNs = m_pendingSeekNs;
                m_pendingSeekNs = -1;
                LogDebug(VB_MEDIAOUT, "GStreamer: prerolled, applying held seek to %0.3fs\n",
                         (double)seekNs / GST_SECOND);
                EndTimelineShift();
                if (!gst_element_seek(m_pipeline, 1.0, GST_FORMAT_TIME,
                                      (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                                      GST_SEEK_TYPE_SET, seekNs, GST_SEEK_TYPE_NONE, 0)) {
                    LogWarn(VB_MEDIAOUT, "GStreamer: held seek to %0.3fs failed\n", (double)seekNs / GST_SECOND);
                }
            }
            // The remaining pipeline/sink introspection here exists purely to
            // populate the debug log — skip the GStreamer queries entirely when
            // MediaOut isn't at DEBUG (or more verbose).
            if (WillLog(LOG_DEBUG, VB_MEDIAOUT)) {
                GstClock* clock = gst_pipeline_get_clock(GST_PIPELINE(m_pipeline));
                LogDebug(VB_MEDIAOUT, "GStreamer: pipeline clock=%s pos=%.1fs\n",
                        clock ? GST_OBJECT_NAME(clock) : "(none)",
                        (float)pos / GST_SECOND);
                if (clock) {
                    GstClockTime ct = gst_clock_get_time(clock);
                    GstClockTime bt = gst_element_get_base_time(m_pipeline);
                    LogDebug(VB_MEDIAOUT, "GStreamer: clock_time=%" GST_TIME_FORMAT " base_time=%" GST_TIME_FORMAT "\n",
                            GST_TIME_ARGS(ct), GST_TIME_ARGS(bt));
                    gst_object_unref(clock);
                }
                // Log consumer kmssink stats (rendered/dropped frame counts)
                for (int cid : m_directConnectorIds) {
                    std::string name = "dkms_" + std::to_string(cid);
                    GstElement* dkms = gst_bin_get_by_name(GST_BIN(m_pipeline), name.c_str());
                    if (dkms) {
                        GstStructure* stats = nullptr;
                        g_object_get(dkms, "stats", &stats, NULL);
                        if (stats) {
                            guint64 rendered = 0, dropped = 0;
                            gst_structure_get_uint64(stats, "rendered", &rendered);
                            gst_structure_get_uint64(stats, "dropped", &dropped);
                            LogDebug(VB_MEDIAOUT, "GStreamer: %s stats: rendered=%" G_GUINT64_FORMAT " dropped=%" G_GUINT64_FORMAT "\n",
                                    name.c_str(), rendered, dropped);
                            gst_structure_free(stats);
                        }
                        GstState st, pend;
                        gst_element_get_state(dkms, &st, &pend, 0);
                        LogDebug(VB_MEDIAOUT, "GStreamer: %s state=%d pending=%d\n", name.c_str(), st, pend);
                        gst_object_unref(dkms);
                    }
                }
                // Check sync on sinks
                GstElement* pwsink = gst_bin_get_by_name(GST_BIN(m_pipeline), "pwsink");
                if (pwsink) {
                    gboolean s; g_object_get(pwsink, "sync", &s, NULL);
                    LogDebug(VB_MEDIAOUT, "GStreamer: pwsink sync=%d\n", s);
                    gst_object_unref(pwsink);
                }
                GstElement* kms = gst_bin_get_by_name(GST_BIN(m_pipeline), "kmsvideosink");
                if (kms) {
                    gboolean s; g_object_get(kms, "sync", &s, NULL);
                    LogDebug(VB_MEDIAOUT, "GStreamer: kmssink sync=%d\n", s);
                    gst_object_unref(kms);
                }
            }
        }

        // Periodic wall-clock vs stream-position diagnostic (DEBUG only — the
        // stall/preroll watchdogs below run independently of this block).
        if (havePos && m_wallStartMs > 0 && WillLog(LOG_DEBUG, VB_MEDIAOUT)) {
            uint64_t wallMs = GetMonotonicTimeMS() - m_wallStartMs;
            float wallSec = wallMs / 1000.0f;
            float streamSec = (float)pos / GST_SECOND;
            if (wallMs - m_lastWallLogMs > 5000) {
                m_lastWallLogMs = wallMs;
                float ratio = (wallSec > 0.1f) ? streamSec / wallSec : 0.0f;
                LogDebug(VB_MEDIAOUT, "GStreamer: wall=%.1fs stream=%.1fs ratio=%.2fx\n",
                        wallSec, streamSec, ratio);
                // Log pipeline clock time and consumer kmssink stats at each 5s checkpoint
                GstClock* chkClock = gst_pipeline_get_clock(GST_PIPELINE(m_pipeline));
                if (chkClock) {
                    GstClockTime ct = gst_clock_get_time(chkClock);
                    GstClockTime bt = gst_element_get_base_time(m_pipeline);
                    LogDebug(VB_MEDIAOUT, "GStreamer: clock_time=%" GST_TIME_FORMAT " base_time=%" GST_TIME_FORMAT " running=%" GST_TIME_FORMAT "\n",
                            GST_TIME_ARGS(ct), GST_TIME_ARGS(bt),
                            GST_TIME_ARGS(ct >= bt ? ct - bt : 0));
                    gst_object_unref(chkClock);
                }
                for (int cid : m_directConnectorIds) {
                    std::string name = "dkms_" + std::to_string(cid);
                    GstElement* dkms = gst_bin_get_by_name(GST_BIN(m_pipeline), name.c_str());
                    if (dkms) {
                        GstState st, pend;
                        gst_element_get_state(dkms, &st, &pend, 0);
                        GstStructure* stats = nullptr;
                        g_object_get(dkms, "stats", &stats, NULL);
                        if (stats) {
                            guint64 rendered = 0, dropped = 0;
                            gst_structure_get_uint64(stats, "rendered", &rendered);
                            gst_structure_get_uint64(stats, "dropped", &dropped);
                            LogDebug(VB_MEDIAOUT, "GStreamer: %s rendered=%" G_GUINT64_FORMAT " dropped=%" G_GUINT64_FORMAT " state=%d pending=%d\n",
                                    name.c_str(), rendered, dropped, st, pend);
                            gst_structure_free(stats);
                        }
                        gst_object_unref(dkms);
                    }
                }
            }
        }

        if (havePos) {
            // Track the maximum observed duration — VBR MP3 files can report
            // fluctuating durations as GStreamer revises its estimate during
            // decoding.  Using the max prevents time-remaining from jumping
            // backwards or going negative.
            if (haveDur && dur > m_maxDuration) {
                m_maxDuration = dur;
            }
            gint64 effectiveDur = m_maxDuration;

            float elapsed = (float)pos / GST_SECOND;
            float remaining = (effectiveDur > pos) ? (float)(effectiveDur - pos) / GST_SECOND : 0.0f;

            // Back the position up to what is actually leaving the DAC, so the
            // sequence servo and the MultiSync packets both follow the sound
            // rather than the graph's write pointer.  See AudioSinkLatencyNs().
            if (posFromAudioSink) {
                // Fed into the output stream, what is heard is measured: the
                // stream knows which of the feed's samples is leaving the
                // speaker now (HeardRunningTime()), and the position is backed
                // up by however far the pipeline's running time is past it --
                // the stream's queue, the graph and the card, and, for a track
                // carrying on the stream's timeline, the lead it runs ahead.
                int64_t latNs = 0;
                bool measured = false;
                if (m_pwFeed && m_pwStream) {
                    GstClockTime heardRt = 0;
                    int heard = m_pwStream->HeardRunningTime(m_pwFeed, &heardRt);
                    if (heard == 1) {
                        if (GstClock* clock = gst_element_get_clock(m_pipeline)) {
                            GstClockTime now = gst_clock_get_time(clock);
                            gst_object_unref(clock);
                            latNs = (int64_t)(now - gst_element_get_base_time(m_pipeline)) - (int64_t)heardRt;
                            // The sound is never further ahead of the running
                            // time than the feed's lead (as it is after a
                            // flush mid-track, the feed's buffers coming that
                            // early into an empty queue): a measurement that
                            // says so is not of this track.
                            measured = latNs > -(PipeWireOutputStream::FeedLeadNs() + (int64_t)(50 * GST_MSECOND));
                            if (measured) {
                                AlignPictureToSound(latNs);
                                if (m_streamSlot >= 1 && m_streamSlot <= StreamSlotManager::MAX_SLOTS) {
                                    s_pictureDelayBaseNs[m_streamSlot] =
                                        latNs - (m_timelineShiftNs ? m_timelineShiftNs->load() : 0);
                                }
                            } else {
                                latNs = 0;
                            }
                        }
                    } else if (heard == 0) {
                        // None of it heard yet: the sound before it (the last
                        // track's tail) is still playing.  It is at its start.
                        latNs = pos;
                        measured = true;
                    } else if (heard == -2 && m_pictureDelayNs > 0) {
                        // Nothing of it in the stream (a seek flushed it and
                        // the pipeline is prerolling again, or it ran dry):
                        // what was last measured still holds.  Measured now,
                        // it would grow by the wait, and the picture held
                        // back by that much showed the seek's first frame
                        // seconds late.
                        latNs = m_pictureDelayNs;
                        measured = true;
                    }
                }
                if (measured) {
                    m_measuredLatNs = latNs;
                    m_measuredLatMs = GetMonotonicTimeMS();
                } else {
                    // No timing from PipeWire: the card's own queue, and the
                    // lead a track carrying on the timeline runs ahead.  A
                    // card not yet playing has played none of it.
                    bool notRunning = false;
                    latNs = AudioSinkLatencyNs(&notRunning);
                    if (notRunning) {
                        latNs = pos;
                    } else {
                        if (m_timelineShiftNs) {
                            latNs += m_timelineShiftNs->load();
                        }
                        if (m_pwFeed) {
                            AlignPictureToSound(latNs);
                        }
                    }
                }
                float latSec = (float)latNs / 1000000000.0f;
                elapsed -= latSec;
                if (elapsed < 0.0f) {
                    elapsed = 0.0f;
                }
                remaining += latSec;
                if (remaining < 0.0f) {
                    remaining = 0.0f;
                }
                // Not while the position is held at the start (latNs == pos:
                // none of the track heard yet): that is no correction, and
                // logged once it stood in for the one that follows.
                if (!m_loggedSinkLatency && latSec != 0.0f && latNs != pos) {
                    m_loggedSinkLatency = true;
                    LogDebug(VB_MEDIAOUT, "GStreamer: position backed up %.1f ms to the sound (%s)\n",
                            latSec * 1000.0f, measured ? "measured" : "estimated");
                }
            }
            // Audible before this report, not just as of it: see below.
            bool wasAudible = m_audible;
            if (elapsed > 0.0f) {
                m_audible = true;
            }
            setMediaElapsed(elapsed, remaining);

            // Only the primary slot represents the show's synced position;
            // companion streams (slot > 1, e.g. extraMedia) play locally on
            // each device and must not broadcast themselves as the master.
            if (m_streamSlot == 1 && m_drivesShowClock && multiSync->isMultiSyncEnabled()) {
                multiSync->SendMediaSyncPacket(m_mediaFilename, m_mediaOutputStatus->mediaSeconds);
            }
            // Only the show's own media paces the sequence.  Media started
            // beside it (Play Media on another slot, a companion) followed the
            // same servo, so the sequence slewed toward whichever clock
            // reported last.
            // Not until the sound has been audible for a report.  Until then
            // the sequence running is not this media's: it is held until the
            // media is audible (PlaylistEntryBoth), and the one before it is
            // still playing the end of its own song's sound, which carries on
            // in the output stream ahead of this one's.  Steered toward this
            // media's start, that one held its last frames and left the
            // light timing off for the next sequence's start.
            if (m_drivesShowClock && wasAudible) {
                // The position is in card time when it comes from the output
                // stream; frames go out at the same pace.
                if (m_pwStream) {
                    SetMediaClockRate(m_pwStream->ClockRate());
                }
                CalculateNewChannelOutputDelay(m_mediaOutputStatus->mediaSeconds);
            }

            // Always update total duration — it may be refined for VBR media
            if (effectiveDur > 0) {
                int totalSecs = (int)(effectiveDur / GST_SECOND);
                int newMin = totalSecs / 60;
                int newSec = totalSecs % 60;
                std::lock_guard<std::mutex> lock(MediaOutputStatus::FieldsLock());
                if (newMin != m_mediaOutputStatus->minutesTotal ||
                    newSec != m_mediaOutputStatus->secondsTotal) {
                    m_mediaOutputStatus->minutesTotal = newMin;
                    m_mediaOutputStatus->secondsTotal = newSec;
                    LogDebug(VB_MEDIAOUT, "GStreamer duration: %d:%02d\n", newMin, newSec);
                }
            }

            // Stall watchdog: detect when PipeWire stops consuming data
            // (e.g. HDMI sink unplugged causing combine-stream to block)
            // Skip watchdog near end of media — position naturally stops advancing
            bool nearEnd = (effectiveDur > 0 && (effectiveDur - pos) < GST_SECOND);

            if (pos != m_lastPosition) {
                m_lastPosition = pos;
                m_stallStartMs = 0; // position advancing, clear stall timer
            } else if (nearEnd) {
                // Position at/near end of media — this is natural completion, not a stall.
                // Wait for EOS from the pipeline, or handle it ourselves after a grace period.
                uint64_t now = GetMonotonicTimeMS();
                if (m_stallStartMs == 0) {
                    m_stallStartMs = now;
                } else if ((now - m_stallStartMs) > (STALL_TIMEOUT_MS * 2)) {
                    // EOS should have arrived by now but didn't — force end
                    LogInfo(VB_MEDIAOUT, "GStreamer: media reached end (%.1fs/%.1fs), forcing stop\n",
                            elapsed, (float)effectiveDur / GST_SECOND);
                    m_playing = false;
                    if (m_mediaOutputStatus && OwnsSlotStatus()) {
                        m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
                    }
                    Stopping();
                    Stopped();
                    return 0;
                }
            } else {
                // Position unchanged — start or continue stall timer
                uint64_t now = GetMonotonicTimeMS();
                if (m_stallStartMs == 0) {
                    m_stallStartMs = now;
                    LogDebug(VB_MEDIAOUT, "GStreamer: position stalled at %.1fs, starting watchdog\n", elapsed);
                } else if ((now - m_stallStartMs) > STALL_TIMEOUT_MS) {
                    LogWarn(VB_MEDIAOUT, "GStreamer pipeline stalled for %dms at position %.1fs — "
                            "audio sink may be blocked (HDMI unplugged?). Stopping playback.\n",
                            STALL_TIMEOUT_MS, elapsed);
                    // The cause, when it showed itself, already has its banner.
                    if (!m_reportedFailure.exchange(true, std::memory_order_acq_rel)) {
                        WarningHolder::AddWarningTimeout(MEDIA_FAILURE_WARNING_SECONDS, 30,
                                                        "Playback of " + m_mediaFilename + " stalled and was stopped");
                    }
                    m_playing = false;
                    if (m_mediaOutputStatus && OwnsSlotStatus()) {
                        m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
                    }
                    Stopping();
                    Stopped();
                    return 0;
                }
            }
        } else {
            // Preroll watchdog: position query keeps failing because the
            // pipeline never reached PLAYING.  Normal startup clears this within
            // a fraction of a second (m_wallStartMs gets set on the first valid
            // position).  If we're still here after PREROLL_TIMEOUT_MS the
            // pipeline is wedged in preroll — e.g. the V4L2 HW decoder stopped
            // producing frames after a long video-only loop (issue #2695) so the
            // video sink never prerolls and the whole pipeline stays PAUSED.
            // The regular stall watchdog above can't catch this (it lives inside
            // the havePos branch), so without this check m_playing stays true
            // forever, the playlist never advances, and only a reboot recovers.
            // Force a stop so FinishPlay()/CloseMediaOutput() tears the pipeline
            // down and the playlist can move on to the next item.
            if (m_wallStartMs == 0 && m_playStartMs > 0 &&
                (GetMonotonicTimeMS() - m_playStartMs) > PREROLL_TIMEOUT_MS) {
                if (!GST_OBJECT_FLAG_IS_SET(m_pipeline, GST_ELEMENT_FLAG_SINK)) {
                    // Nothing left to play to: no sound, and no display opened.
                    // That is not the decoder's doing, nor PipeWire's.
                    LogWarn(VB_MEDIAOUT, "GStreamer: no display or sound output could be opened for %s, stopping it\n",
                            m_mediaFilename.c_str());
                    if (!m_reportedFailure.exchange(true, std::memory_order_acq_rel)) {
                        WarningHolder::AddWarningTimeout(MEDIA_FAILURE_WARNING_SECONDS, 30,
                                                        "No display or sound output could be opened for " + m_mediaFilename);
                    }
                } else {
                    LogWarn(VB_MEDIAOUT, "GStreamer pipeline failed to preroll within %dms "
                            "(stuck in PAUSED — HW decoder may have wedged, see issue #2695). "
                            "Forcing stop so the playlist advances.\n", PREROLL_TIMEOUT_MS);
                    bool hwDecoder = PipelineHasHwVideoDecoder(m_pipeline);
                    RecordWedgeEventAndMaybeRestart("pipeline failed to preroll", hwDecoder);
                    // Stopping cancels the start thread's wait for PLAYING, which
                    // was the only place this reached the UI: tell the user here.
                    // A wedged hardware decoder has its own restart and reboot
                    // rungs above.
                    if (!hwDecoder) {
                        WarningHolder::AddWarningTimeout(60, 30, kMediaDidNotStartWarning);
                    }
                }
                m_playing = false;
                if (m_mediaOutputStatus && OwnsSlotStatus()) {
                    m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
                }
                Stopping();
                Stopped();
                return 0;
            }
            LogExcess(VB_MEDIAOUT, "GStreamer position query pending (pipeline not yet PLAYING)\n");
        }
    }

    return m_playing ? 1 : 0;
}

void GStreamerOutput::ProcessMessages() {
    if (!m_bus)
        return;

    GstMessage* msg;
    while ((msg = gst_bus_pop(m_bus)) != nullptr) {
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_EOS:
            LogDebug(VB_MEDIAOUT, "GStreamer: End of stream\n");
            if (m_loopCount > 0 || m_loopCount == -1) {
                // Loop: seek back to beginning
                if (m_loopCount > 0)
                    m_loopCount--;
                EndTimelineShift();
                gst_element_seek_simple(m_pipeline, GST_FORMAT_TIME,
                                        (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                                        0);
                LogDebug(VB_MEDIAOUT, "GStreamer: Looping (remaining: %d)\n", m_loopCount);
            } else {
                m_playing = false;
                if (m_mediaOutputStatus && OwnsSlotStatus()) {
                    m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
                }
                Stopping();
                Stopped();
            }
            break;

        case GST_MESSAGE_ERROR: {
            GError* err;
            gchar* debug;
            gst_message_parse_error(msg, &err, &debug);
            LogErr(VB_MEDIAOUT, "GStreamer error: %s\n", err->message);
            LogDebug(VB_MEDIAOUT, "GStreamer debug: %s\n", debug ? debug : "(none)");
            g_error_free(err);
            g_free(debug);
            m_playing = false;
            if (m_mediaOutputStatus && OwnsSlotStatus()) {
                m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
            }
            Stopping();
            Stopped();
            break;
        }

        case GST_MESSAGE_STATE_CHANGED: {
            if (GST_MESSAGE_SRC(msg) == GST_OBJECT(m_pipeline)) {
                GstState oldState, newState, pending;
                gst_message_parse_state_changed(msg, &oldState, &newState, &pending);
                LogDebug(VB_MEDIAOUT, "GStreamer state: %s -> %s\n",
                         gst_element_state_get_name(oldState),
                         gst_element_state_get_name(newState));
                if (newState == GST_STATE_PLAYING) {
                    Playing();
                }
            }
            break;
        }

        default:
            break;
        }
        gst_message_unref(msg);
    }
}

// What a playback error says is wrong with the file, or nullptr when it isn't
// the file's fault.  STREAM_ERROR_FAILED ("Internal data stream error") is left
// out: a demuxer posts it when anything downstream fails, a sink included.
static const char* MediaFileFault(GstMessage* msg, const GError* err, bool audioOnly) {
    GstElement* src = GST_IS_ELEMENT(GST_MESSAGE_SRC(msg)) ? GST_ELEMENT(GST_MESSAGE_SRC(msg)) : nullptr;
    GstElementFactory* f = src ? gst_element_get_factory(src) : nullptr;
    const char* factory = f ? GST_OBJECT_NAME(f) : "";
    if (err->domain == GST_STREAM_ERROR) {
        switch (err->code) {
        case GST_STREAM_ERROR_CODEC_NOT_FOUND:
            return "it uses a format this device can't decode";
        case GST_STREAM_ERROR_DECODE: {
            // A hardware decoder's own fault (issue #2695) is not the file's.
            const char* klass = f ? gst_element_factory_get_metadata(f, GST_ELEMENT_METADATA_KLASS) : nullptr;
            if (strncmp(factory, "v4l2", 4) == 0 || (klass && strstr(klass, "Hardware"))) {
                return nullptr;
            }
            return "the file looks damaged or is not a media file";
        }
        case GST_STREAM_ERROR_TYPE_NOT_FOUND:
        case GST_STREAM_ERROR_WRONG_TYPE:
        case GST_STREAM_ERROR_DEMUX:
        case GST_STREAM_ERROR_FORMAT:
            return "the file looks damaged or is not a media file";
        default:
            return nullptr;
        }
    }
    // The audio-only pipeline's missing plug-in is the no-audio case, not this.
    if (err->domain == GST_CORE_ERROR && err->code == GST_CORE_ERROR_MISSING_PLUGIN && !audioOnly) {
        return "it uses a format this device can't decode";
    }
    if (err->domain == GST_RESOURCE_ERROR && strcmp(factory, "filesrc") == 0) {
        return "the file could not be read";
    }
    return nullptr;
}

// A sink's message is often just "general resource error"; the reason is the
// last line of its debug text ("drmModeSetPlane failed: No space left on device (28)").
std::string GStreamerOutput::ErrorReason(const GError* err, const gchar* debug) {
    std::string d = debug ? debug : "";
    while (!d.empty() && isspace((unsigned char)d.back())) {
        d.pop_back();
    }
    size_t nl = d.find_last_of('\n');
    if (nl != std::string::npos && nl + 1 < d.size()) {
        return d.substr(nl + 1);
    }
    return err->message ? err->message : "unknown error";
}

void GStreamerOutput::ReportFileFailure(const char* what, const std::string& reason) {
    if (m_reportedFailure.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    WarningHolder::AddWarningTimeout(MEDIA_FAILURE_WARNING_SECONDS, 30,
                                    "Can't play " + m_mediaFilename + ": " + what + " (" + reason + ")");
}

// Keyed on the display and the reason, not the file, so a playlist of videos
// failing the same way shares one banner.
void GStreamerOutput::ReportVideoOutputFailure(const char* sinkName, const std::string& reason) {
    if (m_reportedFailure.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::string display;
    std::string warning;
#ifdef PLATFORM_OSX
    display = "the video window";
#else
    std::string cardPath = m_hdmiCardPath;
    int connectorId = m_hdmiConnectorId;
    if (strncmp(sinkName, "dkms_", 5) == 0) {
        int connId = atoi(sinkName + 5);
        auto it = m_dkmsConnectorNames.find(connId);
        display = (it != m_dkmsConnectorNames.end() && !it->second.empty()) ? it->second
                                                                             : "display connector " + std::to_string(connId);
        auto card = m_dkmsCardPaths.find(connId);
        cardPath = card != m_dkmsCardPaths.end() ? card->second : "";
        connectorId = connId;
    } else {
        display = m_videoOut;
        if (display == "--HDMI--" || display == "--hdmi--" || display == "HDMI") {
            display = "HDMI-A-1";
        }
    }
    // One cause of ENOSPC that FPP can name, with the setting that avoids it.
    warning = VideoOutputManager::AspectMismatchWarning(display, cardPath, connectorId, reason);
#endif
    if (warning.empty()) {
        warning = "Video output to " + display + " failed (" + reason + ")";
    }
    WarningHolder::AddWarningTimeout(MEDIA_FAILURE_WARNING_SECONDS, 74, warning); // Display Refused Video
}

GstBusSyncReply GStreamerOutput::BusSyncHandler(GstBus* bus, GstMessage* msg, gpointer userData) {
    // Everything this handler doesn't act on is dropped without touching the
    // output.  Passing it on queued it on the bus for Process() to pop, and
    // nothing calls Process() for Play Media with no playlist running: every
    // tag, QoS, state-change and stream-status message piled up there for the
    // whole of the media, a looping video's indefinitely.  Of the state
    // changes, only the pipeline's own matter -- it is the one source on its
    // bus with no parent.
    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_EOS:
    case GST_MESSAGE_ERROR:
        break;
    case GST_MESSAGE_STATE_CHANGED:
        if (!GST_MESSAGE_SRC(msg) || GST_OBJECT_PARENT(GST_MESSAGE_SRC(msg))) {
            gst_message_unref(msg);
            return GST_BUS_DROP;
        }
        break;
    default:
        gst_message_unref(msg);
        return GST_BUS_DROP;
    }

    // An EOS or error marks the output idle below, and the playlist can then
    // destroy it from the main thread while this call is still running.  The
    // scope holds Close() off until the call returns.
    BusCallbackScope scope(userData);
    GStreamerOutput* self = scope.self;
    if (!self)
        return GST_BUS_PASS;

    switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_EOS:
        LogDebug(VB_MEDIAOUT, "GStreamer sync: End of stream\n");
        if (self->m_loopCount > 0 || self->m_loopCount == -1) {
            if (self->m_loopCount > 0)
                self->m_loopCount--;
            ScheduleLoopSeek(scope.guard);
            LogDebug(VB_MEDIAOUT, "GStreamer sync: Looping (remaining: %d)\n", self->m_loopCount);
        } else {
            // When the last of the sound is heard, as the output stream
            // measures it.  Read now, before the stream lays silence behind it
            // for the next track.
            if (self->m_feedsStream) {
                int64_t queued = PipeWireOutputStream::QueuedAheadNsForSlot(self->m_streamSlot);
                if (queued >= 0) {
                    self->m_soundEndMs = GetMonotonicTimeMS() + (uint64_t)(queued / 1000000);
                }
            }
            // Detach AES67 inline branches so the standalone pipeline
            // resumes sending — EOS means no more data will flow through
            // the tee, so the inline branch is useless.
#ifdef HAS_AES67_GSTREAMER
            self->DetachAES67Branches();
#endif
            self->m_playing = false;
            if (self->m_mediaOutputStatus && self->OwnsSlotStatus()) {
                self->m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
            }
            self->Stopping();
            self->Stopped();
        }
        gst_message_unref(msg);
        return GST_BUS_DROP;

    case GST_MESSAGE_ERROR: {
        GError* err;
        gchar* debug;
        gst_message_parse_error(msg, &err, &debug);

        if (self->m_prepared.load()) {
            // Prepared and waiting while another track plays: the slot's
            // status and the callbacks are that track's.  Start() builds this
            // one again, and reports whatever fails then.
            LogWarn(VB_MEDIAOUT, "GStreamer: prepared %s failed (%s); it will be built again when it starts\n",
                    self->m_mediaFilename.c_str(), err && err->message ? err->message : "unknown error");
            self->m_pipelineFailed = true;
            g_error_free(err);
            g_free(debug);
            gst_message_unref(msg);
            return GST_BUS_DROP;
        }

        // Identify which element produced the error
        const gchar* srcName = GST_MESSAGE_SRC(msg) ?
            GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)) : "unknown";

        // AES67 inline RTP branch elements are named "aes67_*".
        // Errors from these branches (e.g. network issues, PipeWire
        // disconnects) should NOT stop media playback.
        // Video PipeWire sink errors ("pwvideosink") are always non-fatal
        // because kmssink is the primary video output — the pipewiresink
        // is a secondary tee branch for PipeWire graph visibility only.
        bool isAES67Branch = (strncmp(srcName, "aes67_", 6) == 0);
        bool isVideoPWSink = (strcmp(srcName, "pwvideosink") == 0);
        // Direct kmssink branches (dkms_*) may fail if a display is
        // disconnected during playback — treat as non-fatal.
        bool isDirectKmsSink = (strncmp(srcName, "dkms_", 5) == 0);

        // A file with nothing decodable to feed the audio-only pipeline fails
        // here, and the raw GStreamer wording is actively misleading: decodebin
        // reports its autoplug failure as "your installation is missing a
        // plug-in" (nothing is missing -- there is simply no audio to plug), and
        // the demuxer then follows with a generic "Internal data stream error".
        // A video-only clip played on an item whose video output is disabled or
        // whose display is unplugged lands exactly here, so say what actually
        // happened and what to do about it.  Everything else keeps the raw
        // message -- this only claims the case it can prove, which is that
        // decodebin never produced an audio pad.
        // "No audio pad yet" is not on its own evidence that the file has no
        // audio: anything that fails before decodebin gets that far leaves the
        // flag clear too.  Stopping PipeWire under a running fppd and playing a
        // plain WAV does exactly that -- pwsink errors first, and blaming the
        // file for an audio-backend outage is a worse lie than the one being
        // fixed.  So the source has to be the decode chain as well.
        bool errorFromDecoder = false;
        for (GstObject* o = GST_MESSAGE_SRC(msg); o; o = GST_OBJECT_PARENT(o)) {
            const gchar* n = GST_OBJECT_NAME(o);
            if (n && strcmp(n, "decoder") == 0) {
                errorFromDecoder = true;
                break;
            }
        }
        // A damaged file is not one with no audio, nor is the follow-on error after it.
        const char* fileFault = MediaFileFault(msg, err, self->m_audioOnlyPipeline);
        if (self->m_audioOnlyPipeline && errorFromDecoder && !fileFault &&
            !self->m_reportedFailure.load(std::memory_order_acquire) &&
            !self->m_sawAudioPad.load(std::memory_order_acquire)) {
            if (!self->m_reportedNoAudio.exchange(true, std::memory_order_acq_rel)) {
                LogErr(VB_MEDIAOUT,
                       "GStreamer: '%s' has no playable audio stream, and no video output is "
                       "configured for it, so there is nothing to play.  If this is a video-only "
                       "file, set the item's Video Output to a connected display; FPP falls back to "
                       "audio-only whenever the chosen display is disabled or unplugged.\n",
                       self->m_mediaFilename.c_str());
                WarningHolder::AddWarningTimeout(60, 30,
                                                "No playable audio in " + self->m_mediaFilename +
                                                    " and no video output — nothing to play");
                LogDebug(VB_MEDIAOUT, "GStreamer no-audio underlying error (src=%s): %s\n",
                         srcName, err->message);
#ifdef HAS_AES67_GSTREAMER
                self->DetachAES67Branches();
#endif
                self->m_playing = false;
                if (self->m_mediaOutputStatus && self->OwnsSlotStatus()) {
                    self->m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
                }
                self->Stopping();
                self->Stopped();
            } else {
                // The demuxer's follow-on error describes the same event; logging
                // it again reads as a second, unrelated failure.
                LogDebug(VB_MEDIAOUT, "GStreamer no-audio follow-on error (src=%s): %s\n",
                         srcName, err->message);
            }
        } else if (isAES67Branch || isVideoPWSink || isDirectKmsSink) {
            std::string reason = ErrorReason(err, debug);
            LogWarn(VB_MEDIAOUT, "GStreamer non-fatal error (src=%s) playing %s: %s\n",
                    srcName, self->m_mediaFilename.c_str(), reason.c_str());
            if (isDirectKmsSink) {
                self->ReportVideoOutputFailure(srcName, reason);
            }
            // Logging it as non-fatal isn't enough: the sink is about to
            // return GST_FLOW_ERROR, which travels back through its queue to
            // the tee and the demuxer, and that ends the media.  This runs on
            // the sink's streaming thread before it returns, so cutting the
            // branch off at the tee here gets in ahead of that.
            if ((isVideoPWSink || isDirectKmsSink) && GST_IS_ELEMENT(GST_MESSAGE_SRC(msg))) {
                self->CutFailedBranch(GST_ELEMENT(GST_MESSAGE_SRC(msg)));
            }
            LogDebug(VB_MEDIAOUT, "GStreamer AES67 branch debug: %s\n",
                     debug ? debug : "(none)");
        } else {
            bool primaryVideoSink = strcmp(srcName, "kmsvideosink") == 0;
            std::string reason = (primaryVideoSink || (fileFault && err->domain == GST_CORE_ERROR))
                                     ? ErrorReason(err, debug)
                                     : std::string(err->message ? err->message : "unknown error");
            LogErr(VB_MEDIAOUT, "GStreamer sync error (src=%s): %s\n", srcName, reason.c_str());
            LogDebug(VB_MEDIAOUT, "GStreamer sync debug: %s\n", debug ? debug : "(none)");
            if (fileFault) {
                self->ReportFileFailure(fileFault, reason);
            } else if (primaryVideoSink) {
                self->ReportVideoOutputFailure(srcName, reason);
            }
#ifdef HAS_AES67_GSTREAMER
            self->DetachAES67Branches();
#endif
            self->m_playing = false;
            if (self->m_mediaOutputStatus && self->OwnsSlotStatus()) {
                self->m_mediaOutputStatus->status = MEDIAOUTPUTSTATUS_IDLE;
            }
            self->Stopping();
            self->Stopped();
        }

        g_error_free(err);
        g_free(debug);
        gst_message_unref(msg);
        return GST_BUS_DROP;
    }

    case GST_MESSAGE_STATE_CHANGED: {
        if (GST_MESSAGE_SRC(msg) == GST_OBJECT(self->m_pipeline)) {
            GstState oldState, newState, pending;
            gst_message_parse_state_changed(msg, &oldState, &newState, &pending);
            LogDebug(VB_MEDIAOUT, "GStreamer sync state: %s -> %s\n",
                     gst_element_state_get_name(oldState),
                     gst_element_state_get_name(newState));
            if (newState == GST_STATE_PLAYING) {
                self->Playing();
            }
        }
        gst_message_unref(msg);
        return GST_BUS_DROP;
    }

    default:
        gst_message_unref(msg);
        return GST_BUS_DROP;
    }
}

// Read a single "<Key>: <N> kB" line from /proc/meminfo.  Returns -1 if the
// key isn't present.  Small and self-contained on purpose — mirrors the
// CmaFree check VideoOutputManager::StartConsumer does before launching an
// HDMI consumer, generalized to whichever key is asked for.
static long ReadMeminfoKB(const char* key) {
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f)
        return -1;
    char line[256];
    long kb = -1;
    size_t keyLen = strlen(key);
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, keyLen) == 0 && line[keyLen] == ':') {
            sscanf(line + keyLen + 1, "%ld", &kb);
            break;
        }
    }
    fclose(f);
    return kb;
}

int GStreamerOutput::Close(void) {
    LogDebug(VB_MEDIAOUT, "GStreamerOutput::Close()\n");

    // Leave the slot table before anything is torn down.  The slot manager
    // calls Process(), SeekTo() and SetVolume() through its pointer under its
    // own lock, so this waits out any such call and makes it the last: from
    // here on nothing can reach this output that way while it is dismantled
    // or freed.  The slot itself (status, KMS gate) is cleared at the end.
    StreamSlotManager::Instance().DetachOutput(m_streamSlot, this);

    std::lock_guard<std::recursive_mutex> opLock(m_opMutex);
    DetachCallbacks();
    m_prepared = false;

    // Neither for a prepared output thrown away unplayed (the delay lines
    // and sends carry the track that is playing), nor for one whose sound
    // the next track carries on from: its tail is still on its way out.
    bool flushTail = m_claimedSlot && !(m_pwStream && PipeWireOutputStream::SlotMayCarryOn(m_streamSlot));
    if (m_pipeline && flushTail) {
        // Flush PipeWire filter-chain delay buffers: a delayed group
        // member's chain still holds the end of this track (see
        // FlushPipeWireDelayBuffers()).  Detached, so Close() doesn't wait.
        FlushPipeWireDelayBuffers();

        // Flush AES67 send pipelines — drop a few buffers to discard
        // tail-end audio from the ending track.  The Start()-time flush
        // is the primary protection; this Close() flush is supplementary
        // for cases where Close→Start is very fast (back-to-back tracks).
#ifdef HAS_AES67_GSTREAMER
        if (AES67Manager::INSTANCE.IsActive()) {
            AES67Manager::INSTANCE.FlushSendPipelines();
        }
#endif
    }
    if (m_pipeline) {

        // Stop() handles shutdown flag, appsink/bus cleanup, AES67 detach,
        // and the pipeline state change.
        Stop();

        // Restore overlay model state if we enabled it
        if (m_wasOverlayDisabled) {
            std::lock_guard<std::mutex> lock(m_videoOverlayModelLock);
            if (m_videoOverlayModel) {
                m_videoOverlayModel->setState(PixelOverlayState(PixelOverlayState::Disabled));
            }
            m_wasOverlayDisabled = false;
        }

        if (m_appsink) {
            gst_object_unref(m_appsink);
            m_appsink = nullptr;
        }
        if (m_videoAppsink) {
            gst_object_unref(m_videoAppsink);
            m_videoAppsink = nullptr;
        }
        if (m_volume) {
            gst_object_unref(m_volume);
            m_volume = nullptr;
        }
        if (m_bus) {
            gst_object_unref(m_bus);
            m_bus = nullptr;
        }
        // Stop()'s asynchronous teardown has already handed the pipeline off.
        if (m_pipeline) {
            gst_object_unref(m_pipeline);
            m_pipeline = nullptr;
        }
    }
    // Branches cut off but not yet removed go down with the pipeline; only
    // our refs on them are left to drop, before the planes are returned below.
    ReleaseFailedBranches();

    // Hand back the DRM leases this pipeline's kmssinks ran on, which also
    // returns their planes.  Must run after gst_object_unref(m_pipeline)
    // above: the kmssinks are destroyed by that unref, and closing a lease
    // under a live one is undefined.  Closing it is also what frees any GEM
    // handles or framebuffers a kmssink failed to release.  Runs outside the
    // `if (m_pipeline)` guard so a Start() that failed after taking a lease
    // still gives it back.
    //
    // EXCEPT after an abandoned (wedged) teardown: the pipeline and its
    // kmssinks are still alive on the reaper thread and still using these.
    // Leak them with the pipeline; the restart once teardowns pile up
    // (STUCK_TEARDOWN_RESTART_LIMIT) bounds the loss.
    if (!m_teardownAbandoned) {
        for (DrmCards::Lease& lease : m_drmLeases) {
            DrmCards::ReleaseLease(lease);
        }
        // The connectors are free again: what stood aside for this video
        // (a camera group on the same display) comes back.
        for (int connectorId : m_mediaConnectors) {
            VideoOutputManager::Instance().ReleaseConnectorFromMedia(connectorId);
        }
    }
    m_drmLeases.clear();
    m_mediaConnectors.clear();
    ReleaseDisplay();

    // Clean up video overlay state
    // The frame state is shared with the sample callback (m_videoFrameMutex)
    // and the channel output thread's overlay push (m_videoFrameMutex for the
    // frame, m_videoOverlayModelLock for the delivery count), so it is reset
    // under the same locks, one at a time.
    uint64_t framesReceived;
    uint64_t framesDelivered;
    {
        std::lock_guard<std::mutex> lock(m_videoFrameMutex);
        framesReceived = m_videoFramesReceived;
        m_videoFrameReady = false;
        m_videoFramesReceived = 0;
    }
    {
        std::lock_guard<std::mutex> lock(m_videoOverlayModelLock);
        framesDelivered = m_videoFramesDelivered;
        m_videoFramesDelivered = 0;
    }
    if (framesReceived > 0 || framesDelivered > 0) {
        LogDebug(VB_MEDIAOUT, "GStreamer video overlay stats: %lu frames received, %lu delivered\n",
                (unsigned long)framesReceived, (unsigned long)framesDelivered);
    }
    m_hasVideoStream = false;
    m_feedVideoLeadS = 0.06;
    m_feedSeekTimesMs.clear();
    m_feedSeekGaveUp = false;
    m_audioChain = nullptr;
    m_videoChain = nullptr;
    m_kmssink = nullptr;     // owned by pipeline bin, already freed
    m_wantHDMI = false;
#ifdef PLATFORM_OSX
    if (m_macVideoWindow) {
        // Deferred, and cancelled if the next item opens it again.
        MacOSHideVideoWindowSoon(m_streamSlot);
    }
#endif
    m_macVideoWindow = false;

    // Consumers already stopped before pipeline NULL; just clear state
    m_videoPipeWireRouting = false;
    m_pwVideoSinkName.clear();

    // Remove model listener
    if (!m_videoOut.empty() && m_videoOut != "--Disabled--") {
        PixelOverlayManager::INSTANCE.removeModelListener(m_videoOut, OverlayListenerId());
    }
    // Deregister before taking m_videoOverlayModelLock: ProcessVideoOverlay()
    // walks the registry and then takes that lock, so acquiring them in the
    // other order here would be a lock inversion.
    {
        std::lock_guard<std::mutex> lock(m_overlayOutputsLock);
        m_overlayOutputs.erase(std::remove(m_overlayOutputs.begin(), m_overlayOutputs.end(), this),
                               m_overlayOutputs.end());
    }
    {
        std::lock_guard<std::mutex> lock(m_videoOverlayModelLock);
        m_videoOverlayModel = nullptr;
    }

    {
        // If we're closing the WLED tap owner, hand it to another active slot
        // (prefer slot 1).  The candidate is found before taking the tap lock
        // so the slot manager's lock is never taken under it.
        GStreamerOutput* next = nullptr;
        for (int s = 1; s <= StreamSlotManager::MAX_SLOTS; s++) {
            if (s == m_streamSlot) continue;
            GStreamerOutput* other = StreamSlotManager::Instance().GetActiveOutput(s);
            if (other && other != this && other->m_playing) {
                next = other;
                break;
            }
        }
        std::lock_guard<std::mutex> lock(s_sampleMutex);
        if (m_currentInstance == this) {
            SetSampleTapOwnerLocked(next);
        }
    }

    // Deregister from StreamSlotManager (only if we still own the slot --
    // see ClearSlot()'s ownership check).
    StreamSlotManager::Instance().ClearSlot(m_streamSlot, this);

    // Per-track CMA trend line -- after every Close() of a video output (not
    // just when m_pipeline was set), including failed-Start cycles, so a slow
    // leak can be correlated with build/teardown count instead of only track
    // count.  Not for sound: it uses no CMA, and a Pi with RAM to spare lends
    // CMA to page cache, so CmaFree after an mp3 only follows the cache.
    // At info only when free CMA reaches a new low by a MB or more: a leak
    // still shows as a run of those, and a show looping one clip all night
    // doesn't write a line to the SD card at every pass.
    if (!m_videoOut.empty() && m_videoOut != "--Disabled--") {
        static std::atomic<long> lowestFreeKB{ LONG_MAX };
        long cmaFreeKB = ReadMeminfoKB("CmaFree");
        long cmaTotalKB = ReadMeminfoKB("CmaTotal");
        long lowest = lowestFreeKB.load();
        if (cmaFreeKB >= 0 && cmaFreeKB + 1024 <= lowest && lowestFreeKB.compare_exchange_strong(lowest, cmaFreeKB)) {
            LogInfo(VB_MEDIAOUT, "GStreamer: post-close CmaFree=%ld kB / CmaTotal=%ld kB (lowest yet)\n", cmaFreeKB, cmaTotalKB);
        } else {
            LogDebug(VB_MEDIAOUT, "GStreamer: post-close CmaFree=%ld kB / CmaTotal=%ld kB\n", cmaFreeKB, cmaTotalKB);
        }
    }
    TrimHeapSoon();

    return 1;
}

int GStreamerOutput::IsPlaying(void) {
    return m_playing ? 1 : 0;
}

int GStreamerOutput::AdjustSpeed(float masterMediaPosition) {
    std::unique_lock<std::recursive_mutex> opLock(m_opMutex, std::try_to_lock);
    if (!opLock.owns_lock() || !m_pipeline || !m_allowSpeedAdjust)
        return 1;

    // Nothing below may touch a pipeline that has never produced a position:
    // both branches that act on a large diff issue a *synchronous* seek, and a
    // seek into a pipeline still stuck in preroll blocks the calling thread
    // forever inside the wedged sink.  This runs on the main loop (MultiSync
    // ProcessControlPacket -> UpdateMasterMediaPosition) while holding
    // mediaOutputLock, so that block takes the whole player down: no sync
    // packets, no status, no `fpp` commands, and "Restart FPPD" never even gets
    // read (issue #2727 -- confirmed 2026-07-29 on FPPv4-3, main thread parked
    // on a PipeWire mutex with the pipeline still ASYNC).  Sitting out the
    // sync until preroll completes is free: the preroll watchdog in Process()
    // tears a genuinely wedged pipeline down and the playlist advances.
    if (m_wallStartMs == 0) {
        LogDebug(VB_MEDIAOUT, "GStreamer: skipping speed adjust, pipeline has not prerolled yet (master %0.3f)\n",
                 masterMediaPosition);
        return 1;
    }

    // Can't adjust speed if not playing yet
    if (m_mediaOutputStatus->mediaSeconds < 0.01f) {
        LogDebug(VB_MEDIAOUT, "GStreamer: Can't adjust speed if not playing yet (%0.3f/%0.3f)\n",
                 masterMediaPosition, m_mediaOutputStatus->mediaSeconds);
        return 1;
    }
    if (m_mediaOutputStatus->mediaSeconds > 1 && m_mediaOutputStatus->status == MEDIAOUTPUTSTATUS_IDLE) {
        LogDebug(VB_MEDIAOUT, "GStreamer: Can't adjust speed if beyond end of media (%0.3f/%0.3f)\n",
                 masterMediaPosition, m_mediaOutputStatus->mediaSeconds);
        return 1;
    }

    if (m_pwStream && m_pwFeed) {
        return AdjustFeedSpeed(masterMediaPosition);
    }

    float rate = m_currentRate;

    if (m_lastRates.empty()) {
        // Preload rate list with normal (1.0) rate
        m_lastRates.push_back(1.0f);
        m_lastRatesSum = 1.0f;
    }

    int rawdiff = (int)(m_mediaOutputStatus->mediaSeconds * 1000) - (int)(masterMediaPosition * 1000);
    int diff = rawdiff;
    int sign = 1;
    if (diff < 0) {
        sign = -1;
        diff = -diff;
    }

    if ((m_mediaOutputStatus->mediaSeconds < 1) || (diff > 3000)) {
        LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tMaster: %0.3f  Local: %0.3f  Rate: %0.3f\n",
                 rawdiff, masterMediaPosition, m_mediaOutputStatus->mediaSeconds, m_currentRate);
    } else {
        LogExcess(VB_MEDIAOUT, "GStreamer Diff: %d\tMaster: %0.3f  Local: %0.3f  Rate: %0.3f\n",
                  rawdiff, masterMediaPosition, m_mediaOutputStatus->mediaSeconds, m_currentRate);
    }

    pushDiff(rawdiff, m_currentRate);

    // Sign-flip detection: if diff sign flipped and we're not at normal speed,
    // reset to 1.0 to avoid oscillation
    int oldSign = m_lastDiff < 0 ? -1 : 1;
    if ((oldSign != sign) && (m_lastDiff != 0) && (m_currentRate != 1.0f)) {
        LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tFlipped, reset speed to normal\t(%0.3f)\n", rawdiff, 1.0f);
        ApplyRate(1.0f);
        // Reset rate average list to 1.0
        m_lastRates.clear();
        m_lastRates.push_back(1.0f);
        m_lastRatesSum = 1.0f;
        m_currentRate = 1.0f;
        m_rateDiff = 0;
        m_lastDiff = rawdiff;
        return 1;
    }

    if (diff < 30) {
        // Close enough — return to normal rate
        if (m_currentRate != 1.0f) {
            rate = 1.0f;
            LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tVery close, use normal rate\t(%0.3f)\n", rawdiff, rate);
            ApplyRate(rate);
            m_lastRates.push_back(rate);
            m_lastRatesSum += rate;
            while ((int)m_lastRates.size() > RATE_AVERAGE_COUNT) {
                m_lastRatesSum -= m_lastRates.front();
                m_lastRates.pop_front();
            }
            m_currentRate = rate;
            m_rateDiff = 0;
            m_lastDiff = rawdiff;
        }
        return 1;
    } else if (diff > 10000) {
        // More than 10 seconds off — jump to the master position
        gint64 pos_ns = (gint64)(masterMediaPosition * GST_SECOND);
        LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tVery far, jumping to: %0.3f\t(currently at %0.3f)\n",
                 rawdiff, masterMediaPosition, m_mediaOutputStatus->mediaSeconds);
        if (!m_pwSinkStreamId.empty() && m_currentRate != 1.0f) {
            // The seek's rate of 1 doesn't reach the clock or the stream.
            ApplyRate(1.0f);
        }
        EndTimelineShift();
        gst_element_seek(m_pipeline, 1.0, GST_FORMAT_TIME,
                         (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                         GST_SEEK_TYPE_SET, pos_ns, GST_SEEK_TYPE_NONE, 0);
        m_lastRates.clear();
        m_lastRates.push_back(1.0f);
        m_lastRatesSum = 1.0f;
        m_currentRate = 1.0f;
        m_rateDiff = 0;
        m_lastDiff = -1; // after seeking, assume slightly behind master
        return 1;
    } else if (diff < 100) {
        // Very close — could be transient; delay one cycle
        if (!m_lastDiff) {
            LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tVery close but could be transient, wait till next time\n", rawdiff);
            m_lastDiff = rawdiff;
            return 1;
        }
    }

    // Calculate proportional rate adjustment
    float rateDiffF = (float)diff;
    if (m_mediaOutputStatus->mediaSeconds > 10) {
        rateDiffF /= 100.0f;
        if (rateDiffF > 10.0f)
            rateDiffF = 10.0f;
    } else {
        // In first 10 seconds, use larger rate changes to sync faster
        rateDiffF /= 50.0f;
        if (rateDiffF > 20.0f)
            rateDiffF = 20.0f;
    }

    rateDiffF *= sign;
    int rateDiffI = (int)std::round(rateDiffF);

    LogExcess(VB_MEDIAOUT, "GStreamer Diff: %d\trateDiffI: %d  m_rateDiff: %d\n", rawdiff, rateDiffI, m_rateDiff);

    if (rateDiffI < m_rateDiff) {
        for (int r = rateDiffI; r < m_rateDiff; r++) {
            rate = rate * 1.02f;
        }
        LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tSpeedUp  %0.3f/%0.3f [goal/current]\n", rawdiff, rate, m_currentRate);
    } else if (rateDiffI > m_rateDiff) {
        for (int r = rateDiffI; r > m_rateDiff; r--) {
            rate = rate * 0.98f;
        }
        LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tSlowDown %0.3f/%0.3f [goal/current]\n", rawdiff, rate, m_currentRate);
    } else {
        // No rate change needed
        LogExcess(VB_MEDIAOUT, "GStreamer Diff: %d\tno rate change\n", rawdiff);
        return 1;
    }

    // Add to rate history for running average
    m_lastRates.push_back(rate);
    m_lastRatesSum += rate;
    if ((int)m_lastRates.size() > RATE_AVERAGE_COUNT) {
        m_lastRatesSum -= m_lastRates.front();
        m_lastRates.pop_front();
    }

    // Cross-unity check: if rate crossed 1.0, reset to 1.0
    if (((rate > 1.0f) && (m_currentRate < 1.0f)) || ((rate < 1.0f) && (m_currentRate > 1.0f))) {
        rate = 1.0f;
        m_rateDiff = 0;
    }

    LogExcess(VB_MEDIAOUT, "GStreamer Diff: %d\toldDiff: %d\tnewRate: %0.3f oldRate: %0.3f avgRate: %0.3f rateSum: %0.3f/%d\n",
              rawdiff, m_lastDiff, m_lastRates.back(), m_currentRate, rate, m_lastRatesSum, (int)m_lastRates.size());

    // Clamp rate to safe range
    if (rate > 2.0f)
        rate = 2.0f;
    if (rate < 0.5f)
        rate = 0.5f;

    // Only apply if rate changed by > 0.001
    if ((int)(rate * 1000) != (int)(m_currentRate * 1000)) {
        LogDebug(VB_MEDIAOUT, "GStreamer Diff: %d\tApplyRate\t(%0.3f)\n", rawdiff, rate);
        ApplyRate(rate);
        m_currentRate = rate;
        if (rate == 1.0f) {
            m_rateDiff = 0;
        } else {
            m_rateDiff = rateDiffI;
        }
    }

    m_lastDiff = rawdiff;
    return 1;
}

// A remote holding its copy of the show audio to the master, when that audio
// plays through the slot's persistent output stream.
//
// AdjustSpeed()'s rate seeks never moved the sound there.  The stream plays at
// the card's fixed rate, so a pipeline sped up 2% only handed it audio faster
// than the card took it: the surplus queued where neither the position nor
// the card's delay shows it, and the remote settled ~0.6 s behind the master
// while reporting itself in sync (slowing down starved the stream instead).
// And mp3 and FLAC -- most shows -- refuse instant rate changes outright
// (GstBaseParse), so every adjustment was a flushing seek.
//
// Here the speed is the stream's feed speed: the feed clock runs that much
// faster or slower and the stream resamples to the card's rate, so the media
// really plays faster or slower (PipeWireOutputStream::SetFeedSpeed()).  A
// PI servo on the error holds it, within +-0.5% (under 9 cents of pitch;
// card-to-card drift needs well under 0.1%).  An error too big to slew away
// in a few seconds -- a remote starting late, a missed sync -- is one
// accurate seek to where the master will be once the seek is heard, aimed
// using what earlier seeks took.
//
// Every decision is made on the lowest reading of the last two seconds, not
// the latest (FeedSyncWindow): a late sync packet can only make this remote
// look ahead, so one alone never seeks, never moves the servo, and never
// teaches the next seek its aim.  An error the window agrees on is acted on
// as before -- behind at once, ahead once two seconds of packets say so.
int GStreamerOutput::AdjustFeedSpeed(float masterMediaPosition) {
    constexpr double kResyncS = 0.050;        // beyond this, seek rather than slew
    constexpr double kMaxSpeedOffset = 0.005; // +-0.5%
    constexpr double kKp = 0.1;               // per second of error
    constexpr double kKi = kKp * kKp / 4;     // critically damped
    constexpr uint64_t kResyncSettleMs = 2000;
    // Video (see m_feedVideoLeadS): a seek costs the picture up to seconds and
    // lands within a few hundred ms at best, so seek only for a real error,
    // let the servo take a wider range to close the rest, and stop seeking
    // after kMaxSeeks in kSeekWindowMs.
    constexpr double kVideoResyncS = 0.300;
    constexpr double kVideoMaxSpeedOffset = 0.02; // +-2% while far off
    constexpr double kVideoMaxLeadS = 0.5;
    constexpr double kDefaultLeadS = 0.06;
    constexpr size_t kMaxSeeks = 3;
    constexpr uint64_t kSeekWindowMs = 20000;
    const bool video = m_hasVideoStream;
    double& leadS = video ? m_feedVideoLeadS : s_feedResyncLeadS;

    uint64_t now = GetMonotonicTimeMS();
    // Where the sound is now, as Process() reports it (what the feed has
    // handed over, less the card's queue) -- but read now: the last
    // Process() can be tens of ms old on a remote, which made every error
    // reading tens of ms off.
    //
    // Backed up by what Process() last measured, as Process() does: the card
    // queue estimate alone isn't what the master's position (or this one's
    // own reports) are measured by, and at the first song after the card had
    // suspended it isn't known at all.
    double local = m_mediaOutputStatus->mediaSeconds;
    gint64 pos = 0;
    if (gst_element_query_position(m_pwFeed, GST_FORMAT_TIME, &pos) && pos >= 0) {
        int64_t latNs;
        if (m_measuredLatMs != 0 && now - m_measuredLatMs < 1000) {
            latNs = m_measuredLatNs;
        } else {
            bool notRunning = false;
            latNs = AudioSinkLatencyNs(&notRunning);
            if (notRunning) {
                latNs = pos;
            }
        }
        local = std::max(0.0, (double)(pos - latNs) / GST_SECOND - mediaOffset);
    }
    double raw = local - masterMediaPosition;  // > 0: this remote is ahead

    if (m_feedResyncMs && now - m_feedResyncMs < kResyncSettleMs) {
        return 1;  // still landing
    }
    // The lowest of the last two seconds (FeedSyncWindow).  Until a second
    // reading agrees, nothing is seeked or learnt on it.
    double err = m_feedErrWindow.Add(now, raw, masterMediaPosition);
    bool agreed = m_feedErrWindow.Agreed();
    if (m_feedResyncLanding && agreed) {
        // How far the last seek landed off is how much more (or less) lead
        // the next one needs.
        m_feedResyncLanding = false;
        if (std::fabs(err) < 1.0) {
            leadS = std::clamp(leadS - 0.8 * err, 0.0, video ? kVideoMaxLeadS : 2.0);
        } else {
            // A landing that far off teaches nothing, and the lead is never
            // corrected from it: left alone, a lead that overshoots by a second
            // lands every seek that far ahead and seeks again, for good.
            leadS = kDefaultLeadS;
        }
        LogDebug(VB_MEDIAOUT, "GStreamer feed sync: resync landed %+.1f ms from the master; seeks now aim %.0f ms ahead\n",
                 err * 1000.0, leadS * 1000.0);
    }
    if (m_startErrPending && agreed) {
        // The first error this track agrees on, before the servo has moved
        // it: how far its start was off, the adjustment it started with
        // included.  The next prepared track starts with half of it: starts
        // also scatter, by up to a graph cycle and on a busy box by tens of
        // ms, and taken whole each would push the next start that far the
        // other way.  A steady difference is within a few ms by the fourth
        // track.  An error past what an adjustment may take is a start gone
        // wrong some other way, not the boxes' difference, and teaches
        // nothing.
        m_startErrPending = false;
        if (m_feedSeekTimesMs.empty() && local < 5.0 && std::fabs(err) * 1000.0 < kMaxRemoteStartAdjustMs) {
            int next = std::clamp(m_startAdjustMs - (int)std::lround(err * 500.0),
                                  -kMaxRemoteStartAdjustMs, kMaxRemoteStartAdjustMs);
            s_remoteStartAdjustMs[m_streamSlot] = next;
            LogDebug(VB_MEDIAOUT, "GStreamer feed sync: started %+.1f ms from the master (moved %+d ms); the next track starts %+d ms\n",
                     err * 1000.0, m_startAdjustMs, next);
        }
    }
    if (video) {
        while (!m_feedSeekTimesMs.empty() && now - m_feedSeekTimesMs.front() > kSeekWindowMs) {
            m_feedSeekTimesMs.pop_front();
        }
    }
    if (agreed && std::fabs(err) > (video ? kVideoResyncS : kResyncS) && !m_feedSeekGaveUp) {
        if (video) {
            m_feedSeekTimesMs.push_back(now);
            if (m_feedSeekTimesMs.size() > kMaxSeeks) {
                m_feedSeekGaveUp = true;
                LogWarn(VB_MEDIAOUT, "GStreamer feed sync: %zu resync seeks in %d s did not hold this video to the master "
                                     "(keyframes too far apart?); steering its speed only from here\n",
                        m_feedSeekTimesMs.size(), (int)(kSeekWindowMs / 1000));
            }
        }
    }
    if (agreed && std::fabs(err) > (video ? kVideoResyncS : kResyncS) && !m_feedSeekGaveUp) {
        double target = masterMediaPosition + leadS;
        LogInfo(VB_MEDIAOUT, "GStreamer feed sync: %+.0f ms from the master (%.3f vs %.3f), seeking to %.3f\n",
                err * 1000.0, local, masterMediaPosition, target);
        m_pwStream->SetFeedSpeed(m_pwFeed, 1.0);
        m_feedSpeedErrInt = 0.0;
        m_feedSpeedLastMs = 0;
        m_feedResyncMs = now;
        m_feedResyncLanding = true;
        m_feedErrWindow.Clear();  // the seek starts a new timeline
        EndTimelineShift();
        gst_element_seek(m_pipeline, 1.0, GST_FORMAT_TIME,
                         (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                         GST_SEEK_TYPE_SET, (gint64)(target * GST_SECOND), GST_SEEK_TYPE_NONE, 0);
        m_pwStream->FlushFeed(m_pwFeed);
        return 1;
    }

    double dt = m_feedSpeedLastMs ? std::clamp((double)(now - m_feedSpeedLastMs) / 1000.0, 0.0, 1.0) : 0.0;
    m_feedSpeedLastMs = now;
    m_feedSpeedErrInt = std::clamp(m_feedSpeedErrInt + err * dt, -kMaxSpeedOffset / kKi, kMaxSpeedOffset / kKi);
    const double maxOffset = (video && std::fabs(err) > kResyncS) ? kVideoMaxSpeedOffset : kMaxSpeedOffset;
    double speed = 1.0 - std::clamp(kKp * err + kKi * m_feedSpeedErrInt, -maxOffset, maxOffset);
    m_pwStream->SetFeedSpeed(m_pwFeed, speed);
    // `error` is what the servo steered by; `this packet` its own reading,
    // larger when it arrived late.
    LogDebug(VB_MEDIAOUT, "GStreamer feed sync: master %.3f local %.3f error %+.1f ms, speed %+.0f ppm (this packet %+.1f ms)\n",
             masterMediaPosition, local, err * 1000.0, (speed - 1.0) * 1e6, raw * 1000.0);
    return 1;
}

double GStreamerOutput::s_feedResyncLeadS = 0.06;

void GStreamerOutput::pushDiff(int diff, float rate) {
    m_diffSum += diff;
    m_rateSum += rate;
    if (m_diffsSize < MAX_DIFFS) {
        m_diffIdx = m_diffsSize;
        m_diffsSize++;
    } else {
        m_diffIdx++;
        if (m_diffIdx == MAX_DIFFS) {
            m_diffIdx = 0;
        }
        m_diffSum -= m_diffs[m_diffIdx].first;
        m_rateSum -= m_diffs[m_diffIdx].second;
    }
    m_diffs[m_diffIdx].first = diff;
    m_diffs[m_diffIdx].second = rate;
}

bool GStreamerOutput::SeekTo(float seconds) {
    std::unique_lock<std::recursive_mutex> opLock(m_opMutex, std::try_to_lock);
    if (!opLock.owns_lock() || !m_pipeline)
        return false;
    gint64 pos_ns = (gint64)(seconds * GST_SECOND);
    // Same rule as AdjustSpeed(): a flushing seek into a pipeline that has
    // never produced a position blocks the caller for good if its preroll is
    // wedged (#2727), and callers hold StreamSlotManager's lock on the main
    // loop.  The usual case is a companion that was just started for a
    // resumed entry, so keep the position and let Process() seek once the
    // pipeline is running.
    if (m_wallStartMs == 0) {
        LogDebug(VB_MEDIAOUT, "GStreamer: holding seek to %0.3fs until the pipeline has prerolled\n", seconds);
        m_pendingSeekNs = pos_ns;
        return true;
    }
    EndTimelineShift();
    return gst_element_seek(m_pipeline, 1.0, GST_FORMAT_TIME,
                            (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                            GST_SEEK_TYPE_SET, pos_ns, GST_SEEK_TYPE_NONE, 0)
               ? true
               : false;
}

void GStreamerOutput::ApplyRate(float rate) {
    if (!m_pipeline)
        return;

    // A pipewiresink of the pipeline's own is drained by PipeWire at the
    // graph's rate whatever the pipeline's, and the rate seek below changed
    // nothing that could be heard or seen: a remote playing more than two
    // channels fell behind a fast master at the full difference.  Two things
    // move it instead.  The stream's adapter resamples by its rate prop, so
    // it takes the media that much faster or slower; but a sink that syncs
    // hands buffers over only as its clock reaches them, so on its own that
    // starves the stream rather than speeding it up.  So the pipeline's
    // clock is run at the same rate, as the persistent stream's feed clock is
    // (AdjustFeedSpeed()): the sink delivers at the speed the stream takes,
    // and the position -- read off that clock -- moves with the sound.
    if (!m_pwSinkStreamId.empty()) {
        if (GstClock* clock = gst_pipeline_get_clock(GST_PIPELINE(m_pipeline))) {
            GstClockTime cInt, cExt, num, den;
            gst_clock_get_calibration(clock, &cInt, &cExt, &num, &den);
            GstClockTime internal = gst_clock_get_internal_time(clock);
            GstClockTime external = gst_clock_adjust_with_calibration(clock, internal, cInt, cExt, num, den);
            gst_clock_set_calibration(clock, internal, external, (GstClockTime)llround(rate * 1e9), 1000000000ULL);
            gst_object_unref(clock);
        }
        SetPipeWireStreamRate(m_pwSinkStreamId, rate);
        return;
    }

    // Use instant-rate-change (GStreamer >= 1.18) for glitch-free rate adjustment.
    // Falls back to a flush seek if instant-rate-change fails.
    gboolean ok = gst_element_seek(m_pipeline, (gdouble)rate, GST_FORMAT_TIME,
                                   GST_SEEK_FLAG_INSTANT_RATE_CHANGE,
                                   GST_SEEK_TYPE_NONE, 0, GST_SEEK_TYPE_NONE, 0);
    if (!ok) {
        // Fallback: flush seek to current position with new rate
        gint64 pos = 0;
        if (gst_element_query_position(m_pipeline, GST_FORMAT_TIME, &pos)) {
            LogDebug(VB_MEDIAOUT, "GStreamer: instant-rate-change failed, falling back to flush seek at %" GST_TIME_FORMAT "\n",
                     GST_TIME_ARGS(pos));
            EndTimelineShift();
            gst_element_seek(m_pipeline, (gdouble)rate, GST_FORMAT_TIME,
                             (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
                             GST_SEEK_TYPE_SET, pos, GST_SEEK_TYPE_NONE, 0);
        } else {
            LogWarn(VB_MEDIAOUT, "GStreamer: ApplyRate(%0.3f) failed — could not query position\n", rate);
        }
    }
}

// A reference to the volume element, or null.  OnNoMorePads() removes the
// audio chain from a video-only pipeline and drops m_volume -- freeing the
// element -- on a streaming thread, under the callback guard, while the
// volume setters run on the playlist or an HTTP thread (a slot's saved volume
// is restored while the pipeline is still prerolling, which is exactly when
// no-more-pads fires).  Taken under the same guard, the reference keeps the
// element alive for the caller's g_object_set().
//
// Stop() races this too: an output stays on its slot until Close(), so Set
// Slot Volume reaches one that Play Media is replacing or Stop Media Slot is
// stopping on another HTTP thread.  DetachCallbacks() clears `self` under the
// guard lock before Stop() hands m_volume to the teardown thread and before
// Close() unrefs it, so with `self` gone m_volume is not ours to read, and the
// guard pointer itself is read atomically because DetachCallbacks() drops it.
// `self` being set says only that no teardown has begun: Start() builds the
// pipeline, m_volume included, without the guard lock, and is kept safe by
// taking the output off its slot first, not by anything here.
// Not m_opMutex: SetSlotVolume() calls in holding StreamSlotManager's lock,
// which m_opMutex holders take, and Process() holds m_opMutex every tick.
GstElement* GStreamerOutput::RefVolumeElement() {
    std::shared_ptr<CallbackGuard> guard = m_cbGuard.load();
    if (!guard) {
        return nullptr;
    }
    std::unique_lock<std::recursive_mutex> lock(guard->mtx);
    if (!guard->self || !m_volume) {
        return nullptr;
    }
    return GST_ELEMENT(gst_object_ref(m_volume));
}

void GStreamerOutput::SetVolume(int volume) {
    TrySetVolume(volume);
}

// Works out what the volume element is to be at: the slot's volume, the file's
// own gain and Play Media's adjustment.
double GStreamerOutput::UpdateLevel() {
    double level = m_slotVolume / 100.0 * m_fileGain;
    // Not at 0: a command can send any number, and 0 times infinity is no level
    if (m_volumeAdjust != 0 && level > 0.0) {
        level *= pow(10.0, m_volumeAdjust / 2000.0); // volAdj is in 0.01dB units
    }
    // The volume element rejects anything over 10.0 (+20 dB) and keeps the
    // old value -- mid-ramp that would leave the song stuck at a fraction.
    level = std::min(level, 10.0);
    m_level->store(level);
    return level;
}

bool GStreamerOutput::TrySetVolume(int volume) {
    GstElement* vol = RefVolumeElement();
    if (vol) {
        // volume parameter is 0-100 percentage
        m_slotVolume = volume;
        double linearVol = UpdateLevel();
        g_object_set(vol, "volume", linearVol, NULL);
        gst_object_unref(vol);
        LogDebug(VB_MEDIAOUT, "GStreamer volume set to %d%% (%.2f)\n", volume, linearVol);
    }
    return vol != nullptr;
}

GstElement* GStreamerOutput::MakeBranchErrorGuard() {
    GstElement* guard = gst_element_factory_make("errorignore", nullptr);
    if (guard) {
        // Only a failing sink is in scope: a branch that can't negotiate
        // still fails the media, as it always has, rather than sitting dead.
        g_object_set(guard,
                     "ignore-error", TRUE,
                     "ignore-notnegotiated", FALSE,
                     "convert-to", GST_FLOW_OK,
                     NULL);
    }
    return guard;
}

bool GStreamerOutput::CutFailedBranch(GstElement* sink) {
    // Walk upstream from the sink to the tee feeding its branch.
    FailedBranch b;
    GstElement* el = GST_ELEMENT(gst_object_ref(sink));
    for (int depth = 0; depth < 16 && el; depth++) {
        b.elements.push_back(el);
        GstPad* sinkPad = gst_element_get_static_pad(el, "sink");
        GstPad* peer = sinkPad ? gst_pad_get_peer(sinkPad) : nullptr;
        if (sinkPad) {
            gst_object_unref(sinkPad);
        }
        GstElement* up = peer ? gst_pad_get_parent_element(peer) : nullptr;
        if (!up) {
            if (peer) {
                gst_object_unref(peer);
            }
            break;
        }
        GstElementFactory* f = gst_element_get_factory(up);
        if (f && strcmp(GST_OBJECT_NAME(f), "tee") == 0) {
            b.tee = up;
            b.teePad = peer;
            break;
        }
        gst_object_unref(peer);
        el = up;
    }
    auto release = [](FailedBranch& fb) {
        for (GstElement* e : fb.elements) {
            gst_object_unref(e);
        }
        if (fb.teePad) {
            gst_object_unref(fb.teePad);
        }
        if (fb.tee) {
            gst_object_unref(fb.tee);
        }
    };
    if (!b.teePad) {
        LogWarn(VB_MEDIAOUT, "GStreamer: no tee above failed sink %s; it cannot be cut off\n",
                GST_OBJECT_NAME(sink));
        release(b);
        return false;
    }

    bool neverStarted = std::all_of(b.elements.begin(), b.elements.end(), [this](GstElement* e) {
        return GST_STATE(e) == GST_STATE_NULL && GST_OBJECT_PARENT(e) == GST_OBJECT(m_pipeline);
    });
    if (neverStarted) {
        // Its display never opened.  This is inside the pipeline's own start,
        // which fails if a failed element is still in it
        // (gst_bin_change_state_func()), and sinks start first, so none of the
        // branch is running yet: take it all out now.
        GstPad* head = gst_pad_get_peer(b.teePad);
        if (head) {
            gst_pad_unlink(b.teePad, head);
            gst_object_unref(head);
        }
        gst_element_release_request_pad(b.tee, b.teePad);
        for (GstElement* e : b.elements) {
            gst_bin_remove(GST_BIN(m_pipeline), e);
        }
        // With no display left to hold the video to the clock, the slot
        // channel's sink has to, so its queue must not leak (see Start()).
        gint branches = 0;
        g_object_get(b.tee, "num-src-pads", &branches, NULL);
        GstElement* chQueue = branches == 1 ? gst_bin_get_by_name(GST_BIN(m_pipeline), "vchq") : nullptr;
        if (chQueue) {
            g_object_set(chQueue, "leaky", 0, NULL);
            gst_object_unref(chQueue);
        }
        LogWarn(VB_MEDIAOUT, "GStreamer: %s did not start; removed its branch so %s plays without it\n",
                GST_OBJECT_NAME(sink), m_mediaFilename.c_str());
        release(b);
        return true;
    }

    std::lock_guard<std::mutex> lock(m_failedBranchLock);
    for (const auto& fb : m_failedBranches) {
        if (fb.teePad == b.teePad) {
            release(b);  // a second error from a branch already cut off
            return true;
        }
    }
    // Everything the tee sends this way is dropped and reported as
    // delivered, so the failed sink's error never makes it upstream.
    gst_pad_add_probe(b.teePad, GST_PAD_PROBE_TYPE_DATA_DOWNSTREAM,
                      [](GstPad*, GstPadProbeInfo*, gpointer) { return GST_PAD_PROBE_DROP; },
                      nullptr, nullptr);
    LogWarn(VB_MEDIAOUT, "GStreamer: %s failed; cut its branch off so %s keeps playing\n",
            GST_OBJECT_NAME(sink), m_mediaFilename.c_str());
    m_failedBranches.push_back(std::move(b));
    m_haveFailedBranches.store(true, std::memory_order_release);
    return true;
}

void GStreamerOutput::RemoveFailedBranches() {
    // The cut branch would still count as a sink that has to preroll after a
    // seek and post EOS at the end -- it can do neither, so a seek would wait
    // forever and the media would never finish.  Take it out of the pipeline.
    std::vector<FailedBranch> branches;
    {
        std::lock_guard<std::mutex> lock(m_failedBranchLock);
        branches.swap(m_failedBranches);
        m_haveFailedBranches.store(false, std::memory_order_release);
    }
    for (auto& b : branches) {
        if (GstPad* qSink = gst_pad_get_peer(b.teePad)) {
            gst_pad_unlink(b.teePad, qSink);
            gst_object_unref(qSink);
        }
        gst_element_release_request_pad(b.tee, b.teePad);
        // Upstream first, so nothing is pushing into an element going down.
        for (auto it = b.elements.rbegin(); it != b.elements.rend(); ++it) {
            GstElement* e = *it;
            gst_element_set_state(e, GST_STATE_NULL);
            if (m_pipeline && GST_OBJECT_PARENT(e) == GST_OBJECT(m_pipeline)) {
                gst_bin_remove(GST_BIN(m_pipeline), e);
            }
        }
        LogInfo(VB_MEDIAOUT, "GStreamer: removed failed branch %s\n",
                b.elements.empty() ? "?" : GST_OBJECT_NAME(b.elements.front()));
        for (GstElement* e : b.elements) {
            gst_object_unref(e);
        }
        gst_object_unref(b.teePad);
        gst_object_unref(b.tee);
    }
}

void GStreamerOutput::ReleaseFailedBranches() {
    std::vector<FailedBranch> branches;
    {
        std::lock_guard<std::mutex> lock(m_failedBranchLock);
        branches.swap(m_failedBranches);
        m_haveFailedBranches.store(false, std::memory_order_release);
    }
    for (auto& b : branches) {
        for (GstElement* e : b.elements) {
            gst_object_unref(e);
        }
        gst_object_unref(b.teePad);
        gst_object_unref(b.tee);
    }
}

void GStreamerOutput::SetVolumeAdjustment(int volAdj) {
    m_volumeAdjust = volAdj;
    if (!m_playing) {
        return;
    }
    if (GstElement* vol = RefVolumeElement()) {
        g_object_set(vol, "volume", UpdateLevel(), NULL);
        gst_object_unref(vol);
    }
}

// Static video overlay methods — called from Sequence.cpp and channeloutputthread.cpp
// These walk every output driving a PixelOverlay model rather than the single
// m_currentInstance they used to.  m_currentInstance is claimed by slot 1
// whenever slot 1 is playing, so a companion stream pointed at a model would
// register the model, receive frames, and then have them go nowhere -- the
// model simply never updated.  m_currentInstance still selects the WLED audio
// tap, which genuinely is a single-source thing.
bool GStreamerOutput::IsOverlayingVideo() {
    std::lock_guard<std::mutex> lock(m_overlayOutputsLock);
    for (GStreamerOutput* o : m_overlayOutputs) {
        if (!o->m_hasVideoStream || !o->m_playing)
            continue;
        // The model listener swaps the pointer under this lock on an output
        // reload.  Taken inside m_overlayOutputsLock, the order
        // ProcessVideoOverlay() uses.
        std::lock_guard<std::mutex> modelLock(o->m_videoOverlayModelLock);
        if (o->m_videoOverlayModel)
            return true;
    }
    return false;
}

bool GStreamerOutput::ProcessVideoOverlay(unsigned int msTimestamp) {
    std::lock_guard<std::mutex> lock(m_overlayOutputsLock);
    for (GStreamerOutput* o : m_overlayOutputs) {
        o->PushVideoOverlayFrame();
    }
    return false;
}

bool GStreamerOutput::PushVideoOverlayFrame() {
    GStreamerOutput* self = this;
    if (!self->m_playing || !self->m_hasVideoStream)
        return false;

    // Take the latest frame by swapping buffers with the sample callback
    // rather than copying it: this runs on the channel output thread every
    // frame, and a frame is the whole model (~855 KB for 534x534).  Both
    // buffers keep their capacity, so after the first frames nothing here or
    // in the callback allocates.
    std::vector<uint8_t>& frameData = self->m_videoOverlayFrame;
    int frameW, frameH;
    {
        std::lock_guard<std::mutex> lock(self->m_videoFrameMutex);
        if (!self->m_videoFrameReady)
            return false;
        frameData.swap(self->m_videoFrameData);
        frameW = self->m_videoFrameWidth;
        frameH = self->m_videoFrameHeight;
        self->m_videoFrameReady = false;
    }

    // Push the RGB frame to the PixelOverlayModel.  blitData(), not
    // setData(): setData() reads width*height*bytesPerPixel from the buffer,
    // and an RGBW model has 4 bytes per pixel to this frame's 3 -- it read a
    // third past the end of every frame.  blitData() converts to the model's
    // format and clips, which also covers a model replaced by one of another
    // size mid-play.
    std::lock_guard<std::mutex> lock(self->m_videoOverlayModelLock);
    if (self->m_videoOverlayModel && !frameData.empty() &&
        frameData.size() >= (size_t)frameW * frameH * 3) {
        self->m_videoOverlayModel->blitData(frameData.data(), frameW, frameH, 3, 0, 0,
                                            PixelOverlayState(PixelOverlayState::Enabled));
        self->m_videoFramesDelivered++;

        if (self->m_videoFramesDelivered == 1 || (self->m_videoFramesDelivered % 100) == 0) {
            LogExcess(VB_MEDIAOUT, "GStreamer: video frame %lu delivered to overlay (%zu bytes)\n",
                    (unsigned long)self->m_videoFramesDelivered, frameData.size());
        }

        // Auto-enable model if it was disabled (same as SDLOutput behavior)
        if (self->m_videoOverlayModel->getState() == PixelOverlayState::Disabled) {
            self->m_wasOverlayDisabled = true;
            self->m_videoOverlayModel->setState(PixelOverlayState(PixelOverlayState::Enabled));
        }
    }
    return false;
}

GstFlowReturn GStreamerOutput::OnNewVideoSample(GstAppSink* appsink, gpointer userData) {
    GStreamerOutput* self = static_cast<GStreamerOutput*>(userData);
    if (!self || self->m_shutdownFlag.load(std::memory_order_acquire))
        return GST_FLOW_EOS;

    GstSample* sample = gst_app_sink_pull_sample(appsink);
    if (!sample)
        return GST_FLOW_OK;

    GstBuffer* buffer = gst_sample_get_buffer(sample);
    // The frame's own size, from its caps: the appsink caps pin it to the
    // overlay model's size at Start(), but this is what the buffer holds.
    int width = self->m_videoOverlayWidth;
    int height = self->m_videoOverlayHeight;
    if (GstCaps* caps = gst_sample_get_caps(sample)) {
        if (const GstStructure* st = gst_caps_get_structure(caps, 0)) {
            gst_structure_get_int(st, "width", &width);
            gst_structure_get_int(st, "height", &height);
        }
    }
    GstMapInfo map;
    if (width > 0 && height > 0 && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        const size_t rowBytes = (size_t)width * 3;  // RGB = 3 bytes/pixel
        const size_t expectedSize = rowBytes * height;
        // Packed RGB rows are padded to 4 bytes unless the buffer is exactly
        // the tightly packed size.
        const size_t stride = (map.size == expectedSize) ? rowBytes : ((rowBytes + 3) & ~(size_t)3);
        if (map.size < stride * (height - 1) + rowBytes) {
            // Shorter than the frame its caps describe: drop it rather than
            // read past the buffer.
            gst_buffer_unmap(buffer, &map);
            gst_sample_unref(sample);
            return GST_FLOW_OK;
        }

        std::lock_guard<std::mutex> lock(self->m_videoFrameMutex);
        if (stride == rowBytes) {
            // No padding — direct copy
            self->m_videoFrameData.assign(map.data, map.data + expectedSize);
        } else {
            // GStreamer pads rows to 4-byte alignment — strip padding
            self->m_videoFrameData.resize(expectedSize);
            for (int y = 0; y < height; y++) {
                memcpy(&self->m_videoFrameData[(size_t)y * rowBytes], map.data + (size_t)y * stride, rowBytes);
            }
        }
        self->m_videoFrameWidth = width;
        self->m_videoFrameHeight = height;
        self->m_videoFrameReady = true;
        self->m_videoFramesReceived++;
        if (self->m_videoFramesReceived == 1 || (self->m_videoFramesReceived % 100) == 0) {
            LogExcess(VB_MEDIAOUT, "GStreamer: video frame %lu received (%zu bytes, stride=%zu, rowBytes=%zu)\n",
                    (unsigned long)self->m_videoFramesReceived, map.size, stride, rowBytes);
        }
        gst_buffer_unmap(buffer, &map);
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

void GStreamerOutput::ReleaseCallbackGuard(gpointer data, GClosure* closure) {
    delete static_cast<std::shared_ptr<CallbackGuard>*>(data);
}

void GStreamerOutput::ReleaseBusCallbackGuard(gpointer data) {
    delete static_cast<std::shared_ptr<CallbackGuard>*>(data);
}

GStreamerOutput::BusCallbackScope::BusCallbackScope(gpointer userData) {
    auto* held = static_cast<std::shared_ptr<CallbackGuard>*>(userData);
    if (!held || !*held)
        return;
    std::lock_guard<std::recursive_mutex> lock((*held)->mtx);
    if (!(*held)->self)
        return;
    guard = *held;
    self = guard->self;
    guard->busInFlight++;
}

void GStreamerOutput::ScheduleLoopSeek(const std::shared_ptr<CallbackGuard>& guard) {
    static std::atomic<unsigned> seq{ 0 };
    std::shared_ptr<CallbackGuard> g = guard;
    Timers::INSTANCE.addTimer("GStreamerLoop" + std::to_string(seq++), GetTimeMS(), [g]() {
        // The guard says whether the output still exists; Close() clears
        // `self` under `mtx`.  Seek on our own pipeline ref, outside the lock,
        // so a Close() on another thread never waits on the seek.
        GstElement* pipeline = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lock(g->mtx);
            GStreamerOutput* self = g->self;
            if (!self || self->m_shutdownFlag.load() || !self->m_pipeline)
                return;
            pipeline = GST_ELEMENT(gst_object_ref(self->m_pipeline));
            self->EndTimelineShift();
        }
        if (!gst_element_seek_simple(pipeline, GST_FORMAT_TIME,
                                     (GstSeekFlags)(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_KEY_UNIT),
                                     0)) {
            LogWarn(VB_MEDIAOUT, "GStreamer: seek back to the start for the next loop failed\n");
        }
        gst_object_unref(pipeline);
    });
}

GStreamerOutput::BusCallbackScope::~BusCallbackScope() {
    if (!guard)
        return;
    std::lock_guard<std::recursive_mutex> lock(guard->mtx);
    if (--guard->busInFlight == 0)
        guard->busIdle.notify_all();
}

void GStreamerOutput::ConnectPadSignals(GstElement* decoder, bool wantNoMorePads) {
    std::shared_ptr<CallbackGuard> guard = m_cbGuard.load();
    if (!decoder || !guard)
        return;
    // The closure owns its own shared_ptr to the guard, released by
    // ReleaseCallbackGuard when the signal connection dies with the decoder --
    // which can be well after this output is gone.
    g_signal_connect_data(decoder, "pad-added", G_CALLBACK(OnPadAdded),
                          new std::shared_ptr<CallbackGuard>(guard),
                          ReleaseCallbackGuard, (GConnectFlags)0);
    if (wantNoMorePads) {
        g_signal_connect_data(decoder, "no-more-pads", G_CALLBACK(OnNoMorePads),
                              new std::shared_ptr<CallbackGuard>(guard),
                              ReleaseCallbackGuard, (GConnectFlags)0);
    }
}

GStreamerOutput* GStreamerOutput::LockCallbackGuard(gpointer userData,
                                                    std::shared_ptr<CallbackGuard>& guard,
                                                    std::unique_lock<std::recursive_mutex>& lock) {
    auto* held = static_cast<std::shared_ptr<CallbackGuard>*>(userData);
    if (!held || !*held)
        return nullptr;
    guard = *held;
    lock = std::unique_lock<std::recursive_mutex>(guard->mtx);
    if (!guard->self) {
        // Close() already ran: the pipeline this callback belongs to is being
        // (or has been) torn down and every member below is stale.
        lock.unlock();
        return nullptr;
    }
    return guard->self;
}

void GStreamerOutput::OnPadAdded(GstElement* element, GstPad* pad, gpointer userData) {
    std::shared_ptr<CallbackGuard> guard;
    std::unique_lock<std::recursive_mutex> guardLock;
    GStreamerOutput* self = LockCallbackGuard(userData, guard, guardLock);
    if (!self)
        return;

    GstCaps* caps = gst_pad_get_current_caps(pad);
    if (!caps)
        caps = gst_pad_query_caps(pad, nullptr);

    if (!caps)
        return;

    // Log all structures in the caps for debugging
    for (guint i = 0; i < gst_caps_get_size(caps); i++) {
        const gchar* sname = gst_structure_get_name(gst_caps_get_structure(caps, i));
        LogDebug(VB_MEDIAOUT, "GStreamer decodebin pad-added caps[%u]: %s\n", i, sname);
    }

    const gchar* name = gst_structure_get_name(gst_caps_get_structure(caps, 0));
    LogDebug(VB_MEDIAOUT, "GStreamer decodebin pad-added: %s\n", name);

    // Record that the file yielded decodable audio, independently of whether
    // this pipeline has an audio chain to link it into.  The audio-only fallback
    // links its pads through gst_parse_launch rather than here, so m_audioChain
    // is null there and the branch below is skipped -- but that pipeline is
    // exactly the one that needs to know, so the flag is set before the check.
    if (g_str_has_prefix(name, "audio/")) {
        self->m_sawAudioPad.store(true, std::memory_order_release);
        int channels = 0;
        if (self->m_prepareCheckChannels &&
            (!gst_structure_get_int(gst_caps_get_structure(caps, 0), "channels", &channels) || channels < 1 ||
             channels > 2)) {
            // Prepared with its sound sent to the output stream on a guess
            // (Start()); the stream can't take this.
            LogDebug(VB_MEDIAOUT, "GStreamer: %s has %d audio channels; it will be built again when it starts\n",
                     self->m_mediaFilename.c_str(), channels);
            self->m_pipelineFailed = true;
        }
    }

    if (g_str_has_prefix(name, "audio/") && self->m_audioChain) {
        GstPad* sinkPad = gst_element_get_static_pad(self->m_audioChain, "sink");
        if (sinkPad && !gst_pad_is_linked(sinkPad)) {
            GstPadLinkReturn ret = gst_pad_link(pad, sinkPad);
            if (GST_PAD_LINK_FAILED(ret)) {
                LogErr(VB_MEDIAOUT, "GStreamer: Failed to link audio pad: %d\n", ret);
            } else {
                LogDebug(VB_MEDIAOUT, "GStreamer: Linked audio pad successfully\n");
                self->m_audioLinked = true;
            }
        } else {
            LogWarn(VB_MEDIAOUT, "GStreamer: Audio pad already linked or sink pad unavailable\n");
        }
        if (sinkPad)
            gst_object_unref(sinkPad);
    } else if (g_str_has_prefix(name, "video/") && self->m_videoChain) {
        GstPad* sinkPad = gst_element_get_static_pad(self->m_videoChain, "sink");
        if (sinkPad && !gst_pad_is_linked(sinkPad)) {
            if (GstPad* convertPad = AddSandConverter(element, self->m_pipeline, self->m_videoChain, caps)) {
                gst_object_unref(sinkPad);
                sinkPad = convertPad;
                if (self->m_kmssink || !self->m_directConnectorIds.empty()) {
                    ShowLateFrames(self->m_pipeline, self->m_kmssink);
                }
            } else if (CapsAreSystemSand(caps) && HavePispConverter()) {
                // The ISP was taken.  Prepared, that is most likely by the
                // track playing now -- the same video, when it repeats --
                // which lets go before this one starts: so build it again
                // then rather than play it on the CPU.
                if (self->m_prepared) {
                    LogDebug(VB_MEDIAOUT, "GStreamer: no Pi 5 ISP free to prepare %s; it will be built again when it starts\n",
                             self->m_mediaFilename.c_str());
                    self->m_pipelineFailed = true;
                } else {
                    LogWarn(VB_MEDIAOUT, "GStreamer: no Pi 5 ISP free (pispconvert) for %s; untiling the video on the CPU, which may not keep up\n",
                            self->m_mediaFilename.c_str());
                }
            }
            GstPadLinkReturn ret = gst_pad_link(pad, sinkPad);
            if (GST_PAD_LINK_FAILED(ret)) {
                LogErr(VB_MEDIAOUT, "GStreamer: Failed to link video pad: %d\n", ret);
            } else {
                LogDebug(VB_MEDIAOUT, "GStreamer: Linked video pad successfully\n");
                self->m_videoLinked = true;
            }
        } else {
            LogWarn(VB_MEDIAOUT, "GStreamer: Video pad already linked or sink pad unavailable\n");
        }
        if (sinkPad)
            gst_object_unref(sinkPad);
    } else {
        LogDebug(VB_MEDIAOUT, "GStreamer: Ignoring pad with caps: %s\n", name);
    }

    gst_caps_unref(caps);
}

void GStreamerOutput::OnNoMorePads(GstElement* element, gpointer userData) {
    std::shared_ptr<CallbackGuard> guard;
    std::unique_lock<std::recursive_mutex> guardLock;
    GStreamerOutput* self = LockCallbackGuard(userData, guard, guardLock);
    if (!self)
        return;

    LogDebug(VB_MEDIAOUT, "GStreamer: no-more-pads (audio=%s, video=%s)\n",
            self->m_audioLinked ? "linked" : "not linked",
            self->m_videoLinked ? "linked" : "not linked");

    // If audio chain was never connected, remove orphaned audio elements from the bin.
    // Without this, the pipeline will never reach EOS because the audio sinks
    // never receive data and never post their individual EOS events.
    if (!self->m_audioLinked && self->m_audioChain && self->m_pipeline) {
        LogDebug(VB_MEDIAOUT, "GStreamer: Removing unconnected audio chain (video-only media)\n");

        // Get all audio elements by name and remove them
        const char* audioNames[] = {"aconv", "aresample", "t", "q1", "vol", "pwsink", "audiosink", "pwfeed",
                                    "q2", "aconv2", "acapsf", "sampletap", nullptr};
        for (int i = 0; audioNames[i]; i++) {
            GstElement* el = gst_bin_get_by_name(GST_BIN(self->m_pipeline), audioNames[i]);
            if (el) {
                gst_element_set_state(el, GST_STATE_NULL);
                gst_bin_remove(GST_BIN(self->m_pipeline), el);
                gst_object_unref(el);
            }
        }

        // Release our refs and clear audio pointers
        if (self->m_appsink) {
            gst_object_unref(self->m_appsink);
            self->m_appsink = nullptr;
        }
        if (self->m_volume) {
            gst_object_unref(self->m_volume);
            self->m_volume = nullptr;
        }
        self->m_audioChain = nullptr;
        self->m_appsinkSignalId = 0;
        // A video that turned out to have no sound fed the output stream
        // nothing: Process() hands the stream back (on the main loop, where
        // the feed is used).
        if (self->m_pwFeed) {
            self->m_pwFeedOrphaned = true;
        }
    }

    // If video chain was never connected, remove orphaned video elements.
    if (!self->m_videoLinked && self->m_videoChain && self->m_pipeline) {
        LogDebug(VB_MEDIAOUT, "GStreamer: Removing unconnected video chain (audio-only media)\n");

        const char* videoNames[] = {"vq", "vconv", "vscale", "vcapsf", "vtee", "vkmsq", "vpwq", "videosink", "kmsvideosink", "displayfeed", "pwvideosink", nullptr};
        for (int i = 0; videoNames[i]; i++) {
            GstElement* el = gst_bin_get_by_name(GST_BIN(self->m_pipeline), videoNames[i]);
            if (el) {
                gst_element_set_state(el, GST_STATE_NULL);
                gst_bin_remove(GST_BIN(self->m_pipeline), el);
                gst_object_unref(el);
            }
        }

        // The consumers' direct kmssink chains hang off vtee, gone now, and
        // their elements are unnamed but for the sink.  Left in, a sink that
        // never negotiates never posts EOS, and the bin waits for one from
        // every sink.  Walk each up from its sink until the link runs out.
        // m_directConnectorIds stays: Close() releases their DRM leases.
        for (int cid : self->m_directConnectorIds) {
            std::string name = "dkms_" + std::to_string(cid);
            GstElement* el = gst_bin_get_by_name(GST_BIN(self->m_pipeline), name.c_str());
            while (el) {
                GstElement* up = nullptr;
                if (GstPad* sp = gst_element_get_static_pad(el, "sink")) {
                    if (GstPad* peer = gst_pad_get_peer(sp)) {
                        up = gst_pad_get_parent_element(peer);
                        gst_object_unref(peer);
                    }
                    gst_object_unref(sp);
                }
                gst_element_set_state(el, GST_STATE_NULL);
                gst_bin_remove(GST_BIN(self->m_pipeline), el);
                gst_object_unref(el);
                el = up;
            }
        }

        // Release our ref and clear video pointers
        if (self->m_videoAppsink) {
            gst_object_unref(self->m_videoAppsink);
            self->m_videoAppsink = nullptr;
        }
        self->m_videoChain = nullptr;
        self->m_videoAppsinkSignalId = 0;
        self->m_hasVideoStream = false;
        self->m_kmssink = nullptr;  // owned by pipeline bin, already removed above
        // No picture of its own, so the last item's must not stay up behind
        // its sound.  Given back by the main loop, which owns m_display (a
        // claim of this output there can be reading it right now).
        self->m_releaseDisplayPending = true;
    }
}

GstFlowReturn GStreamerOutput::OnNewSample(GstAppSink* appsink, gpointer userData) {
    GStreamerOutput* self = static_cast<GStreamerOutput*>(userData);
    if (!self || self->m_shutdownFlag.load(std::memory_order_acquire))
        return GST_FLOW_EOS;

    GstSample* sample = gst_app_sink_pull_sample(appsink);
    if (!sample)
        return GST_FLOW_OK;

    GstBuffer* buffer = gst_sample_get_buffer(sample);
    GstCaps* caps = gst_sample_get_caps(sample);

    int rate = 0;
    if (caps) {
        GstStructure* s = gst_caps_get_structure(caps, 0);
        gst_structure_get_int(s, "rate", &rate);
    }

    GstMapInfo map;
    if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        int numFloats = map.size / sizeof(float);
        const float* src = reinterpret_cast<const float*>(map.data);

        std::lock_guard<std::mutex> lock(s_sampleMutex);
        // Every playing slot has a tap; only the owner's audio goes in the
        // ring, or two slots interleave into noise.
        if (self == m_currentInstance) {
            if (rate > 0) {
                s_sampleRate = rate;
            }
            for (int i = 0; i < numFloats; i++) {
                s_sampleBuffer[s_sampleWritePos] = src[i];
                s_sampleWritePos = (s_sampleWritePos + 1) % SAMPLE_BUFFER_SIZE;
            }
            s_sampleLastWriteMs = GetMonotonicTimeMS();
        }

        gst_buffer_unmap(buffer, &map);
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

GstPadProbeReturn GStreamerOutput::GateSampleTap(GstPad* pad, GstPadProbeInfo* info, gpointer userData) {
    uint64_t lastRead = s_sampleTapReadMs.load(std::memory_order_relaxed);
    if (lastRead && (uint64_t)GetMonotonicTimeMS() - lastRead < SAMPLE_TAP_IDLE_MS) {
        return GST_PAD_PROBE_OK;
    }
    return GST_PAD_PROBE_DROP;
}

void GStreamerOutput::SetSampleTapOwnerLocked(GStreamerOutput* o) {
    m_currentInstance = o;
    s_sampleBuffer.fill(0.0f);
    s_sampleWritePos = 0;
    s_sampleRate = 0;
    s_sampleLastWriteMs = 0;
}

bool GStreamerOutput::GetAudioSamples(float* samples, int numSamples, int& sampleRate) {
    if (numSamples <= 0 || numSamples > SAMPLE_BUFFER_SIZE)
        return false;  // the read position below would leave the ring
    std::lock_guard<std::mutex> lock(s_sampleMutex);
    if (!m_currentInstance)
        return false;

    uint64_t now = GetMonotonicTimeMS();
    uint64_t lastRead = s_sampleTapReadMs.exchange(now, std::memory_order_relaxed);

    if (!lastRead || now - lastRead >= SAMPLE_TAP_IDLE_MS) {
        // The tap has been closed, so what the buffer holds is from whenever
        // it last ran.  Its audio starts flowing again from here.
        s_sampleBuffer.fill(0.0f);
        s_sampleWritePos = 0;
        return false;
    }
    if (s_sampleRate == 0 || now - s_sampleLastWriteMs > SAMPLE_STALE_MS)
        return false;

    sampleRate = s_sampleRate;

    // Read the most recent numSamples from the circular buffer
    int readPos = (s_sampleWritePos - numSamples + SAMPLE_BUFFER_SIZE) % SAMPLE_BUFFER_SIZE;
    for (int i = 0; i < numSamples; i++) {
        samples[i] = s_sampleBuffer[readPos];
        readPos = (readPos + 1) % SAMPLE_BUFFER_SIZE;
    }
    return true;
}

// ──────────────────────────────────────────────────────────────────────────────
// AES67 zero-hop RTP branch helpers (Phase 7.9)
// ──────────────────────────────────────────────────────────────────────────────
#ifdef HAS_AES67_GSTREAMER
void GStreamerOutput::AttachAES67Branches(GstElement* tee) {
    // Inline zero-hop branches are disabled.  They create a second RTP stream
    // (different SSRC) alongside the standalone pipewiresrc→udpsink pipeline,
    // which confuses AES67 receivers causing repeated/out-of-time audio.
    // The standalone pipeline with sync=false already provides low latency.
    (void)tee;
    return;
}

void GStreamerOutput::DetachAES67Branches() {
    // No-op: inline branches are disabled.
}
#endif // HAS_AES67_GSTREAMER

// ──────────────────────────────────────────────────────────────────────────────
// PipeWire filter-chain delay buffer flush
// ──────────────────────────────────────────────────────────────────────────────
// A delayed group member plays through a filter-chain of builtin delay nodes,
// and their ring buffers hold the last delaySec of whatever went in.  When a
// track stops, that tail would play on for the length of the delay, and
// after an idle spell a stalled chain plays it ahead of the next track.
//
// Nothing in PipeWire empties a delay node's ring buffer: it has no reset,
// and changing its "Delay (s)" only moves the read point, so zeroing the
// delay and restoring it reads the same old samples back.  Instead the
// chain's output (<fx>_out, a stream FPP itself never mutes -- a member's
// mute is on the chain's sink) is muted for the length of the delay: by then
// everything in the buffer came in after the flush, and the next track,
// itself delayed that long, has not come through yet.

static const char* const kPipeWireEnv =
    "PIPEWIRE_RUNTIME_DIR=/run/pipewire-fpp XDG_RUNTIME_DIR=/run/pipewire-fpp";

// The id of the newest PipeWire node whose property `key` is `value`, or -1.
// From pw-dump: pw-cli ls lists only a few properties of each node, and a
// grep -B1 on its node.name line found the "=" of the node.description line
// above it.  Newest by object.serial: a pipeline still closing can hold a
// node of the same name.
int GStreamerOutput::FindPipeWireNodeId(const std::string& key, const std::string& value) {
    std::string cmd = std::string(kPipeWireEnv) + " timeout 3 pw-dump 2>/dev/null";
    FILE* fp = popen(cmd.c_str(), "r");
    if (!fp) {
        return -1;
    }
    std::string out;
    char buf[8192];
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), fp)) > 0) {
        out.append(buf, r);
    }
    pclose(fp);
    Json::Value dump;
    if (!LoadJsonFromString(out, dump) || !dump.isArray()) {
        return -1;
    }
    int best = -1;
    Json::Int64 bestSerial = -1;
    for (const auto& obj : dump) {
        if (!obj.isObject() || obj.get("type", "").asString() != "PipeWire:Interface:Node") {
            continue;
        }
        const Json::Value& props = obj["info"]["props"];
        if (!props.isObject() || !props.isMember(key) || props[key].asString() != value) {
            continue;
        }
        const Json::Value& serial = props["object.serial"];
        Json::Int64 n = serial.isIntegral() ? serial.asInt64() : 0;
        if (n >= bestSerial && obj["id"].isIntegral()) {
            best = obj["id"].asInt();
            bestSerial = n;
        }
    }
    return best;
}

// No result: fppd reaps its children itself (SA_NOCLDWAIT), so system()
// returns -1 whatever pw-cli did.
static void SetPipeWireNodeProps(int nodeId, const std::string& props) {
    std::string cmd = std::string(kPipeWireEnv) + " timeout 3 pw-cli set-param " + std::to_string(nodeId) +
                      " Props '" + props + "' >/dev/null 2>&1";
    system(cmd.c_str());
}

// Sets the adapter rate of the stream tagged fpp.stream.id = `streamId`.
// Detached, since AdjustSpeed() runs on the main loop with mediaOutputLock
// held, and serialized: of the requests queued behind one in flight only the
// newest is sent.
void GStreamerOutput::SetPipeWireStreamRate(const std::string& streamId, float rate) {
    static std::mutex lock;
    static std::mutex sendLock;
    static std::map<std::string, uint64_t> latest;
    uint64_t seq;
    {
        std::lock_guard<std::mutex> l(lock);
        seq = ++latest[streamId];
    }
    std::thread([streamId, rate, seq]() {
        SetThreadName("FPP-PWRate");
        std::lock_guard<std::mutex> sending(sendLock);
        {
            std::lock_guard<std::mutex> l(lock);
            auto it = latest.find(streamId);
            if (it == latest.end() || it->second != seq) {
                return;
            }
        }
        int nodeId = FindPipeWireNodeId("fpp.stream.id", streamId);
        if (nodeId < 0) {
            LogDebug(VB_MEDIAOUT, "GStreamer: no PipeWire node for stream %s, rate %0.3f not set\n",
                     streamId.c_str(), rate);
            std::lock_guard<std::mutex> l(lock);
            auto it = latest.find(streamId);
            if (it != latest.end() && it->second == seq) {
                latest.erase(it);
            }
            return;
        }
        char props[64];
        snprintf(props, sizeof(props), "{ rate = %.6f }", rate);
        SetPipeWireNodeProps(nodeId, props);
        LogDebug(VB_MEDIAOUT, "GStreamer: PipeWire stream rate %0.3f (node %d)\n", rate, nodeId);
        std::lock_guard<std::mutex> l(lock);
        auto it = latest.find(streamId);
        if (it != latest.end() && it->second == seq) {
            latest.erase(it);  // one id per track: don't keep them all
        }
    }).detach();
}

bool GStreamerOutput::OwnsSlotStatus() {
    return m_claimedSlot && StreamSlotManager::Instance().ClaimedByOrFree(m_streamSlot, this);
}

void GStreamerOutput::StartFlushes() {
    FlushPipeWireDelayBuffers();
#ifdef HAS_AES67_GSTREAMER
    if (AES67Manager::INSTANCE.IsActive()) {
        AES67Manager::INSTANCE.FlushSendPipelines();
    }
#endif
}

void GStreamerOutput::FlushPipeWireDelayBuffers() {
    // Read audio groups config to find delay values
    std::string configPath = FPP_DIR_CONFIG("/pipewire-audio-groups.json");
    if (!FileExists(configPath)) {
        return;
    }

    Json::Value root;
    if (!LoadJsonFromFile(configPath, root, JsonRoot::Object) || !root.isMember("groups")) {
        return;
    }

    struct DelayInfo {
        std::string fxOutName; // e.g. fpp_fx_g1_s3_out
        double delaySec;
    };
    std::vector<DelayInfo> delays;

    // Values of the wrong JSON type threw from here, on media start, to
    // std::terminate; flush what could be read.
    try {
        for (const auto& group : root["groups"]) {
            int groupId = group.get("id", 0).asInt();
            if (!group.isMember("members"))
                continue;
            for (const auto& member : group["members"]) {
                std::string cardId = member.get("cardId", "").asString();
                double delayMs = member.get("delayMs", 0.0).asDouble();
                if (cardId.empty() || delayMs <= 0)
                    continue; // no delay buffer to flush

                // Normalize card ID to match PHP: preg_replace('/[^a-zA-Z0-9_]/', '_', strtolower($cardId))
                std::string cardIdNorm;
                for (char c : cardId) {
                    if (std::isalnum(c) || c == '_')
                        cardIdNorm += std::tolower(c);
                    else
                        cardIdNorm += '_';
                }
                std::string fxNodeName = "fpp_fx_g" + std::to_string(groupId) + "_" + cardIdNorm;
                delays.push_back({ fxNodeName + "_out", delayMs / 1000.0 });
            }
        }
    } catch (const std::exception& e) {
        WarningHolder::InvalidConfigEntry("pipewire-audio-groups.json", e.what());
    }

    if (delays.empty())
        return;

    // Start() and Close() both flush, often within a few ms of each other:
    // only the newest flush of a chain unmutes it.
    static std::mutex flushLock;
    static std::map<std::string, uint64_t> flushGeneration;
    for (const auto& d : delays) {
        uint64_t generation;
        {
            std::lock_guard<std::mutex> lock(flushLock);
            generation = ++flushGeneration[d.fxOutName];
        }
        // Detached: pw-cli takes ~100 ms, and this runs from Start() and
        // Close() with media locks held.
        uint64_t unmuteAt = GetMonotonicTimeMS() + (uint64_t)(d.delaySec * 1000.0);
        std::thread([d, generation, unmuteAt]() {
            SetThreadName("FPP-PWFlush");
            int nodeId = FindPipeWireNodeId("node.name", d.fxOutName);
            if (nodeId < 0) {
                LogDebug(VB_MEDIAOUT, "PipeWire delay flush: no node %s\n", d.fxOutName.c_str());
                return;
            }
            SetPipeWireNodeProps(nodeId, "{ mute = true }");
            LogDebug(VB_MEDIAOUT, "PipeWire delay flush: muted %s (node %d)\n", d.fxOutName.c_str(), nodeId);
            uint64_t now = GetMonotonicTimeMS();
            if (unmuteAt > now) {
                std::this_thread::sleep_for(std::chrono::milliseconds(unmuteAt - now));
            }
            {
                std::lock_guard<std::mutex> lock(flushLock);
                if (flushGeneration[d.fxOutName] != generation) {
                    return; // a later flush holds the mute now
                }
            }
            SetPipeWireNodeProps(nodeId, "{ mute = false }");
            LogDebug(VB_MEDIAOUT, "PipeWire delay buffer of %s flushed (%.0f ms)\n", d.fxOutName.c_str(),
                     d.delaySec * 1000.0);
        }).detach();
    }
}

#endif // HAS_GSTREAMER
