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
#include <thread>

#include "../config.h"

typedef enum {
    IT_Random = -2,
    IT_Default = -1,
    IT_Normal = 0,
    IT_SlideUp,         // Slide up from the bottom to the top
    IT_SlideDown,       // Slide down from the top to the bottom
    IT_SlideLeft,       // Slide in from the right to the left
    IT_SlideRight,      // Slide in from the left to the right
    IT_WipeUp,          // Draw new over old by row starting from the bottom
    IT_WipeDown,        // Draw new over old by row starting from the top
    IT_WipeLeft,        // Draw new over old by column starting from the left
    IT_WipeRight,       // Draw new over old by column starting from the right
    IT_WipeToHCenter,   // Wipe down/up to center
    IT_WipeFromHCenter, // Wipe up/down from center
    IT_HorzBlindsOpen,  // Horizontal blinds opening \__Very little difference in these two
    IT_HorzBlindsClose, // Horizontal blinds closing /
    IT_Mosaic,          // Fill in small random squares until totally done
    IT_MAX,             // PLACEHOLDER - ALL ITEMS ABOVE THIS LINE ARE ENABLED, BELOW ARE DISABLED
    IT_Wipe45,          // Wipe at 45 degree angle to upper right corner
    IT_Wipe135,         // Wipe at 135 degree angle to bottom right corner
    IT_Wipe225,         // Wipe at 225 degree angle to bottom left corner
    IT_Wipe315,         // Wipe at 315 degree angle to top left corner
    IT_WipeToVCenter,   // Wipe from left/right to vert line going down center
    IT_WipeFromVCenter, // Wipe to left/right from vert line going down center
    IT_WipeInRect,      // Wipe from outside corners inward in rect shape
    IT_WipeOutRect,     // Wipe to outside corners outward in rect shape
    IT_WipeInCorners,   // Wipe 4 rectangles from corners growing inward (4 growing rectangles in corners, shrinking + sign)
    IT_WipeOutCorners,  // Wipe 4 rectangles from center shrinking outward (creates a growing + sign in middle of screen)
    IT_WipeCW,          // CW wipe from 0 degrees top dead center
    IT_WipeCCW,         // CCW wipe from 0 degrees top dead center
    IT_WipeQuadCW,      // Quad CW wipe from 0 degrees top dead center
    IT_WipeQuadCCW,     // Quad CCW wipe from 0 degrees top dead center
    IT_WipeOctoCW,      // Octo CW wipe from 0 degrees top dead center
    IT_WipeOctoCCW,     // Octo CCW wipe from 0 degrees top dead center
    IT_VertBlindsOpen,  // Vertical blinds (8 bands?)
    IT_VertBlindsClose, // Vertical blinds (8 bands?)
    IT_Fade,            // Fade from one image to the other (copy original and slowly fade each pixel)
    IT_END
} ImageTransitionType;

class FrameBuffer {
protected:
    FrameBuffer();

public:
    static FrameBuffer* createFrameBuffer(const Json::Value& config);

    virtual ~FrameBuffer();

    virtual int InitializeFrameBuffer() = 0;
    virtual void DestroyFrameBuffer();
    void ClipToPage();
    virtual void SyncLoop() = 0;
    virtual void SyncDisplay(bool pageChanged = false) = 0;
    virtual void FBCopyData(const uint8_t* buffer, int draw = 0);

    virtual void EnableDisplay() {}
    virtual void DisableDisplay() {}

    // Variable-refresh support (KMS/DPI only).  A frame buffer that manages its
    // own display timing can change the output refresh rate at runtime by
    // adjusting the vertical blanking while keeping the pixel clock and
    // resolution fixed.  The base class does not support this.
    virtual bool SupportsVariableRefresh() { return false; }
    // Highest refresh rate (fps) achievable at the current resolution, or 0 when
    // variable refresh is not supported.
    virtual int GetMaxRefreshRate() { return 0; }
    // Set the output refresh rate (fps).  Returns true when applied (or already
    // at that rate); a no-op returning false when unsupported.
    virtual bool SetRefreshRate(int fps) { return false; }
    // Block until the page returned by Page() is no longer being scanned out,
    // i.e. the previous SyncDisplay() flip has retired.  Lets a caller that
    // prepares frames elsewhere copy into the free page without tearing.  The
    // base class has no flip tracking, so this is a no-op.
    virtual void WaitForPageFree() {}

    void FBStartDraw(ImageTransitionType transitionType = IT_Default);

    virtual void Dump(void);
    void DrawLoop(void);

    int Width() { return m_width; }
    int Height() { return m_height; }
    int Page(bool producer = false) { return producer ? m_pPage : m_cPage; }
    int PageCount() { return m_pages; }
    int PageSize() { return m_pageSize; }
    int RowStride() { return m_rowStride; }
    int RowPadding() { return m_rowPadding; }
    uint8_t* BufferPage(int page = 0);
    int BitsPerPixel() { return m_bpp; }
    int BytesPerPixel() { return m_bpp / 8; }
    bool IsDirty(int page) { return (m_dirtyPages[page] == 1); }
    void SetDirty(int page, uint8_t dirty = 1) { m_dirtyPages[page] = dirty; }

