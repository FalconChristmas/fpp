/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include "fpp-pch.h"

#include "Warnings.h" // WarningHolder -- needed directly for NOPCH builds

#include "VideoOutputManager.h"
#include "VideoInputManager.h"
#include "StreamSlotManager.h"
#include "GStreamerOut.h"
#include "common.h"
#include "settings.h"
#include "log.h"
#include "MultiSync.h"
#include "overlays/PixelOverlay.h"
#include "overlays/PixelOverlayModel.h"

#include <algorithm> // any_of -- one output per connector (needed directly for NOPCH builds)
#include <cmath> // lround -- crop fractions to pixels (needed directly for NOPCH builds)
#include <fstream>
#include <cctype>
#include <cstdlib> // abs, labs -- AspectMismatchWarning (needed directly for NOPCH builds)
#include <cstring>
#include <thread>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <unistd.h>
#include <sys/wait.h>
#include <fcntl.h>

#if __has_include(<gst/app/gstappsink.h>)
#include <gst/app/gstappsink.h>
#endif

#include "fpp-json.h"
#include "../SysSocket.h"

// SAP (Session Announcement Protocol) constants — RFC 2974
static constexpr const char* SAP_MCAST_ADDR = "239.255.255.255";
static constexpr int SAP_PORT              = 9875;
static constexpr int SAP_TTL               = 255;
static constexpr int SAP_VERSION           = 1;
static constexpr int SAP_INTERVAL_S        = 30;

#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
// Resolve a fractional VideoCropRect against a concrete frame size and push the
// result into a videocrop element.  Offsets and extents are forced even: NV12 /
// I420 subsample chroma 2x2, and an odd source rectangle on a DRM plane splits
// a chroma pair between the two halves of a split, tinting the seam.
static void ApplyCropForFrameSize(GstElement* cropElem, const VideoCropRect& crop,
                                  int frameW, int frameH) {
    if (frameW <= 0 || frameH <= 0)
        return;

    auto evenDown = [](long v) { return (int)(v < 0 ? 0 : (v & ~1L)); };

    int left = evenDown(lround(crop.x * frameW));
    int top = evenDown(lround(crop.y * frameH));
    int cropW = evenDown(lround(crop.width * frameW));
    int cropH = evenDown(lround(crop.height * frameH));

    // Keep the region inside the frame even if the fractions round outward.
    if (left >= frameW) left = evenDown(frameW - 2);
    if (top >= frameH) top = evenDown(frameH - 2);
    if (left + cropW > frameW) cropW = evenDown(frameW - left);
    if (top + cropH > frameH) cropH = evenDown(frameH - top);
    if (cropW < 2) cropW = 2;
    if (cropH < 2) cropH = 2;

    // "fill": trim the region, centred, down to the display's shape so the
    // aspect-preserving scale downstream covers the display with no bars.
    // Done here rather than with an aspectratiocrop element so the whole crop
    // stays one videocrop next to the sink, where it rides along as the DRM
    // plane's source rectangle instead of copying every frame.
    if (crop.targetAspect > 0.0) {
        double regionAspect = (double)cropW / (double)cropH;
        if (regionAspect > crop.targetAspect) {
            // Region is wider than the display — trim the sides.
            int fillW = evenDown(lround(cropH * crop.targetAspect));
            if (fillW >= 2 && fillW < cropW) {
                left += evenDown((cropW - fillW) / 2);
                cropW = fillW;
            }
        } else if (regionAspect < crop.targetAspect) {
            // Region is taller than the display — trim top and bottom.
            int fillH = evenDown(lround(cropW / crop.targetAspect));
            if (fillH >= 2 && fillH < cropH) {
                top += evenDown((cropH - fillH) / 2);
                cropH = fillH;
            }
        }
    }

    g_object_set(cropElem,
                 "left", left,
                 "top", top,
                 "right", frameW - left - cropW,
                 "bottom", frameH - top - cropH,
                 NULL);

    LogDebug(VB_MEDIAOUT, "VideoOutputManager: crop %s → source %dx%d, region %dx%d+%d+%d\n",
             GST_ELEMENT_NAME(cropElem), frameW, frameH, cropW, cropH, left, top);
}

// Watches the caps arriving at a videocrop element and re-resolves the
// fractional region whenever the source resolution is announced.  Runs before
// the first buffer, so the very first frame is already cropped -- important
// here because the alternative (setting the crop after PLAYING) would flash a
// full uncropped frame across both displays on every track change.
static GstPadProbeReturn CropCapsProbe(GstPad* pad, GstPadProbeInfo* info, gpointer userData) {
    GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
    if (!event || GST_EVENT_TYPE(event) != GST_EVENT_CAPS)
        return GST_PAD_PROBE_OK;

    GstCaps* caps = nullptr;
    gst_event_parse_caps(event, &caps);
    if (!caps)
        return GST_PAD_PROBE_OK;

    GstStructure* s = gst_caps_get_structure(caps, 0);
    int width = 0, height = 0;
    if (s && gst_structure_get_int(s, "width", &width) &&
        gst_structure_get_int(s, "height", &height)) {
        GstElement* elem = gst_pad_get_parent_element(pad);
        if (elem) {
            ApplyCropForFrameSize(elem, *static_cast<const VideoCropRect*>(userData),
                                  width, height);
            gst_object_unref(elem);
        }
    }
    return GST_PAD_PROBE_OK;
}

// Make an existing videocrop element track `crop` for whatever resolution the
// source turns out to be.  Split out from CreateCropElement so the gst_parse_launch
// paths, which get their videocrop from the pipeline description, share it.
static void AttachCropResolver(GstElement* cropElem, const VideoCropRect& crop) {
    // The probe outlives this call, so the region it reads has to as well.
    // Owned by the element: freed with it, whichever bin ends up holding it.
    VideoCropRect* cropCopy = new VideoCropRect(crop);
    g_object_set_data_full(G_OBJECT(cropElem), "fpp-crop-rect", cropCopy,
                           [](gpointer p) { delete static_cast<VideoCropRect*>(p); });

    GstPad* sinkPad = gst_element_get_static_pad(cropElem, "sink");
    if (sinkPad) {
        gst_pad_add_probe(sinkPad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                          CropCapsProbe, cropCopy, nullptr);
        gst_object_unref(sinkPad);
    }

    LogInfo(VB_MEDIAOUT, "VideoOutputManager: '%s' shows source region %.1f%%,%.1f%% %.1f%%x%.1f%%%s\n",
            GST_ELEMENT_NAME(cropElem), crop.x * 100.0, crop.y * 100.0,
            crop.width * 100.0, crop.height * 100.0,
            crop.targetAspect > 0.0 ? ", cropped to the display's shape (fill)" : "");
}

GstElement* VideoOutputManager::CreateCropElement(const VideoCropRect& crop,
                                                  const std::string& name) {
    if (crop.IsFullFrame())
        return nullptr;
    if (!crop.IsValid()) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: ignoring invalid crop region "
                "%.3f,%.3f %.3fx%.3f for '%s'\n",
                crop.x, crop.y, crop.width, crop.height, name.c_str());
        return nullptr;
    }

    GstElement* cropElem = gst_element_factory_make("videocrop", name.c_str());
    if (!cropElem) {
        LogErr(VB_MEDIAOUT, "VideoOutputManager: videocrop element not available — "
               "is gstreamer1.0-plugins-good installed?  Output '%s' will show the full frame\n",
               name.c_str());
        // Permanent: the element appears only with a package install and a restart.
        WarningHolder::AddWarning(31, "Video crop unavailable: videocrop element missing (install gstreamer1.0-plugins-good)");
        return nullptr;
    }

    AttachCropResolver(cropElem, crop);
    return cropElem;
}

std::vector<GstElement*> VideoOutputManager::CreateScaleElements(
    const std::string& scaling, int displayWidth, int displayHeight,
    const std::string& namePrefix) {
    std::vector<GstElement*> elems;

    // "fit" is what kmssink does unaided; "fill" is already handled by the
    // crop's target aspect.  Neither needs an element, and adding one would
    // only cost a CPU rescale of every frame.
    if (scaling != "stretch")
        return elems;

    if (displayWidth <= 0 || displayHeight <= 0) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: '%s' asked for stretch but the display "
                "size is unknown — showing it fitted instead\n", namePrefix.c_str());
        return elems;
    }

    // add-borders=false is the whole point: with the output caps pinned to the
    // display's exact size and square pixels, videoscale has no freedom left
    // and scales non-uniformly rather than letterboxing.
    GstElement* scale = gst_element_factory_make("videoscale", (namePrefix + "_scale").c_str());
    GstElement* caps = gst_element_factory_make("capsfilter", (namePrefix + "_caps").c_str());
    if (!scale || !caps) {
        LogErr(VB_MEDIAOUT, "VideoOutputManager: videoscale/capsfilter unavailable for '%s' — "
               "showing it fitted instead\n", namePrefix.c_str());
        if (scale) gst_object_unref(scale);
        if (caps) gst_object_unref(caps);
        return elems;
    }

    g_object_set(scale, "add-borders", FALSE, NULL);

    GstCaps* c = gst_caps_new_simple("video/x-raw",
                                     "width", G_TYPE_INT, displayWidth,
                                     "height", G_TYPE_INT, displayHeight,
                                     "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                                     NULL);
    g_object_set(caps, "caps", c, NULL);
    gst_caps_unref(c);

    LogInfo(VB_MEDIAOUT, "VideoOutputManager: '%s' stretched to %dx%d (aspect ratio ignored)\n",
            namePrefix.c_str(), displayWidth, displayHeight);

    elems.push_back(scale);
    elems.push_back(caps);
    return elems;
}
#endif

// The name people give a screen of this shape ("16:9"), or "" for an unusual one.
static std::string ScreenShapeName(uint32_t width, uint32_t height) {
    static const struct {
        int w, h;
        const char* name;
    } kShapes[] = { { 16, 9, "16:9" }, { 16, 10, "16:10" }, { 4, 3, "4:3" }, { 5, 4, "5:4" }, { 21, 9, "21:9" } };
    double ratio = (double)width / height;
    for (const auto& s : kShapes) {
        if (std::fabs(ratio / ((double)s.w / s.h) - 1.0) < 0.03) {
            return s.name;
        }
    }
    return "";
}

// The Force HDMI Resolution values this board's dropdown offers: the list
// hdmi_table.json.php builds from hdmi_modes.json, with its Pi and Pi 4/5 tests.
static std::set<std::string> OfferedHdmiModes() {
    std::set<std::string> offered;
    Json::Value modes;
    if (!LoadJsonFromFile(getFPPDDir("/www/hdmi_modes.json"), modes) || !modes.isObject()) {
        return offered;
    }
    // Both from the board's model: "Raspberry Pi ..." for every Pi, and FPP's
    // own board type, so a Pi 400, CM4 or CM5 counts as its Pi.
    std::vector<std::string> lists = { "all" };
    std::string model = GetFileContents("/proc/device-tree/model");
    if (model.find("Raspberry Pi") != std::string::npos) {
        lists.push_back("pi");
    }
    MultiSyncSystemType board = MultiSync::ModelStringToType(model);
    if (board == kSysTypeFPPRaspberryPi4 || board == kSysTypeFPPRaspberryPi5) {
        lists.push_back("pi4pi5");
    }
    for (const auto& name : lists) {
        for (const auto& m : modes[name]) {
            offered.insert(m.asString());
        }
    }
    return offered;
}

std::string VideoOutputManager::AspectMismatchWarning(const std::string& display, const std::string& cardPath,
                                                      int connectorId, const std::string& reason) {
    // kmssink's "drmModeSetPlane failed: <translated strerror> (28)".  Revisit
    // once FPPOS ships GStreamer MR !5944: an ENOSPC here would then have
    // another cause (the Pi 0-3 display load limit) this banner would hide.
    if (reason.find("drmModeSetPlane failed") == std::string::npos || reason.find("(28)") == std::string::npos) {
        return "";
    }
    DrmCards::AspectMismatch m = DrmCards::CheckAspectMismatch(cardPath, connectorId);
    if (!m.found) {
        return "";
    }
    LogWarn(VB_MEDIAOUT, "%s reports a %ux%u mm screen but runs %dx%d@%d; kmssink treats that as non-square "
            "pixels and the display refuses the frame (FPP issue #3135)\n",
            display.c_str(), m.mmWidth, m.mmHeight, m.current.width, m.current.height, m.current.refresh);

    // The setting exists on a Pi and a BeagleBone Black (not BB64); Port 2 on a Pi only.
    std::string setting;
#if defined(PLATFORM_PI) || defined(PLATFORM_BBB)
    if (display == "HDMI-A-1") {
        setting = "Force HDMI Resolution";
    }
#endif
#if defined(PLATFORM_PI)
    if (display == "HDMI-A-2") {
        setting = "Force Port 2 HDMI Resolution";
    }
#endif
    // A square-pixel mode the dropdown offers: same refresh first (30 Hz is no
    // fix for a show), then nearest size.
    std::string fix;
    {
        std::set<std::string> offered;
        if (!setting.empty()) {
            offered = OfferedHdmiModes();
        }
        long area = (long)m.current.width * m.current.height;
        std::pair<int, long> best = { -1, -1 };
        for (const auto& mode : m.squareModes) {
            std::string name = std::to_string(mode.width) + "x" + std::to_string(mode.height) + "@" + std::to_string(mode.refresh);
            if (!setting.empty() && !offered.count(name)) {
                continue;
            }
            std::pair<int, long> key = { std::abs(mode.refresh - m.current.refresh),
                                         std::labs((long)mode.width * mode.height - area) };
            if (best.first < 0 || key < best) {
                best = key;
                fix = name;
            }
        }
    }

    std::string shape = ScreenShapeName(m.mmWidth, m.mmHeight);
    std::string text = "Video output to " + display + " failed: this display's reported screen shape" +
                       (shape.empty() ? "" : " (" + shape + ")") + " doesn't match its " +
                       std::to_string(m.current.width) + "x" + std::to_string(m.current.height) + " resolution. ";
    std::string target = !fix.empty() ? fix : shape.empty() ? "a resolution of the same shape" : "a " + shape + " resolution";
    if (setting.empty()) {
        return text + "Run the display at " + target + ".";
    }
    return text + "Set Status/Control > FPP Settings > Audio/Video > " + setting + " to " + target + " and reboot.";
}

