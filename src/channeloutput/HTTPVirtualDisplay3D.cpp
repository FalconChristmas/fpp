/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */

#include "fpp-pch.h"

#include "fpp-json.h"


#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>
#include <unordered_map>

#include <ctime>
#include <iomanip>

#include "../fppversion.h"
#include "../log.h"
#include "../common.h"

#include "HTTPVirtualDisplay3D.h"
#include "ChannelOutputSetup.h"

#include "Plugin.h"
#include "../SysSocket.h"

class HTTPVirtualDisplay3DPlugin : public FPPPlugins::Plugin, public FPPPlugins::ChannelOutputPlugin {
public:
    HTTPVirtualDisplay3DPlugin() :
        FPPPlugins::Plugin("HTTPVirtualDisplay3D") {
    }
    virtual ChannelOutput* createChannelOutput(unsigned int startChannel, unsigned int channelCount) override {
        return new HTTPVirtualDisplay3DOutput(startChannel, channelCount);
    }
};

extern "C" {
FPPPlugins::Plugin* createPlugin() {
    return new HTTPVirtualDisplay3DPlugin();
}
}
/////////////////////////////////////////////////////////////////////////////

/*
 *
 */
HTTPVirtualDisplay3DOutput::HTTPVirtualDisplay3DOutput(unsigned int startChannel,
                                                       unsigned int channelCount) :
    VirtualDisplayBaseOutput(startChannel, channelCount),
    m_port(HTTPVIRTUALDISPLAY3DPORT),
    m_screenSize(0),
    m_updateInterval(25),  // Default: 25ms (40fps) to match typical sequence frame rate
    m_nextSendMS(0),
    m_socket(-1),
    m_running(true),
    m_connListChanged(true),
    m_connThread(nullptr),
    m_selectThread(nullptr) {
    LogDebug(VB_CHANNELOUT, "HTTPVirtualDisplay3DOutput::HTTPVirtualDisplay3DOutput(%u, %u)\n",
             startChannel, channelCount);

    m_bytesPerPixel = 3;
    m_bpp = 24;
}

/*
 *
 */
HTTPVirtualDisplay3DOutput::~HTTPVirtualDisplay3DOutput() {
    LogDebug(VB_CHANNELOUT, "HTTPVirtualDisplay3DOutput::~HTTPVirtualDisplay3DOutput()\n");

    Close();

    m_running = false;

    if (m_connThread) {
        m_connThread->join();
        delete m_connThread;
    }

    if (m_selectThread) {
        m_selectThread->join();
        delete m_selectThread;
    }

    // Also reached when Init() failed part way.  Without this every reload
    // left the old listener open on the port.
    if (m_socket >= 0) {
        close(m_socket);
        m_socket = -1;
    }

    if (m_connList.size()) {
        for (int i = m_connList.size() - 1; i >= 0; i--) {
            close(m_connList[i]);
            m_connList.erase(m_connList.begin() + i);
        }
    }
}

/*
 *
 */
void RunConnectionThread3D(HTTPVirtualDisplay3DOutput* VirtualDisplay) {
    LogDebug(VB_CHANNELOUT, "Started 3D ConnectionThread()\n");
    VirtualDisplay->ConnectionThread();
}

/*
 *
 */
void RunSelectThread3D(HTTPVirtualDisplay3DOutput* VirtualDisplay) {
    LogDebug(VB_CHANNELOUT, "Started 3D SelectThread()\n");
    VirtualDisplay->SelectThread();
}

/*
 *
 */
