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

#include <shared_mutex>

#include "fpp-json.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <sstream>
#include <string>

#include "ChannelOutput.h"
#include "ChannelOutputSetup.h"
#include "Sequence.h"
#include "channeloutputthread.h"
#include "ThreadedChannelOutput.h"
#include "Warnings.h"
#include "common.h"
#include "log.h"
#include "settings.h"
#include "../AtomicSharedPtr.h"
#include "../FileMonitor.h"
#include "../OutputMonitor.h"
#include "../Plugin.h"
#include "../Plugins.h"
#include "../config.h"
#include "../MultiSync.h"
#include "../e131bridge.h"

#include "processors/OutputProcessor.h"

/////////////////////////////////////////////////////////////////////////////

class FPPChannelOutputInstance {
public:
    FPPChannelOutputInstance() {}
    ~FPPChannelOutputInstance() {}

    unsigned int startChannel = 0;
    unsigned int channelCount = 0;
    ChannelOutput* output = nullptr;
    std::string sourceFile;

    std::atomic<FPPChannelOutputInstance*> prev;
    std::atomic<FPPChannelOutputInstance*> next;
};

std::atomic<unsigned long> channelOutputFrame{ 0 };
std::atomic<float> mediaElapsedSeconds{ 0.0f };

std::atomic<FPPChannelOutputInstance*> channelOutputs;
std::atomic<FPPChannelOutputInstance*> lastChannelOutput;
inline void addChannelOutput(FPPChannelOutputInstance* inst) {
    // the output thread walks this list under outputThreadLock; linking a node
    // in takes several stores, so publish them all before it can see any
    std::unique_lock<std::mutex> lock = LockOutputThread();
    // An output added while the output thread is already up -- a config reload,
    // which is what an xLights auto-upload does -- missed the StartingOutput()
    // that thread made when it came up, and would otherwise run in the stopped
    // state for as long as it lives: BBShiftPanel leaves its PRUs parked, so
    // the panels stay dark, and PCA9685 never leaves sleep.  The thread sets
    // ThreadIsRunning and makes its own StartingOutput() call under this same
    // lock, so checking here cannot land in between the two and either miss
    // the call or make it twice.
    if (inst->output && ChannelOutputThreadIsRunning()) {
        LogDebug(VB_CHANNELOUT, "Output thread already running, starting output on new %s\n",
                 inst->output->GetOutputType().c_str());
        inst->output->StartingOutput();
    }
    inst->prev = lastChannelOutput.load();
    if (lastChannelOutput) {
        lastChannelOutput.load()->next = inst;
    } else {
        channelOutputs = inst;
    }
    lastChannelOutput = inst;
}

OutputProcessors outputProcessors;

bool HasChannelOutputs() {
    return channelOutputs.load() != nullptr;
}

// This and GetOutputTypes() below walk the list from HTTP/MultiSync threads.
// They can't take outputThreadLock: the output thread holds it across
// Sequence::SendSequenceData(), which runs FSEQ-triggered commands, and a
// command that reached back into either of these would deadlock the output
// thread.  They read under outputListFreeLock instead, which the reload path
// takes last, only while it unlinks instances, and which these walks hold
// alone -- a leaf, so nothing can wait on it in a cycle.  Without it they
// could read an instance the reload was freeing.  The reload frees what it
// unlinked only after letting go: an output's Close() takes other locks
// (UDPOutput's removes its NetworkMonitor callback, whose dispatch takes
// MultiSync's lock, which is held around these walks), and the walk that
// could still see an unlinked instance is one the exclusive lock waited out.
static std::shared_mutex outputListFreeLock;

bool HasUniverseOutputs() {
    std::string universeFile = FPP_DIR_CONFIG("/co-universes.json");
    std::shared_lock<std::shared_mutex> l(outputListFreeLock);
    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        if (inst->sourceFile == universeFile) {
            return true;
        }
    }
    return false;
}

static std::map<std::string, std::set<std::string>> outputLoadWarnings;
// Warnings the outputs themselves raise while a config file's outputs are
// being initialised (AddOutputConfigWarning), retracted with that file's other
// load warnings when it is next loaded.  Main loop only, like the loader.
static std::map<std::string, std::set<std::pair<int, std::string>>> outputConfigWarnings;
static std::string outputConfigWarningSource;