VideoOutputManager& VideoOutputManager::Instance() {
    static VideoOutputManager instance;
    return instance;
}

VideoOutputManager::~VideoOutputManager() {
    Shutdown();
}

void VideoOutputManager::Init() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_initialized)
        return;

    // Only init if PipeWire backend is active (Simple or Advanced)
    if (!isPipeWireBackend()) {
        std::string backend = getSetting("MediaBackend");
        LogDebug(VB_MEDIAOUT, "VideoOutputManager: Skipping init (MediaBackend=%s, not pipewire)\n", backend.c_str());
        return;
    }

    // Check if video routing is configured
    std::string videoSink = getSetting("PipeWireVideoSinkName");
    if (videoSink.empty()) {
        LogDebug(VB_MEDIAOUT, "VideoOutputManager: No PipeWireVideoSinkName configured, skipping\n");
        return;
    }

    m_initialized = true;

    // Load config but don't start on-demand consumers yet — those start
    // when GStreamerOut calls StartConsumers() after the producer is ready.
    // However, consumers with a sourceNode (targeting a persistent video
    // input source) can start immediately.
    if (LoadConfig()) {
        // Persistent consumers (those with a sourceNode) are NOT started
        // here — they are deferred until NotifyProducerReady() is called
        // by VideoInputManager once the source pipeline has its first
        // video frame.  This avoids the consumer spinning on expensive
        // videoconvert+videoscale of black frames during the HLS buffering
        // window (which can burn a full CPU core at 30fps 1080p).
        int persistentCount = 0;
        for (auto& c : m_consumers) {
            if (!c.sourceNode.empty())
                persistentCount++;
        }
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Initialized with %d consumer(s) "
                "(%d persistent deferred, %d on-demand)\n",
                (int)m_consumers.size(), persistentCount,
                (int)m_consumers.size() - persistentCount);
        // Start SAP multicast announcer for any persistent RTP consumers
        if (HasRunningRtpLocked())
            StartSAPAnnouncer();
    }
}

void VideoOutputManager::Reload() {
    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Reloading configuration\n");

    // Stop SAP before taking the lock (SAP thread needs m_mutex)
    StopSAPAnnouncer();
    {
        std::lock_guard<std::mutex> rl(m_restartMutex);
        m_restarts.clear();
    }

    std::string savedProducer;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        StopAllConsumers();
        m_consumers.clear();
        savedProducer = m_activeProducer;
    }

    // Wait for detached teardown threads to finish releasing DRM/CMA
    // before starting new consumer pipelines.
    WaitForPendingTeardowns(5000);

    // Re-check if video routing is configured
    std::string videoSink = getSetting("PipeWireVideoSinkName");
    if (videoSink.empty()) {
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Video routing disabled (no PipeWireVideoSinkName)\n");
        return;
    }

    bool shouldStartSAP = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_initialized = true;

        if (LoadConfig()) {
            LogInfo(VB_MEDIAOUT, "VideoOutputManager: Reloaded with %d consumer(s)\n", (int)m_consumers.size());
            // If a producer was active, restart consumers targeting it
            if (!savedProducer.empty()) {
                m_activeProducer = savedProducer;
                for (auto& consumer : m_consumers) {
                    if (consumer.type == "rtp")
                        shouldStartSAP = true;
                    StartConsumer(consumer);
                }
            }

            // A consumer bound to a video input source is normally started by
            // NotifyProducerReady, which the source fires once its pipeline has
            // a first frame.  The stop above killed such a consumer while its
            // source carried on running, and a source that never stopped will
            // never fire that notification again — so without this the output
            // stays dark after every Apply until fppd or the source restarts.
            // That is what made a settings change look like it did nothing.
            for (auto& consumer : m_consumers) {
                if (consumer.sourceNode.empty() || consumer.running)
                    continue;
                if (!VideoInputManager::Instance().IsSourceRunning(consumer.sourceNode))
                    continue;  // still deferred: its source will notify us
                if (consumer.type == "rtp")
                    shouldStartSAP = true;
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: Restarting consumer '%s' — source '%s' "
                        "is already running, so no producer-ready notification is coming\n",
                        consumer.name.c_str(), consumer.sourceNode.c_str());
                if (!StartConsumer(consumer))
                    ScheduleConsumerRestart(consumer.sourceNode);
            }
        }
        shouldStartSAP = shouldStartSAP && HasRunningRtpLocked();
    }
    if (shouldStartSAP)
        StartSAPAnnouncer();
}

void VideoOutputManager::Shutdown() {
    // Idempotent: main() calls this at shutdown and ~VideoOutputManager() calls
    // it again at static-destruction time. Run the teardown only once.
    if (m_shutdownDone.exchange(true)) {
        return;
    }
    // Stop SAP announcer first — outside the lock because SAP thread needs m_mutex
    StopSAPAnnouncer();
    // The restart worker takes m_mutex too.
    std::thread restartWorker;
    {
        std::lock_guard<std::mutex> rl(m_restartMutex);
        m_stopRestarts = true;
        m_restarts.clear();
        restartWorker = std::move(m_restartThread);
    }
    m_restartCv.notify_all();
    if (restartWorker.joinable()) {
        restartWorker.join();
    }
    // The warm worker takes m_mutex too.
    std::thread warmWorker;
    {
        std::lock_guard<std::mutex> wl(m_warmMutex);
        m_stopWarm = true;
        m_prewarmRequests.clear();
        warmWorker = std::move(m_warmThread);
    }
    m_warmCv.notify_all();
    if (warmWorker.joinable()) {
        warmWorker.join();
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        StopAllConsumers();
        m_consumers.clear();
        m_activeProducer.clear();
        m_initialized = false;
    }
    // The teardown threads StopAllConsumers() started use this object's
    // teardown mutex and condition variable; at exit this object is destroyed
    // next, under them.  Bounded: a wedged teardown must not hang shutdown.
    WaitForPendingTeardowns(5000);
    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Shutdown complete\n");
}

void VideoOutputManager::StartConsumers(const std::string& producerNodeName,
                                        uint64_t producerGeneration) {
    bool shouldStartSAP = false;
    WaitForCmaIfLow();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_initialized || m_consumers.empty()) {
            return;
        }
        if (producerGeneration != 0 && producerGeneration != m_producerGeneration.load()) {
            // The producer was stopped between its start and this call (its
            // deferred attach runs on another thread).  Consumers started now
            // would run against a dead producer until the next track.
            LogDebug(VB_MEDIAOUT, "VideoOutputManager: producer '%s' already stopped, not starting consumers\n",
                     producerNodeName.c_str());
            return;
        }

        m_activeProducer = producerNodeName;

        // Extract stream slot number from producer node name (e.g. "fppd_video_stream_2" → 2)
        int producerSlot = 0;
        {
            const std::string prefix = "fppd_video_stream_";
            auto pos = producerNodeName.find(prefix);
            if (pos != std::string::npos) {
                std::string slotStr = producerNodeName.substr(pos + prefix.size());
                try { producerSlot = std::stoi(slotStr); } catch (...) {}
            }
        }

        // Only start consumers that don't have a fixed sourceNode — those
        // depend on fppd media playback.  Consumers with sourceNode are
        // already running (started at Init).
        // If the consumer has streamSlots configured, only start it for matching slots.
        int started = 0;
        int reused = 0;
        for (auto& consumer : m_consumers) {
            if (consumer.sourceNode.empty()) {
                // Check stream slot filter
                if (!consumer.streamSlots.empty() && producerSlot > 0) {
                    bool slotMatch = false;
                    for (int s : consumer.streamSlots) {
                        if (s == producerSlot) { slotMatch = true; break; }
                    }
                    if (!slotMatch) continue;
                }
                if (consumer.type == "rtp")
                    shouldStartSAP = true;
                if (consumer.running && consumer.parked) {
                    if (consumer.channel == producerNodeName) {
                        // Prewarmed or parked from the last video: only
                        // needs to go PLAYING.
                        ActivateConsumer(consumer);
                        started++;
                        reused++;
                        continue;
                    }
                    StopConsumer(consumer);  // parked on another slot's channel
                }
                StartConsumer(consumer);
                started++;
            }
        }
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Started %d on-demand consumer(s) (%d already built) "
                "targeting producer '%s' (slot %d)\n",
                started, reused, producerNodeName.c_str(), producerSlot);
        shouldStartSAP = shouldStartSAP && HasRunningRtpLocked();
    }
    // Start SAP announcer outside the lock (SAPAnnounceLoop needs m_mutex)
    if (shouldStartSAP)
        StartSAPAnnouncer();
}

void VideoOutputManager::ClaimConnectorForMedia(int connectorId) {
    if (connectorId <= 0) {
        return;
    }
    int stopped = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_mediaConnectors[connectorId]++;
        for (auto& c : m_consumers) {
            if (c.sourceNode.empty() || c.type != "hdmi" || c.connectorId != connectorId) {
                continue;
            }
            // Running or not, it waits for the media to finish: one that is
            // between retries would otherwise start up under the video.
            c.suspendedForMedia = true;
            if (c.running) {
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: '%s' stands aside for media on connector %s\n",
                        c.name.c_str(), c.connector.c_str());
                StopConsumer(c);
                stopped++;
            }
        }
    }
    if (stopped) {
        // Its lease on the connector goes once its pipeline is down; the
        // media's own lease needs it.
        WaitForPendingTeardowns(2000);
    }
}

void VideoOutputManager::ReleaseConnectorFromMedia(int connectorId) {
    if (connectorId <= 0) {
        return;
    }
    std::set<std::string> channels;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_mediaConnectors.find(connectorId);
        if (it == m_mediaConnectors.end()) {
            return;
        }
        if (--it->second > 0) {
            return;  // another slot's media still shows here
        }
        m_mediaConnectors.erase(it);
        for (auto& c : m_consumers) {
            if (c.suspendedForMedia && c.connectorId == connectorId) {
                // No media holds the connector now.  Cleared here, not on a
                // successful start: a comeback that fails (display off, a
                // pipeline that won't build) must leave it to the ordinary
                // retry, which skips a consumer still standing aside.
                c.suspendedForMedia = false;
                channels.insert(c.sourceNode);
            }
        }
    }
    // Through the retry worker, which brings a consumer back only while its
    // source runs (a dead source restarts itself and notifies).
    for (const auto& channel : channels) {
        ScheduleConsumerResume(channel, MEDIA_RESUME_DELAY_MS);
    }
}

void VideoOutputManager::NotifyProducerReady(const std::string& channelName) {
    WaitForCmaIfLow();
    std::lock_guard<std::mutex> lock(m_mutex);

    // Zombie sweep: a consumer whose bus-monitor thread saw ERROR/EOS sets
    // pipelineDead but leaves `running` true (nothing else clears it), so it
    // would hold its DRM lease and CMA forever and never be started again.
    // StopConsumer() clears `running` synchronously (only its pipeline-NULL
    // transition is detached), so the start loop below picks it straight up.
    for (auto& c : m_consumers) {
        if (c.sourceNode == channelName &&
            c.running && c.pipelineDead && c.pipelineDead->load()) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' pipeline died (ERROR/EOS) — tearing down for restart\n",
                    c.name.c_str());
            StopConsumer(c);
        }
    }

    // Group persistent HDMI consumers by sourceNode for grouped start.
    std::map<std::string, std::vector<size_t>> hdmiSourceGroups;
    for (size_t i = 0; i < m_consumers.size(); i++) {
        auto& c = m_consumers[i];
        if (c.sourceNode == channelName && !c.running && c.type == "hdmi") {
            hdmiSourceGroups[c.sourceNode].push_back(i);
        }
    }

    int started = 0;
    std::set<size_t> startedAsGroup;
    for (auto& [sourceNode, indices] : hdmiSourceGroups) {
        if (indices.size() > 1) {
            if (StartHdmiConsumerGroup(indices)) {
                started += indices.size();
                for (auto idx : indices) startedAsGroup.insert(idx);
            }
        }
    }

    for (size_t i = 0; i < m_consumers.size(); i++) {
        auto& c = m_consumers[i];
        if (c.sourceNode == channelName && !c.running
            && startedAsGroup.find(i) == startedAsGroup.end()) {
            if (StartConsumer(c))
                started++;
        }
    }

    if (started > 0)
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Producer '%s' ready — started %d consumer(s)\n",
                channelName.c_str(), started);

    // StartConsumer() refuses a display that isn't connected, and nothing
    // else will try it again while this source keeps running.  An HDMI
    // consumer saved without a connector id is a config error a retry
    // can't fix.
    // One standing aside for media comes back when the media releases it.
    for (const auto& c : m_consumers) {
        if (c.sourceNode == channelName && !c.running && !c.suspendedForMedia &&
            !(c.type == "hdmi" && (c.connectorId <= 0 || c.cardPath.empty()))) {
            ScheduleConsumerRestart(channelName);
            break;
        }
    }
}