int HTTPVirtualDisplay3DOutput::Init(Json::Value config) {
    LogDebug(VB_CHANNELOUT, "HTTPVirtualDisplay3DOutput::Init()\n");

    if (!VirtualDisplayBaseOutput::Init(config))
        return 0;

    if (config.isMember("port"))
        m_port = config["port"].asInt();

    if (config.isMember("updateInterval"))
        m_updateInterval = config["updateInterval"].asInt();
    
    // Clamp to reasonable values (10-100ms between updates)
    // Typical: 25ms for 40fps, 16ms for 60fps, 50ms for 20fps
    if (m_updateInterval < 10) m_updateInterval = 10;
    if (m_updateInterval > 100) m_updateInterval = 100;

    // Enable duplicate pixels for 3D mode - we can have multiple physical lights at same coordinates
    m_allowDuplicatePixels = true;

    // Signal base class to allocate m_virtualDisplay buffer
    m_width = -1;
    m_height = -1;

    if (!InitializePixelMap()) {
        LogErr(VB_CHANNELOUT, "Error, unable to initialize pixel map\n");
        AddOutputConfigWarning(37, "3D Virtual Display preview: could not initialize pixel map");
        return 0;
    }

    // An empty/headerless map parses "successfully" but allocates nothing (and
    // absurd map dimensions fail the allocation inside InitializePixelMap the
    // same way): refuse to run with no buffer or dimensions that cannot form
    // one, instead of bzero()'ing a null display below. Mirrors the 2D guard.
    if (m_virtualDisplay == nullptr ||
        virtualDisplayBufferBytes(m_width, m_height, m_bytesPerPixel) == 0) {
        LogErr(VB_CHANNELOUT, "Error, virtual display has no usable buffer (%dx%d)\n",
               m_width, m_height);
        AddOutputConfigWarning(37, "3D Virtual Display preview: could not initialize pixel map");
        return 0;
    }

    // Auto-calculate channel range from virtualdisplaymap
    if (!m_pixels.empty()) {
        unsigned int minChannel = m_pixels[0].ch;
        unsigned int maxChannel = m_pixels[0].ch;
        
        for (const auto& pixel : m_pixels) {
            if (pixel.ch < minChannel) minChannel = pixel.ch;
            // Each pixel uses cpp channels (typically 3 for RGB)
            unsigned int pixelMaxCh = pixel.ch + pixel.cpp - 1;
            if (pixelMaxCh > maxChannel) maxChannel = pixelMaxCh;
        }
        
        // Update our channel range to match what's in the map
        m_startChannel = minChannel;
        m_channelCount = (maxChannel - minChannel) + 1;
        
        LogInfo(VB_CHANNELOUT, "HTTPVirtualDisplay3D auto-detected channel range: %u - %u (%u channels, %zu pixels)\n",
                m_startChannel, maxChannel, m_channelCount, m_pixels.size());

        // pixel.ch stays absolute: PrepData() is handed the whole sequence
        // buffer, not one offset to this output, and GetRequiredChannelRanges()
        // reports the pixels' own channels.  Rebasing them by the lowest
        // channel showed channel ch - min for every pixel whenever the map
        // did not start at channel 1, and requested the wrong range.
    }

    m_screenSize = (int)virtualDisplayBufferBytes(m_width, m_height, m_bytesPerPixel);

    bzero(m_virtualDisplay, m_screenSize);

    // Bind a dual-stack socket (IPv6 with V6ONLY off) so the SSE feed
    // is reachable on both IPv4 and IPv6 clients without two listeners.
    m_socket = OpenSocket(AF_INET6, SOCK_STREAM, 0);
    if (m_socket < 0) {
        LogErr(VB_CHANNELOUT, "Could not create socket: %s\n", FPPstrerror(errno));
        AddOutputConfigWarning(37, "3D Virtual Display preview: could not create socket");
        return 0;
    }

    fcntl(m_socket, F_SETFL, O_NONBLOCK);

    // SO_REUSEADDR so a reload can rebind while the previous instance's
    // connections sit in TIME_WAIT.  Not SO_REUSEPORT: that lets a listener
    // that was never closed keep taking a share of the new connections.
    int optval = 1;
    if (setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) < 0) {
        LogErr(VB_CHANNELOUT, "Error turning on SO_REUSEADDR; %s\n", FPPstrerror(errno));
        return 0;
    }
    int v6only = 0;
    setsockopt(m_socket, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));

    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons(m_port);

    int rc = bind(m_socket, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0) {
        LogErr(VB_CHANNELOUT, "Could not bind socket: %s\n", FPPstrerror(errno));
        AddOutputConfigWarning(37, "3D Virtual Display preview: could not bind to its port (already in use?)");
        return 0;
    }

    // Increase listen backlog to handle rapid reconnections (hard refresh)
    rc = listen(m_socket, 32);
    if (rc < 0) {
        LogErr(VB_CHANNELOUT, "Could not listen on socket: %s\n", FPPstrerror(errno));
        AddOutputConfigWarning(37, "3D Virtual Display preview: could not listen on its socket");
        return 0;
    }

    m_connThread = new std::thread(RunConnectionThread3D, this);
    m_selectThread = new std::thread(RunSelectThread3D, this);
    
    LogInfo(VB_CHANNELOUT, "HTTPVirtualDisplay3D listening on port %d\n", m_port);
    return 1;
}