void AddOutputConfigWarning(int id, const std::string& warning) {
    WarningHolder::AddWarning(id, warning);
    if (!outputConfigWarningSource.empty()) {
        outputConfigWarnings[outputConfigWarningSource].insert({ id, warning });
    }
}
void RemoveOutputConfigWarnings(const std::string& source) {
    auto it = outputConfigWarnings.find(source);
    if (it != outputConfigWarnings.end()) {
        for (auto& [id, warning] : it->second) {
            WarningHolder::RemoveWarning(id, warning);
        }
        outputConfigWarnings.erase(it);
    }
}
OutputConfigWarningScope::OutputConfigWarningScope(const std::string& source) :
    previous(outputConfigWarningSource) {
    outputConfigWarningSource = source;
}
OutputConfigWarningScope::~OutputConfigWarningScope() {
    outputConfigWarningSource = previous;
}

using OutputRangeVec = std::vector<std::pair<uint32_t, uint32_t>>;
// Snapshots published by ComputeOutputRanges() and handed out by
// GetOutputRangesSnapshot(). Both are seeded here with the {0,8} default so a
// snapshot is never null and never empty -- readers never mutate these, so no
// lock is needed to see a consistent list while ComputeOutputRanges()
// publishes a new one from another thread.
static AtomicSharedPtr<const OutputRangeVec> outputRanges(std::make_shared<const OutputRangeVec>(OutputRangeVec{ { 0, 8 } }));
static AtomicSharedPtr<const OutputRangeVec> preciseOutputRanges(std::make_shared<const OutputRangeVec>(OutputRangeVec{ { 0, 8 } }));

// Returns a snapshot of the current ranges; the caller should hold the
// returned shared_ptr for the duration of any iteration over it rather than
// calling this repeatedly. Never null, never empty.
std::shared_ptr<const OutputRangeVec> GetOutputRangesSnapshot(bool precise) {
    return precise ? preciseOutputRanges.load() : outputRanges.load();
}

// False while the snapshots hold only the {0,8} placeholder: no output or
// output processor asked for any channels.
static std::atomic<bool> haveOutputRanges(false);
bool HaveOutputRanges() {
    return haveOutputRanges.load();
}

// Plugin-compatibility API (fpp-brightness and fpp-Capture call this; the
// return type is not part of the C++ name mangling, so changing it would let
// an already-compiled plugin misread the return value rather than fail to
// link).  Each calling thread gets its own copy of the snapshot, so the
// reference stays valid and immutable for that thread until IT calls again --
// a recompute on another thread can no longer mutate a list a plugin is
// iterating.  In-tree code should use GetOutputRangesSnapshot() instead.
const OutputRangeVec& GetOutputRanges(bool precise) {
    // One copy per flavor, so holding the precise and non-precise references
    // at the same time works, as it did when these were two distinct vectors.
    static thread_local OutputRangeVec copies[2];
    OutputRangeVec& copy = copies[precise ? 1 : 0];
    copy = *GetOutputRangesSnapshot(precise);
    return copy;
}

std::string GetOutputRangesAsString(bool precise, bool oneBased) {
    std::string ret;
    bool first = true;
    int offset = oneBased ? 1 : 0;
    auto ranges = GetOutputRangesSnapshot(precise);
    for (auto& a : *ranges) {
        if (!first) {
            ret += ",";
        } else {
            first = false;
        }
        ret += std::to_string(a.first + offset) + "-" + std::to_string(a.first + a.second - 1 + offset);
    }
    if (ret == "") {
        ret = "1-8";
    }
    return ret;
}

