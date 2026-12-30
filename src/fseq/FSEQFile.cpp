// This #define must be before any #include's
#define _FILE_OFFSET_BITS 64
#define __STDC_FORMAT_MACROS

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <vector>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include <pthread.h>

#include <chrono>
using namespace std::literals;
using namespace std::chrono_literals;
using namespace std::literals::chrono_literals;

#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>

#ifdef _MSC_VER
#include <wx/wx.h>
int gettimeofday(struct timeval* tp, struct timezone* tzp) {
    // Note: some broken versions only have 8 trailing zero's, the correct epoch has 9 trailing zero's
    // This magic number is the number of 100 nanosecond intervals since January 1, 1601 (UTC)
    // until 00:00:00 January 1, 1970
    static const uint64_t EPOCH = ((uint64_t)116444736000000000ULL);

    SYSTEMTIME system_time;
    FILETIME file_time;
    uint64_t time;

    GetSystemTime(&system_time);
    SystemTimeToFileTime(&system_time, &file_time);
    time = ((uint64_t)file_time.dwLowDateTime);
    time += ((uint64_t)file_time.dwHighDateTime) << 32;

    tp->tv_sec = (long)((time - EPOCH) / 10000000L);
    tp->tv_usec = (long)(system_time.wMilliseconds * 1000);
    return 0;
}
#define ftello _ftelli64
#define fseeko _fseeki64

#else
#include <sys/time.h>
#include <unistd.h>
#endif

#include "FSEQFile.h"

static void SetThreadName(const std::string& name) {
#ifdef PLATFORM_OSX
    pthread_setname_np(name.c_str());
#else
    pthread_setname_np(pthread_self(), name.c_str());
#endif
}

#if defined(PLATFORM_OSX)
#define PLATFORM_UNKNOWN
#endif

#if defined(PLATFORM_PI) || defined(PLATFORM_BBB) || defined(PLATFORM_BB64) || defined(PLATFORM_UNKNOWN) || defined(PLATFORM_DEBIAN) || defined(PLATFORM_FEDORA) || defined(PLATFORM_UBUNTU) || defined(PLATFORM_MINT)
// for FPP, use FPP logging
#include "Warnings.h"
#include "log.h"
inline void AddSlowStorageWarning() {
    WarningHolder::AddWarningTimeout(90, 18, "FSEQ Data Block not available - Likely slow storage");
}
#else
// compiling within xLights, use log4cpp
#define PLATFORM_UNKNOWN
#include <log4cpp/Category.hh>
template<typename... Args>
static void LogErr(int i, const char* fmt, Args... args) {
    static log4cpp::Category& fseq_logger_base = log4cpp::Category::getInstance(std::string("log_base"));
    char buf[256];
    const char* nfmt = fmt;
    if (fmt[strlen(fmt) - 1] == '\n') {
        strcpy(buf, fmt);
        buf[strlen(fmt) - 1] = 0;
        nfmt = buf;
    }
    fseq_logger_base.error(nfmt, args...);
}
template<typename... Args>
static void LogInfo(int i, const char* fmt, Args... args) {
    static log4cpp::Category& fseq_logger_base = log4cpp::Category::getInstance(std::string("log_base"));
    char buf[256];
    const char* nfmt = fmt;
    if (fmt[strlen(fmt) - 1] == '\n') {
        strcpy(buf, fmt);
        buf[strlen(fmt) - 1] = 0;
        nfmt = buf;
    }
    fseq_logger_base.info(nfmt, args...);
}
template<typename... Args>
static void LogDebug(int i, const char* fmt, Args... args) {
    static log4cpp::Category& fseq_logger_base = log4cpp::Category::getInstance(std::string("log_base"));
    char buf[256];
    const char* nfmt = fmt;
    if (fmt[strlen(fmt) - 1] == '\n') {
        strcpy(buf, fmt);
        buf[strlen(fmt) - 1] = 0;
        nfmt = buf;
    }
    fseq_logger_base.debug(nfmt, args...);
}
inline void AddSlowStorageWarning() {
}

#define VB_SEQUENCE 1
#define VB_ALL 0
#endif

#ifndef NO_ZSTD
#include <zstd.h>
#endif
#ifndef NO_ZLIB
#include <zlib.h>
#endif

using FrameData = FSEQFile::FrameData;

inline void DumpHeader(const char* title, unsigned char data[], int len) {
    int x = 0;
    char tmpStr[128];

    snprintf(tmpStr, 128, "%s: (%d bytes)\n", title, len);
    LogInfo(VB_ALL, tmpStr);

    for (int y = 0; y < len; y++) {
        if (x == 0) {
            snprintf(tmpStr, 128, "%06x: ", y);
        }
        snprintf(tmpStr + strlen(tmpStr), 128 - strlen(tmpStr), "%02x ", (int)(data[y] & 0xFF));
        x++;
        if (x == 16) {
            x = 0;
            snprintf(tmpStr + strlen(tmpStr), 128 - strlen(tmpStr), "\n");
            LogInfo(VB_ALL, tmpStr);
        }
    }
    if (x != 0) {
        snprintf(tmpStr + strlen(tmpStr), 128 - strlen(tmpStr), "\n");
        LogInfo(VB_ALL, tmpStr);
    }
}

inline uint64_t GetTime(void) {
    struct timeval now_tv;
    gettimeofday(&now_tv, NULL);
    return now_tv.tv_sec * 1000000LL + now_tv.tv_usec;
}

inline long roundTo4Internal(long i) {
    long remainder = i % 4;
    if (remainder == 0) {
        return i;
    }
    return i + 4 - remainder;
}

inline uint32_t read4ByteUInt(const uint8_t* data) {
    uint32_t r = (data[0]) + (data[1] << 8) + (data[2] << 16) + (data[3] << 24);
    return r;
}
inline uint32_t read3ByteUInt(const uint8_t* data) {
    uint32_t r = (data[0]) + (data[1] << 8) + (data[2] << 16);
    return r;
}
inline uint32_t read2ByteUInt(const uint8_t* data) {
    uint32_t r = (data[0]) + (data[1] << 8);
    return r;
}
inline void write2ByteUInt(uint8_t* data, uint32_t v) {
    data[0] = (uint8_t)(v & 0xFF);
    data[1] = (uint8_t)((v >> 8) & 0xFF);
}
inline void write3ByteUInt(uint8_t* data, uint32_t v) {
    data[0] = (uint8_t)(v & 0xFF);
    data[1] = (uint8_t)((v >> 8) & 0xFF);
    data[2] = (uint8_t)((v >> 16) & 0xFF);
}
inline void write4ByteUInt(uint8_t* data, uint32_t v) {
    data[0] = (uint8_t)(v & 0xFF);
    data[1] = (uint8_t)((v >> 8) & 0xFF);
    data[2] = (uint8_t)((v >> 16) & 0xFF);
    data[3] = (uint8_t)((v >> 24) & 0xFF);
}

static const int V1FSEQ_MINOR_VERSION = 0;
static const int V1FSEQ_MAJOR_VERSION = 1;

static const int V2FSEQ_MINOR_VERSION = 0;
static const int V2FSEQ_MAJOR_VERSION = 2;

static const int V1ESEQ_MINOR_VERSION = 0;
static const int V1ESEQ_MAJOR_VERSION = 2;
static const int V1ESEQ_HEADER_IDENTIFIER = 'E';
static const int V1ESEQ_CHANNEL_DATA_OFFSET = 20;
static const int V1ESEQ_STEP_TIME = 50;

// Largest channel count any real writer input buffer can hold. Sequence
// m_seqData is FPPD_MAX_CHANNELS (8192*1024) and the fsequtils buffers are
// sized to match, so clamping file-fed counts/ranges here to the same ceiling
// keeps the write path inside every real caller buffer. Valid files sit far
// below it, so this is a no-op for them. Kept file-local to avoid a
// Sequence -> FSEQFile include inversion (cf. FPPD_MAX_CHANNELS in Sequence.h).
static constexpr uint64_t MAX_CHANNEL_SPACE = (uint64_t)8192 * 1024;

FSEQFile* FSEQFile::openFSEQFile(const std::string& fn) {
    FILE* seqFile = fopen((const char*)fn.c_str(), "rb");
    if (seqFile == NULL) {
        LogErr(VB_SEQUENCE, "Error pre-reading FSEQ file (%s), fopen returned NULL\n", fn.c_str());
        return nullptr;
    }
    flock(fileno(seqFile), LOCK_SH);
    fseeko(seqFile, 0L, SEEK_SET);

    // An initial read request of 8 bytes covers the file identifier, version fields and channel data offset
    // This is the minimum needed to validate the file and prepare the proper sized buffer for a larger read
    static const int initialReadLen = 8;

    unsigned char headerPeek[initialReadLen];
    int bytesRead = fread(headerPeek, 1, initialReadLen, seqFile);
#ifndef PLATFORM_UNKNOWN
    posix_fadvise(fileno(seqFile), 0, 0, POSIX_FADV_SEQUENTIAL);
    posix_fadvise(fileno(seqFile), 0, 1024 * 1024, POSIX_FADV_WILLNEED);
#endif

    // Validate bytesRead covers at least the initial read length
    if (bytesRead < initialReadLen) {
        LogErr(VB_SEQUENCE, "Error pre-reading FSEQ file (%s) header, required %d bytes but read %d\n", fn.c_str(), initialReadLen, bytesRead);
        DumpHeader("File hader peek:", headerPeek, bytesRead);
        flock(fileno(seqFile), LOCK_UN);
        fclose(seqFile);
        return nullptr;
    }

    // Validate the 4 byte file format identifier is supported
    if ((headerPeek[0] != 'P' && headerPeek[0] != 'F' && headerPeek[0] != V1ESEQ_HEADER_IDENTIFIER) || headerPeek[1] != 'S' || headerPeek[2] != 'E' || headerPeek[3] != 'Q') {
        LogErr(VB_SEQUENCE, "Error pre-reading FSEQ file (%s) header, invalid identifier\n", fn.c_str());
        DumpHeader("File header peek:", headerPeek, bytesRead);
        flock(fileno(seqFile), LOCK_UN);
        fclose(seqFile);
        return nullptr;
    }

    uint64_t seqChanDataOffset = read2ByteUInt(&headerPeek[4]);
    int seqVersionMinor = headerPeek[6];
    int seqVersionMajor = headerPeek[7];

    // Test for a ESEQ file (identifier[0] == 'E')
    // ESEQ files are uncompressed V2 FSEQ files with a custom header
    if (headerPeek[0] == V1ESEQ_HEADER_IDENTIFIER) {
        seqChanDataOffset = V1ESEQ_CHANNEL_DATA_OFFSET;
        seqVersionMajor = V1ESEQ_MAJOR_VERSION;
        seqVersionMinor = V1ESEQ_MINOR_VERSION;
    }

    // The ctors index fixed header fields directly, so require at least the
    // bytes they touch before building the header buffer. Anything shorter is
    // truncated/corrupt: base reads [18] (normal) or [8..11] (ESEQ), V2 reads
    // [20],[21],[22],[24..31], V2-ESEQ reads [12..19]. All callers already
    // handle a nullptr return, and valid files are far larger than these floors.
    size_t minHeaderSize = 19;
    if (headerPeek[0] == V1ESEQ_HEADER_IDENTIFIER) {
        minHeaderSize = 20;
    } else if (seqVersionMajor == V2FSEQ_MAJOR_VERSION) {
        minHeaderSize = 32;
    }
    if (seqChanDataOffset < minHeaderSize) {
        LogErr(VB_SEQUENCE, "Error reading FSEQ file (%s) header, channel data offset %" PRIu64 " is below minimum %d bytes, file is truncated\n",
               fn.c_str(), seqChanDataOffset, (int)minHeaderSize);
        DumpHeader("File header peek:", headerPeek, bytesRead);
        flock(fileno(seqFile), LOCK_UN);
        fclose(seqFile);
        return nullptr;
    }

    // Read the full header size (beginning at 0 and ending at seqChanDataOffset)
    std::vector<uint8_t> header(seqChanDataOffset);
    fseeko(seqFile, 0L, SEEK_SET);
    bytesRead = fread(&header[0], 1, seqChanDataOffset, seqFile);

    if (bytesRead != seqChanDataOffset) {
        LogErr(VB_SEQUENCE, "Error reading FSEQ file (%s) header, length is %d bytes but read %d\n", fn.c_str(), seqChanDataOffset, bytesRead);
        DumpHeader("File header:", &header[0], bytesRead);
        flock(fileno(seqFile), LOCK_UN);
        fclose(seqFile);
        return nullptr;
    }

    // The low 4 bits of byte 20 are the compression type.  Reading a type we
    // don't know as uncompressed would send its compressed bytes to the lights.
    if (seqVersionMajor == V2FSEQ_MAJOR_VERSION && headerPeek[0] != V1ESEQ_HEADER_IDENTIFIER && (header[20] & 0xF) > 2) {
        LogErr(VB_SEQUENCE, "Error opening FSEQ file (%s), unknown compression type: %d\n", fn.c_str(), (int)(header[20] & 0xF));
        flock(fileno(seqFile), LOCK_UN);
        fclose(seqFile);
        return nullptr;
    }

    // Validate the major version is supported
    // Return a file wrapper to handle version specific metadata
    FSEQFile* file = nullptr;
    if (seqVersionMajor == V1FSEQ_MAJOR_VERSION) {
        file = new V1FSEQFile(fn, seqFile, header);
    } else if (seqVersionMajor == V2FSEQ_MAJOR_VERSION) {
        file = new V2FSEQFile(fn, seqFile, header);
    } else {
        LogErr(VB_SEQUENCE, "Error opening FSEQ file (%s), unknown version %d.%d\n", fn.c_str(), seqVersionMajor, seqVersionMinor);
        DumpHeader("File header:", &header[0], bytesRead);
        flock(fileno(seqFile), LOCK_UN);
        fclose(seqFile);
        return nullptr;
    }

    file->dumpInfo();
    return file;
}
FSEQFile* FSEQFile::createFSEQFile(const std::string& fn,
                                   int version,
                                   CompressionType ct,
                                   int level) {
    if (version == V1FSEQ_MAJOR_VERSION) {
        V1FSEQFile* f = new V1FSEQFile(fn);
        if (!f->m_seqFile) {
            delete f;
            f = nullptr;
        }
        return f;
    } else if (version == V2FSEQ_MAJOR_VERSION) {
        V2FSEQFile* f = new V2FSEQFile(fn, ct, level);
        if (!f->m_seqFile) {
            delete f;
            f = nullptr;
        }
        return f;
    }
    LogErr(VB_SEQUENCE, "Error creating FSEQ file (%s), unknown version %d\n", fn.c_str(), version);
    return nullptr;
}
std::string FSEQFile::getMediaFilename(const std::string& fn) {
    std::unique_ptr<FSEQFile> file(FSEQFile::openFSEQFile(fn));
    if (file) {
        return file->getMediaFilename();
    }
    return "";
}
std::string FSEQFile::getMediaFilename() const {
    for (auto& a : m_variableHeaders) {
        if (a.code[0] == 'm' && a.code[1] == 'f') {
            const auto& data = a.getData();
            if (data.empty()) {
                continue;
            }
            const char* d = (const char*)data.data();
            size_t len = strnlen(d, data.size());
            if (len == 0) {
                continue;
            }
            return std::string(d, len);
        }
    }
    return "";
}

static const int FSEQ_DEFAULT_STEP_TIME = 50;
static const int FSEQ_VARIABLE_HEADER_SIZE = 4;

FSEQFile::FSEQFile(const std::string& fn) :
    m_filename(fn),
    m_seqNumFrames(0),
    m_seqChannelCount(0),
    m_seqStepTime(FSEQ_DEFAULT_STEP_TIME),
    m_variableHeaders(),
    m_uniqueId(0),
    m_seqFileSize(0),
    m_memoryBuffer(),
    m_seqChanDataOffset(0),
    m_memoryBufferPos(0) {
    if (fn == "-memory-") {
        m_seqFile = nullptr;
        m_memoryBuffer.reserve(1024 * 1024);
    } else {
        m_seqFile = fopen((const char*)fn.c_str(), "wb");
        if (m_seqFile) {
            flock(fileno(m_seqFile), LOCK_EX);
        } else {
            // createFSEQFile() checks m_seqFile and returns nullptr; the
            // caller is expected to handle that, so only log here.
            LogErr(VB_SEQUENCE, "Error creating FSEQ file (%s), fopen returned NULL: %s\n", fn.c_str(), strerror(errno));
        }
    }
}

