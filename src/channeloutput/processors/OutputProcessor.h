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

#include "../../Sequence.h"
#include "fpp-json-fwd.h"
#include <functional>

class OutputProcessor {
public:
    OutputProcessor();
    virtual ~OutputProcessor();

    virtual void ProcessData(unsigned char* channelData) const = 0;

    bool isActive() { return active; }

    enum OutputProcessorType {
        UNKNOWN,
        REMAP,
        SETVALUE,
        BRIGHTNESS,
        COLORORDER,
        HOLDVALUE,
        THREETOFOUR,
        OVERRIDEZERO,
        FOLD,
        CLAMPVALUE,
        SCALE
    };

    virtual OutputProcessorType getType() const { return UNKNOWN; }

    virtual void GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) = 0;

    virtual void GetRequiredChannelRange(int& min, int& max) final {
        min = 0;
        max = FPPD_MAX_CHANNELS;
    }

protected:
    std::string description;
    bool active;
};

class OutputProcessors {
public:
    OutputProcessors();
    ~OutputProcessors();

    void ProcessData(unsigned char* channelData) const;

    // The chain owns its processors.  addProcessor() takes ownership and
    // deletes one it rejects; removeProcessor() deletes the processor it
    // removes (a JSON-loaded one included), and does nothing to one that is
    // no longer in the chain (a config reload may already have replaced it).
    void addProcessor(OutputProcessor* p);
    void removeProcessor(OutputProcessor* p);

    OutputProcessor* find(std::function<bool(OutputProcessor*)> f) const;

    void loadFromJSON(const Json::Value& config);
    // Whether an overlay model that loadFromJSON() looked up has other channels
    // now, or came or went: its processors then have to be loaded again.  Main
    // loop only, like loadFromJSON().
    bool modelsChanged() const;

    void GetRequiredChannelRanges(const std::function<void(int, int)>& addRange);

protected:
    void removeAll();
    OutputProcessor* create(const Json::Value& config);
    bool rangeIsValid(OutputProcessor* p);

    mutable std::mutex processorsLock;
    std::list<OutputProcessor*> processors;
    std::list<OutputProcessor*> fromJsonProcessors;

    // warnings for processors addProcessor() refused and those raised with
    // AddProcessorConfigWarning(); retracted on the next loadFromJSON(), which
    // is when a corrected config arrives
    std::list<std::string> rejectedWarnings;
};

// For a processor's constructor: raises a warning about its configuration that
// comes down the next time the processors are loaded - when the user has
// presumably fixed it.  A plain AddWarning() raised from there stays up until
// fppd restarts.
void AddProcessorConfigWarning(const std::string& warning);

// Reads "model" from a processor's config, makes start a 0-based channel of the
// show and keeps the processor inside its model.  channelsPerCount is how many
// channels one of count takes: 1, or 3 or 4 where it counts nodes.  False if the
// model can't be used, which raised a warning; start and count are 0 then.
bool ProcessModelConfig(const Json::Value& config, std::string& model, int& start, int& count, int channelsPerCount);
void ProcessModelConfig(const Json::Value& config, std::string& model, int& start, int& count);