/*
 *
 */
int HTTPVirtualDisplay3DOutput::Close(void) {
    LogDebug(VB_CHANNELOUT, "HTTPVirtualDisplay3DOutput::Close()\n");

    return VirtualDisplayBaseOutput::Close();
}

/*
 *
 */
void HTTPVirtualDisplay3DOutput::ConnectionThread(void) {
    SetThreadName("FPP-HTTPVD3D-Con");
    int client;

    while (m_running) {
        client = AcceptSocket(m_socket, NULL, NULL);

        if (client >= 0) {
            // Enable TCP keepalive to detect dead connections
            int keepalive = 1;
            setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
            
            // Set socket to non-blocking to avoid write() blocking on dead connections
            int flags = fcntl(client, F_GETFL, 0);
            fcntl(client, F_SETFL, (flags < 0 ? 0 : flags) | O_NONBLOCK);
            
            auto t = std::time(nullptr);
            struct tm tm;
            localtime_r(&t, &tm);
            std::stringstream sstr;
            sstr << std::put_time(&tm, "%a %b %d %H:%M:%S %Z %Y");

            std::string sseResp;
            sseResp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream;charset=UTF-8\r\n"
                "Transfer-Encoding: chunked\r\n"
                "Connection: close\r\n"
                "Date: ";
            sseResp += sstr.str();
            sseResp +=
                "\r\n"
                "Server: fppd\r\n"
                "X-Powered-By: FPP/";
            sseResp += getFPPVersion();
            sseResp += "\r\n"
                       "Cache-Control: no-cache, private\r\n"
                       "Access-Control-Allow-Origin: *\r\n"
                       "Access-Control-Allow-Credentials: true\r\n"
                       "\r\n";

            // Reset our display cache so we draw everything needed
            bzero(m_virtualDisplay, m_screenSize);

            std::unique_lock<std::mutex> lock(m_connListLock);
            m_connList.push_back(client);
            // A page that reconnects still shows the last picture it got.
            m_viewersLit = true;

            write(client, sseResp.c_str(), sseResp.length());

            m_connListChanged = true;
            
            LogDebug(VB_CHANNELOUT, "3D Virtual Display client connected\n");
        }

        usleep(100000);
    }
}

/*
 *
 */