void FSEQFile::dumpInfo(bool indent) {
    char ind[5] = "    ";
    if (!indent) {
        ind[0] = 0;
    }
    LogDebug(VB_SEQUENCE, "%sSequence File Information\n", ind);
    LogDebug(VB_SEQUENCE, "%sseqFilename           : %s\n", ind, m_filename.c_str());
    LogDebug(VB_SEQUENCE, "%sseqVersion            : %d.%d\n", ind, m_seqVersionMajor, m_seqVersionMinor);
    LogDebug(VB_SEQUENCE, "%sseqChanDataOffset     : %d\n", ind, m_seqChanDataOffset);
    LogDebug(VB_SEQUENCE, "%sseqChannelCount       : %d\n", ind, m_seqChannelCount);
    LogDebug(VB_SEQUENCE, "%sseqNumPeriods         : %d\n", ind, m_seqNumFrames);
    LogDebug(VB_SEQUENCE, "%sseqStepTime           : %dms\n", ind, m_seqStepTime);
}

void FSEQFile::initializeFromFSEQ(const FSEQFile& fseq) {
    m_seqNumFrames = fseq.m_seqNumFrames;
    m_seqChannelCount = fseq.m_seqChannelCount;
    m_seqStepTime = fseq.m_seqStepTime;
    m_variableHeaders = fseq.m_variableHeaders;
    m_uniqueId = fseq.m_uniqueId;

    if (fseq.getVersionMajor() >= 2) {
        const V2FSEQFile* v2 = dynamic_cast<const V2FSEQFile*>(&fseq);
        if (v2 && !v2->m_sparseRanges.empty()) {
            for (auto& a : v2->m_sparseRanges) {
                // File-fed: use 64-bit so a.first + a.second cannot wrap, and
                // cap the expansion at channel space. Without the cap a crafted
                // sparse end (3-byte fields allow ~33M) inflates m_seqChannelCount
                // far beyond any real input buffer, turning the dense write path
                // (write(data, getChannelCount())) into an OOB read.
                uint64_t end = (uint64_t)a.first + (uint64_t)a.second;
                if (end > MAX_CHANNEL_SPACE) {
                    end = MAX_CHANNEL_SPACE;
                }
                m_seqChannelCount = std::max(m_seqChannelCount, (uint32_t)end);
            }
        }
    }
}

FSEQFile::FSEQFile(const std::string& fn, FILE* file, const std::vector<uint8_t>& header) :
    m_filename(fn),
    m_seqFile(file),
    m_uniqueId(0),
    m_memoryBuffer(),
    m_memoryBufferPos(0) {
    fseeko(m_seqFile, 0L, SEEK_END);
    m_seqFileSize = ftello(m_seqFile);
    fseeko(m_seqFile, 0L, SEEK_SET);

    if (header[0] == V1ESEQ_HEADER_IDENTIFIER) {
        m_seqChanDataOffset = V1ESEQ_CHANNEL_DATA_OFFSET;
        m_seqVersionMinor = V1ESEQ_MINOR_VERSION;
        m_seqVersionMajor = V1ESEQ_MAJOR_VERSION;
        m_seqChannelCount = read4ByteUInt(&header[8]);
        m_seqStepTime = V1ESEQ_STEP_TIME;
        // Both operands of the frame-count division come straight out of the
        // file, and openFSEQFile() only validates the 'ESEQ' magic - so a
        // truncated or corrupt effect file reaches here unfiltered. A zero
        // channel count divides by zero, which on 32-bit ARM traps in
        // __aeabi_ldiv0 and takes fppd down from StartEffect(); a file shorter
        // than the header underflows the unsigned subtraction into a huge frame
        // count. Report either as an empty sequence and let the caller's
        // existing zero-frame handling deal with it.
        if (m_seqChannelCount == 0 || m_seqFileSize < (uint64_t)V1ESEQ_CHANNEL_DATA_OFFSET) {
            LogErr(VB_SEQUENCE, "Invalid ESEQ file %s: %u channels, %" PRIu64 " bytes\n",
                   m_filename.c_str(), m_seqChannelCount, m_seqFileSize);
            m_seqNumFrames = 0;
        } else {
            m_seqNumFrames = (m_seqFileSize - V1ESEQ_CHANNEL_DATA_OFFSET) / m_seqChannelCount;
        }
    } else {
        m_seqChanDataOffset = read2ByteUInt(&header[4]);
        m_seqVersionMinor = header[6];
        m_seqVersionMajor = header[7];
        m_seqChannelCount = read4ByteUInt(&header[10]);
        m_seqNumFrames = read4ByteUInt(&header[14]);
        m_seqStepTime = header[18];
        // The step time is one unvalidated byte out of the file, and every
        // consumer divides by it: a truncated or zero-filled header yields 0
        // and the first "which frame are we on?" division traps (SIGFPE on
        // x86_64, __aeabi_idiv0 on 32-bit ARM) and takes fppd down from the
        // playlist's main loop.  Clamp it here, at the single point it enters
        // the program, rather than guarding each divide.
        if (m_seqStepTime <= 0) {
            LogErr(VB_SEQUENCE, "Invalid FSEQ file %s: step time %d, using %dms\n",
                   m_filename.c_str(), m_seqStepTime, FSEQ_DEFAULT_STEP_TIME);
            m_seqStepTime = FSEQ_DEFAULT_STEP_TIME;
        }
    }
}
FSEQFile::~FSEQFile() {
    if (m_seqFile) {
        flock(fileno(m_seqFile), LOCK_UN);
        fclose(m_seqFile);
    }
}

int FSEQFile::seek(uint64_t location, int origin) {
    if (m_seqFile) {
        return fseeko(m_seqFile, location, origin);
    } else if (origin == SEEK_SET) {
        m_memoryBufferPos = location;
    } else if (origin == SEEK_CUR) {
        m_memoryBufferPos += location;
    } else if (origin == SEEK_END) {
        m_memoryBufferPos = m_memoryBuffer.size();
    }
    return 0;
}

uint64_t FSEQFile::tell() {
    if (m_seqFile) {
        return ftello(m_seqFile);
    }
    return m_memoryBufferPos;
}

uint64_t FSEQFile::write(const void* ptr, uint64_t size) {
    if (m_seqFile) {
        return fwrite(ptr, 1, size, m_seqFile);
    }
    if ((m_memoryBufferPos + size) > m_memoryBuffer.size()) {
        m_memoryBuffer.resize(m_memoryBufferPos + size);
    }
    memcpy(&m_memoryBuffer[m_memoryBufferPos], ptr, size);
    m_memoryBufferPos += size;
    return size;
}

uint64_t FSEQFile::read(void* ptr, uint64_t size) {
    return fread(ptr, 1, size, m_seqFile);
}

void FSEQFile::preload(uint64_t pos, uint64_t size) {
#ifndef PLATFORM_UNKNOWN
    if (posix_fadvise(fileno(m_seqFile), pos, size, POSIX_FADV_WILLNEED) != 0) {
        LogErr(VB_SEQUENCE, "Could not advise kernel %d  size: %d\n", (int)pos, (int)size);
    }
#endif
}

inline bool isRecognizedStringVariableHeader(uint8_t a, uint8_t b) {
    // mf - media filename
    // sp - sequence producer
    // see https://github.com/FalconChristmas/fpp/blob/master/docs/FSEQ_Sequence_File_Format.txt#L48 for more information
    return (a == 'm' && b == 'f') || (a == 's' && b == 'p');
}
inline bool isRecognizedBinaryVariableHeader(uint8_t a, uint8_t b) {
    // FC - FPP Commands
    // FE - FPP Effects
    // ED - Extended data
    // SR - Sparse ranges past the 255 the fixed header can count
    // XS - xLight xsq (zstd compressed binary)
    // XN - xLight xlights_network.xml (zstd compressed binary)
    // XR - xLight xlights_rgbeffects.xml (zstd compressed binary)
    // eS - xLights effect sequence (1 byte, version/flag)
    return (a == 'e' && b == 'S') || (a == 'F' && b == 'C') || (a == 'F' && b == 'E') || (a == 'E' && b == 'D') || (a == 'X' && b == 'S') || (a == 'X' && b == 'N') || (a == 'X' && b == 'R') || (a == 'S' && b == 'R');
}
void FSEQFile::VariableHeader::loadData() const {
    if (!data.empty() || length == 0 || !fseqFile) {
        return;
    }

    // offset/length come straight from the file (ED header): never allocate or
    // read past EOF. An unchecked length is a multi-GB resize (OOM) from a tiny
    // file, and an offset past EOF makes the read return nothing.
    uint64_t fileSize = fseqFile->m_seqFileSize;
    if (offset >= fileSize) {
        return; // leave empty; consumers treat empty as absent
    }
    uint64_t toRead = length;
    if (toRead > fileSize - offset) {
        toRead = fileSize - offset;
    }

    // seek to the offset and read the data
    uint64_t currentPos = fseqFile->tell();
    fseqFile->seek(offset, SEEK_SET);
    data.resize((size_t)toRead);
    uint64_t got = fseqFile->read(data.data(), toRead);
    if (got < toRead) {
        data.resize((size_t)got);
    }
    fseqFile->seek(currentPos, SEEK_SET);
}

void FSEQFile::parseVariableHeaders(const std::vector<uint8_t>& header, int readIndex) {
    const int VariableCodeSize = 2;
    const int VariableLengthSize = 2;

    // when encoding, the header size is rounded to the nearest multiple of 4
    // this comparison ensures that there is enough bytes left to at least constitute a 2 byte length + 2 byte code
    while (readIndex + FSEQ_VARIABLE_HEADER_SIZE < header.size()) {
        int dataLength = read2ByteUInt(&header[readIndex]);
        readIndex += VariableLengthSize;

        uint8_t code0 = header[readIndex];
        uint8_t code1 = header[readIndex + 1];
        readIndex += VariableCodeSize;

        VariableHeader vheader(this);
        vheader.code[0] = code0;
        vheader.code[1] = code1;
        if (dataLength <= FSEQ_VARIABLE_HEADER_SIZE) {
            // empty data, advance only the length of the 2 byte code
            LogInfo(VB_SEQUENCE, "VariableHeader has 0 length data: %c%c", code0, code1);
        } else if (code0 == 'E' && code1 == 'D') {
            // The actual data is elsewhere in the file
            // The 2-byte codes + 8-byte offset + 4-byte length below need 14
            // bytes; a truncated ED block would otherwise memcpy past the end.
            if (readIndex + 14 > header.size()) {
                LogErr(VB_SEQUENCE, "VariableHeader 'ED' is truncated, %d bytes remain but 14 needed\n",
                       (int)(header.size() - readIndex));
                return;
            }
            code0 = header[readIndex];
            code1 = header[readIndex + 1];
            readIndex += VariableCodeSize;
            vheader.code[0] = code0;
            vheader.code[1] = code1;
            vheader.extendedData = true;

            uint64_t offset;
            memcpy(&offset, &header[readIndex], 8);
            uint32_t len;
            memcpy(&len, &header[readIndex + 8], 4);

            vheader.setDataLocation(offset, len);
            readIndex += 12;
        } else if (readIndex + (dataLength - FSEQ_VARIABLE_HEADER_SIZE) > header.size()) {
            // ensure the data length is contained within the header
            // this is primarily protection against hand modified, or corrupted, sequence files
            LogErr(VB_SEQUENCE, "VariableHeader '%c%c' has out of bounds data length: %d bytes, max length: %d bytes\n",
                   code0, code1, readIndex + dataLength, header.size());

            // there is no reasonable way to recover from this error - the reported dataLength is longer than possible
            // return from parsing variable headers and let the program attempt to read the rest of the file
            return;
        } else {
            // log when reading unrecongized variable headers
            dataLength -= FSEQ_VARIABLE_HEADER_SIZE;
            if (isRecognizedStringVariableHeader(code0, code1)) {
                // print a warning if the data is not null terminated
                // this is to assist debugging potential string related issues
                // the data is not forcibly null terminated to avoid mutating unknown data
                if (header.size() < readIndex + dataLength) {
                    LogErr(VB_SEQUENCE, "VariableHeader %c%c data exceeds header buffer size!  %d > %d\n",
                           code0, code1, (readIndex + dataLength), header.size());
                } else if (header[readIndex + dataLength - 1] != '\0') {
                    LogErr(VB_SEQUENCE, "VariableHeader %c%c data is not NULL terminated!\n", code0, code1);
                }
            } else if (!isRecognizedBinaryVariableHeader(code0, code1)) {
                LogDebug(VB_SEQUENCE, "Unrecognized VariableHeader code: %c%c, length: %d bytes\n", code0, code1, dataLength);
            }

            vheader.resizeData(dataLength);
            memcpy(vheader.getData().data(), &header[readIndex], dataLength);

            LogDebug(VB_SEQUENCE, "Variable Header: Code %c%c, Length: %d, Extended: %s, ExtDataOffset: %" PRIu64 "\n", vheader.code[0], vheader.code[1], vheader.getDataLength(), vheader.extendedData ? "Yes" : "No", vheader.getExtDataOffset());

            // advance the length of the data
            // readIndex now points at the next VariableHeader's length (if any)
            readIndex += dataLength;
        }
        m_variableHeaders.push_back(vheader);
    }
}
void FSEQFile::finalize() {
    fflush(m_seqFile);
}

static const int V1FSEQ_HEADER_SIZE = 28;

V1FSEQFile::V1FSEQFile(const std::string& fn) :
    FSEQFile(fn),
    m_dataBlockSize(0) {
    m_seqVersionMinor = V1FSEQ_MINOR_VERSION;
    m_seqVersionMajor = V1FSEQ_MAJOR_VERSION;
}

void V1FSEQFile::writeHeader() {
    // Cap a file-inflated count (see initializeFromFSEQ) so the header and
    // the per-frame writes agree. No-op for valid files (<= channel space).
    if ((uint64_t)m_seqChannelCount > MAX_CHANNEL_SPACE) {
        m_seqChannelCount = (uint32_t)MAX_CHANNEL_SPACE;
    }
    // Additional file format documentation available at:
    // https://github.com/FalconChristmas/fpp/blob/master/docs/FSEQ_Sequence_File_Format.txt#L1

    // Compute headerSize to include the header and variable headers
    int headerSize = V1FSEQ_HEADER_SIZE;
    headerSize += m_variableHeaders.size() * FSEQ_VARIABLE_HEADER_SIZE;
    for (auto& a : m_variableHeaders) {
        headerSize += a.getData().size();
    }

    // Round to a product of 4 for better memory alignment
    m_seqChanDataOffset = roundTo4Internal(headerSize);

    // Use m_seqChanDataOffset for buffer size to avoid additional writes or buffer allocations
    // It also comes pre-memory aligned to avoid additional padding
    uint8_t* header = (uint8_t*)malloc(m_seqChanDataOffset);
    memset(header, 0, m_seqChanDataOffset);

    // File identifier (PSEQ) - 4 bytes
    header[0] = 'P';
    header[1] = 'S';
    header[2] = 'E';
    header[3] = 'Q';

    // Channel data start offset - 2 bytes
    write2ByteUInt(&header[4], m_seqChanDataOffset);

    // File format version - 2 bytes
    header[6] = m_seqVersionMinor;
    header[7] = m_seqVersionMajor;

    // Fixed header length - 2 bytes
    // Unlike m_seqChanDataOffset this is a static value and does not include m_variableHeaders
    write2ByteUInt(&header[8], V1FSEQ_HEADER_SIZE);
    // Channel count - 4 bytes
    write4ByteUInt(&header[10], m_seqChannelCount);
    // Number of frames - 4 bytes
    write4ByteUInt(&header[14], m_seqNumFrames);

    // Step time in milliseconds - 1 byte
    header[18] = m_seqStepTime;
    // Flags (unused & reserved, should be 0) - 1 byte
    header[19] = 0;

    // Universe count (unused by fpp, should be 0) - 2 bytes
    write2ByteUInt(&header[20], 0);
    // Universe size (unused by fpp, should be 0) - 2 bytes
    write2ByteUInt(&header[22], 0);

    // Gamma (unused by fpp, should be 1) - 1 byte
    header[24] = 1;
    // Color order (unused by fpp, should be 2) - 1 byte
    header[25] = 2;
    // Unused and reserved field(s), should be 0 - 2 bytes
    header[26] = 0;
    header[27] = 0;

    int writePos = V1FSEQ_HEADER_SIZE;

    // Variable headers
    // 4 byte size minimum (2 byte length + 2 byte code)
    for (auto& a : m_variableHeaders) {
        auto& data = a.getData();
        uint32_t len = FSEQ_VARIABLE_HEADER_SIZE + data.size();
        write2ByteUInt(&header[writePos], len);
        header[writePos + 2] = a.code[0];
        header[writePos + 3] = a.code[1];
        if (!data.empty()) {
            memcpy(&header[writePos + 4], data.data(), data.size());
        }
        writePos += len;
    }

    // Validate final write position matches expected channel data offset
    if (roundTo4Internal(writePos) != m_seqChanDataOffset) {
        LogErr(VB_SEQUENCE, "Final write position (%d, roundTo4 = %d) does not match channel data offset (%d)! This means the header size failed to compute an accurate buffer size.\n", writePos, roundTo4Internal(writePos), m_seqChanDataOffset);
    }

    // Write full header at once
    // header buffer is sized to the value of m_seqChanDataOffset, which comes padded for memory alignment
    // If writePos extends past m_seqChanDataOffset (in error), writing m_seqChanDataOffset prevents data overflow
    write(header, m_seqChanDataOffset);
    free(header);
    LogDebug(VB_SEQUENCE, "Setup for writing v1 FSEQ\n");
    dumpInfo(true);
}

