
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <list>
#include <string>
#include <vector>

#include "fppversion.h"
#include "log.h"

#include "FSEQFile.h"

void HexDump(const char* title, const void* data, int len, FPPLoggerInstance& facility, int perLine = 16);

void usage(char* appname) {
    printf("Usage: %s [OPTIONS] FileName.fseq\n", appname);
    printf("\n");
    printf("  Options:\n");
    printf("   -V                - Print version information\n");
    printf("   -v                - verbose\n");
    printf("   -o OUTPUTFILE     - Filename for Output FSEQ\n");
    printf("   -m FSEQFILE       - FSEQ to merge onto the input, ignoring 0\n");
    printf("   -M[ FSEQFILE      - FSEQ to merge onto the input, copy 0\n");
    printf("   -f #              - FSEQ Version\n");
    printf("   -c (none|zstd|zlib) - Compession type\n");
    printf("   -l #              - Compression level (-99 for default)\n");
    printf("   -r (#-# | #+#)    - Channel Range.  Use - to separate start/end channel\n");
    printf("                            Use + to separate start channel + num channels\n");
    printf("                       If used before first -m/-M argument, sets a sparse range of output\n");
    printf("                       If used after -m/-M argument, sets a range to read from last merged sequence.\n");
    printf("                       If used before -d argument, sets the range to dump.\n");
    printf("   -n                - No Sparse. -r will only read the range, but the resulting fseq is not sparse.\n");
    printf("   -j                - Output the fseq file metadata to json\n");
    printf("   -d                - Dump the fseq data to stdout in human-readable format\n");
    printf("   -h                - This help output\n");
}
const char* outputFilename = nullptr;

class MergeFSEQ {
public:
    MergeFSEQ(const std::string& f, bool cz) :
        filename(f),
        copyZero(cz) {}

    std::string filename;
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    bool copyZero = false;
    FSEQFile* srcFile = nullptr;
};

static std::list<MergeFSEQ> mergeFseqs;
static int fseqMajVersion = 2;
static int fseqMinVersion = 0;
static int compressionLevel = -99;
static bool verbose = false;
static std::vector<std::pair<uint32_t, uint32_t>> ranges;
static bool sparse = true;
static bool json = false;
static bool dump = false;
static V2FSEQFile::CompressionType compressionType = V2FSEQFile::CompressionType::zstd;

// Channel buffers here are sized to the channel space the FSEQ library writes
// (MAX_CHANNEL_SPACE in FSEQFile.cpp, == FPPD_MAX_CHANNELS).  Channels past it
// are dropped on read and on write, so say so rather than silently producing a
// shorter file or dump.
static constexpr uint32_t CHANNEL_SPACE = 8192 * 1024;

static void warnIfBeyondChannelSpace(const std::vector<std::pair<uint32_t, uint32_t>>& rngs, uint32_t maxChannel) {
    uint64_t wanted = 0;
    for (auto& r : rngs) {
        wanted = std::max(wanted, (uint64_t)r.first + r.second);
    }
    wanted = std::min(wanted, (uint64_t)maxChannel);
    if (wanted > CHANNEL_SPACE) {
        printf("Warning: only the first %u channels are used; channels %u-%" PRIu64 " are dropped.\n",
               CHANNEL_SPACE, CHANNEL_SPACE + 1, wanted);
    }
}

static bool parseRanges(std::vector<std::pair<uint32_t, uint32_t>>& ranges, char* rng) {
    char* p = rng;
    errno = 0;
    long start = strtol(p, &p, 10);
    if (p == rng || errno == ERANGE || start < 1 || (uint64_t)start > UINT32_MAX) {
        return false;
    }

    // The CLI documents exactly two forms: start-end and start+count.  Only
    // skip a separator we actually saw: advancing unconditionally walked past
    // the NUL of a bare number and made the next strtol() read out of bounds.
    if (*p != '-' && *p != '+') {
        return false;
    }
    char separator = *p++;

    char* numberStart = p;
    errno = 0;
    long end = strtol(p, &p, 10);
    if (p == numberStart || errno == ERANGE || end < 1 || (uint64_t)end > UINT32_MAX) {
        return false;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != '\0') {
        return false;
    }

    uint32_t first = (uint32_t)(start - 1);
    uint64_t count;
    if (separator == '-') {
        if (end < start) {
            return false;
        }
        count = (uint64_t)end - (uint64_t)start + 1;
    } else {
        count = (uint64_t)end;
    }
    if (count == 0 || count > UINT32_MAX) {
        return false;
    }

    ranges.emplace_back(first, (uint32_t)count);
    return true;
}

