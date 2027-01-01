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

#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <errno.h>
#include <fcntl.h>
#include <mutex>
#include <stdlib.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>

#include "Warnings.h"
#include "common.h"
#include "log.h"
#include "settings.h"
#include "commands/Commands.h"

#include "FrameBuffer.h"
#include "IOCTLFrameBuffer.h"
#include "KMSFrameBuffer.h"
#include "SocketFrameBuffer.h"
#include "X11FrameBuffer.h"

#define FB_CURRENT_PAGE_PTR (m_pageBuffers[m_cPage])

/*
 * Usage:
 *
 * AutoSync Off:
 *
 * Client -> FBCopyData();
 * Client -> FBSyncDisplay();
 * FrameBuffer::DrawLoop() calls transition effect
 * - None -> NextPage(false); copy output buffer, SyncDisplay();
 * - Others -> loop(copy output buffer, SyncDisplay())
 *   (effects only work on a single m_cPage page)
 *
 * AutoSync On:
 * Client:
 *   page = Page(true);
 *   if IsDirty(page) then can't do anything, else do...
 *   NextPage(true)
 *   copy data to BufferPage(page)
 *   SetDirty(page)
 * FrameBuffer::SyncLoop*():
 * - if page m_cPage is dirty, then output and increment else just sleep/wait
 *
 */

void StartDrawLoopThread(FrameBuffer* fb);

/*
 *
 */
FrameBuffer::FrameBuffer() {
    LogDebug(VB_CHANNELOUT, "FrameBuffer::FrameBuffer()\n");

    m_typeSeed = (unsigned int)time(NULL);
}

/*
 *
 */
void FrameBuffer::StopDrawLoop(void) {
    if (!m_drawThread) {
        m_runLoop = false;
        return;
    }

    // Flip the predicate under the same lock DrawLoop() waits on, otherwise a
    // notify that lands between its m_runLoop check and its wait() is lost and
    // the join() below never returns.
    {
        std::unique_lock<std::mutex> lock(m_bufferLock);
        m_runLoop = false;
    }
    m_drawSignal.notify_all();

    m_drawThread->join();
    delete m_drawThread;
    m_drawThread = nullptr;
}

FrameBuffer::~FrameBuffer() {
    // Subclasses stop the loop in their own destructors (where their state is
    // still alive); this covers a bare FrameBuffer and is a no-op once they have.
    StopDrawLoop();

    if (m_outputBuffer) {
        free(m_outputBuffer);
        m_outputBuffer = nullptr;
    }
    if (m_stagingBuffer) {
        free(m_stagingBuffer);
        m_stagingBuffer = nullptr;
    }

    // Only the base teardown - the vtable is already demoted to FrameBuffer here,
    // so this can never reach a subclass override.  Subclasses call their own
    // DestroyFrameBuffer() from their destructor; this is the no-subclass case
    // and a no-op once one has run (it clears m_fbFd).
    if (m_fbFd > -1) {
        FrameBuffer::DestroyFrameBuffer();
    }

    if (m_dirtyPages) {
        delete[] m_dirtyPages;
        m_dirtyPages = nullptr;
    }
}

/*
 *
 */