// Uncompressed channel data is frameSize bytes a frame from dataOffset, so a
// file cut short (an interrupted upload, a full disk) holds fewer frames than
// its header says.  Without this every frame past the end failed its read and
// logged it -- a line a frame for the rest of the sequence.  Returns the frame
// count the file can actually supply, having logged a short file once.
static uint32_t FramesPresent(const std::string& fn, uint32_t headerFrames, uint64_t fileSize,
                              uint64_t dataOffset, uint64_t frameSize) {
    if (frameSize == 0) {
        return headerFrames;
    }
    uint64_t present = fileSize > dataOffset ? (fileSize - dataOffset) / frameSize : 0;
    if (present >= headerFrames) {
        return headerFrames;
    }
    LogErr(VB_SEQUENCE, "FSEQ file %s is truncated: its header says %u frames but it holds %" PRIu64 ". Playing those.\n",
           fn.c_str(), headerFrames, present);
    return (uint32_t)present;
}

V1FSEQFile::V1FSEQFile(const std::string& fn, FILE* file, const std::vector<uint8_t>& header) :
    FSEQFile(fn, file, header) {
    parseVariableHeaders(header, V1FSEQ_HEADER_SIZE);
    m_seqNumFrames = FramesPresent(fn, m_seqNumFrames, m_seqFileSize, m_seqChanDataOffset, m_seqChannelCount);

    // Use the last modified time for the uniqueId
    struct stat stats;
    fstat(fileno(file), &stats);
    m_uniqueId = stats.st_mtime;
}

V1FSEQFile::~V1FSEQFile() {
}

// What every frame read between two prepareRead() calls shares: the ranges
// read and a pool of channel buffers of the size they add up to.  Playback
// reads frames ahead on one thread and frees them on the channel output
// thread, a frame each 10-50 ms.  Allocating each buffer fresh put a free() on
// the output thread for every frame, and a 32-bit glibc serves a block over
// 512 KB with mmap, so that free was an munmap -- measured at 0.5 ms a frame,
// 2.6 ms at worst, for 600 KB frames on an AM335x -- and the next frame's read
// page-faulted its buffer back in.  A frame hands its buffer back here instead.
// The frames hold the context, so a frame may outlive its file or a later
// prepareRead() on it.
class FrameReadContext {
public:
    FrameReadContext(const std::vector<std::pair<uint32_t, uint32_t>>& r, uint32_t sz) :
        ranges(r),
        size(sz) {}
    ~FrameReadContext() {
        for (auto* b : m_free) {
            free(b);
        }
    }
    // A buffer of size bytes, or nullptr if none could be allocated.  A new one
    // is zeroed.  A recycled one still holds the frame it last carried: the
    // reader must write or blank() every byte of it.
    uint8_t* take(bool& recycled) {
        {
            std::lock_guard<std::mutex> lk(m_lock);
            if (!m_free.empty()) {
                uint8_t* b = m_free.back();
                m_free.pop_back();
                recycled = true;
                return b;
            }
        }
        recycled = false;
        return (uint8_t*)calloc(1, size);
    }
    void give(uint8_t* b) {
        {
            std::lock_guard<std::mutex> lk(m_lock);
            // Enough for the read-ahead to keep pace with playback; a skip
            // that drops the whole cache at once frees the rest.
            if (m_free.size() < 8) {
                m_free.push_back(b);
                return;
            }
        }
        free(b);
    }

    const std::vector<std::pair<uint32_t, uint32_t>> ranges;
    const uint32_t size;

private:
    std::mutex m_lock;
    std::vector<uint8_t*> m_free;
};

class UncompressedFrameData : public FSEQFile::FrameData {
public:
    UncompressedFrameData(uint32_t frame, std::shared_ptr<FrameReadContext> ctx) :
        FrameData(frame),
        m_size(ctx->size),
        // NOT zeroed when recycled: every reader returns the frame even when a
        // seek or read failed part-way (a truncated file), so the reader must
        // blank() whatever it did not write, or an earlier frame reaches the
        // lights.
        m_data(ctx->take(m_recycled)),
        m_ranges(ctx->ranges),
        m_ctx(std::move(ctx)) {
    }
    // A frame with no context to share (V1 files): one of its own, so its
    // buffer is always new and zeroed, and V1 does not blank().
    UncompressedFrameData(uint32_t frame,
                          uint32_t sz,
                          const std::vector<std::pair<uint32_t, uint32_t>>& ranges) :
        UncompressedFrameData(frame, std::make_shared<FrameReadContext>(ranges, sz)) {
    }
    virtual ~UncompressedFrameData() {
        if (m_data != nullptr) {
            m_ctx->give(m_data);
        }
    }

    // Zero bytes [from, to) of the frame, clamped to its size.  A new buffer is
    // zero already, and writing it would only commit its memory: gigabytes, for
    // a damaged header with a huge channel count.  A recycled one of that size
    // is still written in full, as it always was.
    void blank(uint64_t from = 0, uint64_t to = UINT64_MAX) {
        if (!m_recycled) {
            return;
        }
        to = std::min<uint64_t>(to, m_size);
        if (from < to) {
            memset(m_data + from, 0, to - from);
        }
    }

    virtual bool readFrame(uint8_t* data, uint32_t maxChannels) override {
        if (m_data == nullptr)
            return false;
        uint32_t offset = 0;
        for (auto& rng : m_ranges) {
            uint32_t toRead = rng.second;
            if ((uint64_t)offset + toRead <= m_size) {
                // Sparse ranges come from the file (or the caller), so a start
                // past the destination must copy nothing -- the subtraction
                // below would otherwise underflow unsigned and memcpy off the
                // end of the channel buffer. The source offset still advances
                // so later ranges stay aligned.
                if (rng.first < maxChannels) {
                    uint32_t toCopy = std::min(toRead, maxChannels - rng.first);
                    memcpy(&data[rng.first], &m_data[offset], toCopy);
                }
                offset += toRead;
            } else {
                return false;
            }
        }
        return true;
    }

    uint32_t m_size;
    bool m_recycled = false; // before m_data, whose initializer sets it
    uint8_t* m_data;
    const std::vector<std::pair<uint32_t, uint32_t>>& m_ranges;

private:
    std::shared_ptr<FrameReadContext> m_ctx;
};

// A frame whose channel buffer could not be allocated is handed back untouched:
// readFrame() already reports false for a null buffer, whereas the read/memcpy
// paths below would write through it.  malloc() failing here is not hypothetical --
// a channel range that starts past the end of the sequence turns m_dataBlockSize
// into a multi-gigabyte request, which no controller can satisfy.
static bool frameBufferAllocated(const UncompressedFrameData* data, uint32_t frame, uint32_t sz) {
    if (data->m_data != nullptr) {
        return true;
    }
    LogErr(VB_SEQUENCE, "Failed to allocate %u bytes of channel data for frame %d\n", sz, (int)frame);
    return false;
}

void V1FSEQFile::prepareRead(const std::vector<std::pair<uint32_t, uint32_t>>& ranges, uint32_t startFrame) {
    m_rangesToRead.clear();
    m_dataBlockSize = 0;
    for (auto rng : ranges) {
        // make sure we don't read beyond the end of the sequence data.
        // Skip any range that starts past the channels present in the file; without
        // this guard "m_seqChannelCount - rng.first" underflows (unsigned), producing a
        // huge length that later overruns a buffer.  Mirrors V2FSEQFile::prepareRead.
        int toRead = rng.second;
        if (rng.first < m_seqChannelCount) {
            if ((rng.first + toRead) > m_seqChannelCount) {
                toRead = m_seqChannelCount - rng.first;
                rng.second = toRead;
            }
            m_dataBlockSize += toRead;
            m_rangesToRead.push_back(rng);
        }
    }
    if (m_dataBlockSize == 0) {
        m_rangesToRead.push_back(std::pair<uint32_t, uint32_t>(0, getMaxChannel()));
        m_dataBlockSize = getMaxChannel();
    }
    FrameData* f = getFrame(startFrame);
    if (f) {
        delete f;
    }
}

FrameData* V1FSEQFile::getFrame(uint32_t frame) {
    if (m_rangesToRead.empty()) {
        std::vector<std::pair<uint32_t, uint32_t>> range;
        range.push_back(std::pair<uint32_t, uint32_t>(0, m_seqChannelCount));
        prepareRead(range, frame);
    }
    uint64_t offset = m_seqChannelCount;
    offset *= frame;
    offset += m_seqChanDataOffset;

    UncompressedFrameData* data = new UncompressedFrameData(frame, m_dataBlockSize, m_rangesToRead);
    if (!frameBufferAllocated(data, frame, m_dataBlockSize)) {
        return data;
    }
    if (seek(offset, SEEK_SET)) {
        LogErr(VB_SEQUENCE, "Failed to seek to proper offset for channel data for frame %d! %" PRIu64 "\n", frame, offset);
        return data;
    }
    uint32_t sz = 0;
    // read the ranges into the buffer
    for (auto& rng : data->m_ranges) {
        if (rng.first < m_seqChannelCount) {
            int toRead = rng.second;
            uint64_t doffset = offset;
            doffset += rng.first;
            seek(doffset, SEEK_SET);
            size_t bread = read(&data->m_data[sz], toRead);
            if (bread != toRead) {
                LogErr(VB_SEQUENCE, "Failed to read channel data for frame %d!   Needed to read %d but read %d\n",
                       frame, toRead, (int)bread);
            }
            sz += toRead;
        }
    }
    return data;
}

void V1FSEQFile::addFrame(uint32_t frame,
                          const uint8_t* data) {
    uint64_t toWrite = m_seqChannelCount;
    if (toWrite > MAX_CHANNEL_SPACE) {
        toWrite = MAX_CHANNEL_SPACE;
    }
    write(data, toWrite);
}

void V1FSEQFile::finalize() {
    FSEQFile::finalize();
}

uint32_t V1FSEQFile::getMaxChannel() const {
    return m_seqChannelCount;
}

static constexpr int V2FSEQ_HEADER_SIZE = 32;
static constexpr int V2FSEQ_SPARSE_RANGE_SIZE = 6;
static constexpr int V2FSEQ_COMPRESSION_BLOCK_SIZE = 8;
#if !defined(NO_ZLIB) || !defined(NO_ZSTD)
// Size of the writers' compressed output buffer, chosen from the memory
// available.  Every writer reads it through here.  It used to be a static that
// only the ZSTD handler's constructor ever filled in, so a process that wrote a
// zlib file without having built a ZSTD handler first -- fsequtils merging
// uncompressed or zlib inputs into zlib output -- got a 0 byte buffer, and
// deflate(Z_FINISH), unable to make progress, spun forever.
static int V2OutBufferSize() {
    static const int size = []() {
        uint64_t pages = sysconf(_SC_PHYS_PAGES);
        uint64_t page_size = sysconf(_SC_PAGESIZE);
        uint64_t total_mem = pages * page_size;
        // more than 1GB of RAM, use a bit larger buffer
        return total_mem > (1024 * 1024 * 1024) ? 32 * 1024 * 1024 : 8 * 1024 * 1024;
    }();
    return size;
}
static constexpr int V2FSEQ_OUT_BUFFER_FLUSH_SIZE = 4 * 1024 * 1024; // 50% full, flush it
static constexpr int V2FSEQ_OUT_COMPRESSION_BLOCK_SIZE = 64 * 1024;  // 64KB blocks
#endif

class V2Handler {
public:
    V2Handler(V2FSEQFile* f) :
        m_file(f) {
        m_seqChanDataOffset = f->m_seqChanDataOffset;
    }
    virtual ~V2Handler() {}

    virtual uint8_t getCompressionType() = 0;
    virtual FrameData* getFrame(uint32_t frame) = 0;

    virtual uint32_t computeMaxBlocks(int max = 255) { return 0; }
    virtual void addFrame(uint32_t frame, const uint8_t* data) = 0;
    virtual std::string GetType() const = 0;

    int seek(uint64_t location, int origin) {
        return m_file->seek(location, origin);
    }
    uint64_t tell() {
        return m_file->tell();
    }
    uint64_t write(const void* ptr, uint64_t size) {
        return m_file->write(ptr, size);
    }
    uint64_t read(void* ptr, uint64_t size) {
        return m_file->read(ptr, size);
    }
    void preload(uint64_t pos, uint64_t size) {
        m_file->preload(pos, size);
    }

    virtual void prepareRead(uint32_t frame) {}

    // Shared by the frames read until the next prepareRead().
    std::shared_ptr<FrameReadContext> readContext() {
        if (!m_readContext || m_readContext->size != m_file->m_dataBlockSize) {
            m_readContext = std::make_shared<FrameReadContext>(m_file->m_rangesToRead, m_file->m_dataBlockSize);
        }
        return m_readContext;
    }
    std::shared_ptr<FrameReadContext> m_readContext;

    virtual void finalize() {
        if (!m_file->getVariableHeaders().empty()) {
            for (int x = 0; x < m_variableHeaderOffsets.size(); x++) {
                if (m_variableHeaderOffsets[x] != 0) {
                    uint64_t curEnd = tell();
                    auto& h = m_file->getVariableHeaders()[x];
                    auto& data = h.getData();
                    if (!data.empty()) {
                        write(data.data(), data.size());
                    }
                    size_t cur = tell();
                    uint64_t off = m_variableHeaderOffsets[x];
                    seek(off, SEEK_SET);
                    write(&curEnd, 8);
                    seek(cur, SEEK_SET);
                }
            }
        }
    }

    V2FSEQFile* m_file = nullptr;
    uint64_t m_seqChanDataOffset = 0;

    std::vector<uint64_t> m_variableHeaderOffsets;
};

class V2NoneCompressionHandler : public V2Handler {
public:
    V2NoneCompressionHandler(V2FSEQFile* f) :
        V2Handler(f) {}
    virtual ~V2NoneCompressionHandler() {}