void VideoOutputManager::ScheduleConsumerRestart(const std::string& channelName) {
    std::lock_guard<std::mutex> rl(m_restartMutex);
    if (m_stopRestarts) {
        return;
    }
    RestartState& r = m_restarts[channelName];
    if (r.pending) {
        return;  // one retry covers every consumer on the channel
    }
    auto now = std::chrono::steady_clock::now();
    if (r.delayMs == 0 || now - r.lastFailure > std::chrono::milliseconds(RESTART_QUIET_RESET_MS)) {
        r.delayMs = RESTART_MIN_DELAY_MS;
    } else {
        r.delayMs = std::min(r.delayMs * 2, RESTART_MAX_DELAY_MS);
    }
    r.lastFailure = now;
    r.due = now + std::chrono::milliseconds(r.delayMs);
    r.pending = true;
    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Retrying consumers of '%s' in %d ms\n",
            channelName.c_str(), r.delayMs);
    if (!m_restartRunning) {
        if (m_restartThread.joinable()) {
            m_restartThread.join();  // a finished worker; it no longer needs the lock
        }
        m_restartRunning = true;
        m_restartThread = std::thread([this]() { RestartWorker(); });
    }
    m_restartCv.notify_all();
}

void VideoOutputManager::ScheduleConsumerResume(const std::string& channelName, int delayMs) {
    std::lock_guard<std::mutex> rl(m_restartMutex);
    if (m_stopRestarts) {
        return;
    }
    RestartState& r = m_restarts[channelName];
    auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(delayMs);
    if (!r.pending || due < r.due) {
        r.due = due;
    }
    r.pending = true;
    if (!m_restartRunning) {
        if (m_restartThread.joinable()) {
            m_restartThread.join();
        }
        m_restartRunning = true;
        m_restartThread = std::thread([this]() { RestartWorker(); });
    }
    m_restartCv.notify_all();
}

void VideoOutputManager::RestartWorker() {
    SetThreadName("FPP-VideoOutRst");
    std::unique_lock<std::mutex> l(m_restartMutex);
    while (!m_stopRestarts) {
        std::string channel;
        std::chrono::steady_clock::time_point due;
        for (const auto& [name, r] : m_restarts) {
            if (r.pending && (channel.empty() || r.due < due)) {
                channel = name;
                due = r.due;
            }
        }
        if (channel.empty()) {
            break;
        }
        if (std::chrono::steady_clock::now() < due) {
            m_restartCv.wait_until(l, due);
            continue;
        }
        m_restarts[channel].pending = false;
        l.unlock();
        // A source that is down restarts itself and calls
        // NotifyProducerReady() when it is back, which is the same retry.
        if (VideoInputManager::Instance().IsSourceRunning(channel)) {
            NotifyProducerReady(channel);
        }
        l.lock();
    }
    m_restartRunning = false;
}

bool VideoOutputManager::HasSlotChannelConsumers(int streamSlot) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& c : m_consumers) {
        if (IsSlotChannelMember(c, streamSlot))
            return true;
    }
    return false;
}

bool VideoOutputManager::IsSlotChannelMember(const ConsumerInfo& c, int streamSlot) {
    if ((c.type != "overlay" && c.type != "rtp") || !c.sourceNode.empty())
        return false;
    return c.streamSlots.empty() || streamSlot <= 0 ||
           std::find(c.streamSlots.begin(), c.streamSlots.end(), streamSlot) != c.streamSlots.end();
}

bool VideoOutputManager::GetSlotChannelOverlaySize(int streamSlot, int& width, int& height) const {
    width = 0;
    height = 0;
    const std::string channel = StreamSlotManager::GetVideoNodeName(streamSlot);
    int maxW = 0;
    int maxH = 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& c : m_consumers) {
        // A consumer bound to a fixed source reads only that source, whatever
        // plays -- unless the source it names is this very channel.
        if (!c.sourceNode.empty()) {
            if (c.sourceNode == channel)
                return false;
            continue;
        }
        if (!c.streamSlots.empty() && streamSlot > 0 &&
            std::find(c.streamSlots.begin(), c.streamSlots.end(), streamSlot) == c.streamSlots.end())
            continue;
        if (c.type == "overlay") {
            PixelOverlayModel* model = PixelOverlayManager::INSTANCE.getModel(c.overlayModel);
            if (!model || model->getWidth() <= 0 || model->getHeight() <= 0)
                return false;
            maxW = std::max(maxW, model->getWidth());
            maxH = std::max(maxH, model->getHeight());
            continue;
        }
        if (c.type == "hdmi") {
            // StartConsumer() never starts these HDMI members, so they don't read
            // the channel (same tests, same order: keep in step with it and
            // StartHdmiConsumerGroup()).  Usually it is the member media shows on.
            if (c.connectorId <= 0 || c.cardPath.empty())
                continue;
#ifdef HAS_GSTREAMER
            if (!c.connector.empty() && !GStreamerOutput::ResolveDrmConnector(c.connector).connected)
                continue;
#endif
            if (m_mediaConnectors.count(c.connectorId))
                continue;
        }
        // RTP, any other HDMI member, or an unknown type: full size, as before.
        return false;
    }
    if (maxW <= 0 || maxH <= 0)
        return false;
    width = maxW;
    height = maxH;
    return true;
}

std::vector<VideoOutputManager::HdmiConsumerInfo> VideoOutputManager::GetHdmiConsumers(
    int streamSlot, const std::set<int>& skipConnectorIds) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<HdmiConsumerInfo> result;
    for (const auto& c : m_consumers) {
        if (c.type != "hdmi" || c.connectorId <= 0)
            continue;
        // Only on-demand consumers (no fixed sourceNode)
        if (!c.sourceNode.empty())
            continue;
        // Stream slot filter
        if (!c.streamSlots.empty() && streamSlot > 0) {
            bool match = false;
            for (int s : c.streamSlots)
                if (s == streamSlot) { match = true; break; }
            if (!match) continue;
        }
        HdmiConsumerInfo info;
        info.connectorId = c.connectorId;
        info.connector = c.connector;
        info.cardPath = c.cardPath;
        info.width = c.width;
        info.height = c.height;
        info.crop = c.crop;
        info.scaling = c.scaling.empty() ? "fit" : c.scaling;

        // The cardPath/connectorId stored in the config were captured when the
        // group was configured, but DRM card numbering is not stable across
        // reboots (a Pi5 was observed moving HDMI from card2 to card1 simply by
        // rebooting).  A stale path points kmssink at the wrong device, so
        // re-resolve from the connector name — which is stable — and only fall
        // back to the stored values if the connector can't be found now.
        // Done before the skipConnectorIds test because the caller's skip list
        // is built from live lookups, so it must be compared against a live id.
        // Without GStreamer there is no DRM resolver, so the stored values
        // assigned above stand as-is.
#ifdef HAS_GSTREAMER
        if (!c.connector.empty()) {
            auto live = GStreamerOutput::ResolveDrmConnector(c.connector);
            if (!live.cardPath.empty()) {
                if (live.cardPath != c.cardPath) {
                    LogInfo(VB_MEDIAOUT,
                            "VideoOutputManager: %s moved %s → %s since config was saved; using current path\n",
                            c.connector.c_str(), c.cardPath.c_str(), live.cardPath.c_str());
                }
                info.cardPath = live.cardPath;
            }
            if (live.connectorId > 0)
                info.connectorId = live.connectorId;
            // The stored size is the mode that was active when the group was
            // saved; the display may have been re-plugged at another mode
            // since, and for a connector that was down at save time it is 0.
            // Both "fill" and "stretch" are defined against the real panel, so
            // prefer what the connector reports now.
            if (live.displayWidth > 0 && live.displayHeight > 0) {
                info.width = live.displayWidth;
                info.height = live.displayHeight;
            }
        }
#endif

        // "fill" is expressed as a crop to the display's shape, so the single
        // videocrop already next to the sink delivers it for free.  Without a
        // known display size there is no shape to crop to, so it stays "fit".
        if (info.scaling == "fill" && info.width > 0 && info.height > 0)
            info.crop.targetAspect = (double)info.width / (double)info.height;

        if (skipConnectorIds.count(info.connectorId))
            continue;
        // One display takes one on-demand output.  Two enabled groups that
        // both list the same connector all subscribe to the one video bus, so
        // without this a single video asks for two kmssinks on that connector;
        // GStreamerOut names each sink branch after its connector, and the
        // second branch's elements collide in the bin.  The first entry wins,
        // which is also the one GetHdmiCropForConnector() reports.
        if (std::any_of(result.begin(), result.end(),
                        [&](const HdmiConsumerInfo& r) { return r.connectorId == info.connectorId; })) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: %s is already driven by an earlier video output; "
                                 "ignoring '%s' for this stream\n",
                    c.connector.empty() ? std::to_string(info.connectorId).c_str() : c.connector.c_str(),
                    c.name.c_str());
            continue;
        }
        result.push_back(info);
    }
    return result;
}

VideoCropRect VideoOutputManager::GetHdmiCropForConnector(int streamSlot, int connectorId) const {
    if (connectorId <= 0)
        return VideoCropRect();

    // Deliberately no lock here and no skip list: GetHdmiConsumers takes the
    // lock itself, and reusing it keeps the entry matching (on-demand only,
    // stream-slot filter) and the live connector re-resolution in one place.
    for (const auto& info : GetHdmiConsumers(streamSlot)) {
        if (info.connectorId == connectorId)
            return info.crop;
    }
    return VideoCropRect();
}

std::string VideoOutputManager::GetHdmiScalingForConnector(int streamSlot, int connectorId) const {
    if (connectorId <= 0)
        return "fit";

    // Same no-lock, no-skip-list rationale as GetHdmiCropForConnector.
    for (const auto& info : GetHdmiConsumers(streamSlot)) {
        if (info.connectorId == connectorId)
            return info.scaling;
    }
    return "fit";
}

void VideoOutputManager::StopConsumers() {
    bool shouldStopSAP = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_producerGeneration++;
        if (!m_initialized) return;

        // Only stop on-demand consumers (those without a fixed sourceNode).
        // Persistent-source consumers keep running independently of media playback.
        // Overlay and RTP members are parked instead, for the next video.
        int stopped = 0;
        int parked = 0;
        const uint64_t holdUntil = GetTimeMS() + LINGER_MS;
        for (auto& consumer : m_consumers) {
            if (!consumer.sourceNode.empty() || !consumer.running || consumer.parked)
                continue;
            if (IsSlotChannelMember(consumer, 0)) {
                ParkConsumer(consumer, holdUntil);
                parked++;
            } else {
                StopConsumer(consumer);
                stopped++;
            }
        }
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Stopped %d and parked %d on-demand consumer(s) (producer gone)\n",
                stopped, parked);
        m_activeProducer.clear();

        // Check if any RTP consumers are still running (persistent-source)
        shouldStopSAP = !HasRunningRtpLocked();
        if (parked) {
            KickWarmWorker();
        }
    }
    if (shouldStopSAP)
        StopSAPAnnouncer();
}

void VideoOutputManager::SetProducerHeld(bool held) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    guint64 timeout = held ? HELD_TIMEOUT_NS : SOURCE_TIMEOUT_NS;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& consumer : m_consumers) {
        if (!consumer.sourceNode.empty() || !consumer.running || !consumer.pipeline) {
            continue;
        }
        // Read for every frame, so this takes effect at once
        GstIterator* it = gst_bin_iterate_all_by_element_factory_name(GST_BIN(consumer.pipeline), "intervideosrc");
        gst_iterator_foreach(
            it,
            [](const GValue* item, gpointer timeout) {
                g_object_set(g_value_get_object(item), "timeout", *(guint64*)timeout, NULL);
            },
            &timeout);
        gst_iterator_free(it);
    }
#endif
}

void VideoOutputManager::ActivateConsumer(ConsumerInfo& consumer) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    if (consumer.overlayState) {
        std::lock_guard<std::mutex> lock(consumer.overlayState->mtx);
        consumer.overlayState->wasDisabled = false;
        consumer.overlayState->active = true;
    }
    {
        std::lock_guard<std::mutex> sl(*consumer.stateLock);
        consumer.playing->store(true);
        if (consumer.pipeline) {
            gst_element_set_state(consumer.pipeline, GST_STATE_PLAYING);
        }
    }
    consumer.parked = false;
    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' resumed on %s\n",
            consumer.name.c_str(), consumer.channel.c_str());
#endif
}