int parseArguments(int argc, char** argv) {
    char* s = NULL;
    int c;

    int this_option_optind = optind;
    while (1) {
        this_option_optind = optind ? optind : 1;
        int option_index = 0;
        static struct option long_options[] = {
            { "help", no_argument, 0, 'h' },
            { "output", required_argument, 0, 'o' },
            { 0, 0, 0, 0 }
        };

        c = getopt_long(argc, argv, "c:l:o:f:r:m:M:hdjVvn", long_options, &option_index);
        if (c == -1) {
            break;
        }

        switch (c) {
        case 'r': {
            auto& rangeList = mergeFseqs.empty() ? ranges : mergeFseqs.back().ranges;
            if (!parseRanges(rangeList, optarg)) {
                printf("Invalid channel range '%s' (expected #-# or #+#)\n", optarg);
                exit(EXIT_FAILURE);
            }
            break;
        }
        case 'j':
            json = true;
            break;
        case 'd':
            dump = true;
            break;
        case 'v':
            verbose = true;
            break;
        case 'c':
            if (strcmp(optarg, "none") == 0) {
                compressionType = V2FSEQFile::CompressionType::none;
            } else if (strcmp(optarg, "zlib") == 0) {
                compressionType = V2FSEQFile::CompressionType::zlib;
            } else if (strcmp(optarg, "zstd") == 0) {
                compressionType = V2FSEQFile::CompressionType::zstd;
            } else {
                printf("Unknown compression type: %s\n", optarg);
                exit(EXIT_FAILURE);
            }
            break;
        case 'l':
            compressionLevel = strtol(optarg, NULL, 10);
            break;
        case 'f': {
            char* next = nullptr;
            fseqMajVersion = strtol(optarg, &next, 10);
            if (*next == '.') {
                next++;
                fseqMinVersion = strtol(next, &next, 10);
            }
        } break;
        case 'o':
            outputFilename = optarg;
            break;
        case 'm':
            mergeFseqs.push_back(MergeFSEQ(optarg, false));
            break;
        case 'M':
            mergeFseqs.push_back(MergeFSEQ(optarg, true));
            break;
        case 'n':
            sparse = false;
            break;
        case 'V':
            printVersionInfo();
            exit(0);
        case 'h':
            usage(argv[0]);
            exit(EXIT_SUCCESS);
        default:
            usage(argv[0]);
            exit(EXIT_FAILURE);
        }
    }
    return this_option_optind;
}