    virtual uint8_t getCompressionType() override { return 0; }
    virtual std::string GetType() const override { return "No Compression"; }
    virtual void prepareRead(uint32_t frame) override {
        FrameData* f = getFrame(frame);
        if (f) {
            delete f;
        }
    }
    virtual FrameData* getFrame(uint32_t frame) override {
        UncompressedFrameData* data = new UncompressedFrameData(frame, readContext());
        if (!frameBufferAllocated(data, frame, m_file->m_dataBlockSize)) {
            return data;
        }
        uint64_t offset = m_file->getChannelCount();
        offset *= frame;
        offset += m_seqChanDataOffset;
        if (seek(offset, SEEK_SET)) {
            LogErr(VB_SEQUENCE, "Failed to seek to proper offset for channel data! %" PRIu64 "\n", offset);
            data->blank();
            return data;
        }
        if (m_file->m_sparseRanges.empty()) {
            uint32_t sz = 0;
            // read the ranges into the buffer
            for (auto& rng : data->m_ranges) {
                if (rng.first < m_file->getChannelCount()) {
                    int toRead = rng.second;
                    uint64_t doffset = offset;
                    doffset += rng.first;
                    seek(doffset, SEEK_SET);
                    size_t bread = read(&data->m_data[sz], toRead);
                    if (bread != toRead) {
                        LogErr(VB_SEQUENCE, "Failed to read channel data!   Needed to read %d but read %d\n", toRead, (int)bread);
                        // rng.second, not toRead: the same count, but toRead is an int and goes negative past 2^31
                        data->blank((uint64_t)sz + bread, (uint64_t)sz + rng.second);
                    }
                    sz += toRead;
                }
            }
            data->blank(sz);
        } else {
            size_t bread = read(data->m_data, m_file->m_dataBlockSize);
            if (bread != m_file->m_dataBlockSize) {
                LogErr(VB_SEQUENCE, "Failed to read channel data!   Needed to read %d but read %d\n", m_file->m_dataBlockSize, (int)bread);
                data->blank(bread);
            }
        }
        return data;
    }
    virtual void addFrame(uint32_t frame, const uint8_t* data) override {
        // Sparse positions index the caller's full input buffer, NOT the packed
        // channel count (getMaxChannel extends by design), so bound them to
        // channel space. The ceiling matches every real input buffer
        // (Sequence m_seqData == FPPD_MAX_CHANNELS; fsequtils buffers are sized
        // to match) and writeHeader() normalizes to the same ceiling, so header
        // and body agree. No-op for valid files, whose ranges sit far below it.
        if (m_file->m_sparseRanges.empty()) {
            uint64_t toWrite = m_file->getChannelCount();
            if (toWrite > MAX_CHANNEL_SPACE) {
                toWrite = MAX_CHANNEL_SPACE;
            }
            write(data, toWrite);
        } else {
            for (auto& a : m_file->m_sparseRanges) {
                if ((uint64_t)a.first >= MAX_CHANNEL_SPACE) {
                    continue;
                }
                uint64_t len = a.second;
                if ((uint64_t)a.first + len > MAX_CHANNEL_SPACE) {
                    len = MAX_CHANNEL_SPACE - a.first;
                }
                write(&data[a.first], (uint32_t)len);
            }
        }
    }
};
class V2CompressedHandler : public V2Handler {
public:
    V2CompressedHandler(V2FSEQFile* f) :
        V2Handler(f),
        m_maxBlocks(0),
        m_curBlock(99999),
        m_framesPerBlock(0),
        m_curFrameInBlock(0),
        m_haveReadThread(false) {
        if (!m_file->m_frameOffsets.empty()) {
            m_maxBlocks = m_file->m_frameOffsets.size() - 1;
        }
    }
    virtual ~V2CompressedHandler() {
        if (m_haveReadThread) {
            m_readThreadRunning = false;
            m_readSignal.notify_all();
            pthread_join(m_readThread, nullptr);
        }
        for (auto& a : m_blockMap) {
            if (a.second) {
                free(a.second);
            }
        }
        m_blockMap.clear();
    }

    virtual uint32_t computeMaxBlocks(int maxNumBlocks) override {
        if (m_maxBlocks > 0) {
            return m_maxBlocks;
        }
        // determine a good number of compression blocks
        uint64_t datasize = m_file->getChannelCount();
        uint64_t numFrames = m_file->getNumFrames();
        datasize *= numFrames;
        uint64_t numBlocks = datasize / V2FSEQ_OUT_COMPRESSION_BLOCK_SIZE;
        if (numBlocks > maxNumBlocks) {
            // need a lot of blocks, use as many as we can
            numBlocks = maxNumBlocks;
        } else if (numBlocks < 1) {
            numBlocks = 1;
        }
        m_framesPerBlock = numFrames / numBlocks;
        if (m_framesPerBlock < 2)
            m_framesPerBlock = 2;
        m_curFrameInBlock = 0;
        m_curBlock = 0;

        numBlocks = m_file->getNumFrames() / m_framesPerBlock + 1;
        while (numBlocks > maxNumBlocks) {
            m_framesPerBlock++;
            numBlocks = m_file->getNumFrames() / m_framesPerBlock + 1;
        }
        // first block is going to be smaller, so add some blocks
        if (numBlocks < (maxNumBlocks - 1)) {
            numBlocks += 2;
        } else if (numBlocks < maxNumBlocks) {
            numBlocks++;
        }
        m_maxBlocks = numBlocks;
        m_curBlock = 0;
        return m_maxBlocks;
    }

    virtual void finalize() override {
        uint64_t lastFrame = tell();
        uint64_t off = V2FSEQ_HEADER_SIZE;
        seek(off, SEEK_SET);
        int count = m_file->m_frameOffsets.size();
        if (count == 0) {
            // not good, count should never be 0 unless no frames were written,
            // this really should never happen, but I've seen fseq files without the
            // blocks filled in so I know it DOES happen, just haven't figured out
            // how it's possible yet.
            LogErr(VB_SEQUENCE, "Error writing fseq file.  No compressed blocks created.\n");

            // we'll use the offset to the data for the 0 frame
            seek(0, SEEK_SET);
            uint8_t header[10];
            read(header, 10);
            int seqChanDataOffset = read2ByteUInt(&header[4]);
            seek(off, SEEK_SET);
            m_file->m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(0, seqChanDataOffset));
            count++;
        }
        m_file->m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(99999999, lastFrame));
        for (int x = 0; x < count; x++) {
            uint8_t buf[8];
            uint32_t frame = m_file->m_frameOffsets[x].first;
            write4ByteUInt(buf, frame);

            uint64_t len64 = m_file->m_frameOffsets[x + 1].second;
            len64 -= m_file->m_frameOffsets[x].second;
            uint32_t len = len64;
            write4ByteUInt(&buf[4], len);
            write(buf, 8);
            // printf("%d    %d: %d\n", x, frame, len);
        }
        m_file->m_frameOffsets.pop_back();

        seek(lastFrame, SEEK_SET);
        V2Handler::finalize();
    }

    // True once a subclass has taken over reading entirely (see the bulk read
    // in V2ZSTDCompressionHandler), in which case the read-ahead thread below
    // would only prefetch blocks nobody ever asks getBlock() for.
    virtual bool bulkReadActive() { return false; }

    // Index of the block holding `frame`.  m_frameOffsets ends with a sentinel
    // entry past the last frame, but reaching that sentinel is not a bound we
    // can rely on: the frame number is not always ours to trust - a MultiSync
    // sync packet or a playlist start position can name a frame from a longer
    // copy of the sequence than this box holds - and the start frames it is
    // compared against come out of the file's own block table.  The size of the
    // table is the bound.
    uint32_t findBlockForFrame(uint32_t frame) const {
        uint32_t block = 0;
        // the last entry terminates the table, so the last real block is size() - 2
        while ((block + 2) < m_file->m_frameOffsets.size() && frame >= m_file->m_frameOffsets[block + 1].first) {
            block++;
        }
        return block;
    }

    virtual void prepareRead(uint32_t frame) override {
        if (bulkReadActive()) {
            return;
        }
        // start reading the first couple blocks immediately
        int block = findBlockForFrame(frame);

        LogDebug(VB_SEQUENCE, "Preparing to read starting frame:  %d    block: %d\n", frame, block);
        m_blocksToRead.push_back(block);
        m_blocksToRead.push_back(block + 1);
        m_blocksToRead.push_back(block + 2);
        m_blocksToRead.push_back(block + 3);
        m_firstBlock = block;
        if (m_haveReadThread) {
            // Already reading ahead for this file.  Starting another here
            // would leak the previous thread, which stays joinable and
            // spinning for the life of the daemon; the blocks queued above are
            // all the existing thread needs.
            m_readSignal.notify_all();
            return;
        }
        m_readThreadRunning = true;
        int rc = startReadThread();
        if (rc != 0) {
            // Every open compressed FSEQ gets its own read-ahead thread, so a
            // box running a lot of FSEQ overlay effects at once can run the
            // process out of threads or (on 32 bit) address space.  The
            // read-ahead is an optimization, not a requirement - getBlock()
            // reads inline without it - so degrade rather than fail the read.
            m_readThreadRunning = false;
            LogWarn(VB_SEQUENCE, "Could not start FSEQ read ahead thread (%s), reading blocks inline\n", strerror(rc));
        }
    }

    // The read-ahead thread only reads and frees blocks, so it gets a small
    // stack rather than the 8 MB default.  On a 32 bit player each open
    // compressed sequence - every FSEQ effect is one - otherwise reserved
    // 8 MB of address space for a thread that uses a few KB of it.
    static constexpr size_t READ_AHEAD_STACK_SIZE = 256 * 1024;

    int startReadThread() {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, READ_AHEAD_STACK_SIZE);
        int rc = pthread_create(&m_readThread, &attr, readAheadMain, this);
        pthread_attr_destroy(&attr);
        if (rc == EINVAL) {
            // glibc carves static TLS out of the stack, and refuses a stack
            // too small to hold it; the default size always fits.
            rc = pthread_create(&m_readThread, nullptr, readAheadMain, this);
        }
        m_haveReadThread = (rc == 0);
        return rc;
    }
    static void* readAheadMain(void* arg) {
        static_cast<V2CompressedHandler*>(arg)->readAheadLoop();
        return nullptr;
    }
    void readAheadLoop() {
        SetThreadName("FSEQReadThread");
        while (m_readThreadRunning) {
            std::unique_lock<std::mutex> readerlock(m_readMutex);
            if (!m_blocksToRead.empty()) {
                readQueuedBlock(readerlock);
            } else {
                m_readSignal.wait_for(readerlock, 25ms);
            }
        }
    }

    // Compressed size of `block`: the buffer readQueuedBlock() allocates and
    // the input length every decoder is given.  They must come from this one
    // place.  They used to clamp separately -- readQueuedBlock() against
    // frames x channels in 32 bit arithmetic, which wraps for a big show, the
    // decoders against the same product in 64 bit or not at all -- and the
    // decoder read off the end of the buffer whenever they disagreed.  The
    // product was never a bound on a compressed block anyway: a short,
    // noisy sequence compresses to more bytes than it has channel data, and
    // clamping it cut off a valid block.  The header parse bounds the block
    // table by the file, which is the real limit.
    uint64_t blockLength(uint32_t block) const {
        if (block + 1 >= m_file->m_frameOffsets.size()) {
            return 0;
        }
        return m_file->m_frameOffsets[block + 1].second - m_file->m_frameOffsets[block].second;
    }

    // Reads the block at the front of m_blocksToRead into m_blockMap.  Called
    // by the read-ahead thread, and by getBlock() when that thread could not
    // be created.  readerlock is held on entry and on return but is dropped
    // around the file I/O.
    void readQueuedBlock(std::unique_lock<std::mutex>& readerlock) {
        int block = m_blocksToRead.front();
        m_blocksToRead.pop_front();
        uint8_t* data = m_blockMap[block];
        if (!data && block < (m_file->m_frameOffsets.size() - 1)) {
            readerlock.unlock();
            uint64_t offset = m_file->m_frameOffsets[block].second;
            uint64_t size = blockLength(block);
            // At least one byte, so an empty block still reads as present
            // rather than as a block getBlock() must keep waiting for.
            data = (uint8_t*)malloc(size ? size : 1);
            if (!data) {
                // Leave the block unread; getBlock() asks for it again.
                LogWarn(VB_SEQUENCE, "Could not allocate %" PRIu64 " bytes for sequence block %d\n", size, block);
            } else {
                seek(offset, SEEK_SET);
                uint64_t got = read(data, size);
                if (got < size) {
                    // Hand the decoder zeros, not whatever malloc returned.
                    LogErr(VB_SEQUENCE, "Short read of sequence block %d: wanted %" PRIu64 " bytes at %" PRIu64 ", got %" PRIu64 "\n",
                           block, size, offset, got);
                    memset(data + got, 0, size - got);
                }
            }

            readerlock.lock();
            m_blockMap[block] = data;
            m_readSignal.notify_all();
        }
    }

    void preloadBlock(int block) {
        for (int b = block; b < block + 4; b++) {
            // let the kernel know that we'll likely need the next few blocks in the near future
            if (b < m_file->m_frameOffsets.size() - 1) {
                uint64_t len2 = m_file->m_frameOffsets[b + 1].second;
                if (b < m_file->m_frameOffsets.size() - 2) {
                    len2 = m_file->m_frameOffsets[b + 2].second;
                }
                len2 -= m_file->m_frameOffsets[b].second;
                uint64_t pos = m_file->m_frameOffsets[b].second;
                preload(pos, len2);
            }
            std::unique_lock<std::mutex> readerlock(m_readMutex);
            m_blocksToRead.push_back(b);
            m_readSignal.notify_all();
        }
    }
    uint8_t* getBlock(int block) {
        std::unique_lock<std::mutex> readerlock(m_readMutex);
        uint8_t* data = m_blockMap[block];
        while (data == nullptr) {
            if (m_haveReadThread && (block > (m_firstBlock + 3)) && m_firstBlock) {
                // if not one of the first few blocks and it's not already
                // available, then something is really slow
                AddSlowStorageWarning();
                LogWarn(VB_SEQUENCE, "Data block not available when needed %d/%d.  First block requested: %d.   Likely slow storage.\n", block, m_maxBlocks, m_firstBlock);
                LogWarn(VB_SEQUENCE, "Blocks: %d     First: %d\n", m_blocksToRead.size(), m_blocksToRead.empty() ? -1 : m_blocksToRead.front());
            }
            m_blocksToRead.push_front(block);
            if (m_haveReadThread) {
                m_readSignal.wait_for(readerlock, 10s);
            } else {
                // No read ahead thread, so nothing else will service the queue
                readQueuedBlock(readerlock);
                if (m_blockMap[block] == nullptr) {
                    // the block cannot be produced at all (past the end of the
                    // file); wait like the read ahead path does rather than
                    // spinning on it
                    m_readSignal.wait_for(readerlock, 10s);
                }
            }
            data = m_blockMap[block];
        }
        if (block > 2) {
            // clean up old blocks we don't need anymore
            uint8_t* old = m_blockMap[block - 2];
            m_blockMap[block - 2] = nullptr;
            free(old);
        }
        return data;
    }

    // for compressed files, this is the compression data
    uint32_t m_framesPerBlock;
    uint32_t m_curFrameInBlock;
    uint32_t m_curBlock;
    uint32_t m_maxBlocks;

    std::atomic_bool m_readThreadRunning;
    pthread_t m_readThread;
    std::atomic_bool m_haveReadThread;
    std::mutex m_readMutex;
    std::map<int, uint8_t*> m_blockMap;
    std::list<int> m_blocksToRead;
    std::condition_variable m_readSignal;
    int m_firstBlock = 0;
};

#ifndef NO_ZSTD
class V2ZSTDCompressionHandler : public V2CompressedHandler {
public:
    V2ZSTDCompressionHandler(V2FSEQFile* f) :
        V2CompressedHandler(f),
        m_cctx(nullptr),
        m_dctx(nullptr) {
        // No output buffer yet: a reader sizes it to the block it is reading
        // in getFrame(), and only a writer needs the V2OutBufferSize() staging
        // buffer (allocated by its first addFrame()).  Allocating that up front
        // cost every open compressed sequence 32 MB it never used: one per FSEQ
        // effect, so a 32 bit player running a few dozen at once ran out of
        // address space.
        m_outBuffer.pos = 0;
        m_outBuffer.size = 0;
        m_outBuffer.dst = nullptr;
        m_inBuffer.src = nullptr;
        m_inBuffer.size = 0;
        m_inBuffer.pos = 0;
        LogDebug(VB_SEQUENCE, "  Prepared to read/write a ZSTD compress fseq file.\n");
    }
    virtual ~V2ZSTDCompressionHandler() {
        bulkShutdown();
        free(m_outBuffer.dst);
        if (m_cctx) {
            ZSTD_freeCStream(m_cctx);
        }
        if (m_dctx) {
            ZSTD_freeDStream(m_dctx);
        }
    }
    virtual uint8_t getCompressionType() override { return 1; }
    virtual std::string GetType() const override { return "Compressed ZSTD"; }