void VideoOutputManager::ParkConsumer(ConsumerInfo& consumer, uint64_t holdUntilMs) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    // Stop showing first, then give the model back, as StopConsumer does.
    if (consumer.overlayState) {
        std::shared_ptr<OverlayState> state = consumer.overlayState;
        std::lock_guard<std::mutex> lock(state->mtx);
        state->active = false;
        if (state->wasDisabled && state->model) {
            state->model->setState(PixelOverlayState(PixelOverlayState::Disabled));
        }
        state->wasDisabled = false;
    }
    // PAUSED stops the source (it is live), so an RTP member stops sending
    // too.  On its own thread, like StopConsumer's teardown: the streaming
    // thread may be inside a callback the caller's locks could block.
    if (consumer.pipeline) {
        GstElement* p = GST_ELEMENT(gst_object_ref(consumer.pipeline));
        std::shared_ptr<std::atomic<bool>> playing = consumer.playing;
        std::shared_ptr<std::mutex> stateLock = consumer.stateLock;
        std::shared_ptr<std::atomic<bool>> stopping = consumer.shutdownRequested;
        playing->store(false);
        std::thread([p, playing, stateLock, stopping]() {
            {
                // Not once StopConsumer() has begun tearing this run down:
                // running after its NULL, PAUSED brought the pipeline back
                // up -- kmssink and all -- after its DRM lease was returned.
                std::lock_guard<std::mutex> sl(*stateLock);
                if (!playing->load() && !stopping->load()) {
                    gst_element_set_state(p, GST_STATE_PAUSED);
                }
            }
            gst_object_unref(p);
        }).detach();
    }
    consumer.parked = true;
    consumer.holdUntilMs = holdUntilMs;
    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' parked for %d ms\n",
            consumer.name.c_str(), (int)(holdUntilMs - GetTimeMS()));
#endif
}

void VideoOutputManager::Prewarm(int streamSlot, int holdMs) {
    if (streamSlot <= 0) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_initialized || !std::any_of(m_consumers.begin(), m_consumers.end(),
                                           [streamSlot](const ConsumerInfo& c) { return IsSlotChannelMember(c, streamSlot); })) {
            return;
        }
    }
    {
        std::lock_guard<std::mutex> wl(m_warmMutex);
        uint64_t& until = m_prewarmRequests[streamSlot];
        until = std::max<uint64_t>(until, GetTimeMS() + holdMs);
    }
    KickWarmWorker();
}

void VideoOutputManager::KickWarmWorker() {
    std::lock_guard<std::mutex> wl(m_warmMutex);
    if (m_stopWarm) {
        return;
    }
    if (!m_warmThread.joinable()) {
        m_warmThread = std::thread([this]() { WarmWorker(); });
    }
    m_warmCv.notify_all();
}

void VideoOutputManager::WarmWorker() {
    SetThreadName("FPP-VideoWarm");
    std::unique_lock<std::mutex> wl(m_warmMutex);
    while (!m_stopWarm) {
        std::map<int, uint64_t> requests;
        requests.swap(m_prewarmRequests);
        wl.unlock();
        ServiceWarm(requests);
        wl.lock();
        if (m_stopWarm) {
            break;
        }
        if (m_prewarmRequests.empty()) {
            m_warmCv.wait_for(wl, std::chrono::milliseconds(250));
        }
    }
}

void VideoOutputManager::ServiceWarm(const std::map<int, uint64_t>& requests) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    if (!requests.empty()) {
        WaitForCmaIfLow();
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_initialized) {
        return;
    }
    for (const auto& [slot, holdUntil] : requests) {
        const std::string channel = StreamSlotManager::GetVideoNodeName(slot);
        for (auto& consumer : m_consumers) {
            if (!IsSlotChannelMember(consumer, slot)) {
                continue;
            }
            if (consumer.running) {
                if (!consumer.parked) {
                    continue;  // showing a video now
                }
                if (consumer.channel == channel) {
                    consumer.holdUntilMs = std::max(consumer.holdUntilMs, holdUntil);
                    continue;
                }
                StopConsumer(consumer);  // parked on another slot's channel
            }
            if (StartConsumer(consumer, channel, false)) {
                consumer.holdUntilMs = holdUntil;
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' prewarmed on %s\n",
                        consumer.name.c_str(), channel.c_str());
            }
        }
    }
    const uint64_t now = GetTimeMS();
    for (auto& consumer : m_consumers) {
        if (consumer.running && consumer.parked && now >= consumer.holdUntilMs) {
            LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' idle, tearing it down\n",
                    consumer.name.c_str());
            StopConsumer(consumer);
        }
    }
#endif
}

bool VideoOutputManager::HasConsumers() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_consumers.empty();
}

bool VideoOutputManager::HasActiveConsumers() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& c : m_consumers) {
        if (c.running && !c.parked)
            return true;
    }
    return false;
}

int VideoOutputManager::ActiveConsumerCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    int count = 0;
    for (const auto& c : m_consumers) {
        if (c.running && !c.parked)
            count++;
    }
    return count;
}

bool VideoOutputManager::LoadConfig() {
    std::string configPath = FPP_DIR_MEDIA("/config/pipewire-video-consumers.json");

    if (!FileExists(configPath)) {
        LogDebug(VB_MEDIAOUT, "VideoOutputManager: No consumer config at %s\n", configPath.c_str());
        return false;
    }

    std::ifstream ifs(configPath);
    if (!ifs.is_open()) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Cannot open %s\n", configPath.c_str());
        return false;
    }

    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errors;
    if (!Json::parseFromStream(builder, ifs, &root, &errors)) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: JSON parse error: %s\n", errors.c_str());
        return false;
    }

    if (!root.isArray()) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Config is not an array\n");
        return false;
    }

    for (const auto& entry : root) {
        ConsumerInfo ci;
        // asInt()/asString() throw on a value of the wrong type, and this
        // runs at startup with nothing above to catch it; skip that consumer.
        try {
            if (!entry.isObject()) {
                continue;
            }
            ci.id = entry.get("id", 0).asInt();
            ci.name = entry.get("name", "").asString();
            ci.type = entry.get("type", "").asString();
            // RTSP members share this file but RTSPOutputManager serves them.
            if (ci.type == "rtsp") {
                continue;
            }
            ci.pipeWireNodeName = entry.get("pipeWireNodeName", "").asString();

            if (ci.type == "hdmi") {
                ci.connector = entry.get("connector", "").asString();
                ci.cardPath = entry.get("cardPath", "").asString();
                ci.connectorId = entry.get("connectorId", -1).asInt();
                ci.width = entry.get("width", 0).asInt();
                ci.height = entry.get("height", 0).asInt();
                ci.scaling = entry.get("scaling", "fit").asString();
                // Anything else would silently land in the "not stretch, not fill"
                // bucket and look like fit without saying so.
                if (ci.scaling != "fit" && ci.scaling != "fill" && ci.scaling != "stretch") {
                    LogWarn(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' has unknown scaling "
                            "mode '%s' — using fit\n", ci.name.c_str(), ci.scaling.c_str());
                    ci.scaling = "fit";
                }
                // Optional sub-region of the source, as fractions of the frame.
                // Absent (the common case) leaves the full-frame default.
                if (entry.isMember("crop") && entry["crop"].isObject()) {
                    const Json::Value& c = entry["crop"];
                    ci.crop.x = c.get("x", 0.0).asDouble();
                    ci.crop.y = c.get("y", 0.0).asDouble();
                    ci.crop.width = c.get("width", 1.0).asDouble();
                    ci.crop.height = c.get("height", 1.0).asDouble();
                    if (!ci.crop.IsValid()) {
                        LogWarn(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' has an out-of-range "
                                "crop region (%.3f,%.3f %.3fx%.3f) — using the full frame\n",
                                ci.name.c_str(), ci.crop.x, ci.crop.y, ci.crop.width, ci.crop.height);
                        ci.crop = VideoCropRect();
                    }
                }
            } else if (ci.type == "overlay") {
                ci.overlayModel = entry.get("overlayModel", "").asString();
            } else if (ci.type == "rtp") {
                ci.address = entry.get("address", "239.0.0.1").asString();
                ci.port = entry.get("port", 5004).asInt();
                ci.rtpEncoding = entry.get("encoding", "raw").asString();
            }

            if (ci.type.empty() || ci.pipeWireNodeName.empty()) {
                LogWarn(VB_MEDIAOUT, "VideoOutputManager: Skipping consumer with missing type or node name\n");
                continue;
            }

            ci.sourceNode = entry.get("sourceNode", "").asString();

            if (entry.isMember("streamSlots") && entry["streamSlots"].isArray()) {
                for (const auto& s : entry["streamSlots"]) {
                    int slot = s.asInt();
                    if (slot >= 1 && slot <= 5)
                        ci.streamSlots.push_back(slot);
                }
            }
        } catch (const std::exception& ex) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: skipping a consumer in %s, a value has the wrong type: %s\n",
                    configPath.c_str(), ex.what());
            continue;
        }

        // Both go into a gst_parse_launch() description unquoted; a space or
        // '!' would re-parse as extra pipeline elements.  Real node names and
        // addresses never need anything outside these characters.
        auto onlyChars = [](const std::string& v, const char* extra) {
            for (unsigned char c : v) {
                if (!std::isalnum(c) && !strchr(extra, c)) {
                    return false;
                }
            }
            return true;
        };
        if (!onlyChars(ci.sourceNode, "_.-") ||
            (ci.type == "rtp" && (ci.address.empty() || !onlyChars(ci.address, ".-:")))) {
            LogErr(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' has an invalid source or address, skipping it\n",
                   ci.name.c_str());
            continue;
        }

        m_consumers.push_back(std::move(ci));
    }

    return !m_consumers.empty();
}

bool VideoOutputManager::StartHdmiConsumerGroup(const std::vector<size_t>& indices) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    // Consumers start from a config reload, which can happen before any media
    // has played -- and playback used to be the only caller of gst_init().
    // See VideoInputManager::StartSource().
    GStreamerOutput::EnsureGStreamerInit();

    if (indices.size() < 2) return false;

    // The first consumer in the group owns the pipeline
    size_t ownerIdx = indices[0];
    ConsumerInfo& owner = m_consumers[ownerIdx];

    if (owner.running) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Group owner '%s' already running\n", owner.name.c_str());
        return true;
    }

    setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire-fpp", 0);

    // Validate all consumers and check connector connectivity
    std::vector<size_t> validIndices;
    for (size_t idx : indices) {
        auto& c = m_consumers[idx];
        if (c.connectorId <= 0 || c.cardPath.empty()) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: Skipping group member '%s' — no valid connector\n", c.name.c_str());
            continue;
        }
        if (!c.connector.empty()) {
            auto drmCheck = GStreamerOutput::ResolveDrmConnector(c.connector);
            if (!drmCheck.connected) {
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: Skipping group member '%s' — connector %s not connected\n",
                        c.name.c_str(), c.connector.c_str());
                continue;
            }
        }
        if (m_mediaConnectors.count(c.connectorId)) {
            c.suspendedForMedia = true;
            continue;
        }
        validIndices.push_back(idx);
    }
    if (validIndices.empty()) return false;
    if (validIndices.size() == 1) {
        // Only one valid — fall back to single consumer
        return StartConsumer(m_consumers[validIndices[0]]);
    }

    // Start each consumer as an independent pipeline with its own intervideosrc.
    // This avoids CMA/DRM buffer exhaustion issues when both kmssink elements
    // in a combined pipeline allocate dumb buffers simultaneously on a shared fd.
    bool allOk = true;
    for (size_t i = 0; i < validIndices.size(); i++) {
        if (!StartConsumer(m_consumers[validIndices[i]])) {
            allOk = false;
        }
    }
    return allOk;