int FrameBuffer::FBInit(const Json::Value& config) {
    if (config.isMember("Name"))
        m_name = config["Name"].asString();

    if (config.isMember("X"))
        m_xOffset = config["X"].asInt();

    if (config.isMember("Y"))
        m_yOffset = config["Y"].asInt();

    if (config.isMember("Width"))
        m_width = config["Width"].asInt();

    if (config.isMember("Height"))
        m_height = config["Height"].asInt();

    if (config.isMember("PixelSize"))
        m_pixelSize = config["PixelSize"].asInt();

    if (config.isMember("Device"))
        m_device = config["Device"].asString();

    if (config.isMember("TransitionType"))
        m_transitionType = (ImageTransitionType)(atoi(config["TransitionType"].asString().c_str()));

    if (config.isMember("Pages")) {
        // Clamp at the one place the page count enters from config.  Only
        // m_pageBuffers[0..MAX_PAGES-1] are ever assigned, and NextPage() walks
        // m_cPage modulo m_pages, so an out-of-range count hands the draw path
        // an index with no buffer behind it.
        int p = config["Pages"].asInt();
        if (p < 1 || p > MAX_PAGES) {
            LogWarn(VB_CHANNELOUT, "FrameBuffer: Pages=%d out of range, using %d\n",
                    p, p < 1 ? 1 : MAX_PAGES);
            p = p < 1 ? 1 : MAX_PAGES;
        }
        m_pages = p;
    }

    if (config.isMember("BitsPerPixel"))
        m_bpp = config["BitsPerPixel"].asInt();

    if (config.isMember("AutoSync"))
        m_autoSync = config["AutoSync"].asBool();

    if (config.isMember("VariableRefresh"))
        m_variableRefresh = config["VariableRefresh"].asBool();

    if (m_pixelSize > 0) {
        m_pixelsWide = m_width / m_pixelSize;
        m_pixelsHigh = m_height / m_pixelSize;

        // Adjust our Width/Height to be whole numbers
        m_width = m_pixelSize * m_pixelsWide;
        m_height = m_pixelSize * m_pixelsHigh;
    } else {
        m_pixelsWide = m_width;
        m_pixelsHigh = m_height;
    }

    int result = InitializeFrameBuffer();
    if (m_pixelSize == 0) {
        m_pixelSize = 1;
    }
    if (!result)
        return 0;

    ClipToPage();

    if (m_autoSync) {
        m_dirtyPages = new volatile uint8_t[m_pages];
        for (int i = 0; i < m_pages; i++)
            m_dirtyPages[i] = 0;
    }

    m_outputBuffer = (uint8_t*)calloc(1, m_pageSize);
    m_stagingBuffer = (uint8_t*)calloc(1, m_pageSize);
    if (!m_outputBuffer || !m_stagingBuffer) {
        LogErr(VB_CHANNELOUT, "Error, unable to allocate outputBuffer buffer\n");
        DestroyFrameBuffer();
        return 0;
    }

    LogDebug(VB_CHANNELOUT, "Initialized %s frame buffer at %dx%d resolution.\n",
             m_device.c_str(), m_width, m_height);

    Dump();
    m_runLoop = true;
    m_drawThread = new std::thread(StartDrawLoopThread, this);
    return 1;
}

FrameBuffer* FrameBuffer::createFrameBuffer(const Json::Value& config) {
    FrameBuffer* fb = nullptr;
    std::string device;
    if (config.isMember("Device")) {
        device = config["Device"].asString();
    }
    
    LogDebug(VB_CHANNELOUT, "FrameBuffer::createFrameBuffer for device='%s'\n", device.c_str());
    
#ifdef USE_X11
    fb = new X11FrameBuffer();
    if (fb->FBInit(config)) {
        return fb;
    }
    delete fb;
    fb = nullptr;
#endif
#ifdef USE_FRAMEBUFFER_SOCKET
    fb = new SocketFrameBuffer();
    if (fb->FBInit(config)) {
        return fb;
    }
    delete fb;
    fb = nullptr;
#endif
#ifdef HAS_KMS_FB
    // DPI needs KMS for direct pixel output
    // For HDMI: Try KMS first for full-resolution displays (better performance)
    // Small models will fall through to IOCTL which has auto-scaling
    bool isDPI = (device.find("DPI") != std::string::npos);
    bool isSmallModel = false;
    
    // Check if this is a small model that needs scaling
    if (config.isMember("Width") && config.isMember("Height")) {
        int width = config["Width"].asInt();
        int height = config["Height"].asInt();
        // Consider anything smaller than 1280x720 as "small" needing potential scaling
        isSmallModel = (width < 1280 || height < 720);
    }
    
    // #2713: named DRM connectors (DSI/HDMI/DPI/DisplayPort) can only be driven
    // correctly via KMS (it scales any model size onto the panel and page-flips,
    // so it scans out reliably). IOCTL fbdev cannot present a buffer smaller than
    // the panel mode and does not reliably scan out on vc4, so never route a
    // connector-named device to IOCTL.
    bool isConnector = isDPI ||
                       device.find("DSI") != std::string::npos ||
                       device.find("HDMI") != std::string::npos ||
                       device.find("DisplayPort") != std::string::npos;
    bool tryKMS = isConnector || device.empty() || !isSmallModel;
    
    if (tryKMS) {
        fb = new KMSFrameBuffer();
        if (fb->FBInit(config)) {
            return fb;
        }
        delete fb;
        fb = nullptr;
    }
#endif
#ifdef HAS_IOCTL_FB
    fb = new IOCTLFrameBuffer();
    if (fb->FBInit(config)) {
        return fb;
    }
    delete fb;
    fb = nullptr;
#endif
    return nullptr;
}