    void ClearAllPages();
    void Clear();

    void NextPage(bool producer = false);

protected:
    // Stops and joins the draw/sync loop thread.  MUST be the first statement of
    // every subclass destructor: the loop calls virtuals (SyncDisplay()) and
    // writes into buffers the subclass destructor tears down, so it has to be
    // dead before any derived state goes away.  ~FrameBuffer() runs last, so
    // joining only there leaves the thread running across the whole derived
    // teardown.  Idempotent - safe to call again from ~FrameBuffer().
    void StopDrawLoop(void);

    int FBInit(const Json::Value& config);
    void FBDrawNormal(void);
    void FBDrawSlideUp(void);
    void FBDrawSlideDown(void);
    void FBDrawSlideLeft(void);
    void FBDrawSlideRight(void);
    void FBDrawWipeUp(void);
    void FBDrawWipeDown(void);
    void FBDrawWipeLeft(void);
    void FBDrawWipeRight(void);
    void FBDrawWipeToHCenter(void);
    void FBDrawWipeFromHCenter(void);
    void FBDrawHorzBlindsOpen(void);
    void FBDrawHorzBlindsClose(void);
    void FBDrawMosaic(void);

    // Helpers
    void DrawSquare(int dx, int dy, int w, int h, int sx = -1, int sy = -1);
    void CopyRows(int y, int rows);

    std::string m_name;
    std::string m_device;
    int m_fbFd = -1;
    int m_xOffset = -1;
    int m_yOffset = -1;
    int m_width = 0;
    int m_height = 0;
    int m_bpp = -1;
    bool m_variableRefresh = false;
    uint8_t* m_buffer = nullptr;
    uint8_t* m_outputBuffer = nullptr;
    // FBCopyData() writes the next image here, under m_stagingLock, and
    // DrawLoop() swaps it with m_outputBuffer before drawing: a transition
    // reads m_outputBuffer for most of a second, and the next image must not
    // be written into it meanwhile.  m_bufferLock can't guard that, since a
    // transition holds it throughout and the output thread can't wait.
    // Swapped by the draw thread only, holding both locks.  Any other thread
    // must hold m_stagingLock to use m_stagingBuffer, or m_bufferLock to use
    // m_outputBuffer, and read the pointer after taking it.
    uint8_t* m_stagingBuffer = nullptr;
    std::mutex m_stagingLock;
    // m_pages must always be in [1, MAX_PAGES] and m_cPage/m_pPage must always
    // be valid indices into m_pageBuffers, i.e. < m_pages.  Everything that
    // dereferences a page goes through m_pageBuffers[m_cPage], so a page index
    // pointing past what InitializeFrameBuffer() actually assigned reads a null
    // pointer and faults on the first write.
    static constexpr int MAX_PAGES = 3;
    uint8_t* m_pageBuffers[MAX_PAGES] = { nullptr, nullptr, nullptr };
    int m_pageSize = 0;

    int m_pixelSize = 0;
    int m_pixelsWide = 0;
    int m_pixelsHigh = 0;

    // The part of the m_pixelsWide x m_pixelsHigh source image that fits in a
    // page once scaled by m_pixelSize. The copy loops write only this much and
    // still step through the source at m_pixelsWide per row. A model larger
    // than the device it lands on - a 1920x1080 model on a framebuffer that is
    // only 768 rows tall - otherwise wrote past the end of the page mapping, or
    // past m_outputBuffer, which is malloc(m_pageSize). Set by ClipToPage().
    int m_drawCols = 0;
    int m_drawRows = 0;
    std::string m_clipWarning;

    ImageTransitionType m_transitionType = IT_Normal;
    std::atomic<ImageTransitionType> m_nextTransitionType{ IT_Normal };
    int m_transitionTime = 800;

    unsigned int m_typeSeed;

    volatile bool m_runLoop = false;
    // Set by FBCopyData() when a new image is in m_stagingBuffer; taken by
    // DrawLoop() before it draws, so one that arrives mid-draw is drawn next.
    // Only changed under m_stagingLock, together with the buffer: set any
    // later, DrawLoop() could take the image, then see the flag and swap the
    // previous one back.
    std::atomic<bool> m_imageReady{ false };
    bool m_displayEnabledOnce = false;  // Track if EnableDisplay() has been called

    std::thread* m_drawThread = nullptr;
    bool m_autoSync = false;
    volatile uint8_t* m_dirtyPages = nullptr;

    std::mutex m_bufferLock;
    std::mutex m_drawLock;

    std::condition_variable m_drawSignal;

    int m_cPage = 0;
    int m_pPage = 0;
    int m_pages = 2;
    int m_bufferSize = 0;
    int m_rowStride = 0;
    int m_rowPadding = 0;
};