    // ---- ReadPattern::Bulk: decompress whole blocks ahead, in parallel ----
    //
    // Each seekable block is an independent zstd frame, so blocks can be
    // decompressed concurrently.  A caller that reads every frame front to back
    // (fseq conversion, or xLights loading a whole sequence) can therefore
    // spread the decompression across cores instead of doing it one frame at a
    // time on the calling thread.  Playback does not: it wants the next frame
    // now and nothing else, which is what the streaming path below already
    // does, so ReadPattern::Streaming - the default - never comes near this.
    //
    // Blocks are held in a ring of slots indexed block % slots.  The ring is
    // only ever filled over the half open range [m_bulkWindowStart,
    // m_bulkNextDispatch), which is never wider than the ring, so that index
    // cannot collide.  Slot buffers and worker threads are both reused for the
    // life of the read: blocks are small and numerous (commonly a few frames
    // each, thousands per file), so allocating either per block costs far more
    // than the decompression itself on a slow ARM host.
    //
    // This reads its own blocks rather than going through the read-ahead thread
    // and getBlock(): it needs several blocks in flight at once, while getBlock
    // hands out one and frees the one two behind it.  prepareRead() therefore
    // skips starting that thread when this path is active (bulkReadActive()).
    static constexpr uint64_t BULK_INFLIGHT_BYTE_BUDGET = 256ull * 1024 * 1024;
    static constexpr uint32_t NO_BLOCK = 0xFFFFFFFF;
    enum BulkSlotState { SLOT_EMPTY = 0,
                         SLOT_QUEUED = 1,
                         SLOT_DONE = 2 };
    struct BulkSlot {
        uint32_t block = NO_BLOCK;
        uint32_t startFrame = 0;
        int state = SLOT_EMPTY;
        std::vector<uint8_t> comp;
        std::vector<uint8_t> out;
        size_t outSize = 0;
    };

    virtual bool bulkReadActive() override {
        if (!m_bulkConfigured) {
            bulkConfigure();
        }
        return m_bulkWorkers > 0;
    }
    void bulkConfigure() {
        m_bulkConfigured = true;
        if (m_file->getReadPattern() != FSEQFile::ReadPattern::Bulk) {
            return;
        }
        if (m_file->m_frameOffsets.size() < 3) {
            return; // one real block at most - nothing to overlap
        }
        unsigned int hw = std::thread::hardware_concurrency();
        if (hw <= 1) {
            // Nothing to win: decompressing a block on "another" core that does
            // not exist just buys a thread and some context switches.  Measured
            // as a wash on a single core BeagleBone, so stay on the simpler path.
            return;
        }
        // Size a slot from the largest block the file actually contains.  The
        // uncompressed side comes from the frame counts in the header and can
        // never be inferred from the compressed size: pixel data routinely
        // expands 10:1 and an all-black block far more.  Each slot also keeps
        // the compressed bytes it read, and neither buffer ever shrinks, so
        // both count against the budget.
        uint32_t maxFramesPerBlock = 0;
        uint64_t maxCompBytes = 0;
        for (size_t i = 0; i + 1 < m_file->m_frameOffsets.size(); i++) {
            uint32_t end = m_file->m_frameOffsets[i + 1].first;
            if (end > m_file->getNumFrames()) {
                end = m_file->getNumFrames();
            }
            uint32_t start = m_file->m_frameOffsets[i].first;
            if (end > start && (end - start) > maxFramesPerBlock) {
                maxFramesPerBlock = end - start;
            }
            uint64_t comp = blockLength(i);
            if (comp > maxCompBytes) {
                maxCompBytes = comp;
            }
        }
        uint64_t slotBytes = (uint64_t)maxFramesPerBlock * m_file->getChannelCount() + maxCompBytes;
        if (maxFramesPerBlock == 0 || slotBytes == 0) {
            return;
        }
        // The window is (workers + 1) slots.  If even two blow the budget - a
        // legacy file with few, huge blocks - stay on the streaming path, which
        // only ever buffers one.
        if (slotBytes * 2 > BULK_INFLIGHT_BYTE_BUDGET) {
            LogDebug(VB_SEQUENCE, "  Bulk read declined: %" PRIu64 " bytes per block exceeds the budget.\n", slotBytes);
            return;
        }
        uint64_t byBudget = (BULK_INFLIGHT_BYTE_BUDGET / slotBytes) - 1;
        uint64_t workers = hw < byBudget ? hw : byBudget;
        if (workers < 1) {
            workers = 1;
        }
        m_bulkWorkers = (int)workers;
        m_bulkSlots.resize(m_bulkWorkers + 1);
        for (int i = 0; i < m_bulkWorkers; i++) {
            m_bulkPool.emplace_back([this]() { bulkWorker(); });
        }
        LogDebug(VB_SEQUENCE, "  Bulk read: %d workers, %" PRIu64 " bytes per block.\n", m_bulkWorkers, slotBytes);
    }
    void bulkWorker() {
        SetThreadName("FSEQBulkDecomp");
        // One decompression stream per worker, reused for every block it takes.
        ZSTD_DStream* dctx = ZSTD_createDStream();
        std::unique_lock<std::mutex> lk(m_bulkMutex);
        while (true) {
            m_bulkWork.wait(lk, [this]() { return m_bulkStop || !m_bulkQueue.empty(); });
            if (m_bulkStop) {
                break;
            }
            uint32_t si = m_bulkQueue.front();
            m_bulkQueue.pop_front();
            BulkSlot& s = m_bulkSlots[si];
            size_t outSize = s.outSize;
            lk.unlock();

            // A block's byte range can hold more than one zstd frame, so this
            // decompresses as a stream and stops once the frames the block
            // contributes are out.  One-shot ZSTD_decompress would instead
            // insist on room for every concatenated frame in the range.
            ZSTD_initDStream(dctx);
            ZSTD_inBuffer_s in = { s.comp.data(), s.comp.size(), 0 };
            ZSTD_outBuffer_s out = { s.out.data(), outSize, 0 };
            while (out.pos < outSize && in.pos < in.size) {
                size_t r = ZSTD_decompressStream(dctx, &out, &in);
                if (ZSTD_isError(r)) {
                    LogErr(VB_SEQUENCE, "Failed to decompress block %d: %s\n", (int)s.block, ZSTD_getErrorName(r));
                    break;
                }
                if (r == 0 && out.pos < outSize && in.pos < in.size) {
                    ZSTD_initDStream(dctx); // on to the next concatenated frame
                }
            }
            if (out.pos < outSize) {
                // Leave no stale bytes from whatever block used this slot last.
                memset(&s.out[out.pos], 0, outSize - out.pos);
            }

            lk.lock();
            s.state = SLOT_DONE;
            m_bulkDone.notify_all();
        }
        ZSTD_freeDStream(dctx);
    }
    void bulkShutdown() {
        if (m_bulkPool.empty()) {
            return;
        }
        {
            std::unique_lock<std::mutex> lk(m_bulkMutex);
            m_bulkStop = true;
            m_bulkWork.notify_all();
        }
        for (auto& t : m_bulkPool) {
            if (t.joinable()) {
                t.join();
            }
        }
        m_bulkPool.clear();
    }
    // Reads the block's compressed bytes here on the calling thread, then hands
    // the decompression to the pool.
    void bulkDispatch(uint32_t block) {
        uint32_t si = block % m_bulkSlots.size();
        {
            std::unique_lock<std::mutex> lk(m_bulkMutex);
            m_bulkDone.wait(lk, [this, si]() { return m_bulkSlots[si].state == SLOT_EMPTY; });
        }
        BulkSlot& s = m_bulkSlots[si];
        s.block = block;
        s.startFrame = m_file->m_frameOffsets[block].first;
        uint32_t endFrame = m_file->m_frameOffsets[block + 1].first;
        if (endFrame > m_file->getNumFrames()) {
            endFrame = m_file->getNumFrames();
        }
        uint32_t frames = endFrame > s.startFrame ? endFrame - s.startFrame : 0;
        s.outSize = (size_t)frames * m_file->getChannelCount();
        if (s.out.size() < s.outSize) {
            s.out.resize(s.outSize);
        }

        uint64_t offset = m_file->m_frameOffsets[block].second;
        uint64_t len = blockLength(block);
        s.comp.resize(len);
        seek(offset, SEEK_SET);
        uint64_t bread = read(s.comp.data(), len);
        if (bread != len) {
            LogErr(VB_SEQUENCE, "Failed to read block %d!  Needed %" PRIu64 " but read %" PRIu64 "\n", (int)block, len, bread);
            s.comp.resize(bread);
        }

        std::unique_lock<std::mutex> lk(m_bulkMutex);
        s.state = SLOT_QUEUED;
        m_bulkQueue.push_back(si);
        m_bulkWork.notify_one();
    }
    // A block that was dispatched but skipped over may still be mid-decompress,
    // so wait for the worker to drop it before handing its buffers back out.
    void bulkRelease(uint32_t block) {
        uint32_t si = block % m_bulkSlots.size();
        std::unique_lock<std::mutex> lk(m_bulkMutex);
        if (m_bulkSlots[si].block != block) {
            return;
        }
        m_bulkDone.wait(lk, [this, si]() { return m_bulkSlots[si].state != SLOT_QUEUED; });
        m_bulkSlots[si].state = SLOT_EMPTY;
        m_bulkSlots[si].block = NO_BLOCK;
        m_bulkDone.notify_all();
    }
    void bulkDrain() {
        std::unique_lock<std::mutex> lk(m_bulkMutex);
        for (auto& s : m_bulkSlots) {
            m_bulkDone.wait(lk, [&s]() { return s.state != SLOT_QUEUED; });
            s.state = SLOT_EMPTY;
            s.block = NO_BLOCK;
        }
        m_bulkCurBlock = NO_BLOCK;
    }
    BulkSlot* bulkGetBlock(uint32_t block) {
        uint32_t maxBlock = m_file->m_frameOffsets.size() - 1;
        if (block >= maxBlock) {
            return nullptr;
        }
        if (block == m_bulkCurBlock) {
            return &m_bulkSlots[block % m_bulkSlots.size()]; // still held - no locking
        }
        if (block < m_bulkWindowStart || block > m_bulkNextDispatch) {
            bulkDrain(); // seek outside the window: restart the pipeline here
            m_bulkWindowStart = m_bulkNextDispatch = block;
        }
        while (m_bulkWindowStart < block) {
            bulkRelease(m_bulkWindowStart);
            m_bulkWindowStart++;
        }
        uint64_t limit = (uint64_t)block + m_bulkSlots.size();
        if (limit > maxBlock) {
            limit = maxBlock;
        }
        while (m_bulkNextDispatch < limit) {
            bulkDispatch(m_bulkNextDispatch++);
        }
        uint32_t si = block % m_bulkSlots.size();
        std::unique_lock<std::mutex> lk(m_bulkMutex);
        m_bulkDone.wait(lk, [this, si, block]() { return m_bulkSlots[si].state == SLOT_DONE && m_bulkSlots[si].block == block; });
        m_bulkCurBlock = block;
        return &m_bulkSlots[si];
    }
    FrameData* getFrameBulk(uint32_t frame) {
        // Resume from the block already in hand - a bulk caller walks the frames
        // in order, so this is almost always either that block or the next one.
        uint32_t block = m_bulkCurBlock;
        if (block == NO_BLOCK || frame < m_file->m_frameOffsets[block].first) {
            block = 0;
        }
        while (block + 1 < m_file->m_frameOffsets.size() && frame >= m_file->m_frameOffsets[block + 1].first) {
            block++;
        }
        BulkSlot* b = bulkGetBlock(block);
        UncompressedFrameData* data = new UncompressedFrameData(frame, readContext());
        if (!frameBufferAllocated(data, frame, m_file->m_dataBlockSize)) {
            return data;
        }
        if (b == nullptr) {
            LogErr(VB_SEQUENCE, "Failed to get block %d for frame %d\n", (int)block, (int)frame);
            data->blank();
            return data;
        }
        uint64_t fidx = (uint64_t)(frame - b->startFrame) * m_file->getChannelCount();
        if ((fidx + m_file->getChannelCount()) > b->outSize) {
            LogErr(VB_SEQUENCE, "Frame %d falls outside block %d\n", (int)frame, (int)block);
            data->blank();
            return data;
        }
        const uint8_t* fdata = b->out.data();
        if (!m_file->m_sparseRanges.empty()) {
            memcpy(data->m_data, &fdata[fidx], m_file->getChannelCount());
            data->blank(m_file->getChannelCount());
        } else {
            uint32_t sz = 0;
            // read the ranges into the buffer
            for (auto& rng : data->m_ranges) {
                if (rng.first < m_file->getChannelCount()) {
                    uint64_t start = fidx + rng.first;
                    memcpy(&data->m_data[sz], &fdata[start], rng.second);
                    sz += rng.second;
                }
            }
            data->blank(sz);
        }
        return data;
    }

