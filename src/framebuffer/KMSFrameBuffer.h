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

#if __has_include(<xf86drm.h>)
#include "FrameBuffer.h"
#include <xf86drm.h>
#include <xf86drmMode.h>
#define HAS_KMS_FB

#include <map>
#include <set>
#include <string>
#include <vector>

struct DumbBuffer {
    uint32_t handle = 0;
    uint32_t fb_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t format = 0;
    uint64_t size = 0;
    void* mapped = nullptr;
};

struct CardInfo {
    int fd = -1;
    std::string path;
    std::vector<uint32_t> reservedConnectors;
    std::vector<uint32_t> reservedCrtcs;
    std::vector<uint32_t> reservedPlanes;
};

class KMSFrameBuffer : public FrameBuffer {
public:
    KMSFrameBuffer();
    virtual ~KMSFrameBuffer();

    virtual int InitializeFrameBuffer() override;
    virtual void DestroyFrameBuffer() override;
    virtual void SyncLoop() override;
    virtual void SyncDisplay(bool pageChanged = false) override;
    virtual void WaitForPageFree() override;

    virtual void EnableDisplay() override;
    virtual void DisableDisplay() override;

    virtual bool SupportsVariableRefresh() override { return m_variableRefresh; }
    virtual int GetMaxRefreshRate() override;
    virtual bool SetRefreshRate(int fps) override;

    int m_cardFd = -1;
    uint32_t m_connectorId = 0;
    uint32_t m_crtcId = 0;
    int m_crtcPipe = 0; // index of m_crtcId in the card's crtc list (vblank pipe)
    uint32_t m_planeId = 0;
    std::string m_connectorName;
    drmModeModeInfo m_mode = {};
    DumbBuffer m_fb[3] = {};
    bool m_displayEnabled = false;

    static std::atomic_int FRAMEBUFFER_COUNT;
    static std::vector<CardInfo*> CARDS;

private:
    static std::string ConnectorFullName(int fd, drmModeConnectorPtr conn);
    static bool CreateDumbBuffer(int fd, uint32_t width, uint32_t height, uint32_t format, DumbBuffer& buf);
    static void DestroyDumbBuffer(int fd, DumbBuffer& buf);
    uint32_t FindPlaneForCrtc(int fd, uint32_t crtcId, uint32_t format);

    // Rewrites the vertical timing of `mode` for `vactive` scanlines at `fps`,
    // keeping the horizontal timing and pixel clock (and thus the DPI/WS bit
    // timing) unchanged.  Requesting an fps above what the vactive allows is
    // clamped to the minimum vertical blanking (i.e. the maximum rate).
    void ApplyVerticalTiming(drmModeModeInfo& mode, int vactive, int fps);

    // Wait for this output's flip (m_flipPending) to retire, or timeoutMs.
    // Caller holds drmMasterLock; given `lock`, the wait sleeps with it released.
    void WaitForPendingFlip(int timeoutMs, std::unique_lock<std::mutex>* lock = nullptr);
    static void PageFlipHandler(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void* data);
    static void VBlankHandler(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void* data);

    // What a queued page flip carries back to PageFlipHandler() instead of
    // "this". Instances on one card share its fd, so any of them can drain an
    // event queued by another - including one queued by an instance that has
    // since been deleted. The handler resolves the token through FLIP_TARGETS
    // and drops one that no longer names a live instance. Never reused.
    uint32_t m_flipToken = 0;
    static std::map<uint32_t, KMSFrameBuffer*> FLIP_TARGETS; // guarded by drmMasterLock
    static uint32_t NEXT_FLIP_TOKEN;                          // guarded by drmMasterLock

    // True while a drmModePageFlip has been queued but its vblank completion
    // event has not yet been drained.  Guarded by drmMasterLock.  Any output
    // on the card may clear it, when it reads our event.
    bool m_flipPending = false;