static constexpr int WARNING_ID_FB_CROPPED = 67;

// Everything that writes a page - FBCopyData() and the transitions - must stay
// inside it, and the page is whatever the device gave us (m_rowStride bytes by
// m_pageSize / m_rowStride rows), which need not be what the model asked for:
// IOCTLFrameBuffer deliberately keeps the framebuffer at its native size. Clip
// once here, after the backend has sized the page, rather than in each loop.
void FrameBuffer::ClipToPage() {
    m_drawCols = m_pixelsWide;
    m_drawRows = m_pixelsHigh;
    int bytesPerPixel = m_bpp / 8;
    if (m_rowStride <= 0 || bytesPerPixel <= 0 || m_pixelSize <= 0) {
        return;
    }
    int pageCols = m_rowStride / bytesPerPixel;
    int pageRows = m_pageSize / m_rowStride;

    m_drawCols = std::min(m_pixelsWide, pageCols / m_pixelSize);
    m_drawRows = std::min(m_pixelsHigh, pageRows / m_pixelSize);
    // The transitions work in device pixels over the same page-sized buffers.
    m_width = std::min(m_width, pageCols);
    m_height = std::min(m_height, pageRows);

    if (m_drawCols < m_pixelsWide || m_drawRows < m_pixelsHigh) {
        m_clipWarning = "Framebuffer " + m_device + ": the " + std::to_string(m_pixelsWide) + "x" +
                        std::to_string(m_pixelsHigh) + " model does not fit the " + std::to_string(pageCols) + "x" +
                        std::to_string(pageRows) + " display, so only the top-left " + std::to_string(m_drawCols) +
                        "x" + std::to_string(m_drawRows) + " is shown";
        LogWarn(VB_CHANNELOUT, "%s\n", m_clipWarning.c_str());
        // Lasts as long as this framebuffer; DestroyFrameBuffer() takes it down.
        WarningHolder::AddWarning(WARNING_ID_FB_CROPPED, m_clipWarning);
    }
}

void FrameBuffer::DestroyFrameBuffer(void) {
    if (!m_clipWarning.empty()) {
        WarningHolder::RemoveWarning(WARNING_ID_FB_CROPPED, m_clipWarning);
        m_clipWarning.clear();
    }
    if (m_buffer) {
        memset(m_buffer, 0, m_bufferSize);
        munmap(m_buffer, m_bufferSize);
        m_buffer = nullptr;
    }

    if (m_fbFd != -1) {
        close(m_fbFd);
        m_fbFd = -1;
    }
}

// One row of RGB source pixels to BGRX words, each repeated pixelSize times.
// The unused 4th byte is written as 0.
static void ExpandRowBGRX(uint8_t* __restrict dst, const uint8_t* __restrict src, int cols, int pixelSize) {
    uint32_t* d = (uint32_t*)dst;
    if (pixelSize == 1) {
        for (int x = 0; x < cols; x++, src += 3) {
            d[x] = src[2] | (src[1] << 8) | (src[0] << 16);
        }
        return;
    }
    for (int x = 0; x < cols; x++, src += 3) {
        const uint32_t bgrx = src[2] | (src[1] << 8) | (src[0] << 16);
        for (int sc = 0; sc < pixelSize; sc++) {
            *d++ = bgrx;
        }
    }
}