    virtual FrameData* getFrame(uint32_t frame) override {
        if (!m_bulkConfigured) {
            bulkConfigure();
        }
        if (m_bulkWorkers > 0) {
            return getFrameBulk(frame);
        }
        if ((m_curBlock + 1) >= m_file->m_frameOffsets.size() || (frame < m_file->m_frameOffsets[m_curBlock].first) || (frame >= m_file->m_frameOffsets[m_curBlock + 1].first)) {
            // frame is not in the current block
            m_curBlock = findBlockForFrame(frame);
            if (m_dctx == nullptr) {
                m_dctx = ZSTD_createDStream();
            }
            ZSTD_initDStream(m_dctx);

            m_inBuffer.pos = 0;
            m_inBuffer.size = blockLength(m_curBlock);

            m_inBuffer.src = getBlock(m_curBlock);

            if (m_curBlock < m_file->m_frameOffsets.size() - 2) {
                // let the kernel know that we'll likely need the next block in the near future
                preloadBlock(m_curBlock + 1);
            }
            uint32_t blockEnd = m_file->m_frameOffsets[m_curBlock + 1].first > m_file->getNumFrames() ? m_file->getNumFrames() : m_file->m_frameOffsets[m_curBlock + 1].first;
            uint32_t blockStart = m_file->m_frameOffsets[m_curBlock].first;
            m_framesPerBlock = blockEnd > blockStart ? blockEnd - blockStart : 0;
            uint64_t needed = (uint64_t)m_framesPerBlock * m_file->getChannelCount();
            if (needed > m_outBufferCapacity) {
                free(m_outBuffer.dst);
                m_outBuffer.dst = malloc(needed);
                m_outBufferCapacity = m_outBuffer.dst ? needed : 0;
            }
            m_outBuffer.size = 0;
            m_outBuffer.pos = 0;
            m_curFrameInBlock = 0;
        }
        UncompressedFrameData* data = new UncompressedFrameData(frame, readContext());
        if (!frameBufferAllocated(data, frame, m_file->m_dataBlockSize)) {
            return data;
        }

        uint32_t blockStart = m_file->m_frameOffsets[m_curBlock].first;
        uint64_t frameEnd = frame < blockStart ? 0 : ((uint64_t)(frame - blockStart) + 1) * m_file->getChannelCount();
        if (m_outBuffer.dst == nullptr || frame < blockStart || frameEnd > m_outBufferCapacity) {
            // The block table did not put this frame where it said it would, or
            // the buffer for the block could not be allocated.  Either way the
            // frame lies outside the decompressed block, which is what the old
            // "fidx < 0" test here was reaching for - but fidx is unsigned, so
            // it could never fire, and the read ran off the buffer instead.
            LogErr(VB_SEQUENCE, "Frame %d is not within block %d (frames %d to %d).  Aborting frame load.\n",
                   (int)frame, (int)m_curBlock, (int)blockStart, (int)(blockStart + m_framesPerBlock));
            data->blank();
            return data;
        }
        uint32_t frameInBlock = frame - blockStart;
        if (frameInBlock >= m_curFrameInBlock) {
            m_outBuffer.size = frameEnd;
            size_t zr = 0;
            // One call stops at the end of a zstd frame, and a block can hold
            // several, so go on until this frame is out or the input runs out.
            while (m_outBuffer.pos < frameEnd) {
                size_t outPos = m_outBuffer.pos;
                size_t inPos = m_inBuffer.pos;
                zr = ZSTD_decompressStream(m_dctx, &m_outBuffer, &m_inBuffer);
                if (ZSTD_isError(zr) || (m_outBuffer.pos == outPos && m_inBuffer.pos == inPos)) {
                    break;
                }
            }
            if (ZSTD_isError(zr) || m_outBuffer.pos < frameEnd) {
                // The stream is unusable after an error (zstd.h), so don't feed
                // it again: blank the rest of the block and treat every frame
                // in it as decoded.  The next block re-initializes the stream.
                // The same goes for a block whose data runs out early (a cut
                // file): the buffer still holds the block before.
                if (ZSTD_isError(zr)) {
                    LogErr(VB_SEQUENCE, "Corrupt compressed data in sequence block %d at frame %d: %s\n",
                           (int)m_curBlock, (int)frame, ZSTD_getErrorName(zr));
                } else {
                    LogErr(VB_SEQUENCE, "The compressed data of sequence block %d ends early, at frame %d\n",
                           (int)m_curBlock, (int)frame);
                }
                uint64_t blockBytes = (uint64_t)m_framesPerBlock * m_file->getChannelCount();
                if (m_outBuffer.pos < blockBytes) {
                    memset((uint8_t*)m_outBuffer.dst + m_outBuffer.pos, 0, blockBytes - m_outBuffer.pos);
                }
                m_curFrameInBlock = m_framesPerBlock;
            } else {
                m_curFrameInBlock = frameInBlock + 1;
            }
        }

        uint64_t fidx = (uint64_t)frameInBlock * m_file->getChannelCount();
        uint8_t* fdata = (uint8_t*)m_outBuffer.dst;

        if (!m_file->m_sparseRanges.empty()) {
            memcpy(data->m_data, &fdata[fidx], m_file->getChannelCount());
            data->blank(m_file->getChannelCount());
        } else {
            uint32_t sz = 0;
            // read the ranges into the buffer
            for (auto& rng : data->m_ranges) {
                if (rng.first < m_file->getChannelCount()) {
                    uint64_t start = fidx + rng.first;
                    memcpy(&data->m_data[sz], &fdata[start], rng.second);
                    sz += rng.second;
                }
            }
            data->blank(sz);
        }
        return data;
    }
    // Feeds all of `input` to the stream.  A zstd error consumes nothing and
    // leaves the stream unusable, so stop on one rather than spin forever.
    void compressData(ZSTD_CStream* m_cctx, ZSTD_inBuffer_s& input, ZSTD_outBuffer_s& output) {
        while (input.pos < input.size) {
            if (output.pos > V2FSEQ_OUT_BUFFER_FLUSH_SIZE) {
                write(output.dst, output.pos);
                output.pos = 0;
            }
            size_t zr = ZSTD_compressStream2(m_cctx, &output, &input, ZSTD_e_continue);
            if (ZSTD_isError(zr)) {
                LogErr(VB_SEQUENCE, "zstd could not compress sequence block %d: %s\n", (int)m_curBlock, ZSTD_getErrorName(zr));
                return;
            }
        }
    }
    // Ends the current zstd frame.  ZSTD_compressStream2 returns the bytes
    // still to flush, but its error codes are also non-zero, so an unchecked
    // "> 0" loop never terminates on an error.
    void endBlock() {
        ZSTD_inBuffer_s input = {
            0, 0, 0
        };
        size_t zr;
        while ((zr = ZSTD_compressStream2(m_cctx, &m_outBuffer, &input, ZSTD_e_end)) > 0) {
            if (ZSTD_isError(zr)) {
                LogErr(VB_SEQUENCE, "zstd could not finish sequence block %d: %s\n", (int)m_curBlock, ZSTD_getErrorName(zr));
                break;
            }
            write(m_outBuffer.dst, m_outBuffer.pos);
            m_outBuffer.pos = 0;
        }
        write(m_outBuffer.dst, m_outBuffer.pos);
        m_outBuffer.pos = 0;
    }
    virtual void addFrame(uint32_t frame, const uint8_t* data) override {
        if (m_cctx == nullptr) {
            m_cctx = ZSTD_createCStream();
        }
        if (m_outBuffer.dst == nullptr) {
            m_outBuffer.dst = malloc(V2OutBufferSize());
            if (m_outBuffer.dst == nullptr) {
                LogErr(VB_SEQUENCE, "Could not allocate the %d byte zstd output buffer\n", V2OutBufferSize());
                return;
            }
            m_outBuffer.size = V2OutBufferSize();
            m_outBufferCapacity = m_outBuffer.size;
            m_outBuffer.pos = 0;
        }
        if (m_curFrameInBlock == 0) {
            uint64_t offset = tell();
            // LogDebug(VB_SEQUENCE, "  Preparing to create a compressed block of data starting at frame %d, offset  %" PRIu64 ".\n", frame, offset);
            m_file->m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(frame, offset));
            int clevel = m_file->m_compressionLevel == -99 ? 2 : m_file->m_compressionLevel;
            if (clevel < -25 || clevel > 25) {
                clevel = 2;
            }
            if (frame == 0 && (ZSTD_versionNumber() > 10305)) {
                // first frame needs to be grabbed as fast as possible
                // or remotes may be off by a few frames at start.  Thus,
                // if using recent zstd, we'll use the negative levels
                // for the first block so the decompression can
                // be as fast as possible
                clevel = -10;
            }
            if (ZSTD_versionNumber() <= 10305 && clevel < 0) {
                clevel = 0;
            }
            ZSTD_initCStream(m_cctx, clevel);
        }

        uint8_t* curData = (uint8_t*)data;
        if (m_file->m_sparseRanges.empty()) {
            uint64_t toCompress = m_file->getChannelCount();
            if (toCompress > MAX_CHANNEL_SPACE) {
                toCompress = MAX_CHANNEL_SPACE;
            }
            ZSTD_inBuffer_s input = {
                curData,
                (size_t)toCompress,
                0
            };
            compressData(m_cctx, input, m_outBuffer);
        } else {
            for (auto& a : m_file->m_sparseRanges) {
                if ((uint64_t)a.first >= MAX_CHANNEL_SPACE) {
                    continue;
                }
                uint64_t len = a.second;
                if ((uint64_t)a.first + len > MAX_CHANNEL_SPACE) {
                    len = MAX_CHANNEL_SPACE - a.first;
                }
                ZSTD_inBuffer_s input = {
                    &curData[a.first],
                    (size_t)len,
                    0
                };
                compressData(m_cctx, input, m_outBuffer);
            }
        }

        if (m_outBuffer.pos > V2FSEQ_OUT_BUFFER_FLUSH_SIZE) {
            // buffer is getting full, better flush it
            write(m_outBuffer.dst, m_outBuffer.pos);
            m_outBuffer.pos = 0;
        }

        m_curFrameInBlock++;
        // if we hit the max per block OR we're in the first block and hit frame #10
        // we'll start a new block.  We want the first block to be small so startup is
        // quicker and we can get the first few frames as fast as possible.
        if ((m_curBlock == 0 && m_curFrameInBlock == 10) || (m_curFrameInBlock >= m_framesPerBlock && m_file->m_frameOffsets.size() < m_maxBlocks)) {
            endBlock();
            // LogDebug(VB_SEQUENCE, "  Finalized block of data ending at frame %d.  Frames in block: %d.\n", frame, m_curFrameInBlock);
            m_curFrameInBlock = 0;
            m_curBlock++;
        }
    }
    virtual void finalize() override {
        if (m_curFrameInBlock) {
            endBlock();
            LogDebug(VB_SEQUENCE, "  Finalized last block of data.  Frames in block: %d.\n", m_curFrameInBlock);
            m_curFrameInBlock = 0;
            m_curBlock++;
        }
        V2CompressedHandler::finalize();
    }

    ZSTD_CCtx* m_cctx = nullptr;
    ZSTD_DStream* m_dctx = nullptr;

    // Block-parallel read state (see bulkConfigure).  m_bulkWorkers == 0 selects
    // the serial streaming path, which is what ReadPattern::Streaming - the
    // default, and all playback - always gets.
    bool m_bulkConfigured = false;
    int m_bulkWorkers = 0;
    std::vector<BulkSlot> m_bulkSlots;
    std::vector<std::thread> m_bulkPool;
    std::deque<uint32_t> m_bulkQueue; // slot indices waiting to be decompressed
    std::mutex m_bulkMutex;
    std::condition_variable m_bulkWork; // wakes the workers
    std::condition_variable m_bulkDone; // wakes the caller
    bool m_bulkStop = false;
    uint32_t m_bulkNextDispatch = 0;
    uint32_t m_bulkWindowStart = 0;
    uint32_t m_bulkCurBlock = NO_BLOCK;
    ZSTD_outBuffer_s m_outBuffer;
    ZSTD_inBuffer_s m_inBuffer;
    // What m_outBuffer.dst can actually hold.  m_outBuffer.size is the limit
    // handed to zstd for one frame and moves with every frame read, so it
    // cannot answer "does this fit".
    size_t m_outBufferCapacity = 0;
};
#endif

#ifndef NO_ZLIB
class V2ZLIBCompressionHandler : public V2CompressedHandler {
public:
    V2ZLIBCompressionHandler(V2FSEQFile* f) :
        V2CompressedHandler(f),
        m_stream(nullptr),
        m_outBuffer(nullptr),
        m_inBuffer(nullptr) {
    }
    virtual ~V2ZLIBCompressionHandler() {
        if (m_outBuffer) {
            free(m_outBuffer);
        }
        // Only a writer still holds a stream here: the read side ends and
        // frees its inflate stream after every block. The writer's last
        // block was finished by finalize() but its deflate state never ended.
        if (m_stream) {
            deflateEnd(m_stream);
            free(m_stream);
        }
    }
    virtual uint8_t getCompressionType() override { return 2; }
    virtual std::string GetType() const override { return "Compressed ZLIB"; }

    virtual FrameData* getFrame(uint32_t frame) override {
        if ((m_curBlock + 1) >= m_file->m_frameOffsets.size() || (frame < m_file->m_frameOffsets[m_curBlock].first) || (frame >= m_file->m_frameOffsets[m_curBlock + 1].first)) {
            // frame is not in the current block
            m_curBlock = findBlockForFrame(frame);

            uint64_t len = blockLength(m_curBlock);
            m_inBuffer = getBlock(m_curBlock);

            if (m_curBlock < m_file->m_frameOffsets.size() - 2) {
                // let the kernel know that we'll likely need the next block in the near future
                preloadBlock(m_curBlock + 1);
            }

            if (m_stream == nullptr) {
                m_stream = (z_stream*)calloc(1, sizeof(z_stream));
                m_stream->next_in = m_inBuffer;
                m_stream->avail_in = len;
                inflateInit(m_stream);
            }
            if (m_outBuffer != nullptr) {
                free(m_outBuffer);
            }
            uint32_t blockEnd = m_file->m_frameOffsets[m_curBlock + 1].first > m_file->getNumFrames() ? m_file->getNumFrames() : m_file->m_frameOffsets[m_curBlock + 1].first;
            uint32_t blockStart = m_file->m_frameOffsets[m_curBlock].first;
            uint32_t numFrames = blockEnd > blockStart ? blockEnd - blockStart : 0;
            uint64_t outsize = (uint64_t)numFrames * m_file->getChannelCount();
            m_outBuffer = outsize ? (uint8_t*)malloc(outsize) : nullptr;
            m_outBufferSize = m_outBuffer ? outsize : 0;
            m_stream->next_out = m_outBuffer;
            m_stream->avail_out = m_outBufferSize;

            if (m_outBuffer != nullptr) {
                int zr = inflate(m_stream, Z_SYNC_FLUSH);
                uint64_t got = m_stream->next_out - m_outBuffer;
                if (got < m_outBufferSize) {
                    // Corrupt or cut short: what wasn't decoded is dark, not
                    // whatever malloc returned.
                    int badFrame = blockStart + got / m_file->getChannelCount();
                    if (zr == Z_OK || zr == Z_BUF_ERROR || zr == Z_STREAM_END) {
                        LogErr(VB_SEQUENCE, "The compressed data of sequence block %d ends early, at frame %d\n",
                               (int)m_curBlock, badFrame);
                    } else {
                        LogErr(VB_SEQUENCE, "Corrupt compressed data in sequence block %d at frame %d: %s\n",
                               (int)m_curBlock, badFrame, m_stream->msg ? m_stream->msg : zError(zr));
                    }
                    memset(m_outBuffer + got, 0, m_outBufferSize - got);
                }
            }
            inflateEnd(m_stream);
            free(m_stream);
            m_stream = nullptr;
        }
        UncompressedFrameData* data = new UncompressedFrameData(frame, readContext());
        if (!frameBufferAllocated(data, frame, m_file->m_dataBlockSize)) {
            return data;
        }

        uint32_t blockStart = m_file->m_frameOffsets[m_curBlock].first;
        uint64_t frameEnd = frame < blockStart ? 0 : ((uint64_t)(frame - blockStart) + 1) * m_file->getChannelCount();
        if (m_outBuffer == nullptr || frame < blockStart || frameEnd > m_outBufferSize) {
            // see the matching check in the ZSTD handler - the block table can
            // put this frame outside the block it selected
            LogErr(VB_SEQUENCE, "Frame %d is not within block %d (starts at frame %d).  Aborting frame load.\n",
                   (int)frame, (int)m_curBlock, (int)blockStart);
            data->blank();
            return data;
        }
        uint64_t fidx = (uint64_t)(frame - blockStart) * m_file->getChannelCount();
        uint8_t* fdata = (uint8_t*)m_outBuffer;
        if (!m_file->m_sparseRanges.empty()) {
            memcpy(data->m_data, &fdata[fidx], m_file->getChannelCount());
            data->blank(m_file->getChannelCount());
        } else {
            uint32_t sz = 0;
            // read the ranges into the buffer
            for (auto& rng : data->m_ranges) {
                if (rng.first < m_file->getChannelCount()) {
                    memcpy(&data->m_data[sz], &fdata[fidx + rng.first], rng.second);
                    sz += rng.second;
                }
            }
            data->blank(sz);
        }
        return data;
    }
    // One deflate() call stops once the output buffer is full, leaving the
    // rest of the input unconsumed; the next caller then points next_in
    // somewhere else and that remainder is silently dropped.  Keep going,
    // flushing as needed, until all of it has been taken.
    void deflateInput(uint8_t* in, uint32_t len) {
        m_stream->next_in = in;
        m_stream->avail_in = len;
        while (m_stream->avail_in > 0) {
            if (m_stream->avail_out == 0) {
                write(m_outBuffer, V2OutBufferSize());
                m_stream->next_out = m_outBuffer;
                m_stream->avail_out = V2OutBufferSize();
            }
            int zr = deflate(m_stream, Z_NO_FLUSH);
            if (zr != Z_OK) {
                LogErr(VB_SEQUENCE, "zlib could not compress sequence block %d: %d\n", (int)m_curBlock, zr);
                break;
            }
        }
    }
    virtual void addFrame(uint32_t frame, const uint8_t* data) override {
        if (m_outBuffer == nullptr) {
            m_outBuffer = (uint8_t*)malloc(V2OutBufferSize());
        }
        if (m_stream == nullptr) {
            m_stream = (z_stream*)calloc(1, sizeof(z_stream));
        }
        if (m_curFrameInBlock == 0) {
            uint64_t offset = tell();
            m_file->m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(frame, offset));
            deflateEnd(m_stream);
            memset(m_stream, 0, sizeof(z_stream));
        }
        if (m_curFrameInBlock == 0) {
            int clevel = m_file->m_compressionLevel == -99 ? 3 : m_file->m_compressionLevel;
            if (clevel < 0 || clevel > 9) {
                clevel = 3;
            }
            deflateInit(m_stream, clevel);
            m_stream->next_out = m_outBuffer;
            m_stream->avail_out = V2OutBufferSize();
        }