#if 0 // Combined pipeline disabled — see comment above
    std::string sourceNodeName = m_consumers[validIndices[0]].sourceNode;
    std::string pipelineDesc = "intervideosrc timeout=5000000000 channel=" + sourceNodeName
        + " ! videoconvert ! tee name=t";
    std::string names; // for logging
    for (size_t i = 0; i < validIndices.size(); i++) {
        auto& c = m_consumers[validIndices[i]];
        std::string sinkName = "sink" + std::to_string(i);
        pipelineDesc += " t. ! queue max-size-buffers=2 leaky=downstream ! videoscale ! ";
        if (c.width > 0 && c.height > 0) {
            // Square pixels for the same reason as the producer caps: without
            // it videoscale satisfies the size request by bending the PAR and
            // the picture reaches the sink with the wrong display aspect.
            pipelineDesc += "video/x-raw,format=BGRx,width=" + std::to_string(c.width)
                         + ",height=" + std::to_string(c.height)
                         + ",pixel-aspect-ratio=1/1 ! ";
        } else {
            pipelineDesc += "video/x-raw,format=BGRx ! ";
        }
        pipelineDesc += "kmssink name=" + sinkName + " sync=false"
                     " connector-id=" + std::to_string(c.connectorId)
                     + " restore-crtc=true skip-vsync=true";
        if (!names.empty()) names += ", ";
        names += c.name;
    }

    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Starting HDMI group [%s] with combined pipeline: %s\n",
            names.c_str(), pipelineDesc.c_str());

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(pipelineDesc.c_str(), &error);
    if (!pipeline) {
        LogErr(VB_MEDIAOUT, "VideoOutputManager: Group pipeline creation failed: %s\n",
               error ? error->message : "unknown");
        WarningHolder::AddWarning(31, "Video output group pipeline creation failed");
        if (error) g_error_free(error);
        return false;
    }
    if (error) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Group pipeline warning: %s\n", error->message);
        g_error_free(error);
    }

    // intervideosrc is configured inline (channel name in pipeline desc).\n    // No PipeWire node configuration or manual pw-link needed.

    // Configure each kmssink with shared DRM fd and plane
    for (size_t i = 0; i < validIndices.size(); i++) {
        auto& c = m_consumers[validIndices[i]];
        std::string sinkName = "sink" + std::to_string(i);
        GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), sinkName.c_str());
        if (sink) {
            // Prefer live-resolved card path over config value
            std::string resolvedCard;
            int resolvedConnId = c.connectorId;
            if (!c.connector.empty()) {
                auto drmCheck = GStreamerOutput::ResolveDrmConnector(c.connector);
                resolvedCard = drmCheck.cardPath;
                if (drmCheck.connectorId > 0)
                    resolvedConnId = drmCheck.connectorId;
            }
            std::string cardForFd = !resolvedCard.empty() ? resolvedCard : c.cardPath;
            int drmFd = cardForFd.empty() ? -1 : GStreamerOutput::GetSharedDrmFd(cardForFd);
            if (drmFd >= 0) {
                g_object_set(sink, "fd", drmFd, NULL);
                int planeId = GStreamerOutput::FindPrimaryPlaneForConnector(drmFd, resolvedConnId);
                if (planeId >= 0) {
                    g_object_set(sink, "plane-id", planeId, NULL);
                }
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group sink '%s' fd=%d plane=%d connector=%d\n",
                        c.name.c_str(), drmFd, planeId, resolvedConnId);
            } else {
                g_object_set(sink, "driver-name", "vc4", NULL);
            }
            gst_object_unref(sink);
        }
    }

    // Store pipeline in the first valid consumer (the "owner")
    size_t pipelineOwnerIdx = validIndices[0];
    m_consumers[pipelineOwnerIdx].pipeline = pipeline;
    m_consumers[pipelineOwnerIdx].shutdownRequested = false;
    m_consumers[pipelineOwnerIdx].running = true;
    m_consumers[pipelineOwnerIdx].groupPipelineOwnerIdx = -1; // owner

    // Mark other group members as running, pointing to the owner
    for (size_t i = 1; i < validIndices.size(); i++) {
        auto& c = m_consumers[validIndices[i]];
        c.running = true;
        c.shutdownRequested = false;
        c.pipeline = nullptr;
        c.groupPipelineOwnerIdx = (int)pipelineOwnerIdx;
    }

    // Start background thread for pipeline lifecycle
    std::string groupNames = names;
    std::atomic<bool>* shutdownFlag = &m_consumers[pipelineOwnerIdx].shutdownRequested;

    m_consumers[pipelineOwnerIdx].startThread = std::thread(
        [pipeline, groupNames, shutdownFlag]() {
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] background thread starting\n", groupNames.c_str());

        GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_PLAYING);
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] set_state(PLAYING) returned %d\n",
                groupNames.c_str(), (int)ret);

        if (ret == GST_STATE_CHANGE_FAILURE) {
            if (!shutdownFlag->load())
                LogWarn(VB_MEDIAOUT, "VideoOutputManager: Group [%s] pipeline failed to start\n", groupNames.c_str());
            return;
        }

        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] pipeline reached PLAYING\n", groupNames.c_str());

        // Bus monitor loop
        GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));
        int busLoopIter = 0;
        while (!shutdownFlag->load()) {
            GstMessage* msg = gst_bus_timed_pop(bus, 500 * GST_MSECOND);
            busLoopIter++;
            if (busLoopIter % 10 == 1) {
                GstState cur = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
                gst_element_get_state(pipeline, &cur, &pend, 0);
                if (cur != GST_STATE_PLAYING || pend != GST_STATE_VOID_PENDING) {
                    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] state check: current=%d pending=%d\n",
                            groupNames.c_str(), (int)cur, (int)pend);
                }
            }
            if (!msg) continue;
            switch (GST_MESSAGE_TYPE(msg)) {
                case GST_MESSAGE_ERROR: {
                    GError* err = nullptr; gchar* debug = nullptr;
                    gst_message_parse_error(msg, &err, &debug);
                    if (!shutdownFlag->load())
                        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Group [%s] error: %s (%s)\n",
                                groupNames.c_str(), err ? err->message : "?", debug ? debug : "");
                    if (err) g_error_free(err); g_free(debug);
                    gst_message_unref(msg); gst_object_unref(bus);
                    return;
                }
                case GST_MESSAGE_EOS:
                    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] EOS\n", groupNames.c_str());
                    gst_message_unref(msg); gst_object_unref(bus);
                    return;
                case GST_MESSAGE_ASYNC_DONE:
                    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] ASYNC_DONE (preroll complete)\n",
                            groupNames.c_str());
                    break;
                case GST_MESSAGE_STATE_CHANGED:
                    if (GST_MESSAGE_SRC(msg) == GST_OBJECT(pipeline)) {
                        GstState oldSt, newSt, pendSt;
                        gst_message_parse_state_changed(msg, &oldSt, &newSt, &pendSt);
                        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] state %d -> %d (pending %d)\n",
                                groupNames.c_str(), (int)oldSt, (int)newSt, (int)pendSt);
                    }
                    break;
                case GST_MESSAGE_WARNING: {
                    GError* err = nullptr; gchar* debug = nullptr;
                    gst_message_parse_warning(msg, &err, &debug);
                    LogWarn(VB_MEDIAOUT, "VideoOutputManager: Group [%s] warning: %s (%s)\n",
                            groupNames.c_str(), err ? err->message : "?", debug ? debug : "");
                    if (err) g_error_free(err); g_free(debug);
                    break;
                }
                default: break;
            }
            gst_message_unref(msg);
        }
        gst_object_unref(bus);
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Group [%s] background thread exiting\n", groupNames.c_str());
    });

    return true;
#endif // #if 0 -- combined pipeline disabled
#else
    return false;
#endif
}