// we'll sort the ranges that the outputs have registered and combine any overlaps
// or close ranges to keep the range list smaller
static void sortRanges(std::vector<std::pair<uint32_t, uint32_t>>& rngs, bool gaps) {
    std::map<uint32_t, uint32_t> ranges;
    // sort
    for (auto& a : rngs) {
        uint32_t cur = ranges[a.first];
        if (cur) {
            ranges[a.first] = std::max(a.second, cur);
        } else {
            ranges[a.first] = a.second;
        }
    }
    rngs.clear();
    std::pair<uint32_t, uint32_t> cur(FPPD_MAX_CHANNELS, FPPD_MAX_CHANNELS);
    uint32_t gapEliminate = gaps ? 1025 : 0;

    for (auto& a : ranges) {
        if (cur.first == FPPD_MAX_CHANNELS) {
            cur.first = a.first;
            cur.second = a.second;
        } else {
            if (a.first <= (cur.first + cur.second + gapEliminate)) {
                // overlap or within 1025 channels of an overlap, need to combine
                // if the two ranges are "close" (wthin 1025 channels) we'll combine
                // as the overhead of doing ranges wouldn't benefit with a small gap
                uint32_t max = cur.first + cur.second - 1;
                uint32_t amax = a.first + a.second - 1;
                max = std::max(max, amax);
                cur.second = max - cur.first + 1;
            } else {
                rngs.push_back(cur);
                cur.first = a.first;
                cur.second = a.second;
            }
        }
    }
    if (cur.first != FPPD_MAX_CHANNELS) {
        rngs.push_back(cur);
    }
    if (rngs.empty()) {
        cur.first = 0;
        cur.second = 8;
        rngs.push_back(cur);
    }
}
static void addRange(uint32_t min, uint32_t max, std::vector<std::pair<uint32_t, uint32_t>>& prec, std::vector<std::pair<uint32_t, uint32_t>>& normal) {
    // Range lengths below are max - min + 1 in unsigned arithmetic, so an
    // inverted range underflows to a ~4GB length that reaches the memset in
    // BlankSequenceData().  The callers pass ints, so a negative max arrives
    // here as a near-UINT32_MAX value that is not inverted -- bound it against
    // the sequence buffer as well.  Both checks are on the incoming values:
    // max is aligned upward further down, which would hide an inversion.
    if (max < min || max >= FPPD_MAX_CHANNELS) {
        LogErr(VB_CHANNELOUT, "Ignoring invalid channel range %u - %u\n", min, max);
        return;
    }
    for (auto& r : prec) {
        int rm = r.first + r.second - 1;
        if (min >= r.first && max <= rm) {
            // within the range, don't add it
            return;
        }
    }
    prec.emplace_back(min, max - min + 1);

    // having the reads be aligned to intervals of 8 can help performance so
    // we'll expand the range a bit to align things better
    // round minimum down to interval of 8
    min &= 0xFFFFFFF8;
    max += 8;
    max &= 0xFFFFFFF8;
    max -= 1;
    for (auto& r : normal) {
        int rm = r.first + r.second - 1;
        if (min >= r.first && max <= rm) {
            // within the range, don't add it
            return;
        }
    }
    normal.emplace_back(min, max - min + 1);
}

static void ComputeOutputRanges() {
    std::vector<std::pair<uint32_t, uint32_t>> normal;
    std::vector<std::pair<uint32_t, uint32_t>> precise;
    FPPChannelOutputInstance* co = channelOutputs;
    while (co != nullptr) {
        if (co->output) {
            co->output->GetRequiredChannelRanges([&precise, &normal, &co](int m1, int m2) {
                LogInfo(VB_CHANNELOUT, "%s: Determined range needed %d - %d\n", co->output->GetOutputType().c_str(), m1, m2);
                addRange(m1, m2, precise, normal);
            });
        }
        co = co->next;
    }
    outputProcessors.GetRequiredChannelRanges([&precise, &normal](int m1, int m2) {
        LogInfo(VB_CHANNELOUT, "OutputProcessor:  Determined range needed %d - %d\n", m1, m2);
        addRange(m1, m2, precise, normal);
    });
    // sortRanges() puts the placeholder into an empty list, so look first
    bool have = !precise.empty();
    sortRanges(normal, false);
    sortRanges(precise, true);
    for (auto& r : precise) {
        LogInfo(VB_CHANNELOUT, "Determined range needed %d - %d\n", r.first, r.first + r.second - 1);
    }
    preciseOutputRanges.store(std::make_shared<const OutputRangeVec>(std::move(precise)));
    outputRanges.store(std::make_shared<const OutputRangeVec>(std::move(normal)));
    haveOutputRanges = have;
    Bridge_OutputRangesChanged();
    MultiSync::INSTANCE.Ping();
    MultiSync::INSTANCE.WriteRuntimeInfoFile();
}