// The same for any other pixel width, writing only the three colour bytes.
// Pixel size 1 has its own loop, and larger sizes are called with a constant
// bytesPerPixel for 24 bit.  Timed at 1080p on x86 with GCC 13.3 and 14.2 at
// -O3, 24 bit is then faster than one byte-by-byte loop for all sizes was, at
// pixel sizes 1, 2 and 4.  Not measured on ARM.
static inline void ExpandRowBGR(uint8_t* __restrict d, const uint8_t* __restrict src, int cols, int pixelSize, int bytesPerPixel) {
    if (pixelSize == 1) {
        for (int x = 0; x < cols; x++, src += 3, d += bytesPerPixel) {
            d[2] = src[0];
            d[1] = src[1];
            d[0] = src[2];
        }
        return;
    }
    for (int x = 0; x < cols; x++, src += 3) {
        const uint8_t r = src[0];
        const uint8_t g = src[1];
        const uint8_t b = src[2];
        for (int sc = 0; sc < pixelSize; sc++) {
            d[2] = r;
            d[1] = g;
            d[0] = b;
            d += bytesPerPixel;
        }
    }
}

/*
 *
 */
void FrameBuffer::FBCopyData(const uint8_t* buffer, int draw) {
    std::unique_lock<std::mutex> lock(draw ? m_bufferLock : m_stagingLock);
    // Read under the lock: DrawLoop() swaps the staging and output buffers.
    uint8_t* ob = m_stagingBuffer;
    if (draw) {
        ob = (m_pixelSize == 1) ? FB_CURRENT_PAGE_PTR : m_outputBuffer;
    }
    const int bytesPerPixel = m_bpp / 8;

    // Rows and columns past m_drawRows/m_drawCols do not fit the page (see
    // ClipToPage()); the source is still walked at its full m_pixelsWide.
    const uint8_t* src = buffer; // Input always RGB
    for (int y = 0; y < m_drawRows; y++) {
        // Output is BGR(A)
        uint8_t* row = ob + (y * m_pixelSize * m_rowStride);

        if (bytesPerPixel == 4 && !draw) {
            // The 4th byte of a staged pixel is always 0, so whole words can
            // be written.  A direct draw keeps the 4th byte: at pixel size 1
            // it goes to a page, where that byte may not be 0.
            ExpandRowBGRX(row, src, m_drawCols, m_pixelSize);
        } else if (bytesPerPixel == 3 && m_pixelSize > 1) {
            ExpandRowBGR(row, src, m_drawCols, m_pixelSize, 3);
        } else {
            ExpandRowBGR(row, src, m_drawCols, m_pixelSize, bytesPerPixel);
        }
        src += m_pixelsWide * 3;

        for (int sc = 1; sc < m_pixelSize; sc++) {
            memcpy(row + (sc * m_rowStride), row, m_rowStride);
        }
    }

    if (!draw) {
        // Still under m_stagingLock, see m_imageReady.
        m_imageReady = true;
    }
}

/*
 *
 */
void FrameBuffer::Dump(void) {
    LogDebug(VB_CHANNELOUT, "Device         : %s\n", m_device.c_str());
    LogDebug(VB_CHANNELOUT, "Width          : %d\n", m_width);
    LogDebug(VB_CHANNELOUT, "Height         : %d\n", m_height);
    LogDebug(VB_CHANNELOUT, "PixelSize      : %d\n", m_pixelSize);
    LogDebug(VB_CHANNELOUT, "Pixels Wide    : %d\n", m_pixelsWide);
    LogDebug(VB_CHANNELOUT, "Pixels High    : %d\n", m_pixelsHigh);
    LogDebug(VB_CHANNELOUT, "bpp            : %d\n", m_bpp);
    LogDebug(VB_CHANNELOUT, "Transition Type: %d\n", (int)m_transitionType);
}

/*
 *
 */
void FrameBuffer::FBStartDraw(ImageTransitionType transitionType) {
    if (transitionType == IT_Default)
        transitionType = m_transitionType;

    if (transitionType == IT_Random)
        transitionType = (ImageTransitionType)(rand_r(&m_typeSeed) % ((int)IT_MAX - 1) + 1);

    m_nextTransitionType = transitionType;

    m_drawSignal.notify_all();
}

/*
 *
 */