bool VideoOutputManager::StartConsumer(ConsumerInfo& consumer, const std::string& channelArg,
                                       bool startPlaying) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    GStreamerOutput::EnsureGStreamerInit();

    if (consumer.running) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' already running\n", consumer.name.c_str());
        return true;
    }

    // Set PipeWire env (same as GStreamerOut)
    setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire-fpp", 0);

    // Build GStreamer consumer pipeline description
    std::string pipelineDesc;

    // Common source: intervideosrc reads from source's intervideosink channel.
    // This uses GStreamer's in-process inter-pipeline communication,
    // bypassing PipeWire for video (PipeWire's video driver scheduling
    // cannot drive video graph cycles at rate=0).
    // timeout=5s — must not overflow gint64 when converted to microseconds
    // and added to g_get_monotonic_time(); UINT64_MAX caused spin-loop.
    // A consumer without a fixed source follows media playback, which
    // publishes the active slot's channel (StartConsumers() records which).
    const std::string channel = !channelArg.empty() ? channelArg
                              : consumer.sourceNode.empty() ? m_activeProducer : consumer.sourceNode;
    if (channel.empty()) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' has no source to read\n", consumer.name.c_str());
        return false;
    }
    const std::string srcDesc = "intervideosrc timeout=" + std::to_string(SOURCE_TIMEOUT_NS) + " channel="
                              + channel + " ! videoconvert ! ";
    pipelineDesc = srcDesc + "videoscale ! ";

    if (consumer.type == "hdmi") {
        if (consumer.connectorId <= 0 || consumer.cardPath.empty()) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: HDMI consumer '%s' has no valid connector\n", consumer.name.c_str());
            return false;
        }

        // GetSlotChannelOverlaySize() and StartHdmiConsumerGroup() repeat
        // this function's three skip tests for HDMI members (no connector,
        // not connected, media shows on it): keep the three in step.
        //
        // Check if the connector is actually connected before launching
        // a consumer pipeline — avoids wasted effort and error log noise.
        // The mode reported here is also the authority on the display size:
        // the values in the config are whatever was current when the group was
        // saved, and are 0 for a connector that was down at the time.  "fill"
        // and "stretch" are both defined against the real panel, so they need
        // the live figures.
        int dispW = consumer.width;
        int dispH = consumer.height;
        if (!consumer.connector.empty()) {
            auto drmCheck = GStreamerOutput::ResolveDrmConnector(consumer.connector);
            if (!drmCheck.connected) {
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: Skipping HDMI consumer '%s' — "
                        "connector %s (id=%d) is not connected\n",
                        consumer.name.c_str(), consumer.connector.c_str(), consumer.connectorId);
                return false;
            }
            if (drmCheck.displayWidth > 0 && drmCheck.displayHeight > 0) {
                dispW = drmCheck.displayWidth;
                dispH = drmCheck.displayHeight;
            }
        }

        // Media playback shows on this connector (its kmssink holds it); a
        // persistent consumer comes back when that ends.  Two kmssinks cannot
        // share one connector.
        if (m_mediaConnectors.count(consumer.connectorId)) {
            if (!consumer.sourceNode.empty()) {
                consumer.suspendedForMedia = true;
            }
            LogInfo(VB_MEDIAOUT, "VideoOutputManager: Skipping HDMI consumer '%s' — "
                    "media is playing on connector %s (id=%d)\n",
                    consumer.name.c_str(), consumer.connector.c_str(), consumer.connectorId);
            return false;
        }

        // Check CMA memory before starting HDMI consumer — kmssink needs
        // ~16-24 MB of CMA for dumb buffers.  CmaFree may appear low because
        // the kernel uses CMA pages for general movable allocations; those
        // pages are migrated on demand when a real DMA allocation occurs.
        // The wait for in-flight teardowns to give their buffers back happens
        // before m_mutex is taken (WaitForCmaIfLow()); here just warn and
        // proceed — the kernel will attempt CMA migration, and if it truly
        // fails the DRM ioctl (and hence pipeline start) will error out on
        // its own.
        {
            long cmaFreeKB = ReadCmaFreeKB();
            if (cmaFreeKB >= 0 && cmaFreeKB < CMA_WARN_KB) {
                LogWarn(VB_MEDIAOUT, "VideoOutputManager: CMA low (%ld kB) for '%s' — "
                        "proceeding anyway (kernel will attempt CMA migration)\n",
                        cmaFreeKB, consumer.name.c_str());
            }
        }

        // Add scaling caps for kmssink (vc4 DRM).  Do NOT force BGRx —
        // vc4 display hardware on all Pi models (3/4/5) natively accepts
        // YUV formats (I420, NV12) and performs YUV→RGB conversion in the
        // HVS scanout pipeline for free.  Letting GStreamer auto-negotiate
        // the format keeps the data in YUV end-to-end so videoscale
        // processes 1.5 bytes/pixel instead of 4 (BGRx), cutting CPU by ~60%.
        int fps = VideoInputManager::Instance().GetSourceFramerate(consumer.sourceNode);
        if (fps <= 0) fps = 30;  // fallback for on-demand consumers

        // How the frame meets the panel.  kmssink scales whatever it is given
        // up to the display preserving aspect ratio, and has no property to
        // stop it doing so, which decides how each mode is reached:
        //
        //   fit     — kmssink's own behaviour; nothing to add.
        //   fill    — hand kmssink a region already shaped like the display,
        //             so its aspect-preserving scale covers the panel exactly.
        //             Expressed as a target aspect on the crop, so the same
        //             single videocrop does the region and the fill together.
        //   stretch — the sink cannot do it, so the frame has to arrive at the
        //             display's exact size: a real videoscale with borders off.
        std::string scaling = consumer.scaling.empty() ? "fit" : consumer.scaling;
        if (scaling != "fit" && (dispW <= 0 || dispH <= 0)) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' asked for %s but the "
                    "display size is unknown — showing it fitted instead\n",
                    consumer.name.c_str(), scaling.c_str());
            scaling = "fit";
        }

        // Idempotent, and derived from the size resolved above rather than the
        // stored one, so a display that comes back at a different mode gets a
        // correct fill on the next start.
        consumer.crop.targetAspect = (scaling == "fill")
                                   ? (double)dispW / (double)dispH : 0.0;

        // Showing a sub-region means the display size caps have to go: they
        // would make videoscale squeeze the whole source down to the panel
        // first, and the crop would then take half of an already-squashed
        // frame.  Crop at source resolution instead and let kmssink scale the
        // region up during scanout, which is free and better quality anyway.
        bool cropping = !consumer.crop.IsFullFrame() && consumer.crop.IsValid();
        if (cropping) {
            // Naming a missing element in the description fails the whole
            // gst_parse_launch, taking the output down entirely.  Losing the
            // crop and showing the full frame is the better failure.
            GstElementFactory* cropFactory = gst_element_factory_find("videocrop");
            if (cropFactory) {
                gst_object_unref(cropFactory);
            } else {
                LogErr(VB_MEDIAOUT, "VideoOutputManager: videocrop element not available for '%s' — "
                       "is gstreamer1.0-plugins-good installed?  Showing the full frame\n",
                       consumer.name.c_str());
                // Permanent: the element appears only with a package install and a restart.
        WarningHolder::AddWarning(31, "Video crop unavailable: videocrop element missing (install gstreamer1.0-plugins-good)");
                cropping = false;
                // Without the crop there is no region and no fill.  Say so, so
                // the missing plugin does not read as a scaling bug.
                consumer.crop.targetAspect = 0.0;
                if (scaling == "fill") {
                    LogWarn(VB_MEDIAOUT, "VideoOutputManager: consumer '%s' falls back to fit — "
                            "fill needs videocrop\n", consumer.name.c_str());
                    scaling = "fit";
                }
            }
        }

        // Stretch keeps the display caps: they are what forces the non-uniform
        // scale.  A region crop then has to be selected BEFORE that scale, at
        // source resolution, or it would take its slice out of an already
        // squashed frame — the same trap the comment above describes.  That
        // costs the videocrop its metadata-only fast path, which stretch was
        // paying for anyway with a full videoscale pass.
        const bool stretching = (scaling == "stretch");

        pipelineDesc = srcDesc;
        if (cropping && stretching)
            pipelineDesc += "videocrop name=vcrop ! ";
        pipelineDesc += "videoscale";
        if (stretching)
            pipelineDesc += " add-borders=false";
        pipelineDesc += " ! ";

        if (stretching) {
            // Guaranteed non-zero: an unknown display size already dropped the
            // mode back to fit above.
            pipelineDesc += "video/x-raw,width=" + std::to_string(dispW)
                         + ",height=" + std::to_string(dispH)
                         + ",pixel-aspect-ratio=1/1"
                         + ",framerate=" + std::to_string(fps) + "/1 ! ";
        } else if (consumer.width > 0 && consumer.height > 0 && !cropping) {
            pipelineDesc += "video/x-raw,width=" + std::to_string(consumer.width)
                         + ",height=" + std::to_string(consumer.height)
                         + ",pixel-aspect-ratio=1/1"
                         + ",framerate=" + std::to_string(fps) + "/1 ! ";
        } else {
            // No size caps: kmssink scales the frame to the panel during
            // scanout, for free and preserving aspect ratio — which is fit,
            // and is also what makes the fill crop land correctly.
            pipelineDesc += "video/x-raw,framerate=" + std::to_string(fps) + "/1 ! ";
        }

        // Queue absorbs timing jitter between intervideosrc and kmssink;
        // without it GStreamer warns about missing latency compensation.
        pipelineDesc += "queue max-size-buffers=2 ! ";

        // Immediately upstream of kmssink so the crop rides along as metadata
        // (the DRM plane's source rectangle) rather than copying every frame.
        if (cropping && !stretching)
            pipelineDesc += "videocrop name=vcrop ! ";

        // kmssink sync=true paces frame rendering by intervideosrc timestamps
        // (fresh monotonic timestamps, independent of HLS timing).
        // skip-vsync=true, as on every other kmssink here: without it kmssink
        // waits for its page-flip event with drmHandleEvent() on its fd. When
        // DrmCards::AcquireLease() can't lease the connector (a restart while
        // the old consumer still holds it), that fd is the card's shared one,
        // whose events the framebuffer outputs drain: kmssink then stalled 3 s
        // on an event they took, or ran its handler on one of theirs, whose
        // user data is a flip token, not its pointer (SIGSEGV).
        pipelineDesc += "kmssink name=sink sync=true"
                     " connector-id=" + std::to_string(consumer.connectorId)
                     + " restore-crtc=true skip-vsync=true";

    } else if (consumer.type == "overlay") {
        // Resolve the pixel overlay model to get its dimensions
        PixelOverlayModel* model = PixelOverlayManager::INSTANCE.getModel(consumer.overlayModel);
        if (!model) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: Overlay model '%s' not found for consumer '%s'\n",
                    consumer.overlayModel.c_str(), consumer.name.c_str());
            return false;
        }

        int overlayW = model->getWidth();
        int overlayH = model->getHeight();
        if (overlayW <= 0 || overlayH <= 0) {
            LogWarn(VB_MEDIAOUT, "VideoOutputManager: Overlay model '%s' has invalid size %dx%d\n",
                    consumer.overlayModel.c_str(), overlayW, overlayH);
            return false;
        }

        // Set up shared overlay state for the appsink callback
        consumer.overlayState = std::make_shared<OverlayState>();
        consumer.overlayState->model = model;
        consumer.overlayState->width = overlayW;
        consumer.overlayState->height = overlayH;
        // A prewarmed member stays dark until ActivateConsumer().
        consumer.overlayState->active = startPlaying;

        // Register model listener so we track model replacement/deletion
        std::weak_ptr<OverlayState> weakState = consumer.overlayState;
        PixelOverlayManager::INSTANCE.addModelListener(consumer.overlayModel,
            "VideoOutputManager_" + consumer.pipeWireNodeName,
            [weakState](PixelOverlayModel* m) {
                if (auto state = weakState.lock()) {
                    std::lock_guard<std::mutex> lock(state->mtx);
                    state->model = m;
                    if (m) {
                        state->width = m->getWidth();
                        state->height = m->getHeight();
                    }
                }
            });

        // Build pipeline: pipewiresrc → videoconvert → videoscale → capsfilter(RGB, WxH) → appsink
        // processing-deadline=0: nothing ahead of the appsink buffers the
        // default 20 ms, so GStreamer warned "please add queues" on every
        // start and used 0 anyway.  A queue would let the 20 ms apply,
        // and the model would show each frame that much later.
        pipelineDesc += "video/x-raw,format=RGB,width=" + std::to_string(overlayW)
                     + ",height=" + std::to_string(overlayH)
                     + ",pixel-aspect-ratio=1/1"
                     + " ! appsink name=sink emit-signals=true sync=true max-buffers=2 drop=true"
                       " processing-deadline=0";

        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Overlay consumer '%s' targeting model '%s' (%dx%d)\n",
                consumer.name.c_str(), consumer.overlayModel.c_str(), overlayW, overlayH);

    } else if (consumer.type == "rtp") {
        // RTP video output — encoding-dependent pipeline
        std::string enc = consumer.rtpEncoding;
        if (enc.empty()) enc = "raw";

        if (enc == "h264") {
            pipelineDesc += "x264enc tune=zerolatency bitrate=4000 speed-preset=ultrafast"
                           " key-int-max=30 bframes=0"
                           " ! video/x-h264,profile=baseline"
                           " ! rtph264pay config-interval=1 pt=96";
        } else if (enc == "h265") {
            pipelineDesc += "x265enc tune=zerolatency bitrate=3000 speed-preset=ultrafast"
                           " key-int-max=30"
                           " ! rtph265pay config-interval=1 pt=96";
        } else if (enc == "mjpeg") {
            pipelineDesc += "jpegenc quality=80 ! rtpjpegpay pt=26";
        } else {
            pipelineDesc += "rtpvrawpay pt=96";
        }

        pipelineDesc += " ! udpsink host=" + consumer.address
                     + " port=" + std::to_string(consumer.port)
                     + " auto-multicast=true";

        // Generate SDP file for receivers (VLC, ffplay, etc.)
        WriteSdpFile(consumer, enc);

    } else {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Unknown consumer type '%s'\n", consumer.type.c_str());
        return false;
    }

    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Starting consumer '%s' (%s): %s\n",
            consumer.name.c_str(), consumer.type.c_str(), pipelineDesc.c_str());

    GError* error = nullptr;
    consumer.pipeline = gst_parse_launch(pipelineDesc.c_str(), &error);
    if (!consumer.pipeline) {
        LogErr(VB_MEDIAOUT, "VideoOutputManager: Failed to create pipeline for '%s': %s\n",
               consumer.name.c_str(), error ? error->message : "unknown error");
        // Re-raised by every later attempt (a persistent consumer is retried,
        // an on-demand one starts with each video), so it ages out once the
        // pipeline builds again.
        WarningHolder::AddWarningTimeout(120, 31, "Video output pipeline creation failed for '" + consumer.name + "'");
        if (error) g_error_free(error);
        return false;
    }
    if (error) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Pipeline warning for '%s': %s\n",
                consumer.name.c_str(), error->message);
        g_error_free(error);
    }

    // intervideosrc is configured inline — no PipeWire node setup needed.

    // For HDMI consumers, pass the shared DRM fd to kmssink so all
    // pipelines share a single DRM master — avoids contention on card1.
    // fd must be set BEFORE driver-name (kmssink rejects fd if devname is set).
    // When fd is available, driver-name is unnecessary (derived from the fd).
    // When fd is unavailable, fall back to driver-name=vc4.
    // The display the kmssink drives, for AspectMismatchWarning() if it fails.
    std::string kmsDisplay, kmsCard;
    int kmsConnId = -1;
    if (consumer.type == "hdmi") {
        // The crop element (if the description asked for one) needs its
        // fractional region bound before the pipeline sees any caps.
        GstElement* cropElem = gst_bin_get_by_name(GST_BIN(consumer.pipeline), "vcrop");
        if (cropElem) {
            AttachCropResolver(cropElem, consumer.crop);
            gst_object_unref(cropElem);
        }

        GstElement* sink = gst_bin_get_by_name(GST_BIN(consumer.pipeline), "sink");
        if (sink) {
            // Prefer live-resolved card path over config value
            std::string resolvedCard;
            int resolvedConnId = consumer.connectorId;
            if (!consumer.connector.empty()) {
                auto drmCheck = GStreamerOutput::ResolveDrmConnector(consumer.connector);
                resolvedCard = drmCheck.cardPath;
                if (drmCheck.connectorId > 0)
                    resolvedConnId = drmCheck.connectorId;
            }
            std::string cardForFd = !resolvedCard.empty() ? resolvedCard : consumer.cardPath;
            if (!cardForFd.empty()) {
                consumer.drmLease = DrmCards::AcquireLease(cardForFd, resolvedConnId);
            }
            kmsDisplay = !consumer.connector.empty() ? consumer.connector
                                                     : "display connector " + std::to_string(resolvedConnId);
            kmsCard = cardForFd;
            kmsConnId = resolvedConnId;
            int drmFd = consumer.drmLease.fd;
            if (drmFd >= 0) {
                g_object_set(sink, "fd", drmFd, NULL);
                int planeId = consumer.drmLease.planeId;
                if (planeId >= 0) {
                    g_object_set(sink, "plane-id", planeId, NULL);
                }
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' kmssink on DRM fd=%d (%s) plane=%d\n",
                        consumer.name.c_str(), drmFd, consumer.drmLease.isLease ? "lease" : "card's shared fd", planeId);
            } else {
                g_object_set(sink, "driver-name", "vc4", NULL);
                LogInfo(VB_MEDIAOUT, "VideoOutputManager: No shared DRM fd for consumer '%s', using driver-name=vc4\n",
                        consumer.name.c_str());
            }
            gst_object_unref(sink);
        }
    }

    // Wire up appsink callback for overlay consumers.
    // user_data is a heap-allocated COPY of the shared_ptr<OverlayState> (not
    // the raw OverlayState*), with a GDestroyNotify that deletes it.  This
    // keeps OverlayState alive until GStreamer itself destroys the appsink
    // element, which can be well after StopConsumer() resets
    // consumer.overlayState: StopConsumer's pipeline-NULL transition runs on
    // a detached thread, so the appsink's own streaming thread can still be
    // in flight (about to call OnNewSample) when the ConsumerInfo's copy of
    // the shared_ptr is reset — passing the raw pointer there was a
    // use-after-free race.
    if (consumer.type == "overlay" && consumer.overlayState) {
        GstElement* sink = gst_bin_get_by_name(GST_BIN(consumer.pipeline), "sink");
        if (sink) {
            GstAppSinkCallbacks callbacks = {};
            callbacks.new_sample = OnOverlaySample;
            auto* stateRef = new std::shared_ptr<OverlayState>(consumer.overlayState);
            gst_app_sink_set_callbacks(GST_APP_SINK(sink), &callbacks, stateRef,
                [](gpointer data) {
                    delete static_cast<std::shared_ptr<OverlayState>*>(data);
                });
            gst_object_unref(sink);
        }
    }

    // Start the pipeline in a background thread.
    // With intervideosrc, set_state(PLAYING) should complete quickly
    // (no PipeWire negotiation needed).
    // Fresh shared_ptr instances per run: a still-draining prior thread (if
    // any) keeps its own copy and is unaffected by this restart.
    consumer.shutdownRequested = std::make_shared<std::atomic<bool>>(false);
    consumer.pipelineDead = std::make_shared<std::atomic<bool>>(false);
    consumer.playing = std::make_shared<std::atomic<bool>>(startPlaying);
    consumer.stateLock = std::make_shared<std::mutex>();
    consumer.running = true;
    consumer.suspendedForMedia = false;
    consumer.parked = !startPlaying;
    consumer.channel = channel;

    std::string consumerName = consumer.name;
    GstElement* pipeline = consumer.pipeline;
    // Own a ref on the pipeline for the lifetime of the bus-monitor thread.
    // StopConsumer()'s detached teardown thread calls gst_object_unref() on
    // the pipeline, which can drop the LAST ref while this thread is about
    // to touch it (gst_element_get_state / gst_bus_timed_pop) — without our
    // own ref that's a use-after-free race. Released by PipelineRefGuard on
    // every exit path below.
    gst_object_ref(pipeline);
    std::shared_ptr<std::atomic<bool>> shutdownFlag = consumer.shutdownRequested;
    std::shared_ptr<std::atomic<bool>> pipelineDead = consumer.pipelineDead;
    std::string sourceNode = consumer.sourceNode;
    std::shared_ptr<std::atomic<bool>> playing = consumer.playing;
    std::shared_ptr<std::mutex> stateLock = consumer.stateLock;

    consumer.startThread = std::thread([pipeline, consumerName, shutdownFlag, pipelineDead, sourceNode,
                                        playing, stateLock, kmsDisplay, kmsCard, kmsConnId]() {
        // A persistent consumer that dies while its source runs gets no
        // producer-ready notification to bring it back.
        auto scheduleRestart = [&sourceNode]() {
            if (!sourceNode.empty()) {
                VideoOutputManager::Instance().ScheduleConsumerRestart(sourceNode);
            }
        };
        struct PipelineRefGuard {
            GstElement* p;
            ~PipelineRefGuard() { gst_object_unref(p); }
        } pipelineRefGuard{pipeline};

        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' background thread starting pipeline\n",
                consumerName.c_str());

        // intervideosrc doesn't need PipeWire links — go straight to PLAYING,
        // or to PAUSED for a prewarmed member (intervideosrc is live, so
        // that is immediate and nothing flows until it is activated).
        GstStateChangeReturn ret;
        bool startPlaying;
        {
            std::lock_guard<std::mutex> sl(*stateLock);
            startPlaying = playing->load();
            ret = gst_element_set_state(pipeline, startPlaying ? GST_STATE_PLAYING : GST_STATE_PAUSED);
        }
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' set_state(%s) returned %d\n",
                consumerName.c_str(), startPlaying ? "PLAYING" : "PAUSED", (int)ret);

        if (ret == GST_STATE_CHANGE_FAILURE) {
            // Check if we were asked to shut down — don't log as error if so
            if (!shutdownFlag->load()) {
                LogWarn(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' pipeline failed to start "
                        "(connector may be disconnected)\n", consumerName.c_str());
                // Never reached PLAYING and nobody asked us to stop — mark
                // dead so persistent-consumer restart logic notices instead
                // of `running` staying true forever with a pipeline that
                // will never produce frames.
                pipelineDead->store(true);
                scheduleRestart();
            }
            return;
        }

        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' pipeline reached PLAYING (ret=%d)\n",
                consumerName.c_str(), ret);

        // Monitor the pipeline bus for errors / EOS while running
        GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));
        int busLoopIter = 0;
        while (!shutdownFlag->load()) {
            GstMessage* msg = gst_bus_timed_pop(bus, 500 * GST_MSECOND);
            busLoopIter++;

            // Periodic state check every ~5s (10 iterations * 500ms)
            if (busLoopIter % 10 == 1) {
                GstState cur = GST_STATE_VOID_PENDING, pend = GST_STATE_VOID_PENDING;
                gst_element_get_state(pipeline, &cur, &pend, 0);
                if (playing->load() && (cur != GST_STATE_PLAYING || pend != GST_STATE_VOID_PENDING)) {
                    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' state check: current=%d pending=%d\n",
                            consumerName.c_str(), (int)cur, (int)pend);
                }
            }

            if (!msg) continue;

            switch (GST_MESSAGE_TYPE(msg)) {
                case GST_MESSAGE_ERROR: {
                    GError* err = nullptr;
                    gchar* debug = nullptr;
                    gst_message_parse_error(msg, &err, &debug);
                    if (!shutdownFlag->load()) {
                        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' error: %s (%s)\n",
                                consumerName.c_str(), err ? err->message : "?", debug ? debug : "");
                        // #3135: name the resolution that avoids it.  Each
                        // restart (<= 60 s apart) re-raises it; it ages out once fixed.
                        if (!kmsDisplay.empty() && GST_MESSAGE_SRC(msg) &&
                            strcmp(GST_OBJECT_NAME(GST_MESSAGE_SRC(msg)), "sink") == 0) {
                            std::string w = VideoOutputManager::AspectMismatchWarning(kmsDisplay, kmsCard, kmsConnId,
                                                                                      debug ? debug : "");
                            if (!w.empty()) {
                                WarningHolder::AddWarningTimeout(300, 74, w); // Display Refused Video
                            }
                        }
                        // Pipeline died on its own (not via StopConsumer) —
                        // see pipelineDead comment on the ConsumerInfo field.
                        pipelineDead->store(true);
                        scheduleRestart();
                    }
                    if (err) g_error_free(err);
                    g_free(debug);
                    gst_message_unref(msg);
                    gst_object_unref(bus);
                    return;
                }
                case GST_MESSAGE_EOS:
                    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' received EOS\n",
                            consumerName.c_str());
                    if (!shutdownFlag->load()) {
                        pipelineDead->store(true);
                        scheduleRestart();
                    }
                    gst_message_unref(msg);
                    gst_object_unref(bus);
                    return;
                case GST_MESSAGE_ASYNC_DONE:
                    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' ASYNC_DONE (preroll complete)\n",
                            consumerName.c_str());
                    break;
                case GST_MESSAGE_STATE_CHANGED:
                    if (GST_MESSAGE_SRC(msg) == GST_OBJECT(pipeline)) {
                        GstState oldSt, newSt, pendSt;
                        gst_message_parse_state_changed(msg, &oldSt, &newSt, &pendSt);
                        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' state %d -> %d (pending %d)\n",
                                consumerName.c_str(), (int)oldSt, (int)newSt, (int)pendSt);
                    }
                    break;
                case GST_MESSAGE_WARNING: {
                    GError* err = nullptr;
                    gchar* debug = nullptr;
                    gst_message_parse_warning(msg, &err, &debug);
                    LogWarn(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' warning: %s (%s)\n",
                            consumerName.c_str(), err ? err->message : "?", debug ? debug : "");
                    if (err) g_error_free(err);
                    g_free(debug);
                    break;
                }
                default:
                    break;
            }
            gst_message_unref(msg);
        }
        gst_object_unref(bus);
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' background thread exiting\n",
                consumerName.c_str());
    });

    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' launched in background thread\n",
            consumer.name.c_str());
    return true;
