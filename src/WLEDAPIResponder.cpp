/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2026 by the Falcon Player Developers.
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

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <openssl/sha.h>
#include <poll.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <sstream>

#include "WLEDAPIResponder.h"

#include "common.h"
#include "fppversion.h"
#include "log.h"
#include "settings.h"

#include "commands/Commands.h"
#include "overlays/PixelOverlay.h"
#include "overlays/PixelOverlayEffects.h"
#include "overlays/PixelOverlayModel.h"
#include "overlays/WLEDEffects.h"
#include "SysSocket.h"

WLEDAPIResponder WLEDAPIResponder::INSTANCE;

namespace {

// RFC 6455 magic GUID, appended to the client's Sec-WebSocket-Key before
// SHA1 + base64 to produce the Sec-WebSocket-Accept response.
constexpr const char* WS_MAGIC = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

std::string headerValue(const std::string& headers, const std::string& name) {
    // Case-insensitive header lookup.
    std::string lname = name;
    std::transform(lname.begin(), lname.end(), lname.begin(), ::tolower);
    std::istringstream is(headers);
    std::string line;
    while (std::getline(is, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string h = line.substr(0, colon);
        std::transform(h.begin(), h.end(), h.begin(), ::tolower);
        if (h != lname) continue;
        std::string v = line.substr(colon + 1);
        // Trim leading spaces and trailing CR/whitespace.
        size_t s = v.find_first_not_of(" \t");
        size_t e = v.find_last_not_of(" \t\r\n");
        if (s == std::string::npos) return "";
        return v.substr(s, e - s + 1);
    }
    return "";
}

// Read until "\r\n\r\n", which separates HTTP headers from body.
// Returns the full headers-and-line string, or empty on error.
bool readUntilHeadersEnd(int fd, std::string& out, size_t maxBytes = 16384) {
    char buf[1024];
    while (out.size() < maxBytes) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        out.append(buf, n);
        if (out.find("\r\n\r\n") != std::string::npos) return true;
    }
    return false;
}

bool readExact(int fd, void* dst, size_t n) {
    auto* p = static_cast<uint8_t*>(dst);
    while (n) {
        ssize_t r = ::recv(fd, p, n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

bool writeAll(int fd, const void* src, size_t n) {
    auto* p = static_cast<const uint8_t*>(src);
    while (n) {
        ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return false;
        p += w;
        n -= w;
    }
    return true;
}

std::string sha1Base64(const std::string& in) {
    unsigned char hash[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(in.data()), in.size(), hash);
    return base64Encode(hash, SHA_DIGEST_LENGTH);
}

// Readers for JSON that came off the network: a field of the wrong type is
// treated as absent rather than thrown on (jsoncpp's as*() throw, and an
// exception on a client thread terminates fppd).
int jsonInt(const Json::Value& v, int dflt) {
    if (v.isNumeric() && v.isConvertibleTo(Json::intValue)) {
        return v.asInt();
    }
    return dflt;
}

bool jsonBool(const Json::Value& v, bool dflt) {
    if (v.isBool()) {
        return v.asBool();
    }
    if (v.isNumeric()) {
        return v.asDouble() != 0;
    }
    return dflt;
}

// The status line's reason phrase: every response used to say "OK", even
// a 404.
const char* reasonPhrase(int code) {
    switch (code) {
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 413:
        return "Payload Too Large";
    default:
        return code < 400 ? "OK" : "Error";
    }
}

void closeFd(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

// Pick the first non-loopback interface and return its MAC (lowercase
// hex, no colons — the form WLED uses) along with its primary IPv4.
void primaryNetIdentity(std::string& macFlat, std::string& ipv4) {
    macFlat.clear();
    ipv4.clear();
    std::string ifname;

    if (DIR* d = opendir("/sys/class/net")) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_name[0] == '.' || std::string(e->d_name) == "lo") continue;
            char path[256];
            snprintf(path, sizeof(path), "/sys/class/net/%s/address", e->d_name);
            FILE* f = fopen(path, "r");
            if (!f) continue;
            char buf[32] = {};
            if (fgets(buf, sizeof(buf), f)) {
                std::string s(buf);
                s.erase(s.find_last_not_of(" \t\r\n") + 1);
                if (!s.empty() && s != "00:00:00:00:00:00") {
                    for (char c : s) if (c != ':') macFlat.push_back(std::tolower(c));
                    ifname = e->d_name;
                    fclose(f);
                    break;
                }
            }
            fclose(f);
        }
        closedir(d);
    }

    if (!ifname.empty()) {
        ifaddrs* ifa = nullptr;
        if (getifaddrs(&ifa) == 0) {
            for (auto* p = ifa; p; p = p->ifa_next) {
                if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
                if (ifname != p->ifa_name) continue;
                char buf[INET_ADDRSTRLEN];
                auto* in = reinterpret_cast<sockaddr_in*>(p->ifa_addr);
                if (inet_ntop(AF_INET, &in->sin_addr, buf, sizeof(buf))) {
                    ipv4 = buf;
                    break;
                }
            }
            freeifaddrs(ifa);
        }
    }
}

} // namespace

WLEDAPIResponder::WLEDAPIResponder() = default;

WLEDAPIResponder::~WLEDAPIResponder() {
    Cleanup();
}

void WLEDAPIResponder::Initialize() {
    if (m_running) return;

    // Allow disabling via /media/settings.
    std::string en = getSetting("WLEDAPIResponder");
    if (en == "0" || en == "false" || en == "off") {
        LogInfo(VB_GENERAL, "WLEDAPIResponder disabled by setting\n");
        return;
    }

    int p = getSettingInt("WLEDAPIPort", 0);
    if (p > 0 && p < 65536) m_port = p;

    m_socket = OpenSocket(AF_INET, SOCK_STREAM, 0);
    if (m_socket < 0) {
        LogErr(VB_GENERAL, "WLEDAPIResponder: socket() failed: %s\n", FPPstrerror(errno));
        return;
    }

    int opt = 1;
    ::setsockopt(m_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    ::setsockopt(m_socket, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // proxied through Apache
    addr.sin_port = htons(m_port);

    if (::bind(m_socket, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        LogErr(VB_GENERAL, "WLEDAPIResponder: bind(%d) failed: %s\n", m_port, FPPstrerror(errno));
        closeFd(m_socket);
        return;
    }
    if (::listen(m_socket, 8) < 0) {
        LogErr(VB_GENERAL, "WLEDAPIResponder: listen() failed: %s\n", FPPstrerror(errno));
        closeFd(m_socket);
        return;
    }
    // The accept thread waits in poll() on the socket and this pipe, and
    // Cleanup() wakes it through the pipe. It used to wait in accept() and be
    // woken by shutdown() on the listening socket, which only Linux honours:
    // on macOS accept() went on waiting and fppd hung on every stop. The
    // socket is non-blocking so a connection that goes away between poll()
    // and accept() can't leave the thread in accept() either.
    if (::pipe(m_wakePipe) < 0) {
        LogErr(VB_GENERAL, "WLEDAPIResponder: pipe() failed: %s\n", FPPstrerror(errno));
        closeFd(m_socket);
        return;
    }
    for (int fd : m_wakePipe) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    fcntl(m_wakePipe[1], F_SETFL, fcntl(m_wakePipe[1], F_GETFL) | O_NONBLOCK);
    fcntl(m_socket, F_SETFL, fcntl(m_socket, F_GETFL) | O_NONBLOCK);

    m_running = true;
    m_acceptThread = new std::thread([this]() {
        SetThreadName("FPP-WLEDAPI");
        AcceptLoop();
    });

    LogInfo(VB_GENERAL, "WLEDAPIResponder: listening on 127.0.0.1:%d\n", m_port);
}

void WLEDAPIResponder::Cleanup() {
    if (!m_running && m_socket < 0) return;
    m_running = false;

    // Wake the accept thread out of its poll(). The descriptors are closed
    // only after it has been joined below: closed while that thread could
    // still loop back into poll() and accept(), they raced it, and accept()
    // could land on a closed descriptor or one already reused elsewhere.
    if (m_wakePipe[1] >= 0) {
        char c = 0;
        if (::write(m_wakePipe[1], &c, 1) < 0) {
            LogWarn(VB_GENERAL, "WLEDAPIResponder: could not wake the accept thread: %s\n", FPPstrerror(errno));
        }
    }

    // Shut down every per-connection socket too — accept-thread might
    // have handed off a connection that's now blocked in recv().
    {
        std::unique_lock<std::mutex> lock(m_clientsLock);
        for (int fd : m_clientFds) ::shutdown(fd, SHUT_RDWR);
        m_wsClients.clear();
    }

    if (m_acceptThread) {
        m_acceptThread->join();
        delete m_acceptThread;
        m_acceptThread = nullptr;
    }
    closeFd(m_socket);
    closeFd(m_wakePipe[0]);
    closeFd(m_wakePipe[1]);
    for (auto& t : m_clientThreads) {
        if (t->thread.joinable()) t->thread.join();
    }
    m_clientThreads.clear();
    {
        std::unique_lock<std::mutex> lock(m_clientsLock);
        m_clientFds.clear();
    }
}

void WLEDAPIResponder::AcceptLoop() {
    std::chrono::steady_clock::time_point lastAcceptWarn{};
    int acceptFailures = 0;
    while (m_running) {
        struct pollfd fds[2] = { { m_socket, POLLIN, 0 }, { m_wakePipe[0], POLLIN, 0 } };
        if (::poll(fds, 2, -1) < 0 && errno != EINTR) {
            LogErr(VB_GENERAL, "WLEDAPIResponder: poll() failed: %s\n", FPPstrerror(errno));
            break;
        }
        if (!m_running || fds[1].revents) {
            break;
        }
        if (!fds[0].revents) {
            continue;
        }
        int client = AcceptSocket(m_socket, nullptr, nullptr);
        if (client < 0) {
            int err = errno;
            if (!m_running) {
                break;
            }
            if (err == EINTR || err == ECONNABORTED || err == EAGAIN || err == EWOULDBLOCK) {
                continue;
            }
            // Out of descriptors (EMFILE/ENFILE) or memory, the pending
            // connection stays queued and accept() fails again at once: this
            // loop spun a core and wrote a log line per spin. Back off, and
            // log once per interval with a count.
            ++acceptFailures;
            auto now = std::chrono::steady_clock::now();
            if (now - lastAcceptWarn >= std::chrono::seconds(10)) {
                LogWarn(VB_GENERAL, "WLEDAPIResponder: accept failed: %s (%d failures)\n", FPPstrerror(err), acceptFailures);
                lastAcceptWarn = now;
                acceptFailures = 0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        // The client thread reads with blocking calls; on macOS an accepted
        // socket inherits the listening socket's O_NONBLOCK.
        fcntl(client, F_SETFL, fcntl(client, F_GETFL) & ~O_NONBLOCK);
        // Writes to a client happen under m_clientsLock (the state
        // broadcast), so one that stops reading must not block them for
        // good: give up on it after a couple of seconds.
        struct timeval tv = { 2, 0 };
        ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        // Hand off to a per-connection thread. WebSocket streams are
        // long-lived, but there will only ever be a handful of clients
        // (one mobile app at a time, maybe a couple), so a dedicated
        // thread per connection is simpler than juggling select/epoll.
        std::vector<std::unique_ptr<ClientThread>> finished;
        {
            // Track every connection fd so Cleanup() can shutdown
            // them all. The client thread removes its fd, and then
            // closes it, when the connection ends.
            std::unique_lock<std::mutex> lock(m_clientsLock);
            m_clientFds.push_back(client);
            for (auto it = m_clientThreads.begin(); it != m_clientThreads.end();) {
                if ((*it)->done) {
                    finished.push_back(std::move(*it));
                    it = m_clientThreads.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& f : finished) {
            f->thread.join(); // done is its last act, so this is immediate
        }
        auto ct = std::make_unique<ClientThread>();
        ClientThread* self = ct.get();
        ct->thread = std::thread([this, client, self]() {
            SetThreadName("FPP-WLEDAPI-cli");
            try {
                ClientLoop(client);
            } catch (const std::exception& ex) {
                // A request is never worth the daemon; ClientLoop's own
                // checks should keep anything from getting here.
                LogWarn(VB_GENERAL, "WLEDAPIResponder: dropped a request: %s\n", ex.what());
            }
            {
                std::unique_lock<std::mutex> lock(m_clientsLock);
                m_clientFds.erase(
                    std::remove(m_clientFds.begin(), m_clientFds.end(), client),
                    m_clientFds.end());
                m_wsClients.erase(
                    std::remove(m_wsClients.begin(), m_wsClients.end(), client),
                    m_wsClients.end());
            }
            // Closed only here, after it has left both lists. ClientLoop
            // used to close it itself: accept() could then hand the same
            // number to a new connection, which the erase above removed
            // along with this one, so Cleanup() never woke it.
            int fd = client;
            closeFd(fd);
            self->done = true;
        });
        std::unique_lock<std::mutex> lock(m_clientsLock);
        m_clientThreads.push_back(std::move(ct));
    }
}

// Never closes fd: the thread that runs it closes it once it is untracked.
void WLEDAPIResponder::ClientLoop(int fd) {
    std::string headerBlock;
    if (!readUntilHeadersEnd(fd, headerBlock)) {
        return;
    }

    auto headerEnd = headerBlock.find("\r\n\r\n");
    std::string requestLine;
    std::string headers;
    std::string body = headerBlock.substr(headerEnd + 4);

    auto firstLineEnd = headerBlock.find("\r\n");
    if (firstLineEnd != std::string::npos) {
        requestLine = headerBlock.substr(0, firstLineEnd);
        headers = headerBlock.substr(firstLineEnd + 2, headerEnd - firstLineEnd - 2);
    }

    // If the request is a WebSocket upgrade, do the handshake and then
    // keep the connection open in WS mode.
    std::string upgrade = headerValue(headers, "Upgrade");
    std::transform(upgrade.begin(), upgrade.end(), upgrade.begin(), ::tolower);
    std::string wsKey = headerValue(headers, "Sec-WebSocket-Key");

    if (upgrade == "websocket" && !wsKey.empty()) {
        if (!DoWebSocketHandshake(fd, wsKey)) {
            return;
        }
        // Send initial state snapshot.
        SendTextFrame(fd, BuildCombinedJson());
        {
            std::unique_lock<std::mutex> lock(m_clientsLock);
            m_wsClients.push_back(fd);
        }
        RunWebSocket(fd);
        {
            std::unique_lock<std::mutex> lock(m_clientsLock);
            m_wsClients.erase(std::remove(m_wsClients.begin(), m_wsClients.end(), fd),
                              m_wsClients.end());
        }
        return;
    }

    // Otherwise treat as plain HTTP. We need the body if Content-Length
    // says so; recv any remainder.  Apache proxies /ws here without the UI
    // password, so the length is a stranger's claim: cap it (a WLED state
    // post is a few hundred bytes; frames are capped the same in ReadFrame)
    // and don't let a stalled sender hold this thread forever.
    static constexpr long MAX_HTTP_BODY = 64 * 1024;
    long contentLen = std::strtol(headerValue(headers, "Content-Length").c_str(), nullptr, 10);
    if (contentLen < 0 || contentLen > MAX_HTTP_BODY) {
        static const char tooLarge[] = "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        writeAll(fd, tooLarge, sizeof(tooLarge) - 1);
        return;
    }
    if (static_cast<long>(body.size()) < contentLen) {
        // curl and others wait for this before sending the body; without it
        // Apache and this thread wait on each other until the proxy timeout.
        std::string expect = headerValue(headers, "Expect");
        if (strcasecmp(expect.c_str(), "100-continue") == 0) {
            static const char cont[] = "HTTP/1.1 100 Continue\r\n\r\n";
            writeAll(fd, cont, sizeof(cont) - 1);
        }
        struct timeval tv = { 5, 0 };
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    while (static_cast<long>(body.size()) < contentLen) {
        char buf[1024];
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        body.append(buf, n);
    }

    HandleHTTPRequest(fd, requestLine, headers, body);
}

bool WLEDAPIResponder::DoWebSocketHandshake(int fd, const std::string& key) {
    std::string accept = sha1Base64(key + WS_MAGIC);
    std::ostringstream resp;
    resp << "HTTP/1.1 101 Switching Protocols\r\n"
         << "Upgrade: websocket\r\n"
         << "Connection: Upgrade\r\n"
         << "Sec-WebSocket-Accept: " << accept << "\r\n"
         << "Server: fppd/" << getFPPVersion() << "\r\n"
         << "\r\n";
    std::string s = resp.str();
    return writeAll(fd, s.data(), s.size());
}

bool WLEDAPIResponder::SendTextFrame(int fd, const std::string& payload) {
    size_t len = payload.size();
    uint8_t header[10];
    size_t headerLen = 0;
    header[headerLen++] = 0x81; // FIN + text opcode
    if (len < 126) {
        header[headerLen++] = static_cast<uint8_t>(len);
    } else if (len <= 0xffff) {
        header[headerLen++] = 126;
        header[headerLen++] = (len >> 8) & 0xff;
        header[headerLen++] = len & 0xff;
    } else {
        header[headerLen++] = 127;
        for (int i = 7; i >= 0; --i) header[headerLen++] = (len >> (i * 8)) & 0xff;
    }
    std::vector<uint8_t> frame;
    frame.reserve(headerLen + len);
    frame.insert(frame.end(), header, header + headerLen);
    frame.insert(frame.end(), payload.begin(), payload.end());
    return writeAll(fd, frame.data(), frame.size());
}

bool WLEDAPIResponder::SendCloseFrame(int fd) {
    uint8_t close[2] = { 0x88, 0x00 };
    return writeAll(fd, close, sizeof(close));
}

int WLEDAPIResponder::ReadFrame(int fd, std::string& out) {
    uint8_t hdr[2];
    if (!readExact(fd, hdr, 2)) return -1;

    uint8_t opcode = hdr[0] & 0x0f;
    bool masked   = (hdr[1] & 0x80) != 0;
    uint64_t len  = hdr[1] & 0x7f;

    if (len == 126) {
        uint8_t e[2];
        if (!readExact(fd, e, 2)) return -1;
        len = (uint64_t(e[0]) << 8) | e[1];
    } else if (len == 127) {
        uint8_t e[8];
        if (!readExact(fd, e, 8)) return -1;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | e[i];
    }

    uint8_t mask[4] = {};
    if (masked && !readExact(fd, mask, 4)) return -1;

    // Sanity cap — the WLED iOS app sends very small messages.
    if (len > 65536) return -1;
    // RFC 6455 5.5: a control frame (close, ping, pong) carries at most 125
    // bytes. A longer ping was echoed with its length in a single byte,
    // whose top bit is the MASK flag, so the pong was unparseable.
    if ((opcode & 0x8) && len > 125) return -1;

    std::string payload;
    payload.resize(len);
    if (len && !readExact(fd, payload.data(), len)) return -1;
    if (masked) {
        for (uint64_t i = 0; i < len; ++i) payload[i] ^= mask[i & 3];
    }

    switch (opcode) {
    case 0x1: // text
        out = std::move(payload);
        return 1;
    case 0x8: { // close
        // Under m_clientsLock, as every other write to a WebSocket is: a
        // frame written alongside a broadcast would interleave with it.
        std::unique_lock<std::mutex> lock(m_clientsLock);
        SendCloseFrame(fd);
        return -1;
    }
    case 0x9: { // ping → pong with same payload (at most 125 bytes, above)
        std::vector<uint8_t> pong;
        pong.push_back(0x8a);
        pong.push_back(static_cast<uint8_t>(payload.size()));
        pong.insert(pong.end(), payload.begin(), payload.end());
        std::unique_lock<std::mutex> lock(m_clientsLock);
        // A pong only partly written leaves the stream mid-frame.
        return writeAll(fd, pong.data(), pong.size()) ? 0 : -1;
    }
    case 0xa: // pong
        return 0;
    default:
        // Binary, continuation, or anything else — ignore for now.
        return 0;
    }
}

void WLEDAPIResponder::RunWebSocket(int fd) {
    std::string msg;
    while (m_running) {
        int r = ReadFrame(fd, msg);
        if (r < 0) break;
        if (r == 0) continue;

        // Apply incoming WledState JSON, then echo back the new combined
        // {state, info} just like the real WLED node does.
        ApplyStatePost(msg);
        // Under m_clientsLock, as NotifyStateChanged() writes: two writers on
        // one socket would interleave their frames.
        std::string reply = BuildCombinedJson();
        std::unique_lock<std::mutex> lock(m_clientsLock);
        if (!SendTextFrame(fd, reply)) break;
    }
}

void WLEDAPIResponder::NotifyStateChanged() {
    std::string snapshot = BuildCombinedJson();
    std::unique_lock<std::mutex> lock(m_clientsLock);
    for (auto it = m_wsClients.begin(); it != m_wsClients.end();) {
        if (SendTextFrame(*it, snapshot)) {
            ++it;
            continue;
        }
        // A send that failed or timed out (SO_SNDTIMEO) may have written
        // part of the frame, so whatever followed on this connection would
        // be read from the middle of it; and a client that stopped reading
        // would cost every later broadcast the full timeout again, all of
        // it under this lock. Drop it: shutdown() ends its ClientLoop's
        // read, and that thread untracks and closes the fd.
        ::shutdown(*it, SHUT_RDWR);
        it = m_wsClients.erase(it);
    }
}

bool WLEDAPIResponder::HandleHTTPRequest(int fd, const std::string& reqLine,
                                         const std::string& /*headers*/,
                                         const std::string& body) {
    std::string method, path;
    {
        std::istringstream is(reqLine);
        is >> method >> path;
    }

    auto respond = [&](int code, const std::string& ctype, const std::string& payload) {
        std::ostringstream r;
        r << "HTTP/1.1 " << code << " " << reasonPhrase(code) << "\r\n"
          << "Content-Type: " << ctype << "\r\n"
          << "Access-Control-Allow-Origin: *\r\n"
          << "Cache-Control: no-store\r\n"
          << "Content-Length: " << payload.size() << "\r\n"
          << "Connection: close\r\n\r\n"
          << payload;
        std::string s = r.str();
        writeAll(fd, s.data(), s.size());
    };

    if (path == "/json/info" || path == "/json/info/") {
        respond(200, "application/json", BuildInfoJson());
    } else if (path == "/json/state" || path == "/json/state/") {
        if (method == "POST" || method == "PUT") ApplyStatePost(body);
        respond(200, "application/json", BuildStateJson());
    } else if (path == "/json/eff" || path == "/json/eff/") {
        respond(200, "application/json", BuildEffectsJson());
    } else if (path == "/json" || path == "/json/") {
        respond(200, "application/json", BuildCombinedJson());
    } else {
        respond(404, "text/plain", "not found\n");
    }
    return true;
}

// ----- JSON builders ------------------------------------------------------

// The WLED version this API behaves like, the same as WLED_COMPAT_VERSION in
// www/json/wled_common.inc.php.  Clients decide by "ver" whether they support
// the node and which layout it sends; FPP's own version is in "release".
static constexpr const char* WLED_COMPAT_VERSION = "0.15.4";

std::string WLEDAPIResponder::BuildInfoJson() {
    Json::Value info;
    info["ver"] = WLED_COMPAT_VERSION;
    info["vid"] = 0;
    info["cn"] = "FPP";
    info["release"] = getFPPVersion();
    // Prefer the actual hostname for the display name. HostDescription
    // is an optional free-text label; if it's empty or still set to the
    // default placeholder "FPP", fall back to HostName so the WLED
    // client shows the same identifier the user sees on the FPP UI and
    // on the network (matching the mDNS service name).
    std::string hn = getSetting("HostName");
    std::string hd = getSetting("HostDescription");
    std::string nm;
    if (!hd.empty() && hd != "FPP") {
        nm = hd;
    } else if (!hn.empty()) {
        nm = hn;
    } else {
        nm = "FPP";
    }
    info["name"] = nm;
    info["brand"] = "FPP";
    info["product"] = "FalconPlayer";
    info["arch"] = getSetting("Platform");

    Json::Value leds(Json::objectValue);
    int totalPixels = 0;
    int segCount = 0;
    for (const auto& name : PixelOverlayManager::INSTANCE.getModelNamesSnapshot()) {
        auto m = PixelOverlayManager::INSTANCE.getModelShared(name);
        if (!m) continue;
        int w = m->getWidth();
        int h = m->getHeight();
        totalPixels += std::max(1, w) * std::max(1, h);
        ++segCount;
    }
    leds["count"]  = totalPixels ? totalPixels : 1;
    leds["pwr"]    = 0;
    leds["fps"]    = 40;
    leds["maxpwr"] = 0;
    leds["maxseg"] = segCount ? segCount : 1;
    leds["bootps"] = 0;
    leds["rgbw"]   = false;
    leds["wv"]     = 0;
    leds["cct"]    = false;
    leds["lc"]     = 1;
    info["leds"] = leds;

    info["fxcount"]  = static_cast<int>(WLEDEffect::getWLEDAPIEffectNames().size());
    info["palcount"] = 1;
    {
        std::string mac, ip;
        primaryNetIdentity(mac, ip);
        info["mac"] = mac;
        info["ip"]  = ip;
    }
    info["udpport"]  = 21324;
    info["live"]     = false;
    {
        // Client threads add and remove themselves while others build this;
        // every caller builds it before taking m_clientsLock.
        std::unique_lock<std::mutex> lock(m_clientsLock);
        info["ws"] = static_cast<int>(m_wsClients.size());
    }
    info["str"]      = false;

    // The WLED Codable expects a `wifi` object even on wired devices.
    // Reporting a fake-good signal keeps clients from rendering us as
    // a degraded node; for an Ethernet-only FPP this is conventional.
    Json::Value wifi(Json::objectValue);
    wifi["bssid"]   = "00:00:00:00:00:00";
    wifi["rssi"]    = -50;
    wifi["signal"]  = 100;
    wifi["channel"] = 0;
    info["wifi"] = wifi;

    return SaveJsonToString(info, "");
}

std::string WLEDAPIResponder::BuildStateJson() {
    Json::Value state;
    Json::Value segs(Json::arrayValue);

    bool anyOn = false;
    int idx = 0;
    const auto& effects = WLEDEffect::getWLEDAPIEffectNames();
    for (const auto& name : PixelOverlayManager::INSTANCE.getModelNamesSnapshot()) {
        auto m = PixelOverlayManager::INSTANCE.getModelShared(name);
        if (!m) continue;

        int w = m->getWidth();
        int h = m->getHeight();
        int len = std::max(1, w) * std::max(1, h);

        // By its state alone: turned off, a model keeps its effect.
        bool on = (int)m->getState().getState() > 0;
        std::string fxName;
        {
            std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
            if (m->getRunningEffect()) {
                fxName = m->getRunningEffect()->name();
            }
        }
        if (on) anyOn = true;

        int fxIdx = 0;
        if (!fxName.empty()) {
            int i = 0;
            for (const auto& en : effects) {
                if (en == fxName) { fxIdx = i; break; }
                ++i;
            }
        }

        Json::Value s;
        s["id"] = idx;
        s["start"] = 0;
        s["stop"] = len;
        s["len"] = len;
        s["grp"] = 1;
        s["spc"] = 0;
        s["of"] = 0;
        s["on"] = on;
        s["frz"] = false;
        s["bri"] = 255;
        s["cct"] = 127;
        s["set"] = 0;
        s["n"] = name;
        Json::Value cols(Json::arrayValue);
        for (int c = 0; c < 3; ++c) {
            Json::Value rgbw(Json::arrayValue);
            for (int b = 0; b < 4; ++b) rgbw.append(c == 0 && b < 3 ? 255 : 0);
            cols.append(rgbw);
        }
        s["col"] = cols;
        s["fx"] = fxIdx;
        s["sx"] = 128;
        s["ix"] = 128;
        s["pal"] = 0;
        s["sel"] = idx == 0;
        s["rev"] = false;
        s["mi"] = false;
        segs.append(s);
        ++idx;
    }
    if (segs.empty()) {
        Json::Value s;
        s["id"] = 0; s["start"] = 0; s["stop"] = 1; s["len"] = 1;
        s["on"] = false; s["bri"] = 255; s["fx"] = 0; s["sx"] = 128;
        s["ix"] = 128; s["pal"] = 0; s["sel"] = true;
        s["n"] = "Placeholder";
        segs.append(s);
    }

    state["on"] = anyOn;
    state["bri"] = 255;
    state["transition"] = 7;
    state["ps"] = -1;
    state["pl"] = -1;
    state["mainseg"] = 0;
    state["seg"] = segs;
    return SaveJsonToString(state, "");
}

std::string WLEDAPIResponder::BuildCombinedJson() {
    Json::Value root;
    Json::Reader r;
    Json::Value s, i;
    r.parse(BuildStateJson(), s);
    r.parse(BuildInfoJson(),  i);
    root["state"] = s;
    root["info"]  = i;
    return SaveJsonToString(root, "");
}

std::string WLEDAPIResponder::BuildEffectsJson() {
    Json::Value arr(Json::arrayValue);
    for (auto& n : WLEDEffect::getWLEDAPIEffectNames()) arr.append(n);
    return SaveJsonToString(arr, "");
}

void WLEDAPIResponder::ApplyStatePost(const std::string& jsonBody) {
    if (jsonBody.empty()) return;
    Json::Value root;
    Json::Reader rdr;
    if (!rdr.parse(jsonBody, root)) {
        LogDebug(VB_GENERAL, "WLEDAPIResponder: ignoring malformed JSON body\n");
        return;
    }

    // Snapshot the current model name list as a vector so we can index it.
    std::vector<std::string> modelNames = PixelOverlayManager::INSTANCE.getModelNamesSnapshot();

    if (!root.isObject()) {
        return;
    }

    auto applyOnOff = [&](const std::string& modelName, bool on) {
        auto m = PixelOverlayManager::INSTANCE.getModelShared(modelName);
        if (!m) return;
        m->setState(PixelOverlayState(on ? PixelOverlayState::Enabled
                                          : PixelOverlayState::Disabled));
    };
    // By its state alone: turned off, a model keeps its effect.
    auto isOn = [&](const std::string& modelName) {
        auto m = PixelOverlayManager::INSTANCE.getModelShared(modelName);
        return m && (int)m->getState().getState() > 0;
    };
    // "on" is true, false or "t", the other way from now.
    auto isOnValue = [](const Json::Value& v) {
        return v.isBool() || v.isNumeric() || (v.isString() && v.asString() == "t");
    };

    // Read only through a const reference: a non-const operator[] inserts a
    // null member, and in jsonInt(seg["fx"], seg.isMember("fx") ? ...)
    // whether that happened before the isMember() test depended on the
    // compiler's argument evaluation order.
    const Json::Value& req = root;

    if (req.isMember("on") && !req.isMember("seg") && isOnValue(req["on"])) {
        bool on = req["on"].isString() ? std::none_of(modelNames.begin(), modelNames.end(), isOn)
                                       : jsonBool(req["on"], false);
        for (auto& n : modelNames) applyOnOff(n, on);
    }

    // WLED takes "seg" as one segment object as well as an array of them.
    Json::Value segList(Json::arrayValue);
    if (req["seg"].isArray()) {
        segList = req["seg"];
    } else if (req["seg"].isObject()) {
        segList.append(req["seg"]);
    }

    if (!segList.empty()) {
        const auto& effList = WLEDEffect::getWLEDAPIEffectNames();
        std::vector<std::string> effects(effList.begin(), effList.end());

        for (const auto& seg : segList) {
            if (!seg.isObject()) continue;
            // No id means the main segment (0); one that isn't a valid
            // index means none.
            int id = seg.isMember("id") ? jsonInt(seg["id"], -1) : 0;
            if (id < 0 || id >= (int)modelNames.size()) continue;
            const std::string& modelName = modelNames[id];

            if (isOnValue(seg["on"])) {
                applyOnOff(modelName, seg["on"].isString() ? !isOn(modelName) : jsonBool(seg["on"], false));
            }

            // Effect change via WLED `fx` index → look up name. We also
            // rebuild the args from the rest of the segment fields any
            // time a fx index, sx/ix/bri, or col[] is provided so live
            // slider drags update the running effect.
            bool hasParamUpdate = seg.isMember("fx") || seg.isMember("sx") ||
                                  seg.isMember("ix") || seg.isMember("bri") ||
                                  seg.isMember("col") || seg.isMember("pal");
            if (hasParamUpdate) {
                auto m = PixelOverlayManager::INSTANCE.getModelShared(modelName);
                if (!m) continue;
                std::string fxName;
                if (seg.isMember("fx")) {
                    int fxIdx = jsonInt(seg["fx"], -1);
                    if (fxIdx < 0 || fxIdx >= (int)effects.size()) continue;
                    fxName = effects[fxIdx];
                    if (fxName == "RSVD") {
                        // A retired effect's number, kept so the ones after
                        // it don't move.
                        LogWarn(VB_GENERAL, "WLEDAPIResponder: effect %d is no longer offered -- ignoring\n", fxIdx);
                        continue;
                    }
                    if (fxName == "Stop Effects" && jsonBool(seg["on"], false)) {
                        // Also what the state gives for a model that is on
                        // with no effect. A client restoring that sends it
                        // with "on": stopping would turn the model off.
                        std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
                        if (!m->getRunningEffect()) continue;
                    }
                } else {
                    // A slider drag or colour pick without "fx" adjusts the
                    // effect that is running. It used to fall back to index
                    // 0, which is "Stop Effects".
                    std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
                    if (m->getRunningEffect()) {
                        fxName = m->getRunningEffect()->name();
                    }
                }
                if (fxName.empty()) continue;
                auto* eff = PixelOverlayEffect::GetPixelOverlayEffect(fxName);
                if (!eff) continue;
                // FPP's own effects aren't adjusted this way: Color Fade would
                // start again in red and then turn the model off.
                if (!seg.isMember("fx") && !dynamic_cast<WLEDEffect*>(eff)) continue;

                std::vector<std::string> args = BuildEffectArgs(eff, seg);
                // Through applyEffect(), not eff->apply(): it checks the
                // argument count every effect relies on.
                m->applyEffect("Enabled", fxName, args);
            }
        }
    }

    NotifyStateChanged();
}

// Translate a WLED segment object into the std::vector<std::string>
// argument list that PixelOverlayEffect::apply() takes. We walk the
// effect's declared CommandArg list and fill each slot by matching the
// arg's name to the relevant WLED segment field. Unrecognized args fall
// back to the CommandArg's default value, which keeps WLED-ported and
// FPP-native effects equally happy.
std::vector<std::string> WLEDAPIResponder::BuildEffectArgs(PixelOverlayEffect* eff,
                                                            const Json::Value& seg) {
    std::vector<std::string> out;
    auto colHex = [&](int idx) -> std::string {
        if (!seg.isMember("col") || !seg["col"].isArray() || (int)seg["col"].size() <= idx) {
            return "";
        }
        const auto& c = seg["col"][idx];
        if (!c.isArray() || c.size() < 3) return "";
        char buf[16];
        snprintf(buf, sizeof(buf), "#%02X%02X%02X",
                 jsonInt(c[0], 0) & 0xFF, jsonInt(c[1], 0) & 0xFF, jsonInt(c[2], 0) & 0xFF);
        return buf;
    };

    auto rangeScaled = [&](int wledVal, int min, int max, int wledMax = 255) -> std::string {
        // WLED slider values are 0-255 (or 0-31 for c3). FPP effect args
        // declare their own min/max; if the FPP arg has the same range we
        // pass through, otherwise we linearly rescale. The value is a
        // network peer's: clamp it to the slider's range first, as an
        // out-of-range one overflowed the int conversion below.
        wledVal = std::clamp(wledVal, 0, wledMax);
        if (max <= 0) return std::to_string(wledVal);
        int v = wledVal;
        if (max != wledMax) {
            // e.g. Blink declares Speed range 1-5000.
            double f = (double)wledVal / wledMax;
            v = min + (int)(f * ((double)max - min));
        }
        if (min <= max) v = std::clamp(v, min, max);
        return std::to_string(v);
    };

    // RawWLEDEffect (every WLED-ported FX) declares an explicit role
    // per arg via getArgRoles(). Use that when available; fall back to
    // matching by arg name for the hand-written effects (Blink, Bars,
    // ColorFade, Text, and the FPP-native ones) whose arg names match
    // the WLED slider naming convention.
    // Only the WLED effects are WLEDEffects: the FPP-native ones (Bars,
    // Text, Color Fade, Image, Stop Effects) are not, and calling
    // getArgRoles() through a static_cast on one of those jumped through a
    // vtable slot it doesn't have.
    std::vector<WLEDArgRole> roles;
    if (auto* we = dynamic_cast<WLEDEffect*>(eff)) {
        roles = we->getArgRoles();
    }

    int idx = 0;
    for (const auto& a : eff->args) {
        WLEDArgRole role = WLEDArgRole::Unknown;
        if (idx < (int)roles.size()) role = roles[idx];

        if (role == WLEDArgRole::Unknown) {
            std::string lname = a.name;
            std::transform(lname.begin(), lname.end(), lname.begin(), ::tolower);
            if      (lname == "brightness")           role = WLEDArgRole::Brightness;
            else if (lname == "speed" || lname == "sx")     role = WLEDArgRole::Speed;
            else if (lname == "intensity" || lname == "ix") role = WLEDArgRole::Intensity;
            else if (lname == "color1")               role = WLEDArgRole::Color1;
            else if (lname == "color2")               role = WLEDArgRole::Color2;
            else if (lname == "color3")               role = WLEDArgRole::Color3;
            else if (lname == "palette")              role = WLEDArgRole::Palette;
        }

        std::string v = a.defaultValue;
        switch (role) {
        case WLEDArgRole::Brightness:
            v = rangeScaled(jsonInt(seg["bri"], 255), a.min, a.max);
            break;
        case WLEDArgRole::Speed:
            v = rangeScaled(jsonInt(seg["sx"], 128), a.min, a.max);
            break;
        case WLEDArgRole::Intensity:
            v = rangeScaled(jsonInt(seg["ix"], 128), a.min, a.max);
            break;
        case WLEDArgRole::Custom1:
            if (seg.isMember("c1")) v = rangeScaled(jsonInt(seg["c1"], 0), a.min, a.max);
            break;
        case WLEDArgRole::Custom2:
            if (seg.isMember("c2")) v = rangeScaled(jsonInt(seg["c2"], 0), a.min, a.max);
            break;
        case WLEDArgRole::Custom3:
            if (seg.isMember("c3")) v = rangeScaled(jsonInt(seg["c3"], 0), a.min, a.max, 31);
            break;
        case WLEDArgRole::Check1:
            if (seg.isMember("o1")) v = jsonBool(seg["o1"], false) ? "1" : "0";
            break;
        case WLEDArgRole::Check2:
            if (seg.isMember("o2")) v = jsonBool(seg["o2"], false) ? "1" : "0";
            break;
        case WLEDArgRole::Check3:
            if (seg.isMember("o3")) v = jsonBool(seg["o3"], false) ? "1" : "0";
            break;
        case WLEDArgRole::Color1: { auto c = colHex(0); if (!c.empty()) v = c; break; }
        case WLEDArgRole::Color2: { auto c = colHex(1); if (!c.empty()) v = c; break; }
        case WLEDArgRole::Color3: { auto c = colHex(2); if (!c.empty()) v = c; break; }
        case WLEDArgRole::Palette:
            // WLED sends a numeric palette index; the WLED-ported effects
            // here want the palette name. Without a full palette catalog
            // round-trip we leave the default in place.
            break;
        default:
            break;
        }
        out.push_back(v);
        ++idx;
    }
    return out;
}