void StartDrawLoopThread(FrameBuffer* fb) {
    fb->DrawLoop();
}

void FrameBuffer::DrawLoop(void) {
    SetThreadName("FPP-FBDrawLoop");
    if (m_autoSync) {
        SyncLoop();
        return;
    }

    std::unique_lock<std::mutex> lock(m_bufferLock);
    while (m_runLoop) {
        // Taken before drawing, not cleared after: an image that arrives while
        // a transition runs (they take most of a second) was marked done along
        // with the one being drawn, and never reached the screen.
        if (m_imageReady) {
            {
                // Swapped, not copied: FBCopyData() always writes the whole
                // image, so the old one left in staging is never seen.
                // m_bufferLock is held too, as a direct FBCopyData() draws
                // into m_outputBuffer.  This is the only place that holds
                // both; m_stagingLock is always the inner one.
                std::lock_guard<std::mutex> staged(m_stagingLock);
                m_imageReady = false;
                std::swap(m_outputBuffer, m_stagingBuffer);
            }
            lock.unlock();

            // FBStartDraw() has already picked the type if it was IT_Random.
            // m_nextTransitionType = IT_WipeFromHCenter;
            switch (m_nextTransitionType) {
            case IT_SlideUp:
                FBDrawSlideUp();
                break;

            case IT_SlideDown:
                FBDrawSlideDown();
                break;

            case IT_SlideLeft:
                FBDrawSlideLeft();
                break;

            case IT_SlideRight:
                FBDrawSlideRight();
                break;

            case IT_WipeUp:
                FBDrawWipeUp();
                break;

            case IT_WipeDown:
                FBDrawWipeDown();
                break;

            case IT_WipeLeft:
                FBDrawWipeLeft();
                break;

            case IT_WipeRight:
                FBDrawWipeRight();
                break;

            case IT_WipeToHCenter:
                FBDrawWipeToHCenter();
                break;

            case IT_WipeFromHCenter:
                FBDrawWipeFromHCenter();
                break;

            case IT_HorzBlindsOpen:
                FBDrawHorzBlindsOpen();
                break;

            case IT_HorzBlindsClose:
                FBDrawHorzBlindsClose();
                break;

            case IT_Mosaic:
                FBDrawMosaic();
                break;

            default:
                FBDrawNormal();
                break;
            }

            lock.lock();
            if (m_nextTransitionType != IT_Normal) {
                // Whatever a transition's step sizes left undrawn, it ends
                // with the whole image on screen.
                memcpy(FB_CURRENT_PAGE_PTR, m_outputBuffer, m_pageSize);
                SyncDisplay();
            }
            continue;
        }

        // FBStartDraw() notifies without m_bufferLock, which a transition holds
        // for its whole length, so a notify can land between the check above
        // and the wait; the timeout bounds how long such an image waits.
        m_drawSignal.wait_for(lock, std::chrono::milliseconds(50),
                              [this] { return !m_runLoop || m_imageReady; });
    }
}

void FrameBuffer::NextPage(bool producer) {
    if (m_pages == 1)
        return;

    // LogInfo(VB_CHANNELOUT, "%s - %d - NextPage() for %s\n", m_device.c_str(), m_cPage, producer ? "producer" : "consumer");
    if (producer)
        m_pPage = (m_pPage + 1) % m_pages;
    else
        m_cPage = (m_cPage + 1) % m_pages;
}

/*
 *
 */