#else
    LogWarn(VB_MEDIAOUT, "VideoOutputManager: GStreamer not available\n");
    return false;
#endif
}

#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
GstFlowReturn VideoOutputManager::OnOverlaySample(GstAppSink* appsink, gpointer userData) {
    // userData is a heap std::shared_ptr<OverlayState>* (see StartConsumer) —
    // unwrap it rather than treating it as a raw OverlayState*.  The
    // shared_ptr keeps OverlayState alive independent of ConsumerInfo, so
    // this is safe even if StopConsumer has already reset the ConsumerInfo's
    // own copy.
    auto* stateRef = static_cast<std::shared_ptr<OverlayState>*>(userData);
    if (!stateRef)
        return GST_FLOW_EOS;
    OverlayState* state = stateRef->get();
    if (!state)
        return GST_FLOW_EOS;

    GstSample* sample = gst_app_sink_pull_sample(appsink);
    if (!sample)
        return GST_FLOW_OK;
    // Inactive: parked or prewarmed (or being stopped).  Drop the frame
    // rather than end the stream, which would end a parked pipeline.
    if (!state->active.load()) {
        gst_sample_unref(sample);
        return GST_FLOW_OK;
    }

    GstBuffer* buffer = gst_sample_get_buffer(sample);
    // The frame's own size comes from its caps.  state->width/height follow
    // the model, which a listener can swap for one of another size while
    // frames negotiated for the old one are still arriving.
    int w = 0;
    int h = 0;
    if (GstCaps* caps = gst_sample_get_caps(sample)) {
        if (const GstStructure* st = gst_caps_get_structure(caps, 0)) {
            gst_structure_get_int(st, "width", &w);
            gst_structure_get_int(st, "height", &h);
        }
    }
    GstMapInfo map;
    if (w > 0 && h > 0 && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
        std::lock_guard<std::mutex> lock(state->mtx);
        // Checked again under the lock: ParkConsumer hands the model back
        // under it, and a frame blitted after that would take it again.
        PixelOverlayModel* model = state->active.load() ? state->model : nullptr;
        const size_t rowBytes = (size_t)w * 3;
        const size_t expectedSize = rowBytes * h;
        // Packed RGB rows are padded to 4 bytes unless the buffer is exactly
        // the tightly packed size.
        const size_t stride = (map.size == expectedSize) ? rowBytes : ((rowBytes + 3) & ~(size_t)3);
        if (model && map.size >= stride * (h - 1) + rowBytes) {
            // blitData(), not setData(): setData() reads
            // width*height*bytesPerPixel, and an RGBW model has 4 bytes per
            // pixel to this frame's 3.  blitData() converts and clips.
            const PixelOverlayState enabled(PixelOverlayState::Enabled);
            if (stride == rowBytes) {
                model->blitData(map.data, w, h, 3, 0, 0, enabled);
            } else {
                std::vector<uint8_t> stripped(expectedSize);
                for (int y = 0; y < h; y++) {
                    memcpy(&stripped[(size_t)y * rowBytes], map.data + (size_t)y * stride, rowBytes);
                }
                model->blitData(stripped.data(), w, h, 3, 0, 0, enabled);
            }

            // Auto-enable model if it was disabled
            if (model->getState() == PixelOverlayState::Disabled) {
                state->wasDisabled = true;
                model->setState(PixelOverlayState(PixelOverlayState::Enabled));
            }
        }
        gst_buffer_unmap(buffer, &map);
    }

    gst_sample_unref(sample);
    return GST_FLOW_OK;
}
#endif

long VideoOutputManager::ReadCmaFreeKB() {
    FILE* f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "CmaFree: %ld kB", &kb) == 1) break;
    }
    fclose(f);
    return kb;
}

void VideoOutputManager::WaitForCmaIfLow() {
    // When CMA is short and a teardown is still releasing its DRM buffers,
    // give it a moment before starting consumers.  Called before m_mutex is
    // taken: it can wait seconds, and media playback's Start() asks this
    // manager for crop rectangles under that lock while holding
    // mediaOutputLock.
    long cmaFreeKB = ReadCmaFreeKB();
    if (cmaFreeKB >= 0 && cmaFreeKB < CMA_WARN_KB) {
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: CMA low (%ld kB), waiting for pending teardowns\n", cmaFreeKB);
        WaitForPendingTeardowns(3000);
    }
}

bool VideoOutputManager::WaitForPendingTeardowns(int timeoutMs) {
    std::unique_lock<std::mutex> tl(m_teardownMutex);
    if (m_pendingTeardowns <= 0)
        return true;
    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Waiting for %d pending pipeline teardown(s) to release DRM/CMA...\n",
            m_pendingTeardowns);
    bool ok = m_teardownCV.wait_for(tl, std::chrono::milliseconds(timeoutMs),
        [this] { return m_pendingTeardowns <= 0; });
    if (!ok) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Timed out waiting for pipeline teardowns "
                "(%d still pending after %d ms)\n", m_pendingTeardowns, timeoutMs);
        // A teardown that never completes leaks its pipeline's CMA, DRM
        // plane, and DRM fd ref forever, and holds m_pendingTeardowns above
        // zero permanently (blocking future WaitForPendingTeardowns calls
        // too).  Surface it as a warning so a 24h soak-test log clearly
        // flags a wedged gst_element_set_state(NULL) instead of silently
        // bleeding memory.
        // Fixed text, so the teardown thread that finally finishes can take
        // it down (the count used to be in it, which no removal could match).
        WarningHolder::AddWarning(31, TEARDOWN_STUCK_WARNING);
        m_teardownStuckWarned = true;
    } else {
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: All pipeline teardowns completed\n");
    }
    return ok;
}