        uint8_t* curData = (uint8_t*)data;
        if (m_file->m_sparseRanges.empty()) {
            uint64_t toCompress = m_file->getChannelCount();
            if (toCompress > MAX_CHANNEL_SPACE) {
                toCompress = MAX_CHANNEL_SPACE;
            }
            deflateInput(curData, (uint32_t)toCompress);
        } else {
            for (auto& a : m_file->m_sparseRanges) {
                if ((uint64_t)a.first >= MAX_CHANNEL_SPACE) {
                    continue;
                }
                uint64_t len = a.second;
                if ((uint64_t)a.first + len > MAX_CHANNEL_SPACE) {
                    len = MAX_CHANNEL_SPACE - a.first;
                }
                deflateInput(&curData[a.first], (uint32_t)len);
            }
        }
        if (m_stream->avail_out < (V2OutBufferSize() - V2FSEQ_OUT_BUFFER_FLUSH_SIZE)) {
            // buffer is getting full, better flush it
            uint64_t sz = V2OutBufferSize();
            sz -= m_stream->avail_out;
            write(m_outBuffer, sz);
            m_stream->next_out = m_outBuffer;
            m_stream->avail_out = V2OutBufferSize();
        }
        m_curFrameInBlock++;
        // if we hit the max per block OR we're in the first block and hit frame #10
        // we'll start a new block.  We want the first block to be small so startup is
        // quicker and we can get the first few frames as fast as possible.
        if ((m_curBlock == 0 && m_curFrameInBlock == 10) || (m_curFrameInBlock == m_framesPerBlock && m_file->m_frameOffsets.size() < m_maxBlocks)) {
            int zr;
            while ((zr = deflate(m_stream, Z_FINISH)) != Z_STREAM_END) {
                if (zr != Z_OK) {
                    LogErr(VB_SEQUENCE, "zlib could not finish sequence block %d: %d\n", (int)m_curBlock, zr);
                    break;
                }
                uint64_t sz = V2OutBufferSize();
                sz -= m_stream->avail_out;
                write(m_outBuffer, sz);
                m_stream->next_out = m_outBuffer;
                m_stream->avail_out = V2OutBufferSize();
            }
            uint64_t sz = V2OutBufferSize();
            sz -= m_stream->avail_out;
            write(m_outBuffer, sz);
            m_stream->next_out = m_outBuffer;
            m_stream->avail_out = V2OutBufferSize();

            m_curFrameInBlock = 0;
            m_curBlock++;
        }
    }
    virtual void finalize() override {
        if (m_curFrameInBlock) {
            int zr;
            while ((zr = deflate(m_stream, Z_FINISH)) != Z_STREAM_END) {
                if (zr != Z_OK) {
                    LogErr(VB_SEQUENCE, "zlib could not finish sequence block %d: %d\n", (int)m_curBlock, zr);
                    break;
                }
                uint64_t sz = V2OutBufferSize();
                sz -= m_stream->avail_out;
                write(m_outBuffer, sz);
                m_stream->next_out = m_outBuffer;
                m_stream->avail_out = V2OutBufferSize();
            }
            uint64_t sz = V2OutBufferSize();
            sz -= m_stream->avail_out;
            write(m_outBuffer, sz);
            m_stream->next_out = m_outBuffer;
            m_stream->avail_out = V2OutBufferSize();

            m_curFrameInBlock = 0;
            m_curBlock++;
        }
        V2CompressedHandler::finalize();
    }

    z_stream* m_stream;
    uint8_t* m_outBuffer;
    // bytes m_outBuffer can hold on the read side (0 when it holds the fixed
    // size write buffer, which the read path never touches)
    uint64_t m_outBufferSize = 0;
    uint8_t* m_inBuffer;
};
#endif

void V2FSEQFile::createHandler() {
    switch (m_compressionType) {
    case CompressionType::none:
        m_handler = new V2NoneCompressionHandler(this);
        break;
    case CompressionType::zstd:
#ifdef NO_ZSTD
        LogErr(VB_ALL, "No support for zstd compression");
#else
        m_handler = new V2ZSTDCompressionHandler(this);
#endif
        break;
    case CompressionType::zlib:
#ifdef NO_ZLIB
        LogErr(VB_ALL, "No support for zlib compression");
#else
        m_handler = new V2ZLIBCompressionHandler(this);
#endif
        break;
    }
    if (m_handler == nullptr) {
        LogDebug(VB_SEQUENCE, "Creating a default none compression handler. %d", (int)m_compressionType);
        m_handler = new V2NoneCompressionHandler(this);
    }
}

V2FSEQFile::V2FSEQFile(const std::string& fn, CompressionType ct, int cl) :
    FSEQFile(fn),
    m_compressionType(ct),
    m_compressionLevel(cl),
    m_handler(nullptr),
    m_allowExtendedBlocks(false) {
    m_seqVersionMajor = V2FSEQ_MAJOR_VERSION;
    m_seqVersionMinor = V2FSEQ_MINOR_VERSION;

    createHandler();
}
void V2FSEQFile::fitSparseRangesToHeader(std::vector<std::pair<uint32_t, uint32_t>>& ranges) {
    if (ranges.size() <= 255) {
        return;
    }
    std::sort(ranges.begin(), ranges.end());
    while (ranges.size() > 255) {
        size_t best = 1;
        uint32_t bestGap = UINT32_MAX;
        for (size_t i = 1; i < ranges.size(); ++i) {
            uint32_t prevEnd = ranges[i - 1].first + ranges[i - 1].second;
            uint32_t gap = ranges[i].first > prevEnd ? ranges[i].first - prevEnd : 0;
            if (gap < bestGap) {
                bestGap = gap;
                best = i;
            }
        }
        auto& prev = ranges[best - 1];
        uint32_t end = std::max(prev.first + prev.second, ranges[best].first + ranges[best].second);
        prev.second = end - prev.first;
        ranges.erase(ranges.begin() + best);
    }
}

void V2FSEQFile::writeHeader() {
    if (!m_sparseRanges.empty()) {
        // make sure the sparse ranges fit, and then
        // recalculate the channel count for in the fseq.
        // Clamp to channel space in 64-bit as well: addFrame() enforces the
        // same ceiling, so normalizing here keeps the header's packed count
        // (sum of lens) equal to the bytes each frame actually writes.
        // Without this, a clamped range would leave frames short and shift
        // every subsequent frame in the file.
        std::vector<std::pair<uint32_t, uint32_t>> newRanges;
        for (auto& a : m_sparseRanges) {
            uint64_t start = a.first;
            if (start >= MAX_CHANNEL_SPACE) {
                continue;
            }
            uint64_t len = a.second;
            if (start + len > MAX_CHANNEL_SPACE) {
                len = MAX_CHANNEL_SPACE - start;
            }
            if (start < m_seqChannelCount) {
                if (start + len > m_seqChannelCount) {
                    len = (uint64_t)m_seqChannelCount - start;
                }
                newRanges.push_back(std::pair<uint32_t, uint32_t>((uint32_t)start, (uint32_t)len));
            }
        }
        m_sparseRanges = newRanges;
        if (m_seqVersionMinor < 3) {
            fitSparseRangesToHeader(m_sparseRanges);
        }
        if (!m_sparseRanges.empty()) {
            m_seqChannelCount = 0;
            for (auto& a : m_sparseRanges) {
                m_seqChannelCount += a.second;
            }
        }
    } else if ((uint64_t)m_seqChannelCount > MAX_CHANNEL_SPACE) {
        // Dense output with a file-inflated count (see initializeFromFSEQ):
        // cap it so the header and the per-frame writes agree.
        m_seqChannelCount = (uint32_t)MAX_CHANNEL_SPACE;
    }

    // Additional file format documentation available at:
    // https://github.com/FalconChristmas/fpp/blob/master/docs/FSEQ_Sequence_File_Format.txt#L17

    uint16_t maxBlocks = m_handler->computeMaxBlocks(m_allowExtendedBlocks ? 4095 : 255) & 0xFFF;

    // A table longer than the header can count goes whole into an 'SR' block.  The
    // header keeps the first 255 so readers that predate 'SR' still play those channels.
    std::erase_if(m_variableHeaders, [](const VariableHeader& vh) { return vh.code[0] == 'S' && vh.code[1] == 'R'; });
    size_t headerRanges = m_sparseRanges.size();
    if (headerRanges > 255) {
        headerRanges = 255;
        VariableHeader sr;
        sr.code[0] = 'S';
        sr.code[1] = 'R';
        sr.extendedData = true;
        sr.resizeData(m_sparseRanges.size() * V2FSEQ_SPARSE_RANGE_SIZE);
        auto& data = sr.getData();
        for (size_t i = 0; i < m_sparseRanges.size(); i++) {
            write3ByteUInt(&data[i * V2FSEQ_SPARSE_RANGE_SIZE], m_sparseRanges[i].first);
            write3ByteUInt(&data[i * V2FSEQ_SPARSE_RANGE_SIZE + 3], m_sparseRanges[i].second);
        }
        m_variableHeaders.push_back(sr);
    }

    // Compute headerSize to include the header, compression blocks and sparse ranges
    int headerSize = V2FSEQ_HEADER_SIZE;
    headerSize += maxBlocks * V2FSEQ_COMPRESSION_BLOCK_SIZE;
    headerSize += headerRanges * V2FSEQ_SPARSE_RANGE_SIZE;

    // Channel data offset is the headerSize plus size of variable headers
    // Round to a product of 4 for better memory alignment
    m_seqChanDataOffset = headerSize;
    uint64_t seqChanDataOffset2 = headerSize;
    for (auto& a : m_variableHeaders) {
        uint32_t sze = a.getDataLength() + FSEQ_VARIABLE_HEADER_SIZE;
        if (a.extendedData) {
            seqChanDataOffset2 += FSEQ_VARIABLE_HEADER_SIZE + 14;
            m_seqChanDataOffset += FSEQ_VARIABLE_HEADER_SIZE + 14;
        } else if (sze <= (14 + FSEQ_VARIABLE_HEADER_SIZE)) {
            // smaller than the extended data type so would never be output
            // as extended data
            m_seqChanDataOffset += sze;
            seqChanDataOffset2 += sze; // smaller than the shifted size
        } else {
            // could potentially be placed in the extended area if the header is too large
            // record both sizes to compare later
            m_seqChanDataOffset += sze;
            seqChanDataOffset2 += FSEQ_VARIABLE_HEADER_SIZE + 14; // 64bit offset into file, 32bit length, new 2byte code
        }
    }
    bool forceExtended = false;
    if (m_seqVersionMinor >= 2 && (m_seqChanDataOffset >= 0xFFFF)) {
        // beyond the byte header size.  The variable header data will need to be stored elsewhere
        m_seqChanDataOffset = seqChanDataOffset2;
        forceExtended = true;
    }
    m_seqChanDataOffset = roundTo4Internal(m_seqChanDataOffset);

    // Use m_seqChanDataOffset for buffer size to avoid additional writes or buffer allocations
    // It also comes pre-memory aligned to avoid adding padding
    // uint8_t header[m_seqChanDataOffset]; // MSW does not support non compile time constant array sizes
    uint8_t* header = (uint8_t*)malloc(m_seqChanDataOffset);
    memset(header, 0, m_seqChanDataOffset);

    // File identifier (PSEQ) - 4 bytes
    header[0] = 'P';
    header[1] = 'S';
    header[2] = 'E';
    header[3] = 'Q';

    // Channel data start offset - 2 bytes
    write2ByteUInt(&header[4], m_seqChanDataOffset);

    // File format version - 2 bytes
    // 2.3 only changes how the sparse ranges are stored, so a file that doesn't
    // need it is marked 2.2 and older readers take it without complaint.
    header[6] = (m_seqVersionMinor >= 3 && headerRanges == m_sparseRanges.size()) ? 2 : m_seqVersionMinor;
    header[7] = m_seqVersionMajor;

    // Computed header length - 2 bytes
    write2ByteUInt(&header[8], headerSize);
    // Channel count - 4 bytes
    write4ByteUInt(&header[10], m_seqChannelCount);
    // Number of frames - 4 bytes
    write4ByteUInt(&header[14], m_seqNumFrames);

    // Step time in milliseconds - 1 byte
    header[18] = m_seqStepTime;
    // Flags (unused & reserved, should be 0) - 1 byte
    header[19] = 0;
    // Compression type and upper 4 bits of max blocks- 1 byte
    header[20] = ((maxBlocks >> 4) & 0xF0) | m_handler->getCompressionType();
    // Number of blocks in compressed channel data (should be 0 if not compressed) - 1 byte, lower 8 bits
    header[21] = maxBlocks & 0xFF;
    // Number of ranges in sparse range index - 1 byte
    header[22] = headerRanges;
    // Flags (unused & reserved, should be 0) - 1 byte
    header[23] = 0;

    // Timestamp based UUID - 8 bytes
    if (m_uniqueId == 0) {
        m_uniqueId = GetTime();
    }
    memcpy(&header[24], &m_uniqueId, sizeof(m_uniqueId));

    int writePos = V2FSEQ_HEADER_SIZE;

    // Empty compression blocks are automatically added when calculating headerSize (see maxBlocks)
    // Their data is initialized to 0 by memset and computed later
    writePos += maxBlocks * V2FSEQ_COMPRESSION_BLOCK_SIZE;

    // Sparse ranges
    // 6 byte size (3 byte value + 3 byte value)
    for (size_t i = 0; i < headerRanges; i++) {
        write3ByteUInt(&header[writePos], m_sparseRanges[i].first);
        write3ByteUInt(&header[writePos + 3], m_sparseRanges[i].second);
        writePos += V2FSEQ_SPARSE_RANGE_SIZE;
    }

    // Variable headers
    // 4 byte size minimum (2 byte length + 2 byte code)
    int idx = 0;
    m_handler->m_variableHeaderOffsets.resize(m_variableHeaders.size());
    for (auto& a : m_variableHeaders) {
        uint32_t len = FSEQ_VARIABLE_HEADER_SIZE + a.getDataLength();
        bool doExtended = a.extendedData;
        if (!doExtended && forceExtended && len > 18) {
            // longer than the extended header and we need to save space
            doExtended = true;
        }
        if (doExtended) {
            len = 14 + FSEQ_VARIABLE_HEADER_SIZE;
        }
        write2ByteUInt(&header[writePos], len);
        writePos += 2;
        if (doExtended) {
            header[writePos] = 'E';
            header[writePos + 1] = 'D';
            writePos += 2;
        }
        header[writePos] = a.code[0];
        header[writePos + 1] = a.code[1];
        writePos += 2;
        if (doExtended) {
            memset(&header[writePos], 0, 8);
            m_handler->m_variableHeaderOffsets[idx] = writePos;
            writePos += 8; // file position
            write4ByteUInt(&header[writePos], a.getDataLength());
            writePos += 4;
        } else {
            auto& data = a.getData();
            m_handler->m_variableHeaderOffsets[idx] = 0;
            if (!data.empty()) {
                memcpy(&header[writePos], data.data(), data.size());
            }
            writePos += data.size();
        }
        ++idx;
    }

    // Validate final write position matches expected channel data offset
    if (roundTo4Internal(writePos) != m_seqChanDataOffset) {
        LogErr(VB_SEQUENCE, "Final write position (%d, roundTo4 = %d) does not match channel data offset (%d)! This means the header size failed to compute an accurate buffer size.\n", writePos, roundTo4Internal(writePos), m_seqChanDataOffset);
    }

    // Write full header at once
    // header buffer is sized to the value of m_seqChanDataOffset, which comes padded for memory alignment
    // If writePos extends past m_seqChanDataOffset (in error), writing m_seqChanDataOffset prevents data overflow
    write(header, m_seqChanDataOffset);

    free(header);

    LogDebug(VB_SEQUENCE, "Setup for writing v2 FSEQ\n");
    dumpInfo(true);
}