    // Flip-path health counters (guarded by drmMasterLock like m_flipPending).
    // Delays are logged rate-limited at Warn (cadence-only changes at Debug)
    // so brief output hitches are visible without debug logging: a stutter
    // on the panel with these counters unchanged means the delay is NOT in
    // the KMS flip path.
    uint32_t m_flipWaitTimeouts = 0;
    uint32_t m_flipRejects = 0;
    uint32_t m_slowSyncs = 0;
    int m_maxSyncMS = 0;
    int m_lastSlowSyncMS = 0;
    long long m_lastFlipWarnMS = 0;
    // Delay totals as of the last flip-path line (m_lastFlipWarnMS is that
    // line's time), so we only log when something new happened (a line then
    // timestamps the event itself).
    uint64_t m_warnedEventTotal = 0;
    // Cadence-break total as of the last line; cadence-only changes log at
    // Debug (see SyncDisplay).
    uint32_t m_loggedCadenceBreaks = 0;

    // Vblank cadence tracking.  Each flip completion event carries the vblank
    // sequence number; at a steady output rate the delta between consecutive
    // flips is constant (e.g. 2 at 20fps on a 40Hz panel).  If the software
    // frame clock beats against the panel clock, the delta oscillates (1,3,
    // 1,3,...) around each phase crossing - visible as a brief judder on the
    // pixels even though every software metric looks perfect.
    uint32_t m_lastFlipSeq = 0;
    uint32_t m_vblankDeltaCounts[5] = { 0, 0, 0, 0, 0 }; // [0]=unused, 1..3, [4]=4+
    uint32_t m_vblankCadenceBreaks = 0;                  // delta changed vs previous delta
    uint32_t m_prevVblankDelta = 0;
    // Vblank timestamp (monotonic us) of the last completed flip, used to
    // phase-align flip submission away from vblank boundaries.
    uint64_t m_lastFlipTimeUS = 0;
    uint32_t m_phaseNudges = 0;

    CardInfo* m_cardInfo = nullptr;

    // Display hotplug.  A KMS client that is DRM master owns recovery after a
    // sink disconnects and comes back: the kernel keeps the CRTC scanning out
    // and keeps accepting page flips, but nothing restarts the link, and some
    // sinks (projectors in particular) stay black until a full modeset.  A
    // thread listens for the kernel's DRM hotplug uevents, re-probes this
    // output's connector, and redoes the modeset when the sink returns.
    static void StartHotplugMonitor();
    static void StopHotplugMonitor();
    static void HotplugMonitorLoop(int sock, int wakeFd);
    // onlyAbsent: re-probe just the outputs that have no display (the periodic
    // recheck), leaving the others - and their EDID reads - alone.
    static void HandleHotplug(const std::string& cardPath, const std::set<uint32_t>& connectorIds, bool onlyAbsent);
    static bool SinkPresent(int fd, drmModeConnectorPtr conn);
    static bool PickMode(drmModeConnectorPtr conn, drmModeModeInfo& mode);
    static drmModeConnectorPtr ProbeConnectorLocked(int fd, uint32_t connectorId);
    // Full off/on modeset of this output; caller holds drmMasterLock.
    void RestartDisplayLocked();

    // A media pipeline's kmssink holds this connector (DrmCards.h).
    bool MediaHoldsConnector() const;
    // While it does, our plane is off: hidden under the video it would still
    // count against the display load the video needs.  Where the driver won't
    // take it off, it shows this black buffer instead, made on first use.
    // m_mediaBlanked says we stood aside.  Both under drmMasterLock.
    DumbBuffer m_blankFb = {};
    bool m_mediaBlanked = false;
    void BlankForMediaLocked();
    void ShowAfterMediaLocked();
    // DrmCards' media-hold listener: a lease on connectorId was taken or given back.
    static void MediaHoldChanged(int fd, uint32_t connectorId);
    // Light the CRTC in m_mode and show the current page on our plane.  Caller
    // holds drmMasterLock and DRM master.  Returns the plane commit's result.
    int ModesetLocked();

    // Set (under drmMasterLock) once InitializeFrameBuffer() has filled in the
    // card/connector/CRTC, cleared again before DestroyFrameBuffer() releases
    // them; the hotplug thread only looks at instances with it set.
    bool m_hotplugReady = false;
    // Whether a display was there at the last probe (see SinkPresent()).
    // False from the start when the output came up without one, running the
    // stand-in mode.
    bool m_sinkPresent = false; // guarded by drmMasterLock
    // Whether the "no display" warning is up for this output; moves with
    // m_sinkPresent, both only through SetSinkPresentLocked().
    bool m_noDisplayWarned = false; // guarded by drmMasterLock
    void SetSinkPresentLocked(bool present);
};

#endif
