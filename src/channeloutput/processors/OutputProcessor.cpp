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

#include <algorithm>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../../log.h"

#include "OutputProcessor.h"
#include "../../Warnings.h"

#include "BrightnessOutputProcessor.h"
#include "ClampValueOutputProcessor.h"
#include "ColorOrderOutputProcessor.h"
#include "FoldOutputProcessor.h"
#include "HoldValueOutputProcessor.h"
#include "OverrideZeroOutputProcessor.h"
#include "RemapOutputProcessor.h"
#include "ScaleValueOutputProcessor.h"
#include "SetValueOutputProcessor.h"
#include "ThreeToFourOutputProcessor.h"
#include "../../overlays/PixelOverlay.h"
#include "../../overlays/PixelOverlayModel.h"

OutputProcessors::OutputProcessors() {
}
OutputProcessors::~OutputProcessors() {
    removeAll();
}

void OutputProcessors::ProcessData(unsigned char* channelData) const {
    std::lock_guard<std::mutex> lock(processorsLock);
    for (OutputProcessor* a : processors) {
        if (a->isActive()) {
            a->ProcessData(channelData);
        }
    }
}

// Whether the processor's channels lie inside the sequence buffer, recording a
// warning when they do not.  Caller holds processorsLock.
bool OutputProcessors::rangeIsValid(OutputProcessor* p) {
    // ProcessData() writes straight into the sequence buffer, which is
    // FPPD_MAX_CHANNELS long, over the channels the processor reports here.
    // The UI only checks that numbers are positive, so a start or a count (or
    // count * loops) can put that past the end - where it overwrites the
    // off/white sentinel channels just past the buffer, or faults on every
    // frame.  Refuse it rather than trust each processor to clamp.  An
    // inverted range is how a processor with nothing to do reports.
    bool bad = false;
    int badMin = 0;
    int badMax = -1;
    p->GetRequiredChannelRanges([&bad, &badMin, &badMax](int m1, int m2) {
        if (!bad && m2 >= m1 && (m1 < 0 || m2 >= (int)FPPD_MAX_CHANNELS)) {
            bad = true;
            badMin = m1;
            badMax = m2;
        }
    });
    if (!bad) {
        return true;
    }
    std::string warning = "Output processor needs channels " + std::to_string(badMin + 1) + "-" +
                          std::to_string(badMax + 1) + ", outside 1-" + std::to_string(FPPD_MAX_CHANNELS) +
                          ". Processor disabled.";
    LogErr(VB_CHANNELOUT, "%s\n", warning.c_str());
    WarningHolder::AddWarning(warning);
    rejectedWarnings.push_back(warning);
    return false;
}