void HTTPVirtualDisplay3DOutput::SelectThread(void) {
    SetThreadName("FPP-HTTPVD3D-Sel");
    fd_set active_fd_set;
    fd_set read_fd_set;
    int selectResult;
    struct timeval timeout;
    char buf[1024];
    int bytesRead;

    FD_ZERO(&active_fd_set);

    while (m_running) {
        if (m_connListChanged) {
            LogDebug(VB_CHANNELOUT, "3D Connection list changed, rebuilding active_fd-set\n");
            FD_ZERO(&active_fd_set);

            std::unique_lock<std::mutex> lock(m_connListLock);

            for (int i = 0; i < m_connList.size(); i++) {
                FD_SET(m_connList[i], &active_fd_set);
            }

            m_connListChanged = false;
        }

        timeout.tv_sec = 1;
        timeout.tv_usec = 0;

        read_fd_set = active_fd_set;

        selectResult = select(FD_SETSIZE, &read_fd_set, NULL, NULL, &timeout);
        if (selectResult < 0) {
            if (errno == EINTR) {
                continue;
            }
            // Don't read read_fd_set after a failure: rebuild it.  EBADF: SendData()
            // closed a connection after the set was built, before select() ran.
            if (errno == EBADF) {
                LogDebug(VB_CHANNELOUT, "3D Connection closed before select(), rebuilding active_fd-set\n");
            } else {
                LogErr(VB_CHANNELOUT, "Main select() failed: %s\n", FPPstrerror(errno));
            }
            m_connListChanged = true;
            continue;
        } else if (selectResult == 0) {
            // Nothing to do
            continue;
        }

        std::unique_lock<std::mutex> lock(m_connListLock);
        for (int i = m_connList.size() - 1; i >= 0; i--) {
            if (FD_ISSET(m_connList[i], &read_fd_set)) {
                bytesRead = recv(m_connList[i], buf, sizeof(buf), 0);

                if (bytesRead > 0) {
                    LogDebug(VB_CHANNELOUT, "Data read from 3D socket %d, connection %d \n", m_connList[i], i);
                } else if (bytesRead == 0) {
                    LogDebug(VB_CHANNELOUT, "Closing 3D socket %d, connection %d\n", m_connList[i], i);
                    close(m_connList[i]);
                    m_connList.erase(m_connList.begin() + i);
                    m_connListChanged = true;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    // stale read_fd_set: SendData() may have closed this fd and a new viewer reused it
                } else {
                    // ECONNRESET: the viewer went away with frames unread (e.g. Apache dropping the proxy on tab close)
                    int err = errno;
                    if (err == ECONNRESET) {
                        LogDebug(VB_CHANNELOUT, "3D socket %d, connection %d reset by peer.  Closing connection.\n", m_connList[i], i);
                    } else {
                        LogErr(VB_CHANNELOUT, "Read failed for 3D socket %d, connection %d: %s.  Closing connection.\n", m_connList[i], i, FPPstrerror(err));
                    }
                    close(m_connList[i]);
                    m_connList.erase(m_connList.begin() + i);
                    m_connListChanged = true;
                }
            }
        }
    }
}

/*
 *
 */
// The output thread's whole budget for preview writes in one frame, and how
// many frames in a row a client may refuse before it is dropped.
static constexpr uint64_t SSE_FRAME_BUDGET_MS = 20;
static constexpr int SSE_MAX_DROPPED_FRAMES = 200;

int HTTPVirtualDisplay3DOutput::WriteSSEPacket(int fd, const std::string& data, uint64_t deadlineMS) {
    int len = data.size();
    std::string sendData;

    // Pre-allocate to avoid reallocations
    sendData.reserve(20 + len); // hex length + delimiters + data

    // Convert length to hex directly into string
    char hexBuf[16];
    snprintf(hexBuf, sizeof(hexBuf), "%x", len);

    sendData = hexBuf;
    sendData += "\r\n";
    sendData += data;
    sendData += "\r\n";

    size_t total = sendData.size();
    size_t sent = 0;

    while (sent < total) {
        ssize_t written = write(fd, sendData.c_str() + sent, total - sent);

        if (written > 0) {
            sent += written;
            continue;
        }

        if (written < 0 && errno == EINTR) {
            continue;
        }

        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (sent == 0) {
                // The client isn't draining fast enough and the send buffer is
                // full.  Drop this frame rather than the connection - nothing is
                // on the wire yet, and every 3D frame is a full refresh so the
                // next one brings the client straight back up to date.
                LogExcess(VB_CHANNELOUT, "3D SSE send buffer full, dropping frame\n");
                return 0;
            }

            // We're part way through a chunk.  We can't abandon it - the client
            // is counting out the bytes we promised in the chunk header, so a
            // truncated chunk desyncs the stream permanently.  Wait (briefly)
            // for room and finish it.
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            // Bounded by the frame's budget, not per client per stall: a
            // client trickling a few bytes at a time otherwise held the
            // output thread (and every output) for as long as it liked.
            long long left = (long long)deadlineMS - (long long)GetMonotonicTimeMS();
            if (left <= 0) {
                LogDebug(VB_CHANNELOUT, "SSE client too slow for this frame (%zu/%zu bytes), closing connection\n", sent, total);
                return -1;
            }
            int pr = poll(&pfd, 1, (int)std::min<long long>(left, 250));
            if (pr > 0) {
                continue;
            }
            if (pr < 0 && errno == EINTR) {
                continue;
            }

            LogDebug(VB_CHANNELOUT, "3D SSE stalled part way through a chunk (%zu/%zu bytes), closing connection\n",
                     sent, total);
            return -1;
        }

        // EPIPE/ECONNRESET/ENOTCONN and anything else: the connection is gone
        LogDebug(VB_CHANNELOUT, "3D SSE write failed (connection closed): %s\n", FPPstrerror(errno));
        return -1;
    }

    return 1;
}