/////////////////////////////////////////////////////////////////////////////

// in some of these cases, we could symlink the shlib
static std::map<std::string, std::string> OUTPUT_REMAPS = {
    { "VirtualMatrix", "FBMatrix" },
    { "DMX-Pro", "USBDMX" },
    { "DMX-Open", "USBDMX" },
    { "Pixelnet-Lynx", "USBPixelnet" },
    { "Pixelnet-Open", "USBPixelnet" },
    { "universes", "UDPOutput" },
    // The RPIWS281X driver has been removed.  DPIPixels drives the same pins and
    // maps the old RPIWS281X string configs itself, so old configs load unchanged.
    { "RPIWS281X", "DPIPixels" }
};

bool skipOutputRangeCompute = false;

// Every output is closed through here.  A ThreadedChannelOutput subclass's
// Close() frees its own resources (serial port, libusb handle, buffers, X
// display) and only then reaches ThreadedChannelOutput::Close(), which stops
// the worker - and the worker flushes any pending frame on its way out, into
// what was just freed.  Stopping it first covers every subclass, plugins
// included, without relying on each one to order its Close() correctly.
static void CloseChannelOutput(ChannelOutput* output) {
    if (auto* threaded = dynamic_cast<ThreadedChannelOutput*>(output)) {
        threaded->StopOutputThread();
    }
    output->Close();
}