void OutputProcessors::addProcessor(OutputProcessor* p) {
    if (p == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(processorsLock);
    if (rangeIsValid(p)) {
        processors.push_back(p);
    } else {
        delete p; // rejected; nothing else owns it
    }
}
void OutputProcessors::removeProcessor(OutputProcessor* p) {
    // ProcessData() walks the chain under processorsLock, so once the
    // processor is out of the list (under the same lock) nothing can be using
    // it.  Removed processors used to be leaked.
    std::lock_guard<std::mutex> lock(processorsLock);
    auto it = std::find(processors.begin(), processors.end(), p);
    if (it != processors.end()) {
        processors.erase(it);
        // One loaded from outputprocessors.json (a playlist Remap "remove"
        // matches those too) is also on fromJsonProcessors, which the next
        // loadFromJSON() frees: take it off, or that frees it a second time.
        fromJsonProcessors.remove(p);
        delete p;
    }
}
void OutputProcessors::removeAll() {
    std::lock_guard<std::mutex> lock(processorsLock);
    // Everything in the chain, and the JSON processors rangeIsValid() kept
    // out of it, which are on fromJsonProcessors alone.
    for (OutputProcessor* a : fromJsonProcessors) {
        if (std::find(processors.begin(), processors.end(), a) == processors.end()) {
            delete a;
        }
    }
    fromJsonProcessors.clear();
    for (OutputProcessor* a : processors) {
        delete a;
    }
    processors.clear();
}

// Submodels, xLights groups and framebuffers have no range of output channels:
// getStartChannel() is 0 for all of them.
static bool hasOwnChannels(const PixelOverlayModel& m) {
    return m.getType() == "Channel";
}

// The start channel and channel count of each model loadFromJSON() looked up,
// 0 and 0 for one without channels of its own, -1 and -1 for a missing one.
static std::map<std::string, std::pair<int, int>> modelChannelsUsed;

static std::pair<int, int> modelChannels(const PixelOverlayModel* m) {
    if (!m) {
        return { -1, -1 };
    }
    return hasOwnChannels(*m) ? std::pair<int, int>(m->getStartChannel(), m->getChannelCount()) : std::pair<int, int>(0, 0);
}

bool OutputProcessors::modelsChanged() const {
    for (auto& [name, channels] : modelChannelsUsed) {
        if (modelChannels(PixelOverlayManager::INSTANCE.getModelShared(name).get()) != channels) {
            return true;
        }
    }
    return false;
}

// Set while loadFromJSON() creates the processors, on the main loop.
static std::vector<std::string>* configWarnings = nullptr;

void AddProcessorConfigWarning(const std::string& warning) {
    LogWarn(VB_CHANNELOUT, "%s\n", warning.c_str());
    if (configWarnings) {
        configWarnings->push_back(warning);
    } else {
        WarningHolder::AddWarning(warning);
    }
}

void OutputProcessors::loadFromJSON(const Json::Value& config) {
    // Build the whole new chain first and swap it in under one lock: removing
    // the old processors, unlocking and adding the new ones one at a time let
    // the output thread run a frame with part of the chain (a brightness or
    // current limit missing for a frame).  Only the processors created from
    // JSON are replaced; plugins may have added their own.
    std::list<OutputProcessor*> created;
    // A processor whose JSON holds a value of the wrong type ("1" for a
    // number, a list, null) threw Json::LogicError out of its constructor,
    // past everything up to std::terminate -- at startup, so with the config
    // saved fppd crash looped.  Refuse that one processor instead, with a
    // warning.
    //
    // Those warnings, and the ones the processors raise about their own values,
    // are raised below, once last time's are retracted.
    std::vector<std::string> raised;
    auto tryCreate = [this, &created, &raised](const Json::Value& v) {
        try {
            if (OutputProcessor* p = create(v)) {
                created.push_back(p);
            }
        } catch (const std::exception& e) {
            std::string what;
            if (v.isObject() && v["type"].isString()) {
                what = v["type"].asString();
            }
            if (what.empty()) {
                what = "an entry";
            }
            raised.push_back("Output processor " + what + " could not be loaded (" + e.what() +
                             "). Processor disabled.");
            LogErr(VB_CHANNELOUT, "%s\n", raised.back().c_str());
        }
    };
    configWarnings = &raised;
    modelChannelsUsed.clear();
    for (Json::Value::const_iterator itr = config.begin(); itr != config.end(); ++itr) {
        std::string name = itr.key().asString();
        if (name == "outputProcessors") {
            Json::Value val = *itr;
            if (val.isArray()) {
                for (int x = 0; x < val.size(); x++) {
                    tryCreate(val[x]);
                }
            } else {
                tryCreate(val);
            }
        }
    }
    configWarnings = nullptr;

    std::list<OutputProcessor*> old;
    {
        std::lock_guard<std::mutex> lock(processorsLock);
        for (auto& w : rejectedWarnings) {
            WarningHolder::RemoveWarning(w);
        }
        rejectedWarnings.clear();
        for (auto& w : raised) {
            WarningHolder::AddWarning(w);
            rejectedWarnings.push_back(w);
        }
        for (auto a : fromJsonProcessors) {
            processors.remove(a);
        }
        old.swap(fromJsonProcessors);
        for (auto p : created) {
            if (rangeIsValid(p)) {
                processors.push_back(p);
            }
            // owned either way, freed on the next reload
            fromJsonProcessors.push_back(p);
        }
    }
    // not running any more, and no longer reachable by the output thread
    for (auto a : old) {
        delete a;
    }
}
OutputProcessor* OutputProcessors::create(const Json::Value& config) {
    int active = config["active"].asInt();
    if (active == 1) {
        std::string type = config["type"].asString();
        if (type == "Remap") {
            return new RemapOutputProcessor(config);
        } else if (type == "Brightness") {
            return new BrightnessOutputProcessor(config);
        } else if (type == "Hold Value") {
            return new HoldValueOutputProcessor(config);
        } else if (type == "Set Value") {
            return new SetValueOutputProcessor(config);
        } else if (type == "Clamp Value") {
            return new ClampValueOutputProcessor(config);
        } else if (type == "Scale Value") {
            return new ScaleValueOutputProcessor(config);
        } else if (type == "Reorder Colors") {
            return new ColorOrderOutputProcessor(config);
        } else if (type == "Three to Four") {
            return new ThreeToFourOutputProcessor(config);
        } else if (type == "Override Zero") {
            return new OverrideZeroOutputProcessor(config);
        } else if (type == "Fold") {
            return new FoldOutputProcessor(config);
        } else {
            LogErr(VB_CHANNELOUT, "Unknown OutputProcessor type: %s\n", type.c_str());
        }
    } else {
        LogDebug(VB_CHANNELOUT, "Skipping disabled OutputProcessor\n");
    }
    return nullptr;
}

OutputProcessor* OutputProcessors::find(std::function<bool(OutputProcessor*)> f) const {
    std::lock_guard<std::mutex> lock(processorsLock);
    for (OutputProcessor* a : processors) {
        if (f(a)) {
            return a;
        }
    }
    return nullptr;
}

void OutputProcessors::GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) {
    // a playlist Remap entry adds and removes processors from other threads
    std::lock_guard<std::mutex> lock(processorsLock);
    for (OutputProcessor* a : processors) {
        a->GetRequiredChannelRanges(addRange);
    }
}