/*
 * PrepData for 3D - sends pixel index instead of 2D coordinates
 * Format: RGB_COLOR:PIXEL_INDEX;PIXEL_INDEX;PIXEL_INDEX|...
 */
void HTTPVirtualDisplay3DOutput::PrepData(unsigned char* channelData) {
    static int id = 0;

    LogExcess(VB_CHANNELOUT, "HTTPVirtualDisplay3DOutput::PrepData(%p)\n",
              channelData);

    {
        // Short circuit if no current connections
        std::unique_lock<std::mutex> lock(m_connListLock);
        if (!m_connList.size()) {
            m_sseData.clear();
            return;
        }
    }

    // We run at the sequence frame rate, which can now be well above anything a
    // browser can render (or even parse) - every 3D frame is a full dump of all
    // lit pixels, not a delta.  Sending faster than the client drains just piles
    // frames up in the socket and proxy buffers, so the preview falls further and
    // further behind playback.  Rate limit to m_updateInterval instead.
    //
    // The deadline is advanced by whole intervals rather than reset to "now" so
    // that an update interval which isn't a multiple of the frame time still
    // averages out to the requested rate instead of aliasing down to the next
    // frame boundary (eg. 25ms against a 20ms sequence gives 40fps, not 25fps).
    //
    // The frame that turns the preview off doesn't wait for its turn: after a
    // stop only two or three more frames are prepared, and it may never come.
    long long now = GetMonotonicTimeMS();
    if (now < m_nextSendMS) {
        if (!m_viewersLit || !AllPixelsDark(channelData)) {
            m_sseData.clear();
            return;
        }
    } else {
        m_nextSendMS += m_updateInterval;
        if (m_nextSendMS <= now) {
            // First frame, or we've been idle/stalled long enough that the deadline
            // is stale - resync rather than sending a burst to catch up.
            m_nextSendMS = now + m_updateInterval;
        }
    }

    int pixelsChanged = 0;
    unsigned char r, g, b;
    
    // Use unordered_map for O(1) lookup instead of std::map O(log n)
    // Key is 24-bit color packed into uint32_t for fast hashing
    static std::unordered_map<uint32_t, std::string> colors;
    colors.clear();
    
    char pixelIdx[16];
    static const char* const base64 = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz+/";
    
    // Pre-build color string lookup for all 64x64x64 = 262144 possible RGB666 values
    // This avoids snprintf in the hot loop
    static bool colorLookupInitialized = false;
    static char colorLookup[64][64][64][4];
    if (!colorLookupInitialized) {
        for (int ri = 0; ri < 64; ri++) {
            for (int gi = 0; gi < 64; gi++) {
                for (int bi = 0; bi < 64; bi++) {
                    colorLookup[ri][gi][bi][0] = base64[ri];
                    colorLookup[ri][gi][bi][1] = base64[gi];
                    colorLookup[ri][gi][bi][2] = base64[bi];
                    colorLookup[ri][gi][bi][3] = '\0';
                }
            }
        }
        colorLookupInitialized = true;
    }

    for (int i = 0; i < m_pixels.size(); i++) {
        GetPixelRGB(m_pixels[i], channelData, r, g, b);

        // 18-bit RGB666 pixel data passed over Event Stream in 3 bytes
        r = r >> 2;
        g = g >> 2;
        b = b >> 2;

        // For 3D mode: Send ALL non-black pixels every frame
        // 3D sends pixel indexes, not buffer positions, and never reads
        // m_virtualDisplay back, so there is nothing to cache here.
        if (r != 0 || g != 0 || b != 0) {
            // Pack RGB into 32-bit key for fast hash lookup
            uint32_t colorKey = (r << 16) | (g << 8) | b;
            
            // Use integer to string conversion (faster than snprintf)
            int len = 0;
            int temp = i;
            do {
                pixelIdx[len++] = '0' + (temp % 10);
                temp /= 10;
            } while (temp > 0);
            // Reverse the digits
            for (int j = 0; j < len / 2; j++) {
                char t = pixelIdx[j];
                pixelIdx[j] = pixelIdx[len - 1 - j];
                pixelIdx[len - 1 - j] = t;
            }
            pixelIdx[len] = '\0';

            auto colorIt = colors.find(colorKey);
            if (colorIt != colors.end()) {
                colorIt->second += ';';
                colorIt->second += pixelIdx;
            } else {
                // First pixel with this color - create entry with "RGB:index"
                std::string entry;
                entry.reserve(24);
                entry = colorLookup[r][g][b];
                entry += ':';
                entry += pixelIdx;
                colors[colorKey] = std::move(entry);
            }

            pixelsChanged++;
        }
    }

    m_sseFrame = colors.empty() ? SSEFrame::Ping : SSEFrame::Lit;
    if (colors.empty() && m_viewersLit) {
        // Every pixel, as black.  Prepared again until SendData() has sent it.
        m_sseFrame = SSEFrame::Black;
        std::string& black = colors[0];
        black = "000:";
        for (size_t i = 0; i < m_pixels.size(); i++) {
            if (i) {
                black += ';';
            }
            black += std::to_string(i);
        }
        pixelsChanged = m_pixels.size();
    }

    if (colors.size()) {
        // Pre-allocate to avoid reallocations during string building
        m_sseData.clear();
        m_sseData.reserve(128 + colors.size() * 16);
        
        m_sseData = "id: ";
        m_sseData += std::to_string(id) + "\r\n";
        m_sseData += "event: message\r\n";
        m_sseData += "data: ";

        std::string data2;
        data2.reserve(colors.size() * 16);
        
        bool first = true;
        for (const auto& pair : colors) {
            if (!first)
                data2 += "|";
            else
                first = false;

            data2 += pair.second;
        }
        m_sseData += data2 + "\r\n\r\n";

        LogExcess(VB_CHANNELOUT, "3D PixelsChanged: %d, Colors: %d, Data Size: %d\n",
                  pixelsChanged, colors.size(), m_sseData.size());
    } else {
        // Send empty update to keep connection alive
        m_sseData = "id: ";
        m_sseData += std::to_string(id) + "\r\n";
        m_sseData += "event: ping\r\n";
        m_sseData += "data: \r\n\r\n";
    }

    id++;
}