static bool ReloadChannelOutputsForFile(const std::string& cfgFile) {
    Json::Value root;
    if (FileExists(cfgFile)) {
        if (!LoadJsonFromFile(cfgFile, root, JsonRoot::Object)) {
            if (!skipOutputRangeCompute) {
                // this is a reload, it could still be writing the file so we'll wait a bit
                // and try again
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!LoadJsonFromFile(cfgFile, root, JsonRoot::Object)) {
                std::string warning = "Could not parse " + cfgFile + ". Some outputs may not work.";
                WarningHolder::AddWarning(26, warning);
                outputLoadWarnings[cfgFile].insert(warning);
                LogErr(VB_CHANNELOUT, "Error parsing %s\n", cfgFile.c_str());
                return false;
            }
        }
    }

    bool changed = false;
    {
        // Unlink and destroy under outputThreadLock.  PrepareChannelData() and
        // SendChannelData() walk this list from the channel output thread,
        // which holds that lock for the whole of its cycle; without it the
        // walk can be sitting inside inst->output->PrepData() when the
        // instance is freed here, and inst = inst->next then reads a freed
        // node as well.  This used to be a 100ms sleep, which is not a
        // barrier at all -- a slow output cycle (the reports that led here had
        // Send: 73ms against a 50ms loop) simply runs past it.
        //
        // Only the teardown is covered.  Init() of the replacement outputs
        // below can take a long time (compileMatrix.sh, PRU firmware loads)
        // and holding the lock across it would stall output for that whole
        // time; a half-populated list is harmless, an unlinked-but-live one is
        // not.
        std::list<FPPChannelOutputInstance*> toDelete;
        std::unique_lock<std::mutex> lock = LockOutputThread();
        // And against a blank being sent inline from another thread (see
        // inlineOutputLock); that send doesn't hold outputThreadLock.
        std::unique_lock<std::recursive_mutex> inlineLock(inlineOutputLock);
        // and against HasUniverseOutputs()/GetOutputTypes(); see there
        std::unique_lock<std::shared_mutex> freeLock(outputListFreeLock);
        for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
            // remove everything in the list that was loaded from the cfgFile
            if (inst->sourceFile == cfgFile) {
                changed = true;
                toDelete.push_back(inst);
                if (inst->next) {
                    inst->next.load()->prev = inst->prev.load();
                }
                if (inst->prev) {
                    inst->prev.load()->next = inst->next.load();
                }
                if (inst == channelOutputs.load()) {
                    channelOutputs = inst->next.load();
                }
                if (inst == lastChannelOutput.load()) {
                    lastChannelOutput = inst->prev.load();
                }
            }
        }
        // Unlinked: no walk under it can reach these any more.  Let go before
        // closing them -- see HasUniverseOutputs().
        freeLock.unlock();
        if (ChannelOutputThreadIsRunning()) {
            // StoppingOutput() is the pair of the StartingOutput() the output
            // thread makes when it comes up, so it is only owed to the outputs
            // if that thread actually ran.
            for (auto inst : toDelete) {
                if (inst->output) {
                    inst->output->StoppingOutput();
                }
            }
        }
        for (auto inst : toDelete) {
            if (inst->output) {
                CloseChannelOutput(inst->output);
                delete inst->output;
            }
            delete inst;
        }
    }
    for (auto& warning : outputLoadWarnings[cfgFile]) {
        WarningHolder::RemoveWarning(26, warning);
    }
    outputLoadWarnings.erase(cfgFile);
    RemoveOutputConfigWarnings(cfgFile);
    if (FileExists(cfgFile)) {
        // indexing a non-array by position throws, out of this callback
        const Json::Value outputs = root["channelOutputs"].isArray() ? root["channelOutputs"] : Json::Value(Json::arrayValue);
        std::string type;
        int start = 0;
        int count = 0;

        for (int c = 0; c < outputs.size(); c++) {
            bool enabled = false;
            try {
                // asInt()/asString() throw on a value of the wrong type
                // (hand-edited or third-party configs), and this runs in the
                // FileMonitor callback: an escaping exception ends fppd
                type = outputs[c]["type"].asString();
                enabled = outputs[c]["enabled"].asInt();
                start = outputs[c]["startChannel"].asInt();
                count = outputs[c]["channelCount"].asInt();
            } catch (const std::exception& ex) {
                std::string warning = "Could not read output " + std::to_string(c + 1) + " in " + cfgFile + " (" + ex.what() + ")";
                WarningHolder::AddWarning(26, warning);
                outputLoadWarnings[cfgFile].insert(warning);
                LogErr(VB_CHANNELOUT, "%s\n", warning.c_str());
                continue;
            }

            if (!enabled) {
                LogDebug(VB_CHANNELOUT, "Skipping Disabled Channel Output: %s\n", type.c_str());
                continue;
            }

            // internally we start channel counts at zero
            start -= 1;
            if (start < 0 && count <= 0) {
                // nothing to send from it, but the start still becomes the
                // offset SendData() is handed; -1 would wrap to UINT_MAX
                start = 0;
            }
            if (start < 0 && count > 0) {
                // we have a negative channel number, but actually are supposed to be outputting data
                // Skip this output as that's not valid
                std::string warning = "Could not initialize output type " + type + ". Invalid start channel.";
                WarningHolder::AddWarning(26, warning);
                outputLoadWarnings[cfgFile].insert(warning);
                LogInfo(VB_CHANNELOUT, "%s\n", warning.c_str());
                continue;
            }

            FPPChannelOutputInstance* channelOutput = new FPPChannelOutputInstance();

            channelOutput->startChannel = start;
            channelOutput->channelCount = count;
            channelOutput->sourceFile = cfgFile;
            std::string libnamePfx = "";

            // First some Channel Outputs enabled everythwere
            if (type == "LEDPanelMatrix") {
                // for LED matrices, the driver is determined by the subType
                libnamePfx = "matrix-";
                // outside the try below: a subType of the wrong JSON type
                // threw from asString() to std::terminate at startup.  A
                // non-string finds no driver, which is reported as usual.
                const Json::Value& subType = outputs[c]["subType"];
                type = subType.isString() ? subType.asString() : std::string("(invalid subType)");
            } else if (OUTPUT_REMAPS.find(type) != OUTPUT_REMAPS.end()) {
                type = OUTPUT_REMAPS[type];
            }

            try {
                // the output's constructor raises warnings too, not just Init()
                OutputConfigWarningScope warningScope(cfgFile);
                LogInfo(VB_CHANNELOUT, "Loading output plugin: type=%s, libname=%s\n", type.c_str(), ("fpp-co-" + libnamePfx + type).c_str());
                FPPPlugins::ChannelOutputPlugin* p = dynamic_cast<FPPPlugins::ChannelOutputPlugin*>(PluginManager::INSTANCE.findPlugin(libnamePfx + type, "fpp-co-" + libnamePfx + type));
                if (p) {
                    LogInfo(VB_CHANNELOUT, "Plugin found, creating output: start=%d, count=%d\n", start, count);
                    channelOutput->output = p->createChannelOutput(start, count);
                    if (channelOutput->output) {
                        // Pins the plugin: the output outlives it and is owned
                        // elsewhere, so the plugin cannot be unloaded.
                        PluginManager::INSTANCE.noteChannelOutputCreated(p);
                    }
                } else {
                    LogWarn(VB_CHANNELOUT, "Plugin NOT found for type: %s\n", type.c_str());
                }
                if (channelOutput->output) {
                    LogInfo(VB_CHANNELOUT, "Calling Init() on %s output\n", type.c_str());
                    bool initOK = channelOutput->output->Init(outputs[c]);
                    if (initOK) {
                        // Every output reads (PrepData) or sends from exactly the
                        // ranges it reports here, straight out of the sequence
                        // buffer, which is FPPD_MAX_CHANNELS long.  addRange()
                        // drops an out-of-bounds range from the read set, but the
                        // output itself would still walk off the end of the
                        // buffer every frame, so it must not be started at all.
                        bool bad = false;
                        int badMin = 0;
                        int badMax = -1;
                        channelOutput->output->GetRequiredChannelRanges([&bad, &badMin, &badMax](int m1, int m2) {
                            // Only a non-empty range outside the buffer: an
                            // inverted one is how an output with nothing to
                            // send reports.  Before channel 1 is as bad as past
                            // the end: an output reads channelData[m1] either way.
                            if (!bad && m2 >= m1 && (m1 < 0 || m2 >= (int)FPPD_MAX_CHANNELS)) {
                                bad = true;
                                badMin = m1;
                                badMax = m2;
                            }
                        });
                        if (bad) {
                            std::string warning = "Output type " + type + " needs channels " +
                                                  std::to_string(badMin + 1) + "-" + std::to_string(badMax + 1) +
                                                  ", outside 1-" + std::to_string(FPPD_MAX_CHANNELS) +
                                                  ". Output disabled.";
                            WarningHolder::AddWarning(26, warning);
                            LogErr(VB_CHANNELOUT, "%s\n", warning.c_str());
                            outputLoadWarnings[cfgFile].insert(warning);
                            CloseChannelOutput(channelOutput->output);
                            delete channelOutput->output;
                            channelOutput->output = nullptr;
                            initOK = false;
                        }
                    }
                    if (initOK) {
                        LogInfo(VB_CHANNELOUT, "Init succeeded, adding to channel outputs\n");
                        addChannelOutput(channelOutput);
                        LogDebug(VB_CHANNELOUT, "Configured %s Channel Output\n", type.c_str());
                        channelOutput = nullptr;
                        changed = true;
                    } else if (channelOutput->output) {
                        std::string warning = "Could not initialize output type " + type + ". Check logs for details.";
                        WarningHolder::AddWarning(26, warning);
                        LogErr(VB_CHANNELOUT, warning);
                        outputLoadWarnings[cfgFile].insert(warning);
                        delete channelOutput->output;
                        channelOutput->output = nullptr;
                    }
                } else {
                    std::string warning = "Could not create output type " + type + ". Check logs for details.";
                    WarningHolder::AddWarning(26, warning);
                    outputLoadWarnings[cfgFile].insert(warning);
                    LogErr(VB_CHANNELOUT, warning);
                }
            } catch (const std::exception& ex) {
                std::string warning = "Could not initialize output type " + type + ". (" + ex.what() + ")";
                WarningHolder::AddWarning(26, warning);
                LogErr(VB_CHANNELOUT, warning);
                outputLoadWarnings[cfgFile].insert(warning);
                if (channelOutput && channelOutput->output) {
                    delete channelOutput->output;
                    channelOutput->output = nullptr;
                }
            }
            if (channelOutput) {
                // if we didn't add the channel output, delete it
                delete channelOutput;
            }
        }
    }
    return changed;
}