V2FSEQFile::V2FSEQFile(const std::string& fn, FILE* file, const std::vector<uint8_t>& header) :
    FSEQFile(fn, file, header),
    m_compressionType(none),
    m_handler(nullptr) {
    if (m_seqVersionMajor == 2 && m_seqVersionMinor > 3) {
        LogErr(VB_SEQUENCE, "Unknown minor version: %d.  FSEQ may not load properly.\n", m_seqVersionMinor);
    }

    if (header[0] == V1ESEQ_HEADER_IDENTIFIER) {
        m_compressionType = CompressionType::none;

        uint32_t modelStart = read4ByteUInt(&header[12]);
        uint32_t modelLen = read4ByteUInt(&header[16]);

        // ESEQ files use 1 based start channels, offset to start at 0
        m_sparseRanges.push_back(std::pair<uint32_t, uint32_t>(modelStart ? modelStart - 1 : modelStart, modelLen));
    } else {
        switch (header[20] & 0xF) {
        case 0:
            m_compressionType = CompressionType::none;
            break;
        case 1:
            m_compressionType = CompressionType::zstd;
            break;
        case 2:
            m_compressionType = CompressionType::zlib;
            break;
        default:
            LogErr(VB_SEQUENCE, "Unknown compression type: %d\n", (int)header[20]);
        }

        // readPos tracks the reader index for variable length data past the fixed header size
        // This is used to check for reader index overflows
        int readPos = V2FSEQ_HEADER_SIZE;

        // Read compression blocks
        // 8 byte size each (4 byte firstFrame + 4 byte length)
        // header[21] is the "max blocks count" field, lower 8 bits
        // header[20] & 0xF0 is the upper 4 bits, total 12 bits
        // for maximum of 4095 blocks
        uint64_t lastBlockOffset = m_seqChanDataOffset;
        uint32_t numBlocks = header[20];
        numBlocks &= 0xF0;
        numBlocks <<= 4;
        numBlocks |= header[21];

        // The block and sparse range counts are file data too; don't let them
        // walk readPos past the header buffer.
        if ((uint64_t)readPos + (uint64_t)numBlocks * V2FSEQ_COMPRESSION_BLOCK_SIZE > header.size()) {
            uint32_t fits = (header.size() - readPos) / V2FSEQ_COMPRESSION_BLOCK_SIZE;
            LogErr(VB_SEQUENCE, "FSEQ header claims %d compression blocks but only has room for %d.  File is truncated or corrupt.\n",
                   (int)numBlocks, (int)fits);
            numBlocks = fits;
        }

        uint32_t lastFirstFrame = 0;
        for (uint32_t i = 0; i < numBlocks; i++) {
            uint32_t firstFrame = read4ByteUInt(&header[readPos]);
            uint64_t length = read4ByteUInt(&header[readPos + 4]);

            if (length > 0) {
                // These start frames are file data.  Every reader indexes a
                // block as (frame - block start) and searches the table by
                // walking forward, so a table that is not in order - the
                // writer's own finalize() has seen files whose block table was
                // never filled in - drives that index off the front of the
                // decompressed block.  Hold the ordering here, where the table
                // is built, rather than at each of the places that trust it.
                if (firstFrame < lastFirstFrame || (m_frameOffsets.empty() && firstFrame != 0)) {
                    LogErr(VB_SEQUENCE, "FSEQ block %d claims to start at frame %d, out of order with the block before it at %d.  Block table is corrupt.\n",
                           (int)i, (int)firstFrame, (int)lastFirstFrame);
                    firstFrame = lastFirstFrame;
                }
                m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(firstFrame, lastBlockOffset));
                lastFirstFrame = firstFrame;
                lastBlockOffset += length;
            }

            readPos += V2FSEQ_COMPRESSION_BLOCK_SIZE;

            // Duplicated legacy behavior
            // Preloads up to [length] bytes starting at m_seqChanDataOffset
            // This pre-buffers the first compression block
            if (i == 0) {
                preload(m_seqChanDataOffset, length);
            }
        }

        // The block lengths read above sum to exactly the channel data, so once
        // every block has been seen lastBlockOffset is the end of the channel
        // data.  Anything the writer put after it (extended variable headers,
        // embedded files) is not part of any block.
        const bool haveBlocks = !m_frameOffsets.empty();
        uint64_t chanDataEnd = lastBlockOffset;

        if (m_compressionType == CompressionType::none) {
            // Push frame offsets that cover the entire file length given the channel data is effectively a single block
            // For uncompressed blocks, maxBlocks should always be 0 and m_frameOffsets initially empty
            m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(0, m_seqChanDataOffset));
        } else if (m_frameOffsets.size() == 0) {
            LogErr(VB_SEQUENCE, "FSEQ file corrupt: did not load any block references from header.\n");

            // File is flagged as compressed but no compression blocks were read
            // The file is likely corrupted, read the full channel data as a single block as a recovery attempt
            m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(0, m_seqChanDataOffset));
        }

        // Push a final frame offset that terminates the last block.  Without a
        // usable block table (uncompressed, or the corrupt-file recovery above)
        // fall back to the file size so the last block still covers the data.
        if (!haveBlocks || chanDataEnd > m_seqFileSize || chanDataEnd <= m_seqChanDataOffset) {
            chanDataEnd = m_seqFileSize;
        }
        // Every reader takes a block's length as the next block's offset minus
        // its own, so no block may start past the end of the data.  A table
        // claiming more bytes than the file holds -- truncated file, corrupt
        // table -- otherwise leaves the later blocks past chanDataEnd and their
        // lengths underflow to nearly 2^64.  Clamp here, where the table is
        // built, so the offsets are non-decreasing and bounded by the file for
        // every reader.
        bool clamped = false;
        for (auto& fo : m_frameOffsets) {
            if (fo.second > chanDataEnd) {
                fo.second = chanDataEnd;
                clamped = true;
            }
        }
        if (clamped) {
            LogErr(VB_SEQUENCE, "FSEQ block table runs past the end of the channel data (%" PRIu64 " bytes).  File is truncated or corrupt.\n",
                   chanDataEnd);
        }
        m_frameOffsets.push_back(std::pair<uint32_t, uint64_t>(getNumFrames() + 2, chanDataEnd));

        // Read sparse ranges
        // 6 byte size each (3 byte firstChannel + 3 byte length)
        // header[22] is the "sparse range count" field
        int numRanges = header[22];
        // Writers before 2.3 stored tables of more than 255 ranges with only the low
        // byte of the count.  Take the count implied by the header size (bytes 8-9) when
        // its low byte matches, the table fits in the header, and the ranges add up to
        // the channel count.
        int tableEnd = read2ByteUInt(&header[8]);
        if (tableEnd > readPos + numRanges * V2FSEQ_SPARSE_RANGE_SIZE && tableEnd <= (int)header.size() &&
            (tableEnd - readPos) % V2FSEQ_SPARSE_RANGE_SIZE == 0) {
            int fullRanges = (tableEnd - readPos) / V2FSEQ_SPARSE_RANGE_SIZE;
            uint64_t total = 0;
            for (int i = 0; i < fullRanges; i++) {
                total += read3ByteUInt(&header[readPos + i * V2FSEQ_SPARSE_RANGE_SIZE + 3]);
            }
            if ((fullRanges & 0xFF) == numRanges && total == m_seqChannelCount) {
                LogInfo(VB_SEQUENCE, "FSEQ header range count %d is the low byte of %d, using %d.\n", numRanges, fullRanges, fullRanges);
                numRanges = fullRanges;
            }
        }
        if (readPos + numRanges * V2FSEQ_SPARSE_RANGE_SIZE > (int)header.size()) {
            LogErr(VB_SEQUENCE, "FSEQ header claims %d sparse ranges but only has room for %d.  File is truncated or corrupt.\n",
                   numRanges, ((int)header.size() - readPos) / V2FSEQ_SPARSE_RANGE_SIZE);
            numRanges = ((int)header.size() - readPos) / V2FSEQ_SPARSE_RANGE_SIZE;
        }
        for (int i = 0; i < numRanges; i++) {
            uint32_t startChan = read3ByteUInt(&header[readPos]);
            uint32_t length = read3ByteUInt(&header[readPos + 3]);

            m_sparseRanges.push_back(std::pair<uint32_t, uint32_t>(startChan, length));

            readPos += V2FSEQ_SPARSE_RANGE_SIZE;
        }

        // Validate read position matches expected header size
        // This does not include the variable headers length
        uint16_t headerSize = read2ByteUInt(&header[8]);

        if (readPos != headerSize) {
            LogErr(VB_SEQUENCE, "Read position (%d) does not match expected header size %d!\n", readPos, headerSize);
        }

        // Read timestamp based UUID - 8 bytes
        // This does not advance readPos since it is a fixed index
        m_uniqueId = *((uint64_t*)&header[24]);

        // The remainder of the buffer (m_seqChanDataOffset - headerSize) contains an unknown count of variable headers
        // This will loop and continue reading until it hits padding or m_seqChanDataOffset
        // As long as readPos == headerSize prior to this call, the read is a success
        parseVariableHeaders(header, readPos);

        // The last m_frameOffsets entry may need to be adjusted if there is extended data as the extended data is
        // placed after the channel data, but the frame offsets and sizes need to be within the channel data area
        for (auto& a : m_variableHeaders) {
            if (a.extendedData && a.getExtDataOffset() < m_frameOffsets.back().second) {
                m_frameOffsets.back().second = a.getExtDataOffset();
            }
        }

        // 2.3+: the whole table when it is longer than the 255 the header can count.
        // Only take it when it extends the header's table and covers the channel count,
        // so a stale copy carried along by an older writer is ignored.
        auto sr = std::find_if(m_variableHeaders.begin(), m_variableHeaders.end(),
                               [](const VariableHeader& vh) { return vh.code[0] == 'S' && vh.code[1] == 'R'; });
        if (sr != m_variableHeaders.end()) {
            const auto& data = sr->getData();
            std::vector<std::pair<uint32_t, uint32_t>> ranges;
            uint64_t total = 0;
            for (size_t pos = 0; pos + V2FSEQ_SPARSE_RANGE_SIZE <= data.size(); pos += V2FSEQ_SPARSE_RANGE_SIZE) {
                ranges.emplace_back(read3ByteUInt(&data[pos]), read3ByteUInt(&data[pos + 3]));
                total += ranges.back().second;
            }
            if (data.size() % V2FSEQ_SPARSE_RANGE_SIZE == 0 && ranges.size() > 255 && m_sparseRanges.size() == 255 &&
                std::equal(m_sparseRanges.begin(), m_sparseRanges.end(), ranges.begin()) && total == m_seqChannelCount) {
                m_sparseRanges = std::move(ranges);
            } else {
                LogErr(VB_SEQUENCE, "FSEQ extended sparse range block does not match the header, using the %d ranges in the header.\n", (int)m_sparseRanges.size());
            }
            m_variableHeaders.erase(sr);
        }
    }

    if (m_compressionType == CompressionType::none) {
        m_seqNumFrames = FramesPresent(fn, m_seqNumFrames, m_seqFileSize, m_seqChanDataOffset, m_seqChannelCount);
    }
    createHandler();
}
V2FSEQFile::~V2FSEQFile() {
    if (m_handler) {
        delete m_handler;
    }
}
void V2FSEQFile::dumpInfo(bool indent) {
    FSEQFile::dumpInfo(indent);
    char ind[5] = "    ";
    if (!indent) {
        ind[0] = 0;
    }

    LogDebug(VB_SEQUENCE, "%sSequence File Information\n", ind);
    LogDebug(VB_SEQUENCE, "%scompressionType       : %d\n", ind, m_compressionType);
    LogDebug(VB_SEQUENCE, "%snumBlocks             : %d\n", ind, m_handler->computeMaxBlocks());
    // Commented out to declutter the logs ... we can add it back in if we start seeing issues
    // for (auto &a : m_frameOffsets) {
    //    LogDebug(VB_SEQUENCE, "%s      %d              : %" PRIu64 "\n", ind, a.first, a.second);
    //}
    LogDebug(VB_SEQUENCE, "%snumRanges             : %d\n", ind, m_sparseRanges.size());
    // Commented out to declutter the logs ... we can add it back in if we start seeing issues
    // for (auto &a : m_sparseRanges) {
    //    LogDebug(VB_SEQUENCE, "%s      Start: %d    Len: %d\n", ind, a.first, a.second);
    //}
}

bool isWithinRange(const std::vector<std::pair<uint32_t, uint32_t>>& ranges, uint32_t start_channel, uint32_t channel_count) {
    for (auto& a : ranges) {
        if ((start_channel >= a.first && start_channel < (a.first + a.second)) && ((start_channel + channel_count - 1) < (a.first + a.second))) {
            return true;
        }
    }
    return false;
}

void V2FSEQFile::prepareRead(const std::vector<std::pair<uint32_t, uint32_t>>& ranges, uint32_t startFrame) {
    if (m_sparseRanges.empty()) {
        m_rangesToRead.clear();
        m_dataBlockSize = 0;
        for (auto rng : ranges) {
            // make sure we don't read beyond the end of the sequence data
            int toRead = rng.second;

            if (rng.first < m_seqChannelCount) {
                if ((rng.first + toRead) > m_seqChannelCount) {
                    toRead = m_seqChannelCount - rng.first;
                    rng.second = toRead;
                }
                m_dataBlockSize += toRead;
                m_rangesToRead.push_back(rng);
            }
        }
        if (m_dataBlockSize == 0) {
            m_rangesToRead.push_back(std::pair<uint32_t, uint32_t>(0, getMaxChannel()));
            m_dataBlockSize = getMaxChannel();
        }
    } else if (m_compressionType != CompressionType::none) {
        // with compression, there is no way to NOT read the entire frame of data, we'll just
        // use the sparse data range since we'll have everything anyway so the ranges
        // needed is relatively irrelevant
        m_dataBlockSize = m_seqChannelCount;
        m_rangesToRead = m_sparseRanges;
    } else {
        // no compression with sparse ranges
        // FIXME - an intersection between the two would be useful, but hard
        // for now, just assume that if it's sparse, it has all the data that is needed
        // and read everything
        m_dataBlockSize = m_seqChannelCount;
        m_rangesToRead = m_sparseRanges;
    }
    for (auto const& [st, cnt] : ranges) {
        if (!isWithinRange(m_rangesToRead, st, cnt)) {
            // xLights effect sequences ('eS') only contain their own models
            bool effectSeq = std::any_of(m_variableHeaders.begin(), m_variableHeaders.end(),
                                         [](const VariableHeader& vh) { return vh.code[0] == 'e' && vh.code[1] == 'S'; });
            // Sequence reopens the file on every start, only warn once per file
            static std::mutex warnedLock;
            static std::set<std::string> warned;
            std::unique_lock<std::mutex> lock(warnedLock);
            if (!effectSeq && warned.insert(m_filename).second) {
                // A sparse file's channel count spans channels it has no data
                // for, so name the range it does hold
                uint32_t hs = m_sparseRanges.empty() ? 0 : m_sparseRanges[0].first;
                uint32_t hc = m_sparseRanges.empty() ? m_seqChannelCount : m_sparseRanges[0].second;
                std::string more = m_sparseRanges.size() > 1 ? " and " + std::to_string(m_sparseRanges.size() - 1) + " more range(s)" : "";
                LogWarn(VB_SEQUENCE, "%s does not contain all output channels: an output range needs channels %u-%u, the file has channels %u-%u%s.\n",
                        m_filename.c_str(), st + 1, st + cnt, hs + 1, hs + hc, more.c_str());
            }
            break;
        }
    }
    m_handler->m_readContext.reset();
    m_handler->prepareRead(startFrame);
}
FrameData* V2FSEQFile::getFrame(uint32_t frame) {
    if (m_rangesToRead.empty()) {
        // no prepareRead() (effects, fsequtils merge): sparse files only have their own ranges
        if (!m_sparseRanges.empty()) {
            prepareRead(m_sparseRanges, frame);
        } else {
            std::vector<std::pair<uint32_t, uint32_t>> range;
            range.push_back(std::pair<uint32_t, uint32_t>(0, getMaxChannel()));
            prepareRead(range, frame);
        }
    }
    if (frame >= m_seqNumFrames) {
        return nullptr;
    }
    if (m_handler != nullptr) {
        FrameData* fd = nullptr;
        try {
            fd = m_handler->getFrame(frame);
        } catch (...) {
            LogErr(VB_SEQUENCE, "Error getting frame from handler %s.\n", m_handler->GetType().c_str());
        }
        return fd;
    }
    return nullptr;
}
void V2FSEQFile::addFrame(uint32_t frame,
                          const uint8_t* data) {
    if (m_handler != nullptr) {
        m_handler->addFrame(frame, data);
    }
}

void V2FSEQFile::finalize() {
    if (m_handler != nullptr) {
        m_handler->finalize();
    }
    FSEQFile::finalize();
}

uint32_t V2FSEQFile::getMaxChannel() const {
    uint64_t ret = m_seqChannelCount;
    for (auto& a : m_sparseRanges) {
        uint64_t m = (uint64_t)a.first + (uint64_t)a.second;
        if (m > ret) {
            ret = m;
        }
    }
    if (ret > 0xFFFFFFFFu) {
        ret = 0xFFFFFFFFu;
    }
    return (uint32_t)ret;
}