void VideoOutputManager::StopConsumer(ConsumerInfo& consumer) {
#ifdef HAS_GSTREAMER_VIDEO_OUTPUT
    if (!consumer.running)
        return;

    // If this consumer is part of a grouped pipeline (not the owner),
    // stop the pipeline owner instead — that tears down the whole group.
    if (consumer.groupPipelineOwnerIdx >= 0) {
        int ownerIdx = consumer.groupPipelineOwnerIdx;
        consumer.groupPipelineOwnerIdx = -1;
        consumer.running = false;
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' is grouped — stopping group owner\n",
                consumer.name.c_str());
        if (ownerIdx < (int)m_consumers.size() && m_consumers[ownerIdx].running) {
            StopConsumer(m_consumers[ownerIdx]);
        }
        return;
    }

    // Signal the background thread to exit first
    consumer.shutdownRequested->store(true);

    // Deactivate overlay state before pipeline teardown to prevent
    // the appsink callback from accessing a model during shutdown
    if (consumer.overlayState) {
        consumer.overlayState->active = false;
    }

    // Detach the background thread — it may be blocked in a GStreamer
    // state change with PipeWire locks held, so joining could hang.
    // The thread checks shutdownRequested and will exit eventually.
    try {
        if (consumer.startThread.joinable())
            consumer.startThread.detach();
    } catch (...) {}

    // Move pipeline NULL transition to a detached background thread.
    // gst_element_set_state(NULL) can block on PipeWire locks held by
    // the pipewiresrc element's internal thread during negotiation.
    // Never call it on the main thread or any critical path.
    // The thread decrements m_pendingTeardowns and notifies m_teardownCV
    // when done so callers (Reload, Resume) can wait for CMA to be freed.
    if (consumer.pipeline) {
        GstElement* p = consumer.pipeline;
        consumer.pipeline = nullptr;
        // Give the DRM lease back only after the pipeline reaches NULL (which
        // destroys the kmssink): closing it frees any GEM handles/FBs the
        // kmssink failed to release, and returns its plane for the next
        // consumer -- neither may happen while the kmssink is alive.
        DrmCards::Lease lease = consumer.drmLease;
        consumer.drmLease = DrmCards::Lease();
        // A restart may ask for the connector before this thread is done.
        DrmCards::RetireLease(lease);
        {
            std::lock_guard<std::mutex> tl(m_teardownMutex);
            m_pendingTeardowns++;
        }
        std::shared_ptr<std::mutex> stateLock = consumer.stateLock;
        std::thread([this, p, lease, stateLock]() mutable {
            uint64_t startMs = GetTimeMS();
            {
                // after any park's PAUSED already under way; see ParkConsumer()
                std::lock_guard<std::mutex> sl(*stateLock);
                gst_element_set_state(p, GST_STATE_NULL);
            }
            gst_object_unref(p);
            DrmCards::ReleaseLease(lease);
            {
                std::lock_guard<std::mutex> tl(m_teardownMutex);
                m_pendingTeardowns--;
                if (m_pendingTeardowns == 0 && m_teardownStuckWarned) {
                    m_teardownStuckWarned = false;
                    WarningHolder::RemoveWarning(31, TEARDOWN_STUCK_WARNING);
                }
            }
            m_teardownCV.notify_all();
            LogDebug(VB_MEDIAOUT, "VideoOutputManager: pipeline teardown completed in %llu ms\n",
                    (unsigned long long)(GetTimeMS() - startMs));
        }).detach();
    } else if (consumer.drmLease.fd >= 0) {
        // No pipeline to tear down (e.g. this consumer never fully started)
        // but a lease was still taken while wiring up the kmssink — release
        // it now since there's no teardown thread to do it later.
        DrmCards::ReleaseLease(consumer.drmLease);
    }

    // Remove the listener, then restore the overlay model's state.  In that
    // order: the listener runs under PixelOverlayManager's modelsLock and
    // takes state->mtx, so removing it (which takes modelsLock) while holding
    // state->mtx deadlocked against a model being re-added or auto-removed.
    if (consumer.overlayState) {
        PixelOverlayManager::INSTANCE.removeModelListener(consumer.overlayModel,
            "VideoOutputManager_" + consumer.pipeWireNodeName);
        // Take the consumer's reference before locking: it is often the last
        // one (the appsink's goes with the pipeline), and the state must
        // outlive the lock on its own mutex.  `state` is declared first, so
        // it is destroyed after `lock` has unlocked.
        std::shared_ptr<OverlayState> state = std::move(consumer.overlayState);
        std::lock_guard<std::mutex> lock(state->mtx);
        if (state->wasDisabled && state->model) {
            state->model->setState(PixelOverlayState(PixelOverlayState::Disabled));
            state->wasDisabled = false;
        }
        state->model = nullptr;
    }

    consumer.running = false;
    consumer.parked = false;

    // Also mark any grouped members as stopped
    int myIdx = (int)(&consumer - &m_consumers[0]);
    for (auto& c : m_consumers) {
        if (c.groupPipelineOwnerIdx == myIdx) {
            c.groupPipelineOwnerIdx = -1;
            c.running = false;
            LogInfo(VB_MEDIAOUT, "VideoOutputManager: Grouped consumer '%s' stopped (group owner stopped)\n",
                    c.name.c_str());
        }
    }

    LogInfo(VB_MEDIAOUT, "VideoOutputManager: Consumer '%s' stopped\n", consumer.name.c_str());
#endif
}

void VideoOutputManager::StopAllConsumers() {
    for (auto& consumer : m_consumers) {
        StopConsumer(consumer);
    }
}

std::string VideoOutputManager::BuildSdp(const ConsumerInfo& consumer, const std::string& encoding) {
    // Build SDP content describing the RTP stream.
    // See RFC 4566 (SDP), RFC 3984 (H.264 RTP), RFC 4175 (raw video RTP).
    std::string sdp;
    sdp += "v=0\r\n";
    sdp += "o=FPP 0 0 IN IP4 " + consumer.address + "\r\n";
    sdp += "s=FPP Video: " + consumer.name + "\r\n";
    sdp += "c=IN IP4 " + consumer.address + "/32\r\n";
    sdp += "t=0 0\r\n";

    if (encoding == "h264") {
        sdp += "m=video " + std::to_string(consumer.port) + " RTP/AVP 96\r\n";
        sdp += "a=rtpmap:96 H264/90000\r\n";
        sdp += "a=fmtp:96 packetization-mode=1\r\n";
    } else if (encoding == "h265") {
        sdp += "m=video " + std::to_string(consumer.port) + " RTP/AVP 96\r\n";
        sdp += "a=rtpmap:96 H265/90000\r\n";
    } else if (encoding == "mjpeg") {
        sdp += "m=video " + std::to_string(consumer.port) + " RTP/AVP 26\r\n";
        sdp += "a=rtpmap:26 JPEG/90000\r\n";
    } else {
        // raw video (rtpvrawpay) — RFC 4175
        sdp += "m=video " + std::to_string(consumer.port) + " RTP/AVP 96\r\n";
        sdp += "a=rtpmap:96 raw/90000\r\n";
    }

    return sdp;
}

void VideoOutputManager::WriteSdpFile(const ConsumerInfo& consumer, const std::string& encoding) {
    std::string sdp = BuildSdp(consumer, encoding);

    // Write to web-accessible location: /home/fpp/media/config/
    std::string sdpPath = FPP_DIR_MEDIA("/config/rtp_" + consumer.pipeWireNodeName + ".sdp");
    std::ofstream ofs(sdpPath);
    if (ofs.is_open()) {
        ofs << sdp;
        ofs.close();
        LogInfo(VB_MEDIAOUT, "VideoOutputManager: Wrote SDP file %s\n", sdpPath.c_str());
    } else {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager: Failed to write SDP file %s\n", sdpPath.c_str());
    }
}

// ──────────────────────────────────────────────────────────────────────────────
// SAP (Session Announcement Protocol) — RFC 2974
// ──────────────────────────────────────────────────────────────────────────────

static std::string GetLocalIPAddress() {
    // Return the first non-loopback IPv4 address
    struct ifaddrs* ifas = nullptr;
    if (getifaddrs(&ifas) != 0)
        return "0.0.0.0";

    std::string result = "0.0.0.0";
    for (struct ifaddrs* ifa = ifas; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        auto* sin = (struct sockaddr_in*)ifa->ifa_addr;
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        if ((ip >> 24) == 127)
            continue;
        char buf[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
        result = buf;
        break;
    }
    freeifaddrs(ifas);
    return result;
}

std::vector<uint8_t> VideoOutputManager::BuildSAPPacket(const std::string& sourceIP,
                                                        uint16_t msgIdHash,
                                                        const std::string& sdp,
                                                        bool isDeletion) {
    // RFC 2974 SAP packet:
    //   Byte 0: V=1 (bits 7-5), A=0 (bit 4), R=0 (bit 3), T=isDeletion (bit 2),
    //           E=0 (bit 1), C=0 (bit 0)
    //   Byte 1: Auth length = 0
    //   Bytes 2-3: Message ID hash (network byte order)
    //   Bytes 4-7: Originating source (IPv4)
    //   Payload type: "application/sdp\0"
    //   SDP data
    uint8_t header0 = (SAP_VERSION << 5);  // V=1
    if (isDeletion) {
        header0 |= 0x04;  // T=1 (deletion)
    }

    struct in_addr srcAddr;
    inet_pton(AF_INET, sourceIP.c_str(), &srcAddr);

    const uint8_t* ipBytes = reinterpret_cast<const uint8_t*>(&srcAddr.s_addr);
    const uint8_t header[] = {
        header0,
        0,  // auth length
        static_cast<uint8_t>((msgIdHash >> 8) & 0xFF),
        static_cast<uint8_t>(msgIdHash & 0xFF),
        ipBytes[0], ipBytes[1], ipBytes[2], ipBytes[3]
    };
    const char payloadType[] = "application/sdp";  // sizeof includes NUL terminator

    std::vector<uint8_t> packet;
    packet.reserve(sizeof(header) + sizeof(payloadType) + sdp.size());
    packet.insert(packet.end(), header, header + sizeof(header));
    packet.insert(packet.end(), payloadType, payloadType + sizeof(payloadType));
    packet.insert(packet.end(), sdp.begin(), sdp.end());

    return packet;
}

bool VideoOutputManager::HasRunningRtpLocked() const {
    for (const auto& c : m_consumers) {
        if (c.type == "rtp" && c.running && !c.parked)
            return true;
    }
    return false;
}

void VideoOutputManager::StartSAPAnnouncer() {
    // Serialize with StopSAPAnnouncer() and with any other Start. The flag on
    // its own was a test-then-set across two unsynchronized threads.
    // The caller decides, under m_mutex, whether any RTP consumer is running
    // (HasRunningRtpLocked()).  Walking m_consumers here under only m_sapLock
    // raced Reload() clearing and refilling the vector.
    std::lock_guard<std::mutex> lock(m_sapLock);
    if (m_sapRunning.load())
        return;

    // Never assign over a joinable thread -- that is an unconditional
    // std::terminate(). Stop() below always leaves this non-joinable, so this
    // only fires if some future path exits the loop another way; joining a
    // finished thread is cheap and keeps the invariant local to the assignment.
    if (m_sapThread.joinable())
        m_sapThread.join();

    m_sapRunning = true;
    m_sapThread = std::thread(&VideoOutputManager::SAPAnnounceLoop, this);
}

void VideoOutputManager::StopSAPAnnouncer() {
    std::lock_guard<std::mutex> lock(m_sapLock);
    // No early-out on the flag. It used to return without joining when the
    // flag read false, which is exactly the state a Start/Stop race leaves
    // behind: Stop clears the flag and finds the thread not yet assigned, Start
    // then assigns it, and the object stays joinable with the loop already
    // exiting -- so the *next* Start assigned over a joinable thread and
    // terminated. Clearing and joining unconditionally is idempotent and
    // leaves m_sapThread non-joinable on every path.
    m_sapRunning = false;
    if (m_sapThread.joinable())
        m_sapThread.join();
}

void VideoOutputManager::SAPAnnounceLoop() {
    LogInfo(VB_MEDIAOUT, "VideoOutputManager SAP announcer thread started\n");

    int sock = OpenSocket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        LogErr(VB_MEDIAOUT, "VideoOutputManager SAP: Failed to create socket: %s\n", FPPstrerror(errno));
        return;
    }

    int ttl = SAP_TTL;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in sapAddr;
    memset(&sapAddr, 0, sizeof(sapAddr));
    sapAddr.sin_family = AF_INET;
    sapAddr.sin_port = htons(SAP_PORT);
    inet_pton(AF_INET, SAP_MCAST_ADDR, &sapAddr.sin_addr);

    std::string localIP = GetLocalIPAddress();

    // Build announce & delete packets for each running RTP consumer
    struct SAPEntry {
        std::vector<uint8_t> announcePacket;
        std::vector<uint8_t> deletePacket;
    };
    std::vector<SAPEntry> entries;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& consumer : m_consumers) {
            if (consumer.type != "rtp" || !consumer.running)
                continue;

            std::string enc = consumer.rtpEncoding.empty() ? "raw" : consumer.rtpEncoding;
            std::string sdp = BuildSdp(consumer, enc);

            // Simple hash from consumer id + port
            uint16_t hash = static_cast<uint16_t>(consumer.id * 31 + consumer.port);

            SAPEntry entry;
            entry.announcePacket = BuildSAPPacket(localIP, hash, sdp, false);
            entry.deletePacket = BuildSAPPacket(localIP, hash, sdp, true);
            entries.push_back(std::move(entry));
        }
    }

    if (entries.empty()) {
        LogWarn(VB_MEDIAOUT, "VideoOutputManager SAP: No RTP consumers to announce\n");
    } else {
        LogInfo(VB_MEDIAOUT, "VideoOutputManager SAP: Announcing %d stream(s) to %s:%d every %ds\n",
                (int)entries.size(), SAP_MCAST_ADDR, SAP_PORT, SAP_INTERVAL_S);
    }

    while (m_sapRunning.load()) {
        for (const auto& entry : entries) {
            ssize_t sent = sendto(sock, entry.announcePacket.data(), entry.announcePacket.size(), 0,
                                  (struct sockaddr*)&sapAddr, sizeof(sapAddr));
            if (sent < 0) {
                LogErr(VB_MEDIAOUT, "VideoOutputManager SAP: sendto failed: %s\n", FPPstrerror(errno));
            }
        }

        // Sleep for SAP_INTERVAL_S, checking shutdown flag every second
        for (int i = 0; i < SAP_INTERVAL_S && m_sapRunning.load(); i++) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    // Send deletion packets on shutdown
    for (const auto& entry : entries) {
        sendto(sock, entry.deletePacket.data(), entry.deletePacket.size(), 0,
               (struct sockaddr*)&sapAddr, sizeof(sapAddr));
    }

    close(sock);
    LogInfo(VB_MEDIAOUT, "VideoOutputManager SAP announcer thread stopped (deletion packets sent)\n");
}