int InitializeChannelOutputs(void) {
    Json::Value root;

    channelOutputFrame = 0;

    // FIXME, build this list dynamically
    const char* configFiles[] = {
        "/co-universes.json",
        "/co-other.json",
        "/co-pwm.json",
#if defined(PLATFORM_BBB) || defined(PLATFORM_BB64)
        "/co-bbbStrings.json",
#else
        "/co-pixelStrings.json",
#endif
        "/channeloutputs.json",
        NULL
    };
    skipOutputRangeCompute = true;
    for (int f = 0; configFiles[f]; f++) {
        std::string configFile = FPP_DIR_CONFIG(configFiles[f]);
        FileMonitor::INSTANCE.AddFile("ChannelOutputSetup", configFile, [configFile]() {
                                 LogDebug(VB_CHANNELOUT, "Reloading Channel Outputs for %s\n", configFile.c_str());
                                 bool changed = ReloadChannelOutputsForFile(configFile);
#if defined(PLATFORM_BBB) || defined(PLATFORM_BB64)
                                 // On BBB platforms, if co-bbbStrings.json changes and we have BBBMatrix outputs,
                                 // we need to reload channeloutputs.json too so compileMatrix.sh gets called
                                 if (changed && configFile.find("co-bbbStrings.json") != std::string::npos) {
                                     std::string channelOutputsFile = FPP_DIR_CONFIG("/channeloutputs.json");
                                     if (FileExists(channelOutputsFile)) {
                                         Json::Value root;
                                         if (LoadJsonFromFile(channelOutputsFile, root, JsonRoot::Object) && root.isMember("channelOutputs")) {
                                             for (int i = 0; i < root["channelOutputs"].size(); i++) {
                                                 // the BBBMatrix driver is the "LEDscapeMatrix"
                                                 // subtype, which is what the UI saves
                                                 const std::string subType = root["channelOutputs"][i]["subType"].asString();
                                                 if (root["channelOutputs"][i]["type"].asString() == "LEDPanelMatrix" &&
                                                     (subType == "LEDscapeMatrix" || subType == "BBBMatrix") &&
                                                     root["channelOutputs"][i]["enabled"].asInt() == 1) {
                                                     LogDebug(VB_CHANNELOUT, "BBBMatrix output detected, reloading %s to ensure PRU code is compiled\n", channelOutputsFile.c_str());
                                                     ReloadChannelOutputsForFile(channelOutputsFile);
                                                     break;
                                                 }
                                             }
                                         }
                                     }
                                 }
#endif
                                 if (changed && !skipOutputRangeCompute) {
                                     ComputeOutputRanges();
                                 }
                             })
            .TriggerFileChanged("ChannelOutputSetup", configFile);
    }
    skipOutputRangeCompute = false;

    int count = 0;
    FPPChannelOutputInstance* co = channelOutputs;
    while (co != nullptr) {
        count++;
        co = co->next;
    }
    LogDebug(VB_CHANNELOUT, "%d Channel Outputs configured\n", count);
    std::string opfilename = FPP_DIR_CONFIG("/outputprocessors.json");
    FileMonitor::INSTANCE.AddFile("outputprocessors.json", opfilename, [opfilename]() {
                             for (auto& warning : outputLoadWarnings[opfilename]) {
                                 WarningHolder::RemoveWarning(26, warning);
                             }
                             outputLoadWarnings.erase(opfilename);
                             Json::Value newRoot;
                             if (FileExists(opfilename) && !LoadJsonFromFile(opfilename, newRoot, JsonRoot::Object)) {
                                 // probably caught part way through being
                                 // written; one retry, as for the outputs, and
                                 // otherwise keep the processors running now
                                 // rather than dropping every one of them
                                 std::this_thread::sleep_for(std::chrono::milliseconds(5));
                                 if (!LoadJsonFromFile(opfilename, newRoot, JsonRoot::Object)) {
                                     LogErr(VB_CHANNELOUT, "Could not parse %s, keeping the current output processors\n", opfilename.c_str());
                                     std::string warning = "Could not parse " + opfilename + ". Some output processors may not work.";
                                     WarningHolder::AddWarning(26, warning);
                                     outputLoadWarnings[opfilename].insert(warning);
                                     // At startup the outputs left their ranges for
                                     // here; without them almost nothing is sent
                                     ComputeOutputRanges();
                                     return;
                                 }
                             }
                             outputProcessors.loadFromJSON(newRoot);
                             ComputeOutputRanges();
                         })
        .TriggerFileChanged("outputprocessors.json", opfilename);
    return 1;
}