// Text that can go into the JSON as it is: UTF-8, as the name of a song may
// hold any letter, without the control characters below 32, which JSON doesn't
// allow in a string.  Anything else is binary data.
static bool isText(const std::string& data) {
    for (size_t i = 0; i < data.size();) {
        unsigned char c = data[i];
        if (c < 32) {
            return false;
        }
        int more = 0; // bytes that follow this one in the same character
        uint32_t cp = c;
        if (c >= 0xF0 && c <= 0xF4) {
            more = 3;
            cp = c & 0x07;
        } else if (c >= 0xE0 && c < 0xF0) {
            more = 2;
            cp = c & 0x0F;
        } else if (c >= 0xC2 && c < 0xE0) {
            more = 1;
            cp = c & 0x1F;
        } else if (c >= 0x80) {
            return false;
        }
        if (data.size() - i <= (size_t)more) {
            return false;
        }
        for (int j = 1; j <= more; j++) {
            unsigned char next = data[i + j];
            if ((next & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (next & 0x3F);
        }
        // Longer than it needs to be, half of a UTF-16 pair, or past the last
        // character there is.
        if ((more == 2 && cp < 0x800) || (more == 3 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
            return false;
        }
        i += more + 1;
    }
    return true;
}

static std::string escape(const std::string& data) {
    std::string out;
    out.reserve(data.size() + 16);
    for (char c : data) {
        // Keep the existing \" and \\ escaping byte-identical; additionally
        // escape C0 controls so filenames with newline etc. stay valid JSON.
        // Header values with controls never reach here (binary placeholder),
        // but baseName has no such gate.
        switch (c) {
        case '"':
        case '\\':
            out.push_back('\\');
            out.push_back(c);
            break;
        case '\b':
            out.append("\\b");
            break;
        case '\f':
            out.append("\\f");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
            if ((unsigned char)c < 32) {
                char u[7];
                snprintf(u, sizeof(u), "\\u%04x", (unsigned char)c);
                out.append(u);
            } else {
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}
std::string getFPPDDir(const std::string& path) {
    return "/tmp";
}
int main(int argc, char* argv[]) {
    int idx = parseArguments(argc, argv);
    if (idx >= argc) {
        usage(argv[0]);
        return 1;
    }
    if (verbose) {
        SetLogLevel("debug");
    } else {
        SetLogFile("stderr", false);
    }
    FSEQFile* src = FSEQFile::openFSEQFile(argv[idx]);
    if (src) {
        if (json) {
            /*
             getNumFrames() const { return m_seqNumFrames; }
             int           getStepTime() const { return m_seqStepTime; }
             uint32_t      getChannelCount() const  { return m_seqChannelCount; }
             uint64_t      getUniqueId() const { return m_uniqueId; }
             const std::string& getFilename() const { return m_filename; }
             */
            std::string fullName = src->getFilename();
            size_t slash = fullName.find_last_of('/');
            std::string baseName = (slash == std::string::npos) ? fullName : fullName.substr(slash + 1);
            printf("{\"Name\": \"%s\", \"Version\": \"%d.%d\", \"ID\": \"%" PRIu64 "\", \"StepTime\": %d, \"NumFrames\": %d, \"MaxChannel\": %d, \"ChannelCount\": %d",
                   escape(baseName).c_str(),
                   src->getVersionMajor(), src->getVersionMinor(),
                   src->getUniqueId(),
                   src->getStepTime(),
                   src->getNumFrames(),
                   src->getMaxChannel(),
                   src->getChannelCount());
            if (!src->getVariableHeaders().empty()) {
                printf(", \"variableHeaders\": {");
                bool first = true;
                for (auto& head : src->getVariableHeaders()) {
                    if (head.code[0] > 32 && head.code[0] <= 127 && head.code[1] > 32 && head.code[1] <= 127) {
                        const auto& vd = head.getData();
                        if (vd.empty()) {
                            continue;
                        }
                        const char* raw = (const char*)vd.data();
                        size_t vlen = strnlen(raw, vd.size());
                        std::string vs(raw, vlen);
                        // Gate on the truncated view that is actually emitted:
                        // bytes past the first NUL are never printed, so they
                        // must not flip a truncated text value to binary.
                        if (isText(vs)) {
                            if (!first) {
                                printf(", ");
                            } else {
                                first = false;
                            }
                            printf("\"%c%c\": \"%s\"", head.code[0], head.code[1], escape(vs).c_str());
                        } else {
                            if (!first) {
                                printf(", ");
                            } else {
                                first = false;
                            }
                            printf("\"%c%c\": \"<binary data of length %d>\"", head.code[0], head.code[1], (int)head.getDataLength());
                        }
                    }
                }
                printf("}");
            }
            if (src->getVersionMajor() >= 2) {
                V2FSEQFile* f = (V2FSEQFile*)src;
                if (!f->m_sparseRanges.empty()) {
                    printf(", \"Ranges\": [");
                    int first = true;
                    for (auto& a : f->m_sparseRanges) {
                        if (!first) {
                            printf(",");
                        }
                        first = false;
                        printf("{\"Start\": %d, \"Length\": %d}", a.first, a.second);
                    }
                    printf("]");
                }
                printf(", \"CompressionType\": %d", (int)f->m_compressionType);
                printf(", \"CompressionTypeString\": \"%s\"", f->CompressionTypeString().c_str());
            }
            printf("}\n");
        } else if (dump) {
            if (ranges.empty()) {
                printf("No channel range specified\n");
                delete src;
                return 1;
            }

            src->setReadPattern(FSEQFile::ReadPattern::Bulk);
            src->prepareRead(ranges);

            warnIfBeyondChannelSpace(ranges, src->getMaxChannel());

            char title[50];
            uint8_t* data = (uint8_t*)malloc(CHANNEL_SPACE);
            for (int x = 0; x < src->getNumFrames(); x++) {
                FSEQFile::FrameData* fdata = src->getFrame(x);
                fdata->readFrame(data, CHANNEL_SPACE);
                delete fdata;

                for (auto& r : ranges) {
                    if ((uint64_t)r.first >= CHANNEL_SPACE) {
                        continue;
                    }
                    uint64_t len = r.second;
                    if ((uint64_t)r.first + len > CHANNEL_SPACE) {
                        len = CHANNEL_SPACE - r.first;
                    }
                    uint64_t end = len == 0 ? r.first : (uint64_t)r.first + len - 1;
                    snprintf(title, 50, "Frame: %d, Range: %d-%d", x, r.first, (int)end);
                    HexDump(title, data + r.first, (int)len, VB_SEQUENCE, 16);
                }
            }
            free(data);
        } else {
            for (auto& f : mergeFseqs) {
                FSEQFile* src = FSEQFile::openFSEQFile(f.filename);
                if (src) {
                    src->setReadPattern(FSEQFile::ReadPattern::Bulk);
                    f.srcFile = src;
                    if (f.ranges.empty()) {
                        f.ranges.push_back(std::pair<uint32_t, uint32_t>(0, CHANNEL_SPACE));
                    }
                }
            }

            if (outputFilename == nullptr) {
                if (!verbose) {
                    printf("No output file defined!\n");
                    printf("Use -v to enable verbose output printing for file information.\n");
                }
                delete src;
                return 0;
            }

            FSEQFile* dest = FSEQFile::createFSEQFile(outputFilename,
                                                      fseqMajVersion,
                                                      compressionType,
                                                      compressionLevel);
            if (dest == nullptr) {
                printf("Failed to create FSEQ file (returned nullptr)!\n");
                delete src;
                return 1;
            }
            dest->enableMinorVersionFeatures(fseqMinVersion);

            if (ranges.empty()) {
                // The whole file: a sparse file's own ranges, otherwise all its
                // channels.  Asking for more than it holds made prepareRead()
                // log that it lacks output channels on every copy
                V2FSEQFile* v2src = dynamic_cast<V2FSEQFile*>(src);
                if (v2src && !v2src->m_sparseRanges.empty()) {
                    ranges = v2src->m_sparseRanges;
                } else {
                    ranges.push_back(std::pair<uint32_t, uint32_t>(0, src->getMaxChannel()));
                }
            } else if (fseqMajVersion == 2 && sparse) {
                V2FSEQFile* f = (V2FSEQFile*)dest;
                f->m_sparseRanges = ranges;
            }
            warnIfBeyondChannelSpace(ranges, src->getMaxChannel());
            src->setReadPattern(FSEQFile::ReadPattern::Bulk);
            src->prepareRead(ranges);

            dest->initializeFromFSEQ(*src);
            dest->writeHeader();

            uint8_t* data = (uint8_t*)calloc(1, CHANNEL_SPACE);
            uint8_t* mergedata = (uint8_t*)malloc(CHANNEL_SPACE);
            memset(mergedata, 0, CHANNEL_SPACE);
            for (int x = 0; x < src->getNumFrames(); x++) {
                FSEQFile::FrameData* fdata = src->getFrame(x);
                fdata->readFrame(data, CHANNEL_SPACE);
                delete fdata;

                for (auto& m : mergeFseqs) {
                    if (m.srcFile) {
                        FSEQFile::FrameData* fdata = m.srcFile->getFrame(x);
                        if (!fdata) {
                            continue; // past the end of a shorter merge file
                        }
                        fdata->readFrame(mergedata, CHANNEL_SPACE);
                        delete fdata;
                        for (auto& r : m.ranges) {
                            // Merge ranges come from the CLI, but never trust an
                            // index past the buffer: stop instead of corrupting heap.
                            for (uint64_t y = 0, idx = r.first; y < r.second && idx < CHANNEL_SPACE; ++y, ++idx) {
                                if (mergedata[idx] || m.copyZero) {
                                    data[idx] = mergedata[idx];
                                    mergedata[idx] = 0;
                                }
                            }
                        }
                    }
                }
                dest->addFrame(x, data);
            }
            free(data);
            free(mergedata);
            dest->finalize();

            if (!strcmp(outputFilename, "-memory-")) {
                printf("size: %d\n", (int)dest->getMemoryBuffer().size());
            }

            delete dest;
            for (auto& a : mergeFseqs) {
                if (a.srcFile) {
                    delete a.srcFile;
                }
            }
        }
        delete src;
    }

    return 0;
}