void FrameBuffer::FBDrawNormal(void) {
    m_bufferLock.lock();

    NextPage();
    memcpy(FB_CURRENT_PAGE_PTR, m_outputBuffer, m_pageSize);
    SyncDisplay(true);
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawSlideUp(void) {
    int rEach = 2;
    int sleepTime = 800 * 1000 * rEach / m_height;

    if ((m_height % 4) == 0)
        rEach = 4;

    m_bufferLock.lock();
    for (int i = m_height - rEach; i >= 0;) {
        memcpy(FB_CURRENT_PAGE_PTR + (m_rowStride * i), m_outputBuffer, m_rowStride * (m_height - i));
        SyncDisplay();

        usleep(sleepTime);

        i -= rEach;
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawSlideDown(void) {
    int rEach = 2;
    int sleepTime = 800 * 1000 * rEach / m_height;

    if ((m_height % 4) == 0)
        rEach = 4;

    m_bufferLock.lock();
    for (int i = rEach; i <= m_height;) {
        memcpy(FB_CURRENT_PAGE_PTR, m_outputBuffer + (m_rowStride * (m_height - i)), m_rowStride * i);
        SyncDisplay();

        usleep(sleepTime);

        i += rEach;
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawSlideLeft(void) {
    int colsEach = 2;
    int sleepTime = 800 * 1000 * colsEach / m_width;

    for (int x = m_width - colsEach; x >= 0; x -= colsEach) {
        DrawSquare(x, 0, m_width - x, m_height, 0, 0);
        SyncDisplay();

        usleep(sleepTime);
    }
}

/*
 *
 */
void FrameBuffer::FBDrawSlideRight(void) {
    int colsEach = 2;
    int sleepTime = 800 * 1000 * colsEach / m_width;

    for (int x = 2; x <= m_width; x += colsEach) {
        DrawSquare(0, 0, x, m_height, m_width - x, 0);
        SyncDisplay();

        usleep(sleepTime);
    }
}

/*
 *
 */
void FrameBuffer::FBDrawWipeUp(void) {
    int rEach = 2;

    if ((m_height % 4) == 0)
        rEach = 4;

    int sleepTime = 800 * 1000 * rEach / m_height;

    m_bufferLock.lock();
    for (int i = m_height - rEach; i >= 0;) {
        CopyRows(i, rEach);
        SyncDisplay();

        usleep(sleepTime);

        i -= rEach;
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawWipeDown(void) {
    int rEach = 2;

    if ((m_height % 4) == 0)
        rEach = 4;

    int sleepTime = 800 * 1000 * rEach / m_height;

    m_bufferLock.lock();
    for (int i = 0; i < m_height;) {
        CopyRows(i, rEach);
        SyncDisplay();

        usleep(sleepTime);

        i += rEach;
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawWipeLeft(void) {
    int BPP = m_bpp / 8;

    m_bufferLock.lock();

    for (int x = m_width - 1; x >= 0; x--) {
        for (int y = 0; y < m_height; y++) {
            memcpy(FB_CURRENT_PAGE_PTR + (m_rowStride * y) + (x * BPP),
                   m_outputBuffer + (m_rowStride * y) + (x * BPP), BPP);
        }
        SyncDisplay();
    }

    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawWipeRight(void) {
    int BPP = m_bpp / 8;

    m_bufferLock.lock();

    for (int x = 0; x < m_width; x++) {
        for (int y = 0; y < m_height; y++) {
            memcpy(FB_CURRENT_PAGE_PTR + (m_rowStride * y) + (x * BPP),
                   m_outputBuffer + (m_rowStride * y) + (x * BPP), BPP);
        }
        SyncDisplay();
    }

    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawWipeToHCenter(void) {
    int rEach = 2;
    int mid = m_height / 2;

    if ((m_height % 4) == 0)
        rEach = 4;

    int sleepTime = 800 * 1000 * rEach / m_height * 2;

    m_bufferLock.lock();
    for (int i = 0; i < mid; i += rEach) {
        CopyRows(i, rEach);
        CopyRows(m_height - i - rEach, rEach);
        SyncDisplay();

        usleep(sleepTime);
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawWipeFromHCenter(void) {
    int mid = m_height / 2;
    int rowsEachUpdate = 2;
    int sleepTime = 800 * 1000 * rowsEachUpdate / m_height * 2;

    m_bufferLock.lock();

    int t = mid - 2;
    for (int b = mid; b < m_height; b += rowsEachUpdate, t -= rowsEachUpdate) {
        CopyRows(b, rowsEachUpdate);
        CopyRows(t, rowsEachUpdate);

        SyncDisplay();

        usleep(sleepTime);
    }

    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawHorzBlindsOpen(void) {
    int rowsEachUpdate = 2;
    int blindSize = 32;
    int sleepTime = 800 * 1000 * rowsEachUpdate / blindSize;

    m_bufferLock.lock();
    for (int i = blindSize - rowsEachUpdate; i >= 0; i -= rowsEachUpdate) {
        for (int y = i; y < m_height; y += blindSize) {
            CopyRows(y, rowsEachUpdate);
        }

        SyncDisplay();

        usleep(sleepTime);
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawHorzBlindsClose(void) {
    int rowsEachUpdate = 2;
    int blindSize = 32;
    int sleepTime = 800 * 1000 * rowsEachUpdate / blindSize;

    m_bufferLock.lock();
    for (int i = 0; i < blindSize; i += rowsEachUpdate) {
        for (int y = i; y < m_height; y += blindSize) {
            CopyRows(y, rowsEachUpdate);
        }

        SyncDisplay();

        usleep(sleepTime);
    }
    m_bufferLock.unlock();
}

/*
 *
 */
void FrameBuffer::FBDrawMosaic(void) {
    int squareSize = 32;
    int xSquares = (m_width + squareSize - 1) / squareSize;
    int ySquares = (m_height + squareSize - 1) / squareSize;
    std::vector<std::vector<int>> squares;
    squares.resize(ySquares, std::vector<int>(xSquares, 0));
    
    int count = xSquares * ySquares;
    int sleepTime = 800 * 1000 / count;


    m_bufferLock.lock();

    for (int i = 0; i < (count * 10); i++) {
        int square = rand_r(&m_typeSeed) % count;
        int x = square % xSquares;
        int y = square / xSquares;

        if (!squares[y][x]) {
            DrawSquare(x * squareSize, y * squareSize, squareSize, squareSize);
            squares[y][x] = 1;

            SyncDisplay();

            usleep(sleepTime);
        }
    }

    for (int y = 0; y < ySquares; y++) {
        for (int x = 0; x < xSquares; x++) {
            if (!squares[y][x]) {
                DrawSquare(x * squareSize, y * squareSize, squareSize,
                           squareSize);
                squares[y][x] = 1;

                SyncDisplay();

                usleep(sleepTime);
            }
        }
    }

    m_bufferLock.unlock();
}

/////////////////////////////////////////////////////////////////////////////

/*
 *
 */
void FrameBuffer::DrawSquare(int dx, int dy, int w, int h, int sx, int sy) {
    if (sx == -1)
        sx = dx;
    if (sy == -1)
        sy = dy;
    // Both rectangles stay on the page: a square past the right or bottom
    // edge ran into the next row, and off the end of the buffers.
    w = std::min({ w, m_width - dx, m_width - sx });
    h = std::min({ h, m_height - dy, m_height - sy });
    if (dx < 0 || dy < 0 || sx < 0 || sy < 0 || w <= 0 || h <= 0)
        return;

    int dRowOffset = dx * m_bpp / 8;
    int sRowOffset = sx * m_bpp / 8;
    int bytesWide = w * m_bpp / 8;

    for (int i = 0; i < h; i++) {
        memcpy(FB_CURRENT_PAGE_PTR + (m_rowStride * (dy + i)) + dRowOffset,
               m_outputBuffer + (m_rowStride * (sy + i)) + sRowOffset, bytesWide);
    }
}

// Rows [y, y + rows) of the new image onto the page, clipped to it: the
// row-band transitions step in fixed sizes that need not divide the height.
void FrameBuffer::CopyRows(int y, int rows) {
    if (y < 0) {
        rows += y;
        y = 0;
    }
    rows = std::min(rows, m_height - y);
    if (rows <= 0)
        return;
    memcpy(FB_CURRENT_PAGE_PTR + (m_rowStride * y), m_outputBuffer + (m_rowStride * y), m_rowStride * rows);
}

void FrameBuffer::ClearAllPages() {
    for (int x = 0; x < 3; x++) {
        if (m_pageBuffers[x]) {
            memset(m_pageBuffers[x], 0, m_pageSize);
        }
    }
}

void FrameBuffer::Clear() {
    memset(FB_CURRENT_PAGE_PTR, 0, m_pageSize);
}

uint8_t* FrameBuffer::BufferPage(int page) {
    return m_pageBuffers[page];
}