OutputProcessor::OutputProcessor() :
    description(),
    active(true) {
}

OutputProcessor::~OutputProcessor() {
}

void ProcessModelConfig(const Json::Value& config, std::string& model, int& start, int& count) {
    ProcessModelConfig(config, model, start, count, 1);
}

bool ProcessModelConfig(const Json::Value& config, std::string& model, int& start, int& count, int channelsPerCount) {
    if (config.isMember("model")) {
        model = config["model"].asString();
        if (!model.empty() && model != "<Use Start Channel>") {
            auto m_model = PixelOverlayManager::INSTANCE.getModelShared(model);
            modelChannelsUsed[model] = modelChannels(m_model.get());
            if (!m_model || !hasOwnChannels(*m_model)) {
                // start counts from the model's first channel, so without one
                // it means nothing: used as a channel of the whole show it put
                // the processor on some other prop.  A count of 0 is how a
                // processor has nothing to do.
                AddProcessorConfigWarning("Output processor " + config["type"].asString() + " is set to model '" + model +
                                          (m_model ? "', which has no channels of its own" : "', which does not exist") +
                                          ". Processor disabled.");
                start = 0;
                count = 0;
                return false;
            } else {
                int m_channel = m_model->getChannelCount();
                // 64 bit: start and count come from the file unchecked
                int64_t last = start + (int64_t)count * channelsPerCount - 1;
                LogDebug(VB_CHANNELOUT, "Before Model applied:   %d-%lld => Model: %s (%d channels)\n",
                         start, (long long)last, model.c_str(), m_channel);

                // start arrives 1-based within the model; getStartChannel() is the
                // model's 0-based absolute start, so the span still available from
                // offset is m_channel - offset + 1 channels.
                int offset = start;
                start = m_model->getStartChannel() + start - 1;

                if (last > m_channel) {
                    count = (m_channel - offset + 1) / channelsPerCount;
                    if (count < 0) {
                        count = 0;
                    }
                    LogWarn(VB_CHANNELOUT, "Output processor for Model: %s starting at channel %d would run past the end of the model (%d channels).  Restricting to %d channels\n",
                            model.c_str(), offset, m_channel, count * channelsPerCount);
                } else if (last < m_channel) {
                    LogInfo(VB_CHANNELOUT, "Output processor for Model: %s is using less channels (%d starting at %d) than overlay model has (%d).  This may be intentional\n",
                            model.c_str(), count * channelsPerCount, offset, m_channel);
                }
            }
        } else {
            model = "";
            --start;
        }
    } else {
        model = "";
        --start;
    }
    // Processors report start + count * (1, 3 or 4) in an int.  A start or a
    // count in the billions overflowed it into the inverted range that means
    // "nothing to do", rangeIsValid() let the processor through, and its
    // ProcessData() then wrote count channels from start: at boot, from
    // outputprocessors.json, so fppd crash looped.  Pin both just outside the
    // buffer instead, where the range still fails the check, and can't overflow.
    if (start < 0) {
        start = -1;
    } else if (start > (int)FPPD_MAX_CHANNELS) {
        start = FPPD_MAX_CHANNELS;
    }
    if (count > (int)FPPD_MAX_CHANNELS + 1) {
        count = FPPD_MAX_CHANNELS + 1;
    }
    return true;
}