/*
 * Set the channel output frame counter to a specific value
 */
void SetChannelOutputFrameNumber(int frameNumber) {
    // Every frame; a value nothing else is published through.
    channelOutputFrame.store(frameNumber, std::memory_order_relaxed);
}

/*
 * Reset the output frame count
 */
void ResetChannelOutputFrameNumber(void) {
    channelOutputFrame = 0;
    mediaElapsedSeconds = 0.0;
}

void OverlayOutputTestData(std::set<std::string> types, unsigned char* channelData, int cycleCnt, float percentOfCycle, int testType, const Json::Value& extraConfig) {
    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        auto output = inst->output;
        if (output && output->SupportsTesting() && (types.empty() || types.find(output->GetOutputType()) != types.end())) {
            output->OverlayTestData(channelData, cycleCnt, percentOfCycle, testType, extraConfig);
        }
    }
}
// see the note on HasUniverseOutputs() for the lock this walk takes
std::set<std::string> GetOutputTypes() {
    std::set<std::string> ret;
    std::shared_lock<std::shared_mutex> l(outputListFreeLock);
    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        auto output = inst->output;
        if (output && output->SupportsTesting()) {
            ret.insert(output->GetOutputType());
        }
    }
    return ret;
}
// The two per-frame walks load each link with acquire rather than seq_cst:
// one barrier instead of two per node on an AM335x, and still enough to see
// the fields of a node addChannelOutput() linked in.
int PrepareChannelData(char* channelData) {
    outputProcessors.ProcessData((unsigned char*)channelData);
    for (auto inst = channelOutputs.load(std::memory_order_acquire); inst != nullptr; inst = inst->next.load(std::memory_order_acquire)) {
        auto output = inst->output;
        if (output) {
            output->PrepData((unsigned char*)channelData);
        }
    }
    return 0;
}