/*
 *
 */
int HTTPVirtualDisplay3DOutput::SendData(unsigned char* channelData) {
    if (m_sseData != "") {
        std::unique_lock<std::mutex> lock(m_connListLock);
        const uint64_t deadline = GetMonotonicTimeMS() + SSE_FRAME_BUDGET_MS;
        bool dropped = false;
        // Iterate backwards so we can safely remove elements
        for (int i = m_connList.size() - 1; i >= 0; i--) {
            int result = WriteSSEPacket(m_connList[i], m_sseData, deadline);
            if (result == 0 && ++m_dropCounts[m_connList[i]] > SSE_MAX_DROPPED_FRAMES) {
                // A client that has taken nothing for this long is gone or
                // stuck; dropping its frames forever also cost every frame a
                // resync of the pixels it never received.
                LogDebug(VB_CHANNELOUT, "SSE client %d took no frames for %d frames, closing it\n", m_connList[i], SSE_MAX_DROPPED_FRAMES);
                result = -1;
            } else if (result > 0) {
                m_dropCounts.erase(m_connList[i]);
            }
            if (result < 0) {
                // Connection is dead, remove it
                LogDebug(VB_CHANNELOUT, "Removing dead 3D SSE connection %d\n", m_connList[i]);
                close(m_connList[i]);
                m_connList.erase(m_connList.begin() + i);
                m_connListChanged = true;
            } else if (result == 0) {
                dropped = true;
            }
        }
        if (m_sseFrame == SSEFrame::Lit) {
            m_viewersLit = true;
        } else if (m_sseFrame == SSEFrame::Black) {
            m_viewersLit = dropped;
        }
        // forget counts for connections the select thread has since closed
        for (auto it = m_dropCounts.begin(); it != m_dropCounts.end();) {
            if (std::find(m_connList.begin(), m_connList.end(), it->first) == m_connList.end()) {
                it = m_dropCounts.erase(it);
            } else {
                ++it;
            }
        }
    }

    return m_channelCount;
}