/*
 *
 */
int SendChannelData(const char* channelData) {
    int i = 0;
    FPPChannelOutputInstance* inst;

    if (WillLog(LOG_DEBUG, VB_CHANNELDATA)) {
        uint32_t minimumNeededChannel = GetOutputRangesSnapshot(false)->at(0).first;
        char buf[128];
        snprintf(buf, sizeof(buf), "Channel Data starting at channel %d", minimumNeededChannel);
        HexDump(buf, &channelData[minimumNeededChannel], 16, VB_CHANNELDATA);
    }

    for (auto inst = channelOutputs.load(std::memory_order_acquire); inst != nullptr; inst = inst->next.load(std::memory_order_acquire)) {
        auto output = inst->output;
        if (output) {
            output->SendData((unsigned char*)(channelData + inst->startChannel));
        }
    }

    return 0;
}

/*
 *
 */
void StartingOutput(void) {
    OutputMonitor::INSTANCE.AutoEnableOutputs();

    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        if (inst->output) {
            inst->output->StartingOutput();
        }
    }
}

/*
 *
 */
void StoppingOutput(void) {
    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        if (inst->output) {
            inst->output->StoppingOutput();
        }
    }
    OutputMonitor::INSTANCE.AutoDisableOutputs();
}

/*
 *
 */
void CloseChannelOutputs(void) {
    // Deliberately not taking outputThreadLock, unlike the reload path: this
    // runs at shutdown, after StopChannelOutputThread(), so there is nothing
    // left to race with.  If that thread did wedge and is still holding the
    // lock, blocking here would trade a crash-exit for a hung daemon.
    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        if (inst->output) {
            CloseChannelOutput(inst->output);
        }
    }
    for (auto inst = channelOutputs.load(); inst != nullptr; inst = inst->next) {
        auto output = inst->output;
        if (output) {
            inst->output = nullptr;
            delete output;
        }
    }
    while (channelOutputs.load() != nullptr) {
        FPPChannelOutputInstance* inst = channelOutputs.load();
        channelOutputs = inst->next.load();
        delete inst;
    }
}
