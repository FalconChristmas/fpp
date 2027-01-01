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
#include "fpphttp.h" // drogon/HTTP helpers used here; no longer pulled transitively (see fpphttp_types.h)
#include "fpphttp_clientip.h" // getEffectiveClientIP() - FPP-internal, not in the plugin API

#include <sys/stat.h>
#include <dirent.h>

#include <algorithm> // std::sort/std::transform in the image file listing, preview ordering
#include <cctype> // tolower/isspace in parseColor
#include <cerrno> // strtoull range check in parseColor
#include <climits> // INT_MAX in the preview node numbering
#include <fcntl.h>
#include <filesystem> // image file listing for the Image effect's picker
#include <set>
#include <fstream> // virtualdisplaymap parse for model preview endpoint
#include <unistd.h> // write -- needed directly for NOPCH builds
#include <vector>

#include <Magick++.h>

#include <magick/type.h>

#include "../channeloutput/channeloutputthread.h"
#include "../common.h"
#include "../effects.h"
#include "../FileMonitor.h"
#include "../Sequence.h" // FPPD_MAX_CHANNELS bounds an overlay range
#include "../log.h"
#include "../settings.h"
#include "../Warnings.h" // InvalidConfigEntry -- needed directly for NOPCH builds

#include "PixelOverlay.h"
#include "PixelOverlayEffects.h"
#include "PixelOverlayModel.h"
#include "PixelOverlayModelFB.h"
#include "PixelOverlayModelSub.h"

// xLights model groups in the lazy index, for GET /api/models?groups=true.
// Filled by loadSubModelIndex() and cleared with the index, both under
// modelsLock.  Kept here rather than in PixelOverlayManager so the class
// layout, which plugins compile in (see PixelOverlay.h), does not change.
namespace {
struct ModelGroupSummary {
    std::string name;
    std::string displayName;
    int memberCount;
};
std::vector<ModelGroupSummary> modelGroupSummaries;
}

PixelOverlayManager PixelOverlayManager::INSTANCE;

class OverlayRange {
public:
    OverlayRange(int s, int e, int v) :
        start(s),
        end(e),
        value(v) {}

    int start = 0;
    int end = 0;
    int value = 0;
};

class PixelOverlayModelHolder {
public:
    PixelOverlayModel* model;
    std::map<std::string, std::function<void(PixelOverlayModel*)>> listeners;

    void toJson(Json::Value& json) const {
        if (model) {
            model->toJson(json);
        }
    }
};

bool PixelOverlayManager::parseColor(const std::string& c, uint32_t& color) {
    static const std::map<std::string, uint32_t> NAMES = {
        { "red", 0xFF0000 }, { "green", 0x00FF00 }, { "blue", 0x0000FF },
        { "yellow", 0xFFFF00 }, { "black", 0x000000 }, { "white", 0xFFFFFF },
        { "cyan", 0x00FFFF }, { "magenta", 0xFF00FF }, { "gray", 0x808080 },
        { "grey", 0x808080 }
    };
    color = 0;
    if (c.empty()) {
        return true;
    }
    std::string lc = c;
    std::transform(lc.begin(), lc.end(), lc.begin(), [](unsigned char ch) { return std::tolower(ch); });
    auto it = NAMES.find(lc);
    if (it != NAMES.end()) {
        color = it->second;
        return true;
    }
    // "#RRGGBB" (or "#RRGGBBWW") is hex; anything else is a number in C
    // notation ("0xFF0000", "16711680"). strtoull, not std::stoul: the latter
    // throws on garbage, and these strings come off MQTT topics.
    const char* digits = c.c_str();
    int base = 0;
    if (c[0] == '#') {
        digits++;
        base = 16;
    }
    if (*digits == '\0' || *digits == '-' || *digits == '+' || std::isspace((unsigned char)*digits)) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    unsigned long long v = strtoull(digits, &end, base);
    if (errno != 0 || *end != '\0' || v > 0xFFFFFFFFull) {
        return false;
    }
    color = (uint32_t)v;
    return true;
}

uint32_t PixelOverlayManager::mapColor(const std::string& c) {
    uint32_t color = 0;
    if (!parseColor(c, color)) {
        LogWarn(VB_CHANNELOUT, "Unrecognized color \"%s\", using black\n", c.c_str());
        return 0x000000;
    }
    return color;
}
void PixelOverlayManager::PixelOverlayModelHolder::toJson(Json::Value& v) const {
    if (model) {
        model->toJson(v);
    }
}
// Models removed from the map whose memory is still alive because something
// holds a reference (getModelShared()). A retired model must not be put back
// on the effect schedule or the active list: both hold raw pointers that
// outlive the last reference. Entries leave the set when the model is freed,
// so a new model at the same address is not mistaken for it. Leaf lock.
static std::mutex s_retiredLock;
static std::set<const PixelOverlayModel*> s_retired;
static bool isRetired(const PixelOverlayModel* m) {
    std::lock_guard<std::mutex> l(s_retiredLock);
    return s_retired.count(m) != 0;
}
static std::shared_ptr<PixelOverlayModel> makeModelOwner(PixelOverlayModel* m) {
    return std::shared_ptr<PixelOverlayModel>(m, [](PixelOverlayModel* p) {
        {
            std::lock_guard<std::mutex> l(s_retiredLock);
            s_retired.erase(p);
        }
        delete p;
    });
}

// One reload at a time: the save that writes model-overlays.json and the
// FileMonitor callback its write sets off both call reloadModels().
static std::mutex s_reloadLock;
// What each model loaded from model-overlays.json was defined as, by name, so
// a reload can leave the unchanged ones alone. Guarded by modelsLock.
static std::map<std::string, std::string> s_fileDefinitions;

// The model definitions in config/model-overlays.json, in file order, and its
// autoCreate if it has one. No file is no models. False when the file is
// there but unusable; the caller keeps what it has.
static bool readModelOverlaysFile(std::vector<Json::Value>& defs, bool& hasAutoCreate, bool& autoCreate) {
    std::string filename(FPP_DIR_CONFIG("/model-overlays.json"));
    if (!FileExists(filename)) {
        return true;
    }
    Json::Value root;
    if (!LoadJsonFromFile(filename, root, JsonRoot::Object)) {
        LogErr(VB_CHANNELOUT, "Error parsing model-overlays.json.\n");
        return false;
    }
    if (root["autoCreate"].isBool()) {
        hasAutoCreate = true;
        autoCreate = root["autoCreate"].asBool();
    }
    const Json::Value& models = root["models"];
    if (!models.isNull() && !models.isArray()) {
        LogErr(VB_CHANNELOUT, "model-overlays.json: \"models\" is not an array - no models loaded from it\n");
        return false;
    }
    for (Json::ArrayIndex c = 0; c < models.size(); c++) {
        defs.push_back(models[c]);
    }
    return true;
}

PixelOverlayManager::PixelOverlayManager() :
    numActive(0) {
}
PixelOverlayManager::~PixelOverlayManager() {
    if (updateThread != nullptr) {
        std::unique_lock<std::mutex> l(threadLock);
        threadKeepRunning = false;
        l.unlock();
        threadCV.notify_all();
        updateThread->join();
        delete updateThread;
        updateThread = nullptr;
    }
    for (auto& a : models) {
        a.second.model = nullptr;
        a.second.owner.reset();
    }
    models.clear();
    modelNames.clear();
}
void PixelOverlayManager::Initialize() {
    loadModelMap();
    loadFonts();
    RegisterCommands();
    // Not modificationsOnly: the config directory is watched too, so a file
    // that is created, replaced by a rename or deleted is seen as well.
    for (const char* f : { "/model-overlays.json", "/xlights-submodels.json", "/xlights-modelgroups.json" }) {
        FileMonitor::INSTANCE.AddFile("PixelOverlayManager", FPP_DIR_CONFIG(f), [this]() {
            reloadModels();
        });
    }
}

void PixelOverlayManager::addModel(Json::Value config) {
    PixelOverlayModel* pmodel = nullptr;

    // The definition comes from an unchecked file; isMember() and asString()
    // throw on the wrong JSON types, and nothing above here catches.
    if (!config.isObject() || (config.isMember("Type") && !config["Type"].isString())) {
        LogErr(VB_CHANNELOUT, "PixelOverlayManager::addModel() - skipping a model definition that is not an object with a text Type\n");
        return;
    }
    if (!config.isMember("Type"))
        config["Type"] = "Channel";

    std::string type = config["Type"].asString();

    // The first definition of a name wins (see below). A second is turned away
    // before it is built: building it mapped the first one's shared memory
    // block by name, and deleting it unlinked it, so programs outside fppd
    // lost their view of the model that stayed. The name is read and cleaned
    // the way the constructor does it.
    std::string newName;
    if (PixelOverlayModel::configName(config, newName)) {
        std::unique_lock<std::recursive_mutex> lock(modelsLock);
        auto it = models.find(newName);
        if (it != models.end() && it->second.model) {
            LogWarn(VB_CHANNELOUT, "A pixel overlay model named \"%s\" already exists; ignoring the second definition\n",
                    newName.c_str());
            return;
        }
    }

    if (type == "Channel") {
        if (config.isMember("StartChannel") && config.isMember("ChannelCount") && config.isMember("StringCount")) {
            pmodel = new PixelOverlayModel(config);
        } else {
            std::string name;
            if (config["Name"].isString()) {
                name = config["Name"].asString();
            }
            LogWarn(VB_CHANNELOUT, "PixelOverlayManager::loadModelMap() - invalid configuration for model %s\n", name.c_str());
        }
    } else if (type == "FB") {
        pmodel = new PixelOverlayModelFB(config);
    } else if (type == "Sub") {
        pmodel = new PixelOverlayModelSub(config);
    }

    if (pmodel && !pmodel->isValid()) {
        // Its definition was rejected, or its channel data could not be
        // allocated, so every accessor on it would index a null pointer. Drop
        // it; the constructor has already logged why.
        LogErr(VB_CHANNELOUT, "PixelOverlayManager::addModel() - model %s was not created\n",
               pmodel->getName().c_str());
        delete pmodel;
        pmodel = nullptr;
    }

    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    if (pmodel && models.count(pmodel->getName()) && models[pmodel->getName()].model) {
        // Replacing the live model in place used to leak it, and freeing it
        // here instead would pull it out from under the active list and the
        // effect thread. The first definition of a name wins; anything that
        // genuinely replaces a model removes the old one first. Only a name
        // added from two threads at once gets this far (checked above); the
        // one built second has mapped the first one's block, so it gives its
        // names up without unlinking them before it goes.
        LogWarn(VB_CHANNELOUT, "A pixel overlay model named \"%s\" already exists; ignoring the second definition (added concurrently)\n",
                pmodel->getName().c_str());
        pmodel->abandonSharedMemoryNames();
        delete pmodel;
        pmodel = nullptr;
    }
    if (pmodel) {
        models[pmodel->getName()].owner = makeModelOwner(pmodel);
        models[pmodel->getName()].model = pmodel;
        modelNames.push_back(pmodel->getName());
        ++modelsGeneration;
        // Resolve submodel parents as models arrive, not at a first
        // setState() that a VirtualMatrix in pass-through never makes: a new
        // submodel whose parent is here, and every submodel of a new model.
        const std::string& name = pmodel->getName();
        for (auto& m : models) {
            PixelOverlayModelSub* sub = dynamic_cast<PixelOverlayModelSub*>(m.second.model);
            if (!sub) {
                continue;
            }
            auto p = models.find(sub->getParentName());
            if ((sub == pmodel && p != models.end() && p->second.model) ||
                (sub != pmodel && sub->getParentName() == name)) {
                sub->resolveParent();
            }
        }
        for (auto& l : models[name].listeners) {
            l.second(pmodel);
        }
    }
}

void PixelOverlayManager::loadModelMap() {
    LogDebug(VB_CHANNELOUT, "PixelOverlayManager::loadModelMap()\n");
    if (updateThread != nullptr) {
        std::unique_lock<std::mutex> l(threadLock);
        threadKeepRunning = false;
        updates.clear();
        l.unlock();
        threadCV.notify_all();
        updateThread->join();
        delete updateThread;
        updateThread = nullptr;
    }
    for (auto& a : models) {
        for (auto& l : a.second.listeners) {
            l.second(a.second.model);
        }
        a.second.model = nullptr;
        a.second.owner.reset();
    }
    models.clear();
    modelNames.clear();
    ++modelsGeneration;
    // Drop the lazy submodel index so a re-uploaded xlights-submodels.json is
    // picked up on the next reference.
    subModelConfigs.clear();
    modelGroupSummaries.clear();
    subModelIndexLoaded = false;
    ConvertCMMFileToJSON();

    std::vector<Json::Value> defs;
    bool hasAutoCreate = false;
    bool fileAutoCreate = true;
    if (!readModelOverlaysFile(defs, hasAutoCreate, fileAutoCreate)) {
        return;
    }
    if (hasAutoCreate) {
        autoCreate = fileAutoCreate;
    }
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    s_fileDefinitions.clear();
    for (size_t c = 0; c < defs.size(); c++) {
        std::string name;
        if (PixelOverlayModel::configName(defs[c], name) && !s_fileDefinitions.count(name)) {
            s_fileDefinitions[name] = SaveJsonToString(defs[c], "");
        }
        // Runs at startup with nothing above it to catch: a throw here was a
        // crash on every boot until someone fixed the file by hand.
        try {
            addModel(defs[c]);
        } catch (const std::exception& e) {
            LogErr(VB_CHANNELOUT, "model-overlays.json: skipping model %d: %s\n", (int)c, e.what());
        }
    }
}

// Takes `name`'s model out of the map, the way a model that goes away while
// fppd runs has to go. modelsLock is held. The returned reference goes to
// finishRetiring() once modelsLock is released.
std::shared_ptr<PixelOverlayModel> PixelOverlayManager::retireModelLocked(const std::string& name) {
    auto it = models.find(name);
    if (it == models.end() || !it->second.model) {
        return nullptr;
    }
    PixelOverlayModel* pmodel = it->second.model;
    // Every submodel of this model lets go of it before it is freed. A
    // submodel caches its parent pointer the first time it resolves it,
    // and the parent's destructor only reaches the children currently
    // enabled within it, so a disabled one (or one refused for lying
    // outside the parent) kept a dangling pointer across an output
    // reload. Enabling it again called into the freed model and put it
    // back on the active list. Done under modelsLock, before the model
    // leaves the map, so nothing can resolve it again in between.
    for (auto& m : models) {
        PixelOverlayModelSub* sub = dynamic_cast<PixelOverlayModelSub*>(m.second.model);
        if (sub && sub->getParentName() == name) {
            sub->resetParent();
        }
    }
    // Retired before it leaves the map: from here a reference holder can
    // still use it, but nothing may schedule it or make it active again.
    {
        std::lock_guard<std::mutex> l(s_retiredLock);
        s_retired.insert(pmodel);
    }
    // Its shm names go now, under modelsLock, before a replacement can
    // be created with them: a holder can keep it alive past that, and its
    // destructor unlinked the replacement's segments.
    pmodel->releaseSharedMemoryNames();
    std::shared_ptr<PixelOverlayModel> owner = std::move(it->second.owner);
    modelNames.remove(name);
    it->second.model = nullptr;
    ++modelsGeneration;
    for (auto& l : it->second.listeners) {
        l.second(nullptr);
    }
    return owner;
}

// The rest of retiring a model, with modelsLock released, which
// removePeriodicUpdateAndWait() requires: it waits for a running update of
// the model to finish.
void PixelOverlayManager::finishRetiring(std::shared_ptr<PixelOverlayModel> owner) {
    if (!owner) {
        return;
    }
    PixelOverlayModel* pmodel = owner.get();
    removePeriodicUpdateAndWait(pmodel);
    std::unique_lock<std::recursive_mutex> alock(activeModelsLock);
    activeModels.remove(pmodel);
    updateActiveCountLocked();
    alock.unlock();

    // Frees it now, or when the last getModelShared() holder lets go -
    // a bulk data PUT or effect start that looked it up before this, a
    // playlist image entry until its next draw, or a submodel's
    // setState() on the effect or output thread. The destructor takes no
    // overlay lock and touches nothing by name, so any of those threads
    // can run it.
    owner.reset();
}

// Brings the models in line with config/model-overlays.json,
// xlights-submodels.json and xlights-modelgroups.json without a restart:
// fppd calls it when one of them is written (FileMonitor) and when
// POST /api/models saves the first.
//
// A model whose definition is unchanged is left alone - its state, its
// running effect and its shared memory carry on - so saving the same files
// again changes nothing. A model whose definition changed or went is retired
// as an output reload retires an auto-created model, and a changed or new one
// is created. xLights submodels and groups are built from the index on first
// use; when anything changed they are all dropped, to be built again from the
// new files (and the new parents) the next time they are named.
// Auto-created models belong to the outputs and are not touched.
void PixelOverlayManager::reloadModels() {
    std::lock_guard<std::mutex> rl(s_reloadLock);

    std::vector<Json::Value> defs;
    bool hasAutoCreate = false;
    bool fileAutoCreate = true;
    if (!readModelOverlaysFile(defs, hasAutoCreate, fileAutoCreate)) {
        LogWarn(VB_CHANNELOUT, "model-overlays.json could not be used; keeping the models already loaded\n");
        return;
    }
    std::map<std::string, std::string> newDefinitions;
    std::vector<std::pair<std::string, Json::Value>> fileModels;
    for (auto& d : defs) {
        std::string name;
        if (!PixelOverlayModel::configName(d, name) || newDefinitions.count(name)) {
            continue; // addModel() turns these away; see loadModelMap()
        }
        newDefinitions[name] = SaveJsonToString(d, "");
        fileModels.emplace_back(name, d);
    }

    std::vector<std::shared_ptr<PixelOverlayModel>> retired;
    std::vector<Json::Value> toAdd;
    {
        std::unique_lock<std::recursive_mutex> lock(modelsLock);
        std::vector<std::string> changed;
        for (auto& m : models) {
            if (!m.second.model || m.second.model->isAutoCreated()) {
                continue;
            }
            auto was = s_fileDefinitions.find(m.first);
            if (was != s_fileDefinitions.end()) {
                auto now = newDefinitions.find(m.first);
                if (now == newDefinitions.end() || now->second != was->second) {
                    changed.push_back(m.first);
                }
            }
        }

        // The index is read again from the new files. Only one that was
        // loaded can have built any models.
        bool hadIndex = subModelIndexLoaded;
        std::map<std::string, std::string> oldSubModels;
        oldSubModels.swap(subModelConfigs);
        modelGroupSummaries.clear();
        subModelIndexLoaded = false;
        if (hadIndex) {
            loadSubModelIndex();
        }

        bool anyChange = s_fileDefinitions != newDefinitions ||
                         (hadIndex && oldSubModels != subModelConfigs);
        if (anyChange) {
            for (auto& m : models) {
                if (m.second.model && !m.second.model->isAutoCreated() &&
                    !s_fileDefinitions.count(m.first) && oldSubModels.count(m.first) &&
                    std::find(changed.begin(), changed.end(), m.first) == changed.end()) {
                    changed.push_back(m.first);
                }
            }
        }
        for (auto& name : changed) {
            retired.push_back(retireModelLocked(name));
        }
        for (auto& f : fileModels) {
            auto it = models.find(f.first);
            if (it == models.end() || !it->second.model) {
                toAdd.push_back(f.second);
            }
        }
        s_fileDefinitions.swap(newDefinitions);
        // Written only when it changes: the outputs read it with no lock.
        if (hasAutoCreate && autoCreate != fileAutoCreate) {
            autoCreate = fileAutoCreate;
        }
        if (anyChange) {
            LogInfo(VB_CHANNELOUT, "Pixel overlay models reloaded: %d removed or replaced, %d created\n",
                    (int)changed.size(), (int)toAdd.size());
        }
    }
    for (auto& o : retired) {
        finishRetiring(std::move(o));
    }
    for (auto& c : toAdd) {
        try {
            addModel(c);
        } catch (const std::exception& e) {
            LogErr(VB_CHANNELOUT, "model-overlays.json: skipping a model: %s\n", e.what());
        }
    }
}

void PixelOverlayManager::ConvertCMMFileToJSON() {
    FILE* fp;
    char buf[64];
    char* s;
    int startChannel;
    int channelCount;
    std::string filename(FPP_DIR_MEDIA("/channelmemorymaps"));

    if (!FileExists(filename)) {
        return;
    }
    Json::Value result;

    LogDebug(VB_CHANNELOUT, "Loading Channel Memory Map data.\n");
    fp = fopen(filename.c_str(), "r");
    if (fp == NULL) {
        LogErr(VB_CHANNELOUT, "Could not open Channel Memory Map config file %s\n", filename.c_str());
        return;
    }

    while (fgets(buf, 64, fp) != NULL) {
        if (buf[0] == '#') {
            // Allow # comments for testing
            continue;
        }
        Json::Value model;
        char* saveptr = nullptr; // for thread-safe strtok_r below

        // Name
        s = strtok_r(buf, ",", &saveptr);
        if (s) {
            std::string modelName = s;
            model["Name"] = modelName;
        } else {
            continue;
        }

        // Start Channel
        s = strtok_r(NULL, ",", &saveptr);
        if (!s)
            continue;
        startChannel = strtol(s, NULL, 10);
        if (startChannel <= 0) {
            continue;
        }
        model["StartChannel"] = startChannel;

        // Channel Count
        s = strtok_r(NULL, ",", &saveptr);
        if (!s)
            continue;
        channelCount = strtol(s, NULL, 10);
        if (channelCount <= 0) {
            continue;
        }
        model["ChannelCount"] = channelCount;

        // Orientation
        s = strtok_r(NULL, ",", &saveptr);
        if (!s)
            continue;
        model["Orientation"] = !strcmp(s, "vertical") ? "vertical" : "horizontal";

        // Start Corner
        s = strtok_r(NULL, ",", &saveptr);
        if (!s)
            continue;
        model["StartCorner"] = s;

        // String Count
        s = strtok_r(NULL, ",", &saveptr);
        if (!s)
            continue;
        model["StringCount"] = (int)strtol(s, NULL, 10);

        // Strands Per String
        s = strtok_r(NULL, ",", &saveptr);
        if (!s)
            continue;
        model["StrandsPerString"] = (int)strtol(s, NULL, 10);
        result["models"].append(model);
    }
    fclose(fp);

    // Only once the models are saved, or a failed save loses them.
    if (SaveJsonToFile(result, FPP_DIR_CONFIG("/model-overlays.json"))) {
        remove(filename.c_str());
    }
}

// Holds output running for a moment after the last overlay goes away, so the
// frame that clears its channels is actually sent. Kept apart from numActive,
// which is recomputed from the active lists and would erase a bump made to it.
static std::atomic_int s_holdOutput{ 0 };
static void holdOutputBriefly() {
    s_holdOutput++;
    std::this_thread::sleep_for(std::chrono::milliseconds(125));
    s_holdOutput--;
}

bool PixelOverlayManager::hasActiveOverlays() {
    // Asked a few times a frame and every main-loop pass.  A hint only:
    // doOverlays() takes activeModelsLock for the models themselves.
    return numActive.load(std::memory_order_relaxed) > 0 || s_holdOutput.load(std::memory_order_relaxed) > 0;
}
// Caller holds activeModelsLock.
void PixelOverlayManager::updateActiveCountLocked() {
    numActive = (int)(activeModels.size() + activeRanges.size());
}
void PixelOverlayManager::resetChildParent(const std::string& name) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    PixelOverlayModel* model = getModelLocked(name);
    if (model) {
        PixelOverlayModelSub* subModel = dynamic_cast<PixelOverlayModelSub*>(model);
        if (subModel) {
            subModel->resetParent();
        }
    }
}

// Brings m's membership of activeModels in line with m->needsOutput(). The
// old/new states are deliberately ignored: a model is active for two reasons
// (its own state, and enabled submodels within it) that change on different
// threads, and acting on each transition separately pushed a parent twice
// (children first, then its own enable) and later dropped it while children
// still needed it - and the counter drifted with every duplicate, so output
// never idled again. Recomputing under the lock converges whatever order the
// calls arrive in.
void PixelOverlayManager::modelStateChanged(PixelOverlayModel* m, const PixelOverlayState& old, const PixelOverlayState& state) {
    std::unique_lock<std::recursive_mutex> lock(activeModelsLock);
    // A removed model still referenced elsewhere can have its state set, but
    // must never reach the output thread again.
    bool want = m->needsOutput() && !isRetired(m);
    bool present = std::find(activeModels.begin(), activeModels.end(), m) != activeModels.end();
    if (want && !present) {
        activeModels.push_back(m);
    } else if (!want && present) {
        activeModels.remove(m);
    }
    updateActiveCountLocked();
    lock.unlock();
    if (numActive > 0) {
        StartChannelOutputThread();
    }
}

// For doOverlays(), which holds activeModelsLock.
//
// The sub-models come first.  Which ones is settled before the first one is
// drawn, as drawing changes what the others would find:
// - One with something new, its own or from a submodel of its own, is drawn on
//   top of the others.  Several are drawn in the order they were enabled.
// - If its parent has something new, that may cover all submodels there, so all
//   are drawn again.
// - One with a submodel that is drawn again covers those that were drawn after
//   it, so they are drawn again too.
// The ones drawn again come before the new ones, in the order they were last
// drawn, so where submodels overlap the same one stays on top.
static void drawActiveModels(const std::list<PixelOverlayModel*>& activeModels, uint8_t* channels) {
    struct Parent {
        PixelOverlayModel* model;
        uint64_t redraw; // its submodels last drawn at this number or later
        int sub = -1; // where it is in subs, if it is a submodel itself
        bool drawnInto = false;
    };
    struct Sub {
        PixelOverlayModelSub* model;
        bool active;
        bool dirty; // it has something new of its own
        bool hasNew;
        int parent = -1; // the model it draws into, in parents
        int self = -1;   // where it is in parents, if it has submodels
        int depth = 0;   // how many submodels there are below it
    };
    constexpr uint64_t NONE = UINT64_MAX;
    // Kept to save the allocations; all under activeModelsLock.
    static std::vector<Parent> parents;
    static std::vector<Sub> subs;
    static std::vector<int> toDraw;
    // Models change on other threads too.  A change that comes after the
    // submodels were drawn covers them, and nothing tells it from one before.
    // So the submodels of a model that was dirty when it was drawn are drawn
    // once more in the next frame.  (These are compared only: a model may be
    // gone by then.)
    static std::vector<const PixelOverlayModel*> drawnDirty;
    static std::vector<const PixelOverlayModel*> drawnDirtyBefore;
    parents.clear();
    subs.clear();
    toDraw.clear();
    drawnDirtyBefore.swap(drawnDirty);
    drawnDirty.clear();
    auto addSub = [](PixelOverlayModel* m, bool active) {
        const bool dirty = m->needRefresh();
        subs.push_back({ static_cast<PixelOverlayModelSub*>(m), active, dirty, dirty });
    };
    for (auto m : activeModels) {
        if (m->getType() == "Sub") {
            addSub(m, true);
        }
    }
    for (int i = 0; i < (int)subs.size(); i++) { // it grows
        PixelOverlayModel* m = subs[i].model->isGridMode() ? nullptr : subs[i].model->drawsInto();
        if (!m) {
            continue;
        }
        auto it = std::find_if(parents.begin(), parents.end(), [m](const Parent& p) { return p.model == m; });
        subs[i].parent = it - parents.begin();
        if (it != parents.end()) {
            continue;
        }
        const bool before = std::find(drawnDirtyBefore.begin(), drawnDirtyBefore.end(), m) != drawnDirtyBefore.end();
        parents.push_back({ m, before || m->needRefresh() ? 0 : NONE });
        if (m->getType() == "Sub") {
            // One that was added after its submodel was enabled does not know of
            // it, and may not be active.
            auto s = std::find_if(subs.begin(), subs.end(), [m](const Sub& o) { return o.model == m; });
            const int at = s - subs.begin();
            if (s == subs.end()) {
                addSub(m, false);
            }
            parents.back().sub = at;
            subs[at].self = parents.size() - 1;
        }
    }
    int depths = 0;
    for (auto& s : subs) {
        for (int p = s.parent; p >= 0 && parents[p].sub >= 0; p = subs[parents[p].sub].parent) {
            s.depth++;
        }
        depths = std::max(depths, s.depth);
    }
    for (int depth = depths; depths && depth >= 0; depth--) { // the topmost ones first
        for (auto& s : subs) {
            if (s.depth != depth || s.parent < 0) {
                continue;
            }
            Parent& p = parents[s.parent];
            if (s.hasNew) {
                if (p.sub >= 0) {
                    subs[p.sub].hasNew = true;
                }
            } else if (s.self >= 0 && parents[s.self].redraw != NONE) {
                p.redraw = std::min(p.redraw, s.model->lastDrawn());
            }
        }
    }
    for (int i = 0; i < (int)subs.size(); i++) {
        const Sub& s = subs[i];
        if (s.model->isGridMode() || (s.parent >= 0 && (s.hasNew || s.model->lastDrawn() >= parents[s.parent].redraw))) {
            toDraw.push_back(i);
        }
    }
    std::stable_sort(toDraw.begin(), toDraw.end(), [](int a, int b) {
        auto order = [](const Sub& s) { return s.hasNew || s.model->isGridMode() ? UINT64_MAX : s.model->lastDrawn(); };
        return subs[a].depth != subs[b].depth ? subs[a].depth > subs[b].depth : order(subs[a]) < order(subs[b]);
    });
    auto noteDirty = [](PixelOverlayModel* m) {
        if (m->needRefresh()) {
            drawnDirty.push_back(m);
        }
    };
    for (int i : toDraw) {
        const Sub& s = subs[i];
        if (s.self >= 0) {
            noteDirty(s.model);
        }
        if (s.model->isGridMode()) {
            s.model->doOverlay(channels);
        } else if (s.model->drawIntoParent(parents[s.parent].model, s.dirty, s.active)) {
            parents[s.parent].drawnInto = true;
        }
    }
    // Then do any non-subs, each once for all that was drawn into it.  One that
    // is not active is drawn here too, see above.  (It is not freed meanwhile,
    // that takes the lock.)
    auto drawModel = [&](PixelOverlayModel* m) {
        auto p = std::find_if(parents.begin(), parents.end(), [m](const Parent& o) { return o.model == m; });
        if (p != parents.end()) {
            noteDirty(m);
            if (p->drawnInto) {
                m->setBufferIsDirty(true); // or a framebuffer may not draw it
                p->drawnInto = false;
            }
        }
        m->doOverlay(channels);
    };
    for (auto m : activeModels) {
        if (m->getType() != "Sub") {
            drawModel(m);
        }
    }
    for (auto& p : parents) {
        if (p.sub < 0 && p.drawnInto) {
            drawModel(p.model);
        }
    }
}

// Runs on the channel output thread, once per frame.
//
// LOCK ORDER: nothing reached from here may take modelsLock. This function
// holds activeModelsLock for the whole pass, while every HTTP handler takes
// modelsLock first and then activeModelsLock (via setState() ->
// modelStateChanged()). Acquiring them in this order deadlocks the two threads
// against each other, and the symptom is nasty: fppd keeps running and
// /api/fppd/status keeps answering 200, but every /api/overlays and /api/models
// request hangs forever and overlays stop updating, so a health check will not
// notice. PixelOverlayModelSub::doOverlay() used to resolve its parent through
// getModel() from here; see the note on PixelOverlayModelSub::foundParent().
//
// removeAutoOverlayModel() and getActiveOverlayEffects() both drop modelsLock
// (or snapshot) before touching activeModelsLock for the same reason.
void PixelOverlayManager::doOverlays(uint8_t* channels) {
    if (numActive == 0) {
        return;
    }
    std::unique_lock<std::recursive_mutex> lock(activeModelsLock);
    // First, flush any buffers
    for (auto m : activeModels) {
        if (m->overlayBufferIsDirty()) {
            m->flushOverlayBuffer();
        }
    }
    // Second, do any sub-models, then any non-subs
    drawActiveModels(activeModels, channels);

    for (auto& m : activeRanges) {
        for (int s = m.start; s <= m.end; s++) {
            channels[s] = m.value;
        }
    }
    lock.unlock();
    std::unique_lock<std::mutex> l(threadLock);
    while (!afterOverlayModels.empty()) {
        PixelOverlayModel* m = afterOverlayModels.front();
        afterOverlayModels.pop_front();
        // Pop and mark in flight under one hold of threadLock: dropping the
        // lock with the model owned by neither the list nor the in-flight set
        // is the window removeAutoOverlayModel() used to delete it in.
        runEffectUpdateLocked(m, l, nullptr);
    }
}

PixelOverlayModel* PixelOverlayManager::getModel(const std::string& name) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    return getModelLocked(name);
}
std::shared_ptr<PixelOverlayModel> PixelOverlayManager::getModelShared(const std::string& name) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    PixelOverlayModel* m = getModelLocked(name); // materializes a lazy submodel
    if (!m) {
        return nullptr;
    }
    return models[m->getName()].owner;
}
bool PixelOverlayManager::tryGetModel(const std::string& name, PixelOverlayModel*& model) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock, std::try_to_lock);
    if (!lock.owns_lock()) {
        return false;
    }
    model = getModelLocked(name);
    return true;
}
PixelOverlayModel* PixelOverlayManager::getModelLocked(const std::string& name) {
    auto a = models.find(name);
    if (a != models.end() && a->second.model) {
        return a->second.model;
    }
    // Not a loaded model -- it may be a lazily-loaded xLights submodel or
    // group.  An entry with no model is only a listener's place-holder
    // (addModelListener() before the first lookup, as video output does).
    return materializeSubModelLocked(name);
}

// Parse config/xlights-submodels.json once into a lightweight name -> compact
// config index.  Never called at boot; only on the first submodel reference or
// discovery request, so systems that never use submodels pay nothing.
void PixelOverlayManager::loadSubModelIndex() {
    if (subModelIndexLoaded) {
        return;
    }
    subModelIndexLoaded = true; // set regardless so a missing file isn't re-stat'd repeatedly

    // Each entry is checked before it is read: the index is marked loaded
    // above, so a throw here would leave every submodel missing until fppd
    // restarts.  An entry without a string Name is skipped.
    auto addEntries = [this](const Json::Value& list, const char* file) {
        for (Json::ArrayIndex c = 0; list.isArray() && c < list.size(); c++) {
            if (!list[c].isObject() || !list[c]["Name"].isString()) {
                WarningHolder::InvalidConfigEntry(file, "entry " + std::to_string(c + 1) + " has no Name");
                continue;
            }
            std::string nm = PixelOverlayModel::normalizedName(list[c]["Name"].asString());
            subModelConfigs[nm] = SaveJsonToString(list[c], "");
        }
    };
    // The groups file is read whether or not a submodels file exists: a
    // missing submodels file used to return here first, so a show with only
    // groups had none.
    std::string filename(FPP_DIR_CONFIG("/xlights-submodels.json"));
    if (FileExists(filename)) {
        Json::Value root;
        if (LoadJsonFromFile(filename, root, JsonRoot::Object)) {
            addEntries(root["submodels"], "xlights-submodels.json");
        } else {
            LogErr(VB_CHANNELOUT, "Error parsing xlights-submodels.json.\n");
        }
    }

    // Model groups share the same lazy index and the same "Sub" materialization
    // path (they are channelgrid Subs spanning multiple members).
    std::string groupFile(FPP_DIR_CONFIG("/xlights-modelgroups.json"));
    if (FileExists(groupFile)) {
        Json::Value groot;
        if (LoadJsonFromFile(groupFile, groot, JsonRoot::Object)) {
            addEntries(groot["modelgroups"], "xlights-modelgroups.json");
            // The group list.  A polar entry is a view of one model, not a
            // group of models, so it is left out.
            const Json::Value& list = groot["modelgroups"];
            for (Json::ArrayIndex c = 0; list.isArray() && c < list.size(); c++) {
                const Json::Value& g = list[c];
                if (!g.isObject() || !g["Name"].isString() ||
                    (g["BufferStyle"].isString() && g["BufferStyle"].asString() == "polar")) {
                    continue;
                }
                ModelGroupSummary sum;
                sum.name = PixelOverlayModel::normalizedName(g["Name"].asString());
                sum.displayName = g["DisplayName"].isString() ? g["DisplayName"].asString() : g["Name"].asString();
                sum.memberCount = g["MemberCount"].isInt() ? g["MemberCount"].asInt() : 0;
                modelGroupSummaries.push_back(sum);
            }
        } else {
            LogErr(VB_CHANNELOUT, "Error parsing xlights-modelgroups.json.\n");
        }
    }
    LogDebug(VB_CHANNELOUT, "Loaded xLights submodel/group index: %d entries\n", (int)subModelConfigs.size());
}

// Materialize a single submodel (build the live PixelOverlayModelSub) the first
// time it is referenced.  Returns nullptr if the name is not a known submodel.
PixelOverlayModel* PixelOverlayManager::materializeSubModelLocked(const std::string& name) {
    if (!subModelIndexLoaded) {
        loadSubModelIndex();
    }
    auto it = subModelConfigs.find(name);
    if (it == subModelConfigs.end()) {
        return nullptr;
    }
    Json::Value config;
    if (!LoadJsonFromString(it->second, config)) {
        LogErr(VB_CHANNELOUT, "Error parsing cached submodel config for %s\n", name.c_str());
        return nullptr;
    }
    try {
        addModel(config);
    } catch (const std::exception& e) {
        // Reached from effect threads and MQTT commands, where nothing
        // catches. addModel() is not expected to throw any more; this keeps
        // a lazy lookup from ever being the thing that does.
        LogErr(VB_CHANNELOUT, "Could not create submodel %s: %s\n", name.c_str(), e.what());
        return nullptr;
    }
    auto a = models.find(name);
    return (a != models.end()) ? a->second.model : nullptr;
}
void PixelOverlayManager::addModelListener(const std::string& name, const std::string& id, std::function<void(PixelOverlayModel*)> listener) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    models[name].listeners[id] = listener;
}
void PixelOverlayManager::removeModelListener(const std::string& name, const std::string& id) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    auto a = models.find(name);
    if (a != models.end()) {
        a->second.listeners.erase(id);
    }
}

// A font file GraphicsMagick (FreeType) can draw with: TrueType, OpenType, a
// TrueType collection (its first face) or Type 1.  Any case: macOS has .TTF
// and .OTF files, and most of its own fonts are .ttc collections.
static bool isFontFile(const std::string& name) {
    if (name.size() < 4) {
        return false;
    }
    std::string ext = name.substr(name.size() - 4);
    for (char& c : ext) {
        c = (char)tolower((unsigned char)c);
    }
    return ext == ".ttf" || ext == ".otf" || ext == ".ttc" || ext == ".pfb";
}
// The newest thing asked of a model wins.  A fill or clear redraws the whole
// model, so it ends whatever effect is running there -- the effect would
// otherwise overwrite it on its next update -- as the bulk pixel PUT already
// did.  A state change or a single pixel doesn't redraw the model, so a
// running effect carries on under it; but a pending Stop Effects, which blanks
// and disables the model a frame later, is cancelled by either: a fill, a
// state or a pixel sent after the stop is the newer instruction.
static void retireEffectFor(PixelOverlayModel* m, bool onlyAStop) {
    std::unique_lock<std::recursive_mutex> l(m->getRunningEffectMutex());
    RunningEffect* e = m->getRunningEffect();
    if (e && (!onlyAStop || e->name() == "Stop Effects")) {
        m->setRunningEffect(nullptr, 25); // one no-op tick, then dropped
    }
}

static void findFonts(const std::string& dir, std::map<std::string, std::string>& fonts) {
    DIR* dp;
    struct dirent* ep;

    dp = opendir(dir.c_str());
    if (dp != NULL) {
        while ((ep = readdir(dp))) {
            // ".", ".." and hidden entries all start with a dot.
            //
            // This used to be done by requiring a dot ANYWHERE in the name and
            // rejecting one at position 0, which quietly made the recursion
            // below dead code: every font on the system lives in a directory
            // named for its family -- truetype/liberation, truetype/noto,
            // truetype/lato, truetype/dejavu -- and not one of those names
            // contains a dot, so each was skipped before it could be recursed
            // into. The only fonts that ever reached the map were the .pfb
            // files sitting flat in /usr/share/fonts/X11/Type1, which is why
            // the overlay Font list offered 35 URW faces and none of the
            // several hundred TrueType fonts actually installed.
            if (ep->d_name[0] == '.') {
                continue;
            }

            struct stat statbuf;
            std::string dname = dir;
            dname += ep->d_name;
            if (lstat(dname.c_str(), &statbuf) != 0) {
                // Raced with a delete, or we cannot stat it; either way there is
                // nothing to classify. Checked because the fields were
                // previously read whether or not the call succeeded.
                continue;
            }
            if (S_ISLNK(statbuf.st_mode)) {
                // symlink, skip -- fontconfig trees are full of them, and
                // following them is how a scan ends up in a loop
                continue;
            } else if (S_ISDIR(statbuf.st_mode)) {
                findFonts(dname + "/", fonts);
            } else if (isFontFile(ep->d_name)) {
                std::string fname = ep->d_name;
                fname.resize(fname.size() - 4);
                fonts[fname] = dname;
            }
        }
        closedir(dp);
    }
}

void PixelOverlayManager::loadFonts() {
    if (!fontsLoaded) {
#ifndef PLATFORM_OSX
        findFonts("/usr/share/fonts/truetype/", fonts);
        findFonts("/usr/share/fonts/X11/Type1/", fonts);
        findFonts("/usr/local/share/fonts/", fonts);
#else
        // The system's, the ones installed for every user, and the user's own
        // (a font installed by double-clicking it goes there).
        findFonts("/System/Library/Fonts/", fonts);
        findFonts("/Library/Fonts/", fonts);
        const char* home = getenv("HOME");
        if (home && *home) {
            findFonts(std::string(home) + "/Library/Fonts/", fonts);
        }
#endif
        fontsLoaded = true;
    }
}

// find(), not operator[]: every unknown name used to be inserted into
// `fonts`, which GET /api/overlays/fonts iterates from other HTTP threads, and
// stayed in the font list for good.
const std::string& PixelOverlayManager::mapFont(const std::string& f) {
    static std::string EMPTY_STR;
    auto it = fonts.find(f);
    if (it != fonts.end()) {
        return it->second;
    }
    return EMPTY_STR;
}

std::vector<std::string> PixelOverlayManager::getModelNamesSnapshot() {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    return std::vector<std::string>(modelNames.begin(), modelNames.end());
}

Json::Value PixelOverlayManager::getModelsAsJson() {
    Json::Value ret;
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    for (auto& mn : modelNames) {
        Json::Value model;
        models[mn].toJson(model);
        ret.append(model);
    }
    return ret;
}
HttpResponsePtr PixelOverlayManager::render_HEAD(const HttpRequestPtr& req) {
    return render_GET(req);
}

// --------------------------------------------------------------------------
// OpenAPI docs for the /models and /overlays/* endpoints handled below.
// --------------------------------------------------------------------------

/**
 * List all configured pixel-overlay models.
 *
 * @route GET /api/models
 * @param boolean simple Return just the model names instead of full definitions.
 * @param boolean all Prepend the "--All Models--" entry to the result.
 * @param boolean groups Return the xLights model groups instead: `Name`, `DisplayName` and `MemberCount` for each. Use `Name` with `/api/models/{model}/channels`.
 * @response 200 Array of models (or model names when `simple=true`, or groups when `groups=true`).
 */

/**
 * Get a single pixel-overlay model definition by name.
 *
 * @route GET /api/models/{model}
 * @response 200 The model definition.
 * @response 404 No model with that name exists.
 */

/**
 * Get the channels a channel model or xLights model group lights, as merged
 * 1-based ranges in channel order. A channel model gives its whole range,
 * white included. A group's member pixels each take their own model's node
 * width, at most 3: an RGBW member's white channel is left out (as group
 * effects do) and a single colour member gets its one channel. The group is
 * not materialized by the call.
 *
 * @route GET /api/models/{model}/channels
 * @response 200 The model's channel ranges.
 * ```json
 * {"Name": "Arches", "PixelCount": 2411, "ChannelCount": 7233, "Ranges": [[633146, 640378]],
 *  "SingleColor": false, "RGBW": false}
 * ```
 * @response 400 The name is another kind of model (an FB or virtual display model) or a submodel that is not a group.
 * @response 404 No model or model group with that name exists.
 */

/**
 * List the fonts available for overlay text effects.
 *
 * @route GET /api/overlays/fonts
 * @response 200 Array of font names.
 */

/**
 * Get the pixel-overlay manager settings.
 *
 * @route GET /api/overlays/settings
 * @response 200 Object with the `autoCreate` flag.
 */

/**
 * List all overlay models with their current runtime state (active state,
 * running effect, dimensions).
 *
 * @route GET /api/overlays/models
 * @response 200 Array of models with runtime state.
 */

/**
 * Get a single overlay model with its current runtime state.
 *
 * @route GET /api/overlays/model/{model}
 * @response 200 Model definition plus runtime state.
 */

/**
 * Get the current pixel buffer of an overlay model. Append /rle for
 * run-length-encoded data, or /raw for the binary form.
 *
 * @route GET /api/overlays/model/{model}/data
 * @response 200 Object with a `data` array (and `rle` flag).
 */

/**
 * Get the current pixel buffer of an overlay model as raw binary:
 * width * height * bytesPerPixel bytes, row-major from the top-left, which is
 * the exact layout `PUT /api/overlays/model/{model}/data` accepts. The model
 * geometry is repeated in the `X-FPP-Model-Width`, `X-FPP-Model-Height` and
 * `X-FPP-Model-BytesPerPixel` response headers.
 *
 * The JSON form spends 4-6 wire bytes per payload byte; this one spends one.
 *
 * @route GET /api/overlays/model/{model}/data/raw
 * @response 200 Binary pixel data (application/octet-stream).
 */

/**
 * Get the per-pixel virtual-display coordinates for a model, for a lightweight
 * layout preview. Sourced from config/virtualdisplaymap (the xLights-exported
 * layout) and returned on demand so the UI never has to inline this data (which
 * can be hundreds of thousands of points per model) for every model at once.
 *
 * @route GET /api/overlays/model/{model}/preview
 * @response 200 Object with a `pixels` array of [x, y, z, node] entries in node
 *   order (node is the 1-based node number, derived from the pixel's channel).
 */

/**
 * Clear (blank) an overlay model's pixel buffer.
 *
 * @route GET /api/overlays/model/{model}/clear
 * @response 200 Model cleared.
 */

/**
 * List the available overlay effects. Add ?full=true for full descriptions.
 *
 * @route GET /api/overlays/effects
 * @param boolean full Return full effect descriptions instead of just names.
 * @response 200 Array of effect names (or descriptions when `full=true`).
 */

/**
 * Get the description of a single overlay effect.
 *
 * @route GET /api/overlays/effects/{effect}
 * @response 200 The effect description.
 */

/**
 * List the overlay effects that are currently running.
 *
 * @route GET /api/overlays/running
 * @response 200 Active overlay effects.
 */
// Normalize an overlay model name for matching (mirrors the UI's
// normalizeModelName()): lowercase, strip everything but [a-z0-9]. Overlay
// model names use underscores (e.g. "Arch_1_-_Bottom") while the
// virtualdisplaymap uses the original xLights names (e.g. "Arch 1 - Bottom"),
// so preview lookups must compare on the normalized form.
static std::string normalizeOverlayModelName(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        if (c >= 'A' && c <= 'Z') {
            c = c - 'A' + 'a';
        }
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out.push_back(c);
        }
    }
    return out;
}

// Collect the names of usable image files under the media images directory,
// relative to it, sorted, for the Image overlay effect's file picker.
static void collectOverlayImageNames(Json::Value& result) {
    std::string dir = FPP_DIR_IMAGE("");
    std::vector<std::string> names;

    try {
        if (!std::filesystem::exists(dir)) {
            result.resize(0);
            return;
        }
        for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
            if (!IsOverlayImageFile(entry.path().string())) {
                continue;
            }
            names.push_back(std::filesystem::relative(entry.path(), dir).string());
        }
    } catch (const std::filesystem::filesystem_error& e) {
        LogErr(VB_CHANNELOUT, "Error listing overlay images: %s\n", e.what());
    }

    std::sort(names.begin(), names.end());
    for (auto& n : names) {
        result.append(n);
    }
    if (names.empty()) {
        result.resize(0); // an empty Json::Value would serialize as null, not []
    }
}

// Collect the per-pixel [x, y, z, node] preview coordinates for one model from
// config/virtualdisplaymap, appending them to pixels. Matches the model section
// on exact or normalized name. Parsing on demand (only when a preview is
// requested) keeps this potentially very large data out of the page.
static void collectModelPreviewPixels(const std::string& modelName, Json::Value& pixels) {
    const std::string want = modelName;
    const std::string wantNorm = normalizeOverlayModelName(modelName);
    std::ifstream in(FPP_DIR_CONFIG("/virtualdisplaymap"));
    if (!in.is_open()) {
        return;
    }
    // Line format: x,y,z,channel(0-based),channelsPerNode,colorOrder,size
    struct PreviewPoint {
        int x = 0, y = 0, z = 0;
        int channel = -1;
        int channelsPerNode = 0;
    };
    std::vector<PreviewPoint> points;
    std::string line;
    bool inModel = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '#') {
            // Model header line looks like: # Model: 'Some Name'
            if (line.find("Model:") != std::string::npos) {
                std::size_t q1 = line.find('\'');
                std::size_t q2 = (q1 == std::string::npos) ? std::string::npos : line.find('\'', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
                    std::string name = line.substr(q1 + 1, q2 - q1 - 1);
                    inModel = (name == want) || (normalizeOverlayModelName(name) == wantNorm);
                }
            }
            continue;
        }
        if (!inModel || line.empty()) {
            continue;
        }
        PreviewPoint pt;
        if (sscanf(line.c_str(), "%d,%d,%d,%d,%d", &pt.x, &pt.y, &pt.z, &pt.channel, &pt.channelsPerNode) >= 3) {
            points.push_back(pt);
        }
    }

    // xLights writes each model's points in spatial order, not node order, so
    // derive each point's node number from its channel or the UI would attach
    // submodel node numbers to the wrong pixels.
    int firstChannel = INT_MAX;
    for (auto& pt : points) {
        firstChannel = std::min(firstChannel, pt.channel);
    }
    std::stable_sort(points.begin(), points.end(), [](const PreviewPoint& a, const PreviewPoint& b) {
        return a.channel < b.channel;
    });
    for (std::size_t i = 0; i < points.size(); i++) {
        const PreviewPoint& pt = points[i];
        int node = (pt.channel >= 0 && pt.channelsPerNode > 0)
                       ? (pt.channel - firstChannel) / pt.channelsPerNode + 1
                       : (int)i + 1;
        Json::Value px(Json::arrayValue);
        px.append(pt.x);
        px.append(pt.y);
        px.append(pt.z);
        px.append(node);
        pixels.append(px);
    }
}

// ---- Bulk pixel data ------------------------------------------------------
//
// Backing code for PUT /api/overlays/model/{model}/data. The per-pixel endpoint
// costs one HTTP round trip per pixel, and the only bulk alternative was the
// mmapped shm buffer -- which is local-only and awkward from anything that is
// not C. This moves a whole frame, or a rectangle of one, per request.

// Query args are parsed with "absent" and "malformed" kept apart so a typo
// reports as an error instead of silently taking the default.
enum class ArgState {
    Missing,
    Bad,
    Ok
};
static ArgState getIntArg(const HttpRequestPtr& req, const char* name, int& out) {
    std::string v = getRequestArg(req, name);
    if (v.empty()) {
        return ArgState::Missing;
    }
    try {
        std::size_t pos = 0;
        int i = std::stoi(v, &pos, 10);
        if (pos != v.size()) {
            return ArgState::Bad;
        }
        out = i;
        return ArgState::Ok;
    } catch (const std::exception&) {
        return ArgState::Bad;
    }
}

// Wire layouts accepted for a raw pixel body. 0 means "not a raw format".
static int bytesForPixelFormat(const std::string& fmt) {
    if (fmt.empty() || fmt == "rgb") {
        return 3;
    }
    if (fmt == "rgbw") {
        return 4;
    }
    if (fmt == "mono" || fmt == "grey" || fmt == "gray") {
        return 1;
    }
    return 0;
}

// ?blend= selects how this one write combines with what is already in the
// model, reusing the overlay state blend rules. Deliberately NOT named "state":
// PUT .../state sets the model's *enable* state, and one arg name meaning both
// things would be a trap.
static bool parseBlend(const std::string& v, PixelOverlayState& out) {
    if (v.empty() || v == "opaque" || v == "Enabled") {
        out = PixelOverlayState(PixelOverlayState::Enabled);
    } else if (v == "transparent" || v == "Transparent") {
        out = PixelOverlayState(PixelOverlayState::Transparent);
    } else if (v == "transparentrgb" || v == "TransparentRGB") {
        out = PixelOverlayState(PixelOverlayState::TransparentRGB);
    } else {
        return false;
    }
    return true;
}

// ?scale= for encoded-image bodies, onto ScaleOverlayImage()'s vocabulary.
static bool parseImageScaling(const std::string& v, std::string& out) {
    if (v.empty() || v == "fit") {
        out = "Scale to Fit";
    } else if (v == "fill" || v == "crop") {
        out = "Crop to Fill";
    } else if (v == "stretch") {
        out = "Stretch";
    } else if (v == "none") {
        out = "None";
    } else {
        return false;
    }
    return true;
}

// Does this body look like an encoded image?
//
// Only ever consulted AFTER the body has failed to match the raw pixel geometry
// the request describes. Raw pixel data can legitimately begin with any byte
// sequence at all -- 0xFF 0xD8 0xFF is a perfectly ordinary red-ish pixel, not
// necessarily a JPEG -- so sniffing before the length check would misread real
// pixel data as an image. Length first, magic second, is unambiguous.
static bool looksLikeEncodedImage(std::string_view b) {
    auto starts = [&](const char* magic, std::size_t n) {
        return b.size() >= n && memcmp(b.data(), magic, n) == 0;
    };
    return starts("\x89PNG\r\n\x1a\n", 8) ||                     // PNG
           starts("\xff\xd8\xff", 3) ||                          // JPEG
           starts("GIF8", 4) ||                                  // GIF
           starts("BM", 2) ||                                    // BMP
           starts("II*\0", 4) ||                                 // TIFF little-endian
           starts("MM\0*", 4) ||                                 // TIFF big-endian
           (b.size() >= 12 && memcmp(b.data(), "RIFF", 4) == 0 && // WebP
            memcmp(b.data() + 8, "WEBP", 4) == 0);
}

// `lock` is render_PUT()'s hold on modelsLock. It is released before the
// expensive part of the request (image decode, the blit itself) for two
// reasons, and the caller must not use it afterwards:
//
//  * The Text branch below already unlocks before dispatching, because
//    touching a model's running effect under modelsLock inverts the order the
//    effect thread uses (effectLock, then modelsLock via a submodel's parent
//    lookup). Evicting an effect here has to follow the same rule.
//  * Holding modelsLock across a GraphicsMagick decode -- milliseconds -- while
//    this endpoint is designed to be called at frame rates widens an existing
//    window in which the channel output thread sits blocked in doOverlays()
//    holding activeModelsLock and waiting on modelsLock. See
//    docs/PixelOverlayBulkData.md.
static HttpResponsePtr bulkPixelDataPut(const HttpRequestPtr& req, PixelOverlayModel* m,
                                        std::unique_lock<std::recursive_mutex>& lock) {
    auto errorResp = [](const std::string& msg) {
        Json::Value r;
        r["Status"] = "ERROR";
        r["Message"] = msg;
        return makeStringResponse(SaveJsonToString(r, ""), 400, "application/json");
    };

    const int modelW = m->getWidth();
    const int modelH = m->getHeight();

    int x = 0, y = 0, w = 0, h = 0;
    bool xExplicit = false, yExplicit = false, wExplicit = false, hExplicit = false;
    struct {
        const char* name;
        int* val;
        bool* explicitly;
    } intArgs[] = {
        { "x", &x, &xExplicit },
        { "y", &y, &yExplicit },
        { "w", &w, &wExplicit },
        { "h", &h, &hExplicit },
    };
    for (auto& a : intArgs) {
        ArgState st = getIntArg(req, a.name, *a.val);
        if (st == ArgState::Bad) {
            return errorResp(std::string("Argument \"") + a.name + "\" is not an integer");
        }
        *a.explicitly = (st == ArgState::Ok);
    }

    std::string fmtArg = getRequestArg(req, "fmt");
    std::string scaleArg = getRequestArg(req, "scale");
    std::string targetArg = getRequestArg(req, "target");
    std::string autoEnableArg = getRequestArg(req, "autoEnable");
    std::string stopEffectArg = getRequestArg(req, "stopEffect");

    PixelOverlayState blend;
    if (!parseBlend(getRequestArg(req, "blend"), blend)) {
        return errorResp("Unknown blend \"" + getRequestArg(req, "blend") +
                         "\"; expected opaque, transparent, or transparentrgb");
    }

    bool toOverlay = false;
    if (targetArg == "overlay") {
        toOverlay = true;
    } else if (!targetArg.empty() && targetArg != "channel") {
        return errorResp("Unknown target \"" + targetArg + "\"; expected channel or overlay");
    }

    // string_view, not getRequestContent(): the body is a whole frame and there
    // is no reason to copy it before we know what it is.
    std::string_view body = req->body();
    if (body.empty()) {
        return errorResp("Empty body");
    }

    std::string ctype = req->getHeader("content-type");
    std::transform(ctype.begin(), ctype.end(), ctype.begin(), ::tolower);

    enum class BodyKind {
        Raw,
        Json,
        Image
    };
    BodyKind kind = BodyKind::Raw;
    if (fmtArg == "image" || startsWith(ctype, "image/")) {
        kind = BodyKind::Image;
    } else if (startsWith(ctype, "application/json")) {
        kind = BodyKind::Json;
    } else {
        std::size_t i = 0;
        while (i < body.size() && isspace((unsigned char)body[i])) {
            i++;
        }
        if (i < body.size() && body[i] == '{') {
            kind = BodyKind::Json;
        }
    }

    // Where the pixel (or encoded image) bytes actually live. The JSON form
    // decodes into `decoded`; the other two point straight at the body.
    std::vector<uint8_t> decoded;
    const uint8_t* data = (const uint8_t*)body.data();
    std::size_t dataLen = body.size();

    if (kind == BodyKind::Json) {
        Json::Value root;
        if (!LoadJsonFromString(std::string(body), root)) {
            return errorResp("Could not parse the JSON body");
        }
        if (!root.isMember("Data")) {
            return errorResp("A JSON body needs a base64 \"Data\" member");
        }
        // JSON members win over query args -- one request, one source of truth.
        struct {
            const char* key;
            int* val;
            bool* explicitly;
        } jsonInts[] = {
            { "X", &x, &xExplicit },
            { "Y", &y, &yExplicit },
            { "W", &w, &wExplicit },
            { "H", &h, &hExplicit },
        };
        for (auto& a : jsonInts) {
            if (root.isMember(a.key)) {
                if (!root[a.key].isIntegral()) {
                    return errorResp(std::string("JSON member \"") + a.key + "\" is not an integer");
                }
                *a.val = root[a.key].asInt();
                *a.explicitly = true;
            }
        }
        if (root.isMember("Format")) {
            fmtArg = root["Format"].asString();
        }
        decoded = base64Decode(root["Data"].asString());
        if (decoded.empty()) {
            return errorResp("The \"Data\" member did not decode to any bytes");
        }
        data = decoded.data();
        dataLen = decoded.size();
        if (fmtArg == "image") {
            kind = BodyKind::Image;
        }
    }

    // An omitted w/h means "from the offset to the far edge", which makes a
    // plain full-frame post need no args at all.
    if (!wExplicit) {
        w = modelW - std::max(0, x);
    }
    if (!hExplicit) {
        h = modelH - std::max(0, y);
    }
    if (w <= 0 || h <= 0) {
        return errorResp("Region " + std::to_string(w) + "x" + std::to_string(h) +
                         " has no area (model is " + std::to_string(modelW) + "x" +
                         std::to_string(modelH) + ")");
    }

    int srcBpp = 3;
    if (kind != BodyKind::Image) {
        srcBpp = bytesForPixelFormat(fmtArg);
        if (!srcBpp) {
            return errorResp("Unknown fmt \"" + fmtArg + "\"; expected rgb, rgbw, mono, or image");
        }
        // 64-bit on every platform: size_t is 32 bits on armhf, where
        // w=1073741825 h=4 mono wrapped to 4 and a 4-byte body passed, sending
        // blitData() striding a gigabyte per row through the request buffer.
        // With an exact match against the body, w*h*bpp can be no larger than
        // the bytes actually received, which bounds every index blitData uses.
        uint64_t expect = (uint64_t)w * (uint64_t)h * (uint64_t)srcBpp;
        if ((uint64_t)dataLen != expect) {
            // Wrong length for the geometry given. If the bytes are an encoded
            // image, the caller almost certainly meant to post one, so take it
            // rather than making them add ?fmt=image.
            if (looksLikeEncodedImage(std::string_view((const char*)data, dataLen))) {
                kind = BodyKind::Image;
            } else {
                return errorResp("Body is " + std::to_string(dataLen) + " bytes; a " +
                                 std::to_string(w) + "x" + std::to_string(h) + " " +
                                 (fmtArg.empty() ? "rgb" : fmtArg) + " region needs " +
                                 std::to_string(expect) +
                                 " (w * h * " + std::to_string(srcBpp) + ")");
            }
        }
    }

    std::string scaling;
    if (kind == BodyKind::Image) {
        if (!parseImageScaling(scaleArg, scaling)) {
            return errorResp("Unknown scale \"" + scaleArg + "\"; expected fit, fill, stretch, or none");
        }
        // For an image, w/h are the box it gets scaled into, and unlike the raw
        // path there is no body length to cross-check them against. Clamp to the
        // model: a bigger box cannot draw anything more (the excess is clipped
        // away), but it would have GraphicsMagick allocate for it first --
        // ?w=9999&h=9999 is a ~300MB resize, which is fatal on a BeagleBone.
        w = std::min(w, modelW);
        h = std::min(h, modelH);
    }

    // autoEnable takes the same vocabulary as the Text and Image effects and,
    // like them, only ever promotes a Disabled model. Done while modelsLock is
    // still held, because that is the order every other state change uses.
    if (!autoEnableArg.empty()) {
        PixelOverlayState st(autoEnableArg);
        if (st.getState() != PixelOverlayState::Disabled &&
            m->getState().getState() == PixelOverlayState::Disabled) {
            m->setState(st);
        }
    }

    // Everything below is either slow or touches the effect lock, so drop
    // modelsLock first. See the note on this function.
    lock.unlock();

    // Take the model over. An effect still ticking on it (scrolling text, a
    // moving image) would overwrite whatever we draw on its very next update;
    // the Image effect's static path evicts the running effect for exactly this
    // reason. ?stopEffect=false opts out for a caller deliberately drawing over
    // one. The .../fill endpoint does the same, and .../pixel cancels only a
    // pending Stop Effects (see retireEffectFor()).
    if (stopEffectArg != "false" && stopEffectArg != "0") {
        std::unique_lock<std::recursive_mutex> l(m->getRunningEffectMutex());
        if (m->getRunningEffect()) {
            m->setRunningEffect(nullptr, 25); // one no-op tick, then dropped
        }
    }

    bool ok = false;
    std::string err;
    if (kind == BodyKind::Image) {
        // With no x/y given, centre the image in the box the way the Image
        // effect does; with either given, honour it as the top-left corner.
        bool center = !xExplicit && !yExplicit;
        ok = DrawEncodedImageOnModel(m, data, dataLen, scaling, w, h,
                                     x, y, center, blend, toOverlay, err);
    } else {
        ok = toOverlay ? m->blitOverlayBuffer(data, w, h, srcBpp, x, y)
                       : m->blitData(data, w, h, srcBpp, x, y, blend);
        if (!ok) {
            err = "the region landed entirely outside the model";
        }
    }
    if (!ok) {
        return errorResp(err);
    }

    LogDebug(VB_CHANNELOUT, "PUT overlay data from %s: model \"%s\", %zu bytes, %s, %dx%d @ %d,%d -> %s\n",
             getEffectiveClientIP(req).c_str(), m->getName().c_str(), dataLen,
             kind == BodyKind::Image ? "image" : (fmtArg.empty() ? "rgb" : fmtArg.c_str()),
             w, h, x, y, toOverlay ? "overlay buffer" : "channel data");

    Json::Value r;
    r["Status"] = "OK";
    r["Message"] = "";
    r["Model"] = m->getName();
    r["X"] = x;
    r["Y"] = y;
    r["W"] = w;
    r["H"] = h;
    r["Target"] = toOverlay ? "overlay" : "channel";
    r["BytesPerPixel"] = m->getBytesPerPixel();
    // True when part of the region fell outside the model and was clipped away
    // rather than rejected -- that is what lets a caller slide something off an
    // edge by reposting it at moving offsets.
    r["Clipped"] = (x < 0) || (y < 0) || ((x + w) > modelW) || ((y + h) > modelH);
    return makeStringResponse(SaveJsonToString(r, ""), 200, "application/json");
}

// GET .../model/<name>/data[/rle] from a copy of the model's pixels
// (PixelOverlayModel::getData()), so it is built with no lock held.  Produces
// exactly what PixelOverlayModel::getDataJson() does: a value per channel, or
// for rle runs of [count, ch0..chN-1] per run of identical pixels.
static void modelDataToJson(const std::vector<uint8_t>& buf, int bpp, bool rle, Json::Value& v) {
    if (!rle) {
        for (uint8_t b : buf) {
            v.append(b);
        }
        return;
    }
    if (bpp <= 0) {
        return;
    }
    const size_t n = buf.size() - (buf.size() % bpp);
    std::vector<uint8_t> last(bpp, 0);
    int count = 0;
    for (size_t c = 0; c < n; c += bpp) {
        if (memcmp(&buf[c], last.data(), bpp) == 0) {
            count++;
        } else {
            if (count) {
                v.append(count);
                for (int ch = 0; ch < bpp; ch++) {
                    v.append(last[ch]);
                }
            }
            count = 1;
            memcpy(last.data(), &buf[c], bpp);
        }
    }
    if (count) {
        v.append(count);
        for (int ch = 0; ch < bpp; ch++) {
            v.append(last[ch]);
        }
    }
}

PixelOverlayManager::ChannelRangesResult PixelOverlayManager::getModelChannelRanges(const std::string& name, ChannelRanges& out) {
    out = ChannelRanges();
    auto& ranges = out.ranges;

    // A member pixel's node width comes from the model holding its channel.
    struct Span {
        int start, end, cpn; // 1-based, inclusive
    };
    std::vector<Span> spans;
    std::string groupConfig;
    {
        std::unique_lock<std::recursive_mutex> lock(modelsLock);
        std::string key = PixelOverlayModel::normalizedName(name);
        // Only "Channel" models sit on output channels: every other type (FB,
        // a virtual display, a materialized submodel) is given StartChannel 0
        // and a width*height*cpn count by PixelOverlayModel's constructor.
        auto a = models.find(key);
        bool exists = a != models.end() && a->second.model;
        if (exists && a->second.model->getType() == "Channel") {
            PixelOverlayModel* m = a->second.model;
            int cpn = m->getChannelsPerNode();
            if (m->getChannelCount() > 0) {
                ranges.push_back({ m->getStartChannel() + 1, m->getStartChannel() + m->getChannelCount() });
                out.pixelCount = cpn > 0 ? m->getChannelCount() / cpn : 0;
            }
            out.singleColor = cpn == 1;
            out.rgbw = cpn >= 4;
            return ChannelRangesOK;
        }
        if (!subModelIndexLoaded) {
            loadSubModelIndex();
        }
        auto c = subModelConfigs.find(key);
        if (c == subModelConfigs.end()) {
            return exists ? ChannelRangesUnsupported : ChannelRangesNotFound;
        }
        groupConfig = c->second;
        for (auto& mn : modelNames) {
            auto e = models.find(mn);
            if (e == models.end() || !e->second.model || e->second.model->getType() != "Channel") {
                continue;
            }
            PixelOverlayModel* m = e->second.model;
            if (m->getChannelCount() > 0) {
                spans.push_back({ m->getStartChannel() + 1, m->getStartChannel() + m->getChannelCount(), m->getChannelsPerNode() });
            }
        }
    }

    // The grid is parsed outside modelsLock: a whole-house group carries
    // hundreds of thousands of channel numbers.
    Json::Value config;
    if (!LoadJsonFromString(groupConfig, config) || !config.isObject() ||
        !config["SubType"].isString() || config["SubType"].asString() != "channelgrid" ||
        !config["Grid"].isString()) {
        return ChannelRangesUnsupported;
    }
    // Cells are '&'-separated 1-based start channels, in ','-separated columns
    // and ';'-separated rows (docs/PixelOverlaySubModels.md); only the
    // channels matter here, not where they sit.
    const std::string grid = config["Grid"].asString();
    std::vector<int> starts;
    long long v = -1;
    for (size_t i = 0; i <= grid.size(); i++) {
        char ch = i < grid.size() ? grid[i] : ',';
        if (ch >= '0' && ch <= '9') {
            v = (v < 0 ? 0 : v) * 10 + (ch - '0');
            if (v > FPPD_MAX_CHANNELS) {
                v = (long long)FPPD_MAX_CHANNELS + 1;
            }
        } else {
            if (v >= 1 && v <= FPPD_MAX_CHANNELS) {
                starts.push_back((int)v);
            }
            v = -1;
        }
    }
    std::sort(starts.begin(), starts.end());
    starts.erase(std::unique(starts.begin(), starts.end()), starts.end());
    out.pixelCount = (int)starts.size();

    std::sort(spans.begin(), spans.end(), [](const Span& x, const Span& y) { return x.start < y.start; });
    size_t m = 0;
    for (int st : starts) {
        while (m < spans.size() && spans[m].end < st) {
            m++;
        }
        int width = 3;
        int end = FPPD_MAX_CHANNELS;
        if (m < spans.size() && spans[m].start <= st) {
            width = std::min(3, spans[m].cpn);
            end = spans[m].end;
            out.singleColor |= width == 1;
            out.rgbw |= spans[m].cpn >= 4;
        }
        int e = std::min(st + width - 1, end);
        if (!ranges.empty() && st <= ranges.back().second + 1) {
            ranges.back().second = std::max(ranges.back().second, e);
        } else {
            ranges.push_back({ st, e });
        }
    }
    return ChannelRangesOK;
}

HttpResponsePtr PixelOverlayManager::render_GET(const HttpRequestPtr& req) {
    auto parts = getPathPieces(req->path());
    std::string p1 = parts[0];
    int plen = parts.size();
    LogDebug(VB_CHANNELOUT, "PixelOverlayManager::render_GET():   %s\n", p1.c_str());
    if (p1 == "models") {
        Json::Value result;
        bool empty = true;
        std::string modelsVer;
        if (plen == 1) {
            std::unique_lock<std::recursive_mutex> lock(modelsLock);
            // Read the generation under the same lock the build runs under, so
            // the tag can never describe a model set newer than the body it
            // goes out with. (The counter is monotonic, so even a torn read
            // could only tag new content with an old version -- costing one
            // extra 200 -- never the reverse, which is the direction that
            // would serve stale content.)
            modelsVer = std::to_string(modelsGeneration.load());
            if (etagMatches(req, modelsVer)) {
                return makeNotModifiedResponse(makeETagToken(req, modelsVer));
            }
            if (getRequestArg(req, "groups") == "true") {
                // The xLights model groups, from the lazy index (loaded here
                // if need be, without materializing any group).
                loadSubModelIndex();
                Json::Value groups(Json::arrayValue);
                for (auto& g : modelGroupSummaries) {
                    Json::Value v;
                    v["Name"] = g.name;
                    v["DisplayName"] = g.displayName;
                    v["MemberCount"] = g.memberCount;
                    groups.append(v);
                }
                return makeVersionedETagResponse(req, modelsVer, SaveJsonToString(groups, ""));
            }
            bool simple = false;
            if (getRequestArg(req, "simple") == "true") {
                simple = true;
            }
            if (getRequestArg(req, "all") == "true") {
                result.append("--All Models--");
            }
            bool includeSubs = getRequestArg(req, "submodels") == "true";
            if (includeSubs) {
                // Listing submodels for discovery: load the index (without
                // materializing every submodel) so their names are selectable.
                loadSubModelIndex();
            }
            for (auto& mn : modelNames) {
                if (simple) {
                    result.append(mn);
                    empty = false;
                } else {
                    Json::Value model;
                    models[mn].toJson(model);
                    result.append(model);
                    empty = false;
                }
            }
            if (includeSubs && simple) {
                // Append submodel names that are not already materialized. Only
                // names are listed here to avoid materializing every submodel.
                for (auto& sc : subModelConfigs) {
                    if (models.find(sc.first) == models.end()) {
                        result.append(sc.first);
                        empty = false;
                    }
                }
            }
        } else if (plen == 3 && parts[2] == "channels") {
            ChannelRanges cr;
            auto rc = getModelChannelRanges(parts[1], cr);
            if (rc == ChannelRangesNotFound) {
                return makeStringResponse("Model not found: " + parts[1], 404);
            }
            if (rc == ChannelRangesUnsupported) {
                return makeStringResponse("Channel ranges are only available for channel models and model groups: " + parts[1], 400);
            }
            result["Name"] = PixelOverlayModel::normalizedName(parts[1]);
            result["PixelCount"] = cr.pixelCount;
            result["Ranges"] = Json::Value(Json::arrayValue);
            long long channels = 0;
            for (auto& r : cr.ranges) {
                Json::Value pair(Json::arrayValue);
                pair.append(r.first);
                pair.append(r.second);
                result["Ranges"].append(pair);
                channels += r.second - r.first + 1;
            }
            result["ChannelCount"] = (Json::Int64)channels;
            result["SingleColor"] = cr.singleColor;
            result["RGBW"] = cr.rgbw;
            return makeStringResponse(SaveJsonToString(result, ""), 200, "application/json");
        } else {
            std::string model = parts[1];
            std::string type;
            std::unique_lock<std::recursive_mutex> lock(modelsLock);
            PixelOverlayModel* m = getModelLocked(model); // resolves lazy submodels too
            if (m) {
                m->toJson(result);
            } else {
                return makeStringResponse("Model not found: " + parts[1], 404);
            }
        }
        if (empty && plen == 1) {
            return makeVersionedETagResponse(req, modelsVer, std::string("[]"));
        } else if (plen == 1) {
            // ~580 bytes per model, so this is the response that scales worst
            // with a large show, and the model pickers on several pages fetch
            // it more than once per load. It carries no live state -- that is
            // /api/overlays/models -- so the model-set generation is a complete
            // version for it.
            return makeVersionedETagResponse(req, modelsVer, SaveJsonToString(result, ""));
        } else {
            std::string resultStr = SaveJsonToString(result, "");
            return makeStringResponse(resultStr, 200, "application/json");
        }
    } else if (p1 == "overlays") {
        std::string p2 = plen > 1 ? parts[1] : "";
        std::string p3 = plen > 2 ? parts[2] : "";
        std::string p4 = plen > 3 ? parts[3] : "";
        std::string p5 = plen > 4 ? parts[4] : "";
        Json::Value result;
        bool etagable = false;
        std::string versionedTag;
        if (p2 == "fonts") {
            for (auto& a : fonts) {
                result.append(a.first);
            }
        } else if (p2 == "images") {
            // Flat list of image files under the media images directory, as
            // paths relative to it, for the Image effect's file picker.  The
            // api/files/Images endpoint returns per-file metadata objects; the
            // command-argument dropdowns want a plain array of strings.
            collectOverlayImageNames(result);
        } else if (p2 == "settings") {
            result["autoCreate"] = autoCreate;
        } else if (p2 == "models") {
            // Deliberately a content hash rather than the model generation:
            // this response carries isActive and effectRunning, which the
            // generation does not track. Versioning it on the model set would
            // report a stopped effect as still running. The hash still saves
            // the transfer, which is what scales with the model count.
            etagable = true;
            std::unique_lock<std::recursive_mutex> lock(modelsLock);
            bool hasModels = false;
            for (auto& mn : modelNames) {
                Json::Value model;
                PixelOverlayModel* m = models[mn].model;
                m->toJson(model);
                model["isActive"] = (int)m->getState().getState();
                std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
                if (m->getRunningEffect()) {
                    model["effectName"] = m->getRunningEffect()->name();
                    model["isLocked"] = true;
                    model["effectRunning"] = true;
                } else {
                    model["effectRunning"] = false;
                }
                hasModels = true;
                model["width"] = m->getWidth();
                model["height"] = m->getHeight();
                result.append(model);
            }
            if (!hasModels) {
                result.resize(0);
            }
        } else if (p2 == "model") {
            std::unique_lock<std::recursive_mutex> lock(modelsLock);
            auto m = getModelLocked(p3); // resolves lazy submodels too
            if (!m && p4 == "data" && p5 == "raw") {
                // The legacy JSON paths fall through and answer 200 with a bare
                // "null" for an unknown model. That is left alone for
                // compatibility, but a binary endpoint must not hand back a
                // 4-byte JSON literal that a caller would read as pixel data.
                return makeStringResponse("Model not found: " + p3, 404);
            }
            if (m && p4 == "preview") {
                // Needs only the name. The virtualdisplaymap parse is the
                // slowest thing this route does, and under modelsLock and the
                // model's effectLock it stalled the effect thread - and the
                // channel output thread too, when the effect updates after
                // output - for as long as it took.
                std::string modelName = m->getName();
                lock.unlock();
                Json::Value pixels(Json::arrayValue);
                collectModelPreviewPixels(modelName, pixels);
                result["pixels"] = pixels;
            } else if (m) {
                std::unique_lock<std::recursive_mutex> effectLock(m->getRunningEffectMutex());
                if (p4 == "data") {
                    // Copy the pixels out under the locks, then let go of both
                    // before building the response.  The JSON is a value per
                    // channel -- hundreds of thousands for a large matrix --
                    // and while effectLock is held the overlay effect thread
                    // waits, and with it the channel output thread when an
                    // effect updates after output.
                    std::vector<uint8_t> buf;
                    m->getData(buf);
                    const int width = m->getWidth();
                    const int height = m->getHeight();
                    const int bpp = m->getBytesPerPixel();
                    const bool effectRunning = m->getRunningEffect() != nullptr;
                    effectLock.unlock();
                    lock.unlock();

                    if (p5 == "raw") {
                        // Binary read-back: width*height*bytesPerPixel bytes,
                        // the exact layout PUT .../data takes. The JSON form
                        // below spends 4-6 wire bytes per payload byte.
                        auto resp = makeStringResponse(std::string((const char*)buf.data(), buf.size()),
                                                       200, "application/octet-stream");
                        resp->addHeader("X-FPP-Model-Width", std::to_string(width));
                        resp->addHeader("X-FPP-Model-Height", std::to_string(height));
                        resp->addHeader("X-FPP-Model-BytesPerPixel", std::to_string(bpp));
                        return resp;
                    }
                    Json::Value data; // stays null for an empty model, as before
                    modelDataToJson(buf, bpp, p5 == "rle", data);
                    result["data"] = std::move(data);
                    result["rle"] = p5 == "rle";
                    result["isLocked"] = effectRunning; // compatibility
                    result["effectRunning"] = effectRunning;
                } else if (p4 == "clear") {
                    retireEffectFor(m, false);
                    m->clear();
                    return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                } else {
                    m->toJson(result);
                    result["isActive"] = (int)m->getState().getState();
                    if (m->getRunningEffect()) {
                        result["effectName"] = m->getRunningEffect()->name();
                        result["isLocked"] = true;
                        result["effectRunning"] = true;
                    } else {
                        result["isLocked"] = false; // compatibility
                        result["effectRunning"] = false;
                    }
                    result["width"] = m->getWidth();
                    result["height"] = m->getHeight();
                }
            }
        } else if (p2 == "effects") {
            // Registration is the only thing that can change this: the font
            // and image lists an effect references are declared as
            // contentListUrls the client fetches separately, not inlined here.
            // So the effect generation is a complete version, and unlike the
            // content hash it was using this skips the build -- ?full=true is
            // ~350KB of JSON, which is 0.9-3.4s of a single-core AM62x to
            // serialize but only ~10KB to send once gzipped.
            std::string effectsVer = std::to_string(PixelOverlayEffect::GetPixelOverlayEffectsGeneration());
            if (etagMatches(req, effectsVer)) {
                return makeNotModifiedResponse(makeETagToken(req, effectsVer));
            }
            versionedTag = effectsVer;
            if (p3 == "") {
                bool fullResult = getRequestArg(req, "full") == "true";
                for (auto& a : PixelOverlayEffect::GetPixelOverlayEffects()) {
                    if (fullResult) {
                        result.append(PixelOverlayEffect::GetPixelOverlayEffect(a)->getDescription());
                    } else {
                        result.append(a);
                    }
                }
            } else {
                PixelOverlayEffect* e = PixelOverlayEffect::GetPixelOverlayEffect(p3);
                if (e) {
                    result = e->getDescription();
                }
            }
        } else if (p2 == "running") {
            result = getActiveOverlayEffects();
        }
        std::string resultStr = SaveJsonToString(result, "");
        if (!versionedTag.empty()) {
            return makeVersionedETagResponse(req, versionedTag, resultStr);
        }
        if (etagable) {
            return makeETagResponse(req, resultStr);
        }
        return makeStringResponse(resultStr, 200, "application/json");
    }
    return makeStringResponse("Not found: " + p1, 404);
}
/**
 * Replace the overlay model definitions (writes config/model-overlays.json) and
 * load them. Changed and new models are live when it answers; fppd is flagged
 * for restart only when autoCreate changed.
 *
 * @route POST /api/models
 * @response 200 Model overlay configuration saved.
 */

/**
 * Upload a raw channel-memory-map file (writes media/channelmemorymaps) and
 * flag fppd for restart.
 *
 * @route POST /api/models/raw
 * @response 200 Raw channel memory map saved.
 */
HttpResponsePtr PixelOverlayManager::render_POST(const HttpRequestPtr& req) {
    auto parts = getPathPieces(req->path());
    std::string p1 = parts[0];
    if (p1 == "models") {
        std::string p2 = parts.size() > 1 ? parts[1] : "";
        if (p2 == "raw") {
            // upload of raw file
            char filename[2048];
            strcpy(filename, FPP_DIR_MEDIA("/channelmemorymaps").c_str());

            int fp = open(filename, O_CREAT | O_TRUNC | O_RDWR, 0666);
            if (fp == -1) {
                LogErr(VB_CHANNELOUT, "Could not open Channel Memory Map config file %s\n", filename);
                return makeStringResponse("Could not open Channel Memory Map config file", 500);
            }
            std::string content(getRequestContent(req));
            write(fp, content.c_str(), content.length());
            close(fp);
            LogDebug(VB_COMMAND, "POST /api/models/raw from %s: saved %zu bytes to %s\n",
                     getEffectiveClientIP(req).c_str(), content.length(), filename);
            std::string nvresults;
            urlPut(getLocalWebURL("/api/settings/restartFlag"), "1", nvresults);
            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
        } else if (parts.size() == 1) {
            // Check the shape before replacing the file: whatever lands there
            // is loaded at the next start, and a file fppd cannot read leaves
            // the box with no models (it used to crash fppd on every boot).
            Json::Value posted;
            std::string body(getRequestContent(req));
            if (!LoadJsonFromString(body, posted) || !posted.isObject() ||
                (posted.isMember("models") && !posted["models"].isArray())) {
                return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Body must be a JSON object whose \\\"models\\\" member is an array\"}", 400);
            }
            for (const auto& m : posted["models"]) {
                if (!m.isObject()) {
                    return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Every entry in \\\"models\\\" must be an object\"}", 400);
                }
            }
            char filename[2048];
            strcpy(filename, FPP_DIR_CONFIG("/model-overlays.json").c_str());

            int fp = open(filename, O_CREAT | O_TRUNC | O_RDWR, 0666);
            if (fp == -1) {
                LogErr(VB_CHANNELOUT, "Could not open Channel Memory Map config file %s\n", filename);
                return makeStringResponse("Could not open Channel Memory Map config file", 500);
            }
            std::string content(getRequestContent(req));
            write(fp, content.c_str(), content.length());
            close(fp);
            LogDebug(VB_COMMAND, "POST /api/models from %s: saved %zu bytes to %s\n",
                     getEffectiveClientIP(req).c_str(), content.length(), filename);
            // The models are live when this answers; the file's own change
            // notification then finds nothing left to do. Only autoCreate
            // still needs a restart: the outputs make their models at start.
            bool oldAutoCreate;
            {
                std::unique_lock<std::recursive_mutex> lock(modelsLock);
                oldAutoCreate = autoCreate;
            }
            reloadModels();
            std::unique_lock<std::recursive_mutex> lock(modelsLock);
            bool autoCreateChanged = autoCreate != oldAutoCreate;
            lock.unlock();
            if (autoCreateChanged) {
                std::string nvresults;
                urlPut(getLocalWebURL("/api/settings/restartFlag"), "1", nvresults);
            }
            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
        }
    }
    return makeStringResponse("POST Not found " + req->path(), 404);
}
/**
 * Set an overlay model's active state. Body: `{"State": <int>}`.
 * A running effect carries on; a pending Stop Effects is cancelled.
 *
 * @route PUT /api/overlays/model/{model}/state
 * @response 200 State updated.
 */

/**
 * Fill an overlay model with a solid color. Body: `{"RGB":[r,g,b]}` or `{"Value":v}`.
 * Ends any effect running on the model, which would otherwise draw over the fill.
 *
 * @route PUT /api/overlays/model/{model}/fill
 * @response 200 Model filled.
 */

/**
 * Set a single pixel in an overlay model. Body: `{"X":x,"Y":y,"RGB":[r,g,b]}`.
 * A running effect carries on (and draws over it); a pending Stop Effects is cancelled.
 *
 * @route PUT /api/overlays/model/{model}/pixel
 * @response 200 Pixel set.
 */

/**
 * Write bulk pixel data to an overlay model in a single request, as an
 * alternative to one round trip per pixel via `.../pixel`.
 *
 * The body may be any of three things, and FPP works out which:
 *
 * - **Raw pixel bytes** (`application/octet-stream`) laid out row-major from
 *   the top-left of the region, `w * h * fmt` bytes exactly. A wrong length is
 *   an error, never a partial write.
 * - **An encoded image** (PNG, JPEG, GIF, BMP, TIFF, WebP), by `Content-Type:
 *   image/*` or `fmt=image`. Decoded and scaled server-side, so a 32x32 PNG
 *   costs a few hundred bytes instead of 3KB and no file has to exist on the
 *   player first.
 * - **JSON** with the payload base64 in a `Data` member:
 *   `{"X":0,"Y":0,"W":32,"H":32,"Format":"rgb","Data":"..."}`. Members given
 *   here override the equivalent query arguments.
 *
 * A region that hangs off an edge is clipped to what is visible rather than
 * rejected, so a caller can slide an image across a model (and off it) by
 * reposting at moving offsets.
 *
 * @route PUT /api/overlays/model/{model}/data
 * @param integer x Left edge of the region. Default 0; may be negative.
 * @param integer y Top edge of the region. Default 0; may be negative.
 * @param integer w Region width. Defaults to the model width less `x`. For an image, the box it is scaled into.
 * @param integer h Region height. Defaults to the model height less `y`. For an image, the box it is scaled into.
 * @param string fmt Raw pixel layout: `rgb` (default), `rgbw`, `mono`, or `image` to force image decoding.
 * @param string blend How this write combines with what is there: `opaque` (default), `transparent`, `transparentrgb`.
 * @param string scale Image scaling: `fit` (default), `fill`, `stretch`, `none`.
 * @param string target `channel` (default) writes the output channel data; `overlay` composites into the mmapped overlay buffer shared with external clients.
 * @param string autoEnable Enable the model if it is currently Disabled: `true`, `Enabled`, `Transparent`, or `TransparentRGB`.
 * @param boolean stopEffect Evict a running effect on the model first. Default true.
 * @response 200 Pixel data written; body reports the region and whether it was clipped.
 * @response 400 Malformed arguments, wrong body length, undecodable image, or a region entirely off the model.
 * @response 404 No model with that name exists.
 */

/**
 * Save an overlay model's current buffer to an image file. Body: `{"File":"name"}`.
 *
 * @route PUT /api/overlays/model/{model}/save
 * @response 200 Overlay saved as image.
 */

/**
 * Render text onto an overlay model. Body includes Message, Color, Font,
 * FontSize, Position, PixelsPerSecond, AntiAlias and optional AutoEnable.
 *
 * @route PUT /api/overlays/model/{model}/text
 * @response 200 Text effect started.
 */

/**
 * Force the overlay buffer to be memory-mapped so external programs can access it.
 *
 * @route PUT /api/overlays/model/{model}/mmap
 * @response 200 Overlay buffer mmapped.
 */

/**
 * Set, update, or delete active overlay channel ranges. Body: `{"Value":v}`,
 * `{"delete":true}`, or `{"deleteAll":true}`.
 *
 * @route PUT /api/overlays/range/{ranges}
 * @response 200 Ranges updated.
 */
HttpResponsePtr PixelOverlayManager::render_PUT(const HttpRequestPtr& req) {
    auto parts = getPathPieces(req->path());
    std::string p1 = parts[0];
    std::string p2 = parts.size() > 1 ? parts[1] : "";
    std::string p3 = parts.size() > 2 ? parts[2] : "";
    std::string p4 = parts.size() > 3 ? parts[3] : "";
    if (p1 == "overlays") {
        if (p2 == "model") {
            std::unique_lock<std::recursive_mutex> lock(modelsLock);
            // getModelLocked(), not models.find(): this resolves lazy xLights
            // submodels the same way render_GET() does. The raw map lookup used
            // here before meant every PUT (state, fill, pixel, ...) 404'd on a
            // submodel that GET could see perfectly well.
            auto m = getModelLocked(p3);
            if (m) {
                // One line per overlay control action so the crash-time log
                // ring can show what last changed a model.  "pixel" and "data"
                // are deliberately excluded: those are the frame-rate paths
                // (see docs/PixelOverlayBulkData.md), and a line each would
                // fill all 256 ring slots in well under a second.  "data"
                // logs its own line on VB_CHANNELOUT, which the ring skips
                // for exactly this reason.
                if (p4 != "pixel" && p4 != "data") {
                    LogDebug(VB_COMMAND, "PUT /api/overlays/model/%s/%s from %s\n",
                             m->getName().c_str(), p4.c_str(),
                             getEffectiveClientIP(req).c_str());
                }
                if (p4 == "state") {
                    Json::Value root;
                    if (LoadJsonFromString(std::string(getRequestContent(req)), root)) {
                        if (root.isMember("State")) {
                            retireEffectFor(m, true);
                            m->setState(PixelOverlayState(root["State"].asInt()));
                            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                        } else {
                            return makeStringResponse("Invalid request " + std::string(getRequestContent(req)), 500);
                        }
                    } else {
                        return makeStringResponse("Could not parse request " + std::string(getRequestContent(req)), 500);
                    }
                } else if (p4 == "fill") {
                    Json::Value root;
                    if (LoadJsonFromString(std::string(getRequestContent(req)), root)) {
                        if (root.isMember("RGB")) {
                            retireEffectFor(m, false);
                            m->fill(root["RGB"][0].asInt(),
                                    root["RGB"][1].asInt(),
                                    root["RGB"][2].asInt());
                            m->flushOverlayBuffer();
                            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                        } else if (root.isMember("Value")) {
                            retireEffectFor(m, false);
                            m->fill(root["Value"].asInt(),
                                    root["Value"].asInt(),
                                    root["Value"].asInt());
                            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                        }
                    }
                } else if (p4 == "pixel") {
                    Json::Value root;
                    if (LoadJsonFromString(std::string(getRequestContent(req)), root)) {
                        if (root.isMember("RGB")) {
                            retireEffectFor(m, true);
                            m->setPixelValue(root["X"].asInt(),
                                             root["Y"].asInt(),
                                             root["RGB"][0].asInt(),
                                             root["RGB"][1].asInt(),
                                             root["RGB"][2].asInt());
                            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                        }
                    }
                } else if (p4 == "data") {
                    // Takes over `lock` and releases it before the slow work,
                    // so the model has to be pinned for the rest of the call:
                    // an output reload can remove it meanwhile.
                    std::shared_ptr<PixelOverlayModel> pin = models[m->getName()].owner;
                    return bulkPixelDataPut(req, m, lock);
                } else if (p4 == "save") {
                    Json::Value root;
                    if (LoadJsonFromString(std::string(getRequestContent(req)), root)) {
                        if (root.isMember("File")) {
                            std::string file = root["File"].asString();
                            if (file != "" && !PixelOverlayModel::isPlainImageFileName(file)) {
                                return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"File must be a plain file name\"}", 400);
                            }
                            m->saveOverlayAsImage(file);
                            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                        }
                    }
                } else if (p4 == "text") {
                    Json::Value root;
                    if (LoadJsonFromString(std::string(getRequestContent(req)), root)) {
                        if (root.isMember("Message")) {
                            std::string color = root["Color"].asString();
                            unsigned int x = mapColor(color);

                            std::string msg = root["Message"].asString();

                            std::string font = root["Font"].asString();
                            std::string position = root["Position"].asString();
                            int fontSize = root["FontSize"].asInt();
                            bool aa = root["AntiAlias"].asBool();
                            int pps = root["PixelsPerSecond"].asInt();
                            bool autoEnable = false;
                            if (root.isMember("AutoEnable")) {
                                autoEnable = root["AutoEnable"].asBool();
                            }

                            std::vector<std::string> args;
                            args.push_back(p3);
                            args.push_back(autoEnable ? "true" : "false");
                            args.push_back("Text");
                            args.push_back(color);
                            args.push_back(font);
                            args.push_back(std::to_string(fontSize));
                            args.push_back(aa ? "true" : "false");
                            args.push_back(position);
                            args.push_back(std::to_string(pps));
                            args.push_back("0");
                            args.push_back(msg);

                            // Optional colour-treatment arguments, in the order
                            // the Text effect declares them after Text.  They
                            // are positional, so a body that sets a later one
                            // without an earlier one still has to push the
                            // earlier one's default -- which is what the loop
                            // does, stopping as soon as nothing further is
                            // named so a body that mentions none of them sends
                            // the same ten arguments it always has.
                            static const struct {
                                const char* key;
                                const char* dflt;
                            } TEXT_COLOR_ARGS[] = {
                                { "ColorMode", "Single" },
                                { "Palette", "Custom" },
                                { "NumColors", "2" },
                                { "Color2", "#0000FF" },
                                { "Color3", "#00FF00" },
                                { "Color4", "#FFFF00" },
                                { "Color5", "#FF00FF" },
                                { "ColorSpeed", "0" }
                            };
                            int lastNamed = -1;
                            for (int ci = 0; ci < (int)(sizeof(TEXT_COLOR_ARGS) / sizeof(TEXT_COLOR_ARGS[0])); ci++) {
                                if (root.isMember(TEXT_COLOR_ARGS[ci].key)) {
                                    lastNamed = ci;
                                }
                            }
                            for (int ci = 0; ci <= lastNamed; ci++) {
                                const char* key = TEXT_COLOR_ARGS[ci].key;
                                args.push_back(root.isMember(key) ? root[key].asString()
                                                                  : TEXT_COLOR_ARGS[ci].dflt);
                            }
                            lock.unlock();
                            LogDebug(VB_COMMAND, "PixelOverlay HTTP API from %s running \"Overlay Model Effect\" on model \"%s\"\n", getEffectiveClientIP(req).c_str(), p3.c_str());
                            CommandManager::INSTANCE.run("Overlay Model Effect", args);
                            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                        }
                    }
                } else if (p4 == "mmap") {
                    // Force mmap the overlay buffer so external programs can have access to it
                    if (!m->getOverlayBuffer()) {
                        return makeStringResponse("{ \"Status\": \"ERROR\", \"Message\": \"Could not allocate the overlay buffer\"}", 500);
                    }
                    return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                } else {
                    return makeStringResponse("Model Command Not found " + p4, 404);
                }
            } else {
                return makeStringResponse("Model Not found " + p3, 404);
            }
        } else if (p2 == "range") {
            // Same reasoning as the model branch above; a range PUT is a
            // one-shot control action, not a per-frame one.
            LogDebug(VB_COMMAND, "PUT /api/overlays/range/%s/%s from %s\n",
                     p3.c_str(), p4.c_str(), getEffectiveClientIP(req).c_str());
            int val = -1;
            bool deleteAll = false;
            if (p4 == "") {
                // The body has to be a JSON object.  Anything else used to fall
                // through as "no Value" -- a delete -- so a garbled request
                // removed the range and answered OK; an array threw from
                // isMember() and answered an empty 500.
                Json::Value root;
                if (!LoadJsonFromString(std::string(getRequestContent(req)), root, JsonRoot::Object)) {
                    return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Request body is not a JSON object\"}", 400);
                }
                if (root.isMember("delete") && root["delete"].asBool()) {
                    val = -1;
                } else if (root.isMember("deleteAll") && root["deleteAll"].asBool()) {
                    std::unique_lock<std::recursive_mutex> lock(activeModelsLock);
                    activeRanges.clear();
                    updateActiveCountLocked();
                    lock.unlock();
                    if (numActive == 0) {
                        holdOutputBriefly();
                    }
                    return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
                } else if (root.isMember("Value")) {
                    if (!root["Value"].isNumeric()) {
                        return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Value must be a number\"}", 400);
                    }
                    val = root["Value"].asInt();
                }
            } else if (p4 != "delete") {
                // a value in the path: a number, or the request is refused
                // (std::stoi threw on anything else, answering a 500)
                char* endp = nullptr;
                long v = strtol(p4.c_str(), &endp, 10);
                if (p4.empty() || endp != p4.c_str() + p4.size() || v < 0 || v > 255) {
                    return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Value must be 0-255\"}", 400);
                }
                val = (int)v;
            }

            // Parse every range before applying any: a syntax error part way
            // along the list threw from std::stoi after the earlier ranges had
            // already been changed, and answered a 500.
            std::vector<std::pair<int, int>> ranges;
            {
                const char* c = p3.c_str();
                while (*c) {
                    char* endp = nullptr;
                    long start = strtol(c, &endp, 10);
                    if (endp == c) {
                        return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Could not parse the channel ranges\"}", 400);
                    }
                    long end = start;
                    c = endp;
                    if (*c == '-') {
                        end = strtol(c + 1, &endp, 10);
                        if (endp == c + 1) {
                            return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Could not parse the channel ranges\"}", 400);
                        }
                        c = endp;
                    }
                    if (*c == ',') {
                        c++;
                    } else if (*c) {
                        return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Could not parse the channel ranges\"}", 400);
                    }
                    ranges.emplace_back((int)std::clamp(start, (long)INT_MIN, (long)INT_MAX),
                                        (int)std::clamp(end, (long)INT_MIN, (long)INT_MAX));
                }
                if (c != p3.c_str() + p3.size()) {
                    // an embedded NUL ended the walk early
                    return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Could not parse the channel ranges\"}", 400);
                }
            }

            bool badRange = false;
            for (auto [start, end] : ranges) {
                int startActive = numActive;
                // doOverlays() writes every channel of the range into the
                // sequence buffer on each frame, so a range past its end was
                // a heap overwrite on the output thread.
                if (start <= 0 || end < start || end > FPPD_MAX_CHANNELS) {
                    LogWarn(VB_CHANNELOUT, "Ignoring overlay range %d-%d: channels must be 1-%d\n",
                            start, end, FPPD_MAX_CHANNELS);
                    badRange = true;
                } else {
                    end--;
                    start--;
                    std::unique_lock<std::recursive_mutex> lock(activeModelsLock);
                    auto it = activeRanges.begin();
                    bool found = false;
                    while (it != activeRanges.end()) {
                        if (it->start == start && it->end == end) {
                            found = true;
                            if (val >= 0) {
                                it->value = val;
                                it++;
                            } else {
                                activeRanges.erase(it);
                                it = activeRanges.begin();
                            }
                        } else {
                            it++;
                        }
                    }
                    // val < 0 is a delete (or a PUT with no usable Value); a
                    // range that was not there stays absent rather than being
                    // added with -1, which wrote 0xFF - every channel full on.
                    if (!found && val >= 0) {
                        activeRanges.push_back(OverlayRange(start, end, val));
                    }
                    updateActiveCountLocked();
                }
                if (numActive == 0 && startActive) {
                    // removed some, may need to wait to make sure the new values are output
                    holdOutputBriefly();
                }
            }
            if (numActive > 0) {
                // As modelStateChanged() does for a model. The output thread
                // idles only past a start request, so a range set while it
                // waited out its 2.5 s idle wait (as it does just after fppd
                // starts) went unsent until the wait timed out, the thread
                // stopped outputs, and the main loop started it again.
                StartChannelOutputThread();
            }
            if (badRange) {
                return makeStringResponse("{ \"Status\": \"Error\", \"Message\": \"Channel range out of bounds\"}", 400);
            }
            return makeStringResponse("{ \"Status\": \"OK\", \"Message\": \"\"}", 200);
        }
    }
    return makeStringResponse("PUT Not found " + req->path(), 404);
}

class OverlayCommand : public Command {
public:
    OverlayCommand(const std::string& s, PixelOverlayManager* m) :
        Command(s),
        manager(m) {}
    virtual ~OverlayCommand() {}

    std::recursive_mutex& getLock() { return manager->modelsLock; }
    PixelOverlayModel* getModelLocked(const std::string& name) {
        return manager->getModelLocked(name);
    }

    PixelOverlayManager* manager;
};

class EnableOverlayCommand : public OverlayCommand {
public:
    EnableOverlayCommand(PixelOverlayManager* m) :
        OverlayCommand("Overlay Model State", m) {
        args.push_back(CommandArg("Model", "multistring", "Model").setContentListUrl("api/models?simple=true", false));
        args.push_back(CommandArg("State", "string", "State").setContentList({ "Disabled", "Enabled", "Transparent", "TransparentRGB" }));
    }

    virtual std::unique_ptr<Command::Result> run(const std::vector<std::string>& args) override {
        if (args.size() != 2) {
            return std::make_unique<Command::ErrorResult>("Command needs 2 arguments, found " + std::to_string(args.size()));
        }
        std::unique_lock<std::recursive_mutex> lock(getLock());
        std::list<PixelOverlayModel*> models;
        for (auto& ms : split(args[0], ',')) {
            auto m = getModelLocked(ms);
            if (m) {
                models.push_back(m);
            } else {
                return std::make_unique<Command::ErrorResult>("No model found: " + ms);
            }
        }
        for (auto m : models) {
            retireEffectFor(m, true);
            m->setState(PixelOverlayState(args[1]));
        }
        return std::make_unique<Command::Result>("Model State Set");
    }
};
class ClearOverlayCommand : public OverlayCommand {
public:
    ClearOverlayCommand(PixelOverlayManager* m) :
        OverlayCommand("Overlay Model Clear", m) {
        args.push_back(CommandArg("Model", "multistring", "Model").setContentListUrl("api/models?simple=true", false));
    }

    virtual std::unique_ptr<Command::Result> run(const std::vector<std::string>& args) override {
        if (args.size() != 1) {
            return std::make_unique<Command::ErrorResult>("Command needs 1 argument, found " + std::to_string(args.size()));
        }
        std::unique_lock<std::recursive_mutex> lock(getLock());
        std::list<PixelOverlayModel*> models;
        for (auto& ms : split(args[0], ',')) {
            auto m = getModelLocked(ms);
            if (m) {
                models.push_back(m);
            } else {
                return std::make_unique<Command::ErrorResult>("No model found: " + ms);
            }
        }
        for (auto m : models) {
            retireEffectFor(m, false);
            m->clear();
        }
        return std::make_unique<Command::Result>("Models Cleared");
    }
};
class FillOverlayCommand : public OverlayCommand {
public:
    FillOverlayCommand(PixelOverlayManager* m) :
        OverlayCommand("Overlay Model Fill", m) {
        args.push_back(CommandArg("Model", "multistring", "Model").setContentListUrl("api/models?simple=true", false));
        args.push_back(CommandArg("State", "string", "State").setContentList({ "Don't Set", "Enabled", "Transparent", "TransparentRGB" }));
        args.push_back(CommandArg("Color", "color", "Color").setDefaultValue("#FF0000"));
    }

    virtual std::unique_ptr<Command::Result> run(const std::vector<std::string>& args) override {
        if (args.size() < 2 || args.size() > 3) {
            return std::make_unique<Command::ErrorResult>("Command needs 2 or 3 arguments, found " + std::to_string(args.size()));
        }
        std::unique_lock<std::recursive_mutex> lock(getLock());
        std::list<PixelOverlayModel*> models;
        for (auto& ms : split(args[0], ',')) {
            auto m = getModelLocked(ms);
            if (m) {
                models.push_back(m);
            } else {
                return std::make_unique<Command::ErrorResult>("No model found: " + ms);
            }
        }
        for (auto m : models) {
            std::string color;
            std::string state = "Don't Set";
            if (args.size() == 2) {
                color = args[1];
            } else {
                state = args[1];
                color = args[2];
            }
            retireEffectFor(m, false);
            if (state != "Don't Set") {
                m->setState(PixelOverlayState(state));
            }
            if (color.size() == 9 && color[0] == '#') {
                // #RRGGBBWW - explicit white channel for RGBW models
                uint32_t x = PixelOverlayManager::mapColor(color);
                m->fillOverlayBuffer((x >> 24) & 0xFF,
                                     (x >> 16) & 0xFF,
                                     (x >> 8) & 0xFF,
                                     x & 0xFF);
            } else {
                unsigned int x = PixelOverlayManager::mapColor(color);
                m->fillOverlayBuffer((x >> 16) & 0xFF,
                                     (x >> 8) & 0xFF,
                                     x & 0xFF);
            }
            m->flushOverlayBuffer();
        }
        return std::make_unique<Command::Result>("Models Filled");
    }
};
class TextOverlayCommand : public OverlayCommand {
public:
    TextOverlayCommand(PixelOverlayManager* m) :
        OverlayCommand("Overlay Model Text", m) {
        args.push_back(CommandArg("Model", "string", "Model").setContentListUrl("api/models?simple=true", false));
        args.push_back(CommandArg("Color", "color", "Color").setDefaultValue("#FF0000"));
        args.push_back(CommandArg("Font", "string", "Font").setContentListUrl("api/overlays/fonts", false));
        args.push_back(CommandArg("FontSize", "int", "FontSize").setRange(4, 100).setDefaultValue("18"));
        args.push_back(CommandArg("FontAntiAlias", "bool", "Anti-Aliased").setDefaultValue("false"));
        args.push_back(CommandArg("Position", "string", "Position").setContentList({ "Center", "Right to Left", "Left to Right", "Bottom to Top", "Top to Bottom" }));
        args.push_back(CommandArg("Speed", "int", "Scroll Speed").setRange(0, 200).setDefaultValue("10"));
        args.push_back(CommandArg("AutoEnable", "bool", "Auto Enable/Disable Model").setDefaultValue("false"));

        // keep text as last argument if possible as the MQTT commands will, by default, use the payload of the mqtt
        // msg as the last argument.  Thus, this allows all of the above to be topic paths, but the text to be
        // sent in the payload
        args.push_back(CommandArg("Text", "string", "Text").setAdjustable());
    }
    virtual bool hidden() const override { return true; }

    virtual std::unique_ptr<Command::Result> run(const std::vector<std::string>& args) override {
        if (args.size() < 8) {
            return std::make_unique<Command::ErrorResult>("Command needs 9 arguments, found " + std::to_string(args.size()));
        }
        std::vector<std::string> newArgs;
        newArgs.push_back(args[0]); // model
        if (args.size() == 9) {
            newArgs.push_back(args[7]);
        } else {
            newArgs.push_back("true");
        }
        newArgs.push_back("Text");
        for (int x = 1; x < 7; x++) {
            newArgs.push_back(args[x]);
        }
        newArgs.push_back("0"); // duration
        if (args.size() == 9) {
            newArgs.push_back(args[8]);
        } else {
            newArgs.push_back(args[7]);
        }
        LogDebug(VB_COMMAND, "Legacy command \"%s\" translating to \"Overlay Model Effect\"\n", name.c_str());
        return CommandManager::INSTANCE.run("Overlay Model Effect", newArgs);
    }
};

class ApplyEffectOverlayCommand : public OverlayCommand {
public:
    ApplyEffectOverlayCommand(PixelOverlayManager* m) :
        OverlayCommand("Overlay Model Effect", m) {
        args.push_back(CommandArg("Models", "multistring", "Models").setContentListUrl("api/models?simple=true&all=true", false));
        args.push_back(CommandArg("AutoEnable", "string", "Auto Enable/Disable").setContentList({ "False", "Enabled", "Transparent", "Transparent RGB" }).setDefaultValue("Enabled"));
        args.push_back(CommandArg("Effect", "subcommand", "Effect").setContentListUrl("api/overlays/effects/", false));
    }

    virtual std::unique_ptr<Command::Result> run(const std::vector<std::string>& args) override {
        if (args.size() < 3) {
            return std::make_unique<Command::ErrorResult>("Command needs at least 3 arguments, found " + std::to_string(args.size()));
        }
        std::unique_lock<std::recursive_mutex> lock(getLock());
        std::list<PixelOverlayModel*> models;

        for (auto& ms : split(args[0], ',')) {
            if (ms == "--All Models--") {
                for (auto& mn : manager->getModelNames()) {
                    auto m = getModelLocked(mn);
                    models.push_back(m);
                }
                break;
            }
            auto m = getModelLocked(ms);
            if (m) {
                models.push_back(m);
            } else {
                return std::make_unique<Command::ErrorResult>("No model found: " + ms);
            }
        }
        for (auto m : models) {
            std::string effect = args[2];
            std::vector<std::string> newArgs(args.begin() + 3, args.end());
            if (!m->applyEffect(args[1], effect, newArgs)) {
                return std::make_unique<Command::ErrorResult>("Could not start effect: " + effect);
            }
        }
        return std::make_unique<Command::Result>("Model Effect Started");
    }
};

// Once, from Initialize(). This used to run when the first model was added,
// which missed the commands entirely when a model listener had already put an
// empty holder in the map, and registered them a second time (leaking the
// first set) whenever the map emptied and refilled.
void PixelOverlayManager::RegisterCommands() {
    CommandManager::INSTANCE.addCategorizedCommand(new EnableOverlayCommand(this), "Pixel Overlay", 1);
    CommandManager::INSTANCE.addCategorizedCommand(new FillOverlayCommand(this), "Pixel Overlay", 1);
    CommandManager::INSTANCE.addCategorizedCommand(new TextOverlayCommand(this), "Pixel Overlay", 1);
    CommandManager::INSTANCE.addCategorizedCommand(new ClearOverlayCommand(this), "Pixel Overlay", 1);
    CommandManager::INSTANCE.addCategorizedCommand(new ApplyEffectOverlayCommand(this), "Pixel Overlay", 1);
}

// colorOrder is accepted for source compatibility with existing channel output
// plugins but is no longer used: a model addresses fppd's channel data, which is
// always R,G,B[,W], so PixelOverlayModel derives the order from the node width.
void PixelOverlayManager::addAutoOverlayModel(const std::string& name,
                                              uint32_t startChannel, uint32_t channelCount, uint32_t channelPerNode,
                                              const std::string& orientation, const std::string& startLocation,
                                              uint32_t strings, uint32_t strands, const std::string& colorOrder) {
    Json::Value val;
    val["Name"] = name;
    val["Type"] = "Channel";
    val["StartChannel"] = startChannel + 1;
    val["ChannelCount"] = channelCount;
    val["StringCount"] = strings;
    val["StrandsPerString"] = strands;
    val["Orientation"] = orientation;
    val["StartCorner"] = startLocation;
    val["ChannelCountPerNode"] = channelPerNode;
    val["autoCreated"] = true;

    addModel(val);
}
void PixelOverlayManager::removeAutoOverlayModel(const std::string& name) {
    std::unique_lock<std::recursive_mutex> lock(modelsLock);
    auto it = models.find(name);
    if (it == models.end() || !it->second.model || !it->second.model->isAutoCreated()) {
        return;
    }
    std::shared_ptr<PixelOverlayModel> owner = retireModelLocked(name);
    lock.unlock();
    finishRetiring(std::move(owner));
}

Json::Value PixelOverlayManager::getActiveOverlayEffects() {
    Json::Value ret = Json::arrayValue;

    // quickly create a snapshot of the active models
    // so we don't hold the lock while iterating through them
    // and to avoid deadlocks if the model is being modified
    // while we are iterating through it
    //
    // The snapshot holds references, not the raw active-list pointers: it is
    // walked with no lock held, and removeAutoOverlayModel() can free a model
    // meanwhile. modelsLock -> activeModelsLock is the sanctioned order.
    std::vector<std::shared_ptr<PixelOverlayModel>> am;
    {
        std::unique_lock<std::recursive_mutex> mlock(modelsLock);
        std::unique_lock<std::recursive_mutex> lock(activeModelsLock);
        for (auto* raw : activeModels) {
            auto it = models.find(raw->getName());
            if (it != models.end() && it->second.owner.get() == raw) {
                am.push_back(it->second.owner);
            }
        }
    }

    for (auto& m : am) {
        std::unique_lock<std::recursive_mutex> l(m->getRunningEffectMutex());
        RunningEffect* eff = m->getRunningEffect();
        if (eff) {
            Json::Value model;
            m->toJson(model);
            eff->toJson(model["effect"]);
            ret.append(model);
        }
    }
    return ret;
}

// `updates` is keyed by GetMonotonicTimeMS().  It was the wall clock: a step
// back (NTP, an RTC that boots in the past) froze every running overlay
// effect for the size of the step, and a step forward ran an hour of 25ms
// requeues back to back.
void PixelOverlayManager::doOverlayModelEffects() {
    SetThreadName("FPP-OverlayME");
    std::unique_lock<std::mutex> l(threadLock);
    while (threadKeepRunning) {
        uint32_t waitTime = 1000;
        if (!updates.empty()) {
            uint64_t curTime = GetMonotonicTimeMS();
            while (!updates.empty() && updates.begin()->first <= curTime) {
                // Drain the due batch one model at a time while holding
                // threadLock rather than snapshotting the whole list and
                // erasing the map entry up front.  A snapshot survives
                // removePeriodicUpdate() -- it only edits `updates` -- so a
                // model removed (and freed) part way through the batch was
                // still run afterwards.  Leaving the remainder in the map
                // makes that removal authoritative for every model that has
                // not started yet, and runEffectUpdateLocked() covers the one
                // that has.
                uint64_t startTime = updates.begin()->first;
                while (!updates.empty() && updates.begin()->first == startTime &&
                       !updates.begin()->second.empty()) {
                    PixelOverlayModel* m = updates.begin()->second.front();
                    updates.begin()->second.pop_front();
                    int32_t ms = 0;
                    runEffectUpdateLocked(m, l, &ms);
                    if (ms > 0) {
                        uint64_t t = startTime + ms;
                        updates[t].push_back(m);
                    } else if (ms < 0) {
                        afterOverlayModels.push_back(m);
                    }
                }
                // Requeues above may have re-created the entry at a later time;
                // only drop it when this batch really is empty.
                if (!updates.empty() && updates.begin()->first == startTime &&
                    updates.begin()->second.empty()) {
                    updates.erase(updates.begin());
                }
                curTime = GetMonotonicTimeMS();
            }
            if (!updates.empty()) {
                waitTime = updates.begin()->first - curTime;
            }
        }
        threadCV.wait_for(l, std::chrono::milliseconds(waitTime));
    }
}
// Runs updateRunningEffects() on `m` with threadLock dropped, marking the model
// in flight for the duration so removePeriodicUpdateAndWait() cannot let it be
// freed underneath the call.  `l` must own threadLock on entry and does again on exit.
// threadLock must be held.  Marks every in-flight update of `m` as removed so
// it reports EFFECT_DONE instead of requeueing, and takes `m` out of both
// schedules.
void PixelOverlayManager::StampAndStripLocked(PixelOverlayModel* m) {
    for (auto& e : inFlightModels) {
        if (e.m == m) {
            e.removed = true;
        }
    }
    for (auto& a : updates) {
        a.second.remove(m);
    }
    afterOverlayModels.remove(m);
}

void PixelOverlayManager::runEffectUpdateLocked(PixelOverlayModel* m,
                                                std::unique_lock<std::mutex>& l,
                                                int32_t* msOut) {
    const auto self = std::this_thread::get_id();
    inFlightModels.push_back({ m, self, false });
    l.unlock();
    int32_t ms = m->updateRunningEffects();
    l.lock();
    bool removed = false;
    for (auto it = inFlightModels.begin(); it != inFlightModels.end(); ++it) {
        if (it->m == m && it->tid == self) {
            removed = it->removed;
            inFlightModels.erase(it);
            break;
        }
    }
    inFlightCV.notify_all();
    if (msOut) {
        // A stamped entry means the model has been taken out of the schedule
        // and may be about to be deleted.  Report EFFECT_DONE so the caller
        // does not requeue it -- requeuing here, under the same threadLock hold
        // that a waiting deleter needs to wake, is exactly how a removed model
        // came back to life and got dereferenced after the free.
        *msOut = removed ? 0 : ms;
    }
}

// Stamp-and-strip, non-blocking.  See the header for why this must never wait:
// setRunningEffect() reaches here holding the model's effectLock, and an
// in-flight entry is registered before updateRunningEffects() takes that lock.
void PixelOverlayManager::removePeriodicUpdate(PixelOverlayModel* m) {
    std::unique_lock<std::mutex> l(threadLock);
    StampAndStripLocked(m);
}

// Strips the model from the schedule and does not return until no *other*
// thread is inside updateRunningEffects() on it, so removeAutoOverlayModel()
// can delete it.
//
// NOTE: this blocks, and must not be called with effectLock or modelsLock held.
//  * effectLock: an in-flight entry is registered before updateRunningEffects()
//    acquires effectLock, so a waiter holding it would be waiting on a thread
//    that needs it -- a hard deadlock, and a silent one (fppd keeps answering
//    /api/fppd/status).  That is why setRunningEffect() gets the non-blocking
//    variant above.
//  * modelsLock: removeAutoOverlayModel() unlocks before calling in, but
//    modelsLock is recursive, so a future caller that already held it one level
//    up would only drop to depth 1 and run this wait under the lock -- and an
//    in-flight effect that needs modelsLock (PixelOverlayModelSub resolving a
//    parent) would deadlock against it.
void PixelOverlayManager::removePeriodicUpdateAndWait(PixelOverlayModel* m) {
    std::unique_lock<std::mutex> l(threadLock);
    // Stamp first: the stamp is what stops runEffectUpdateLocked()'s caller
    // putting the model back into the schedule after the wait below is already
    // satisfiable.  The in-flight thread erases its entry and then requeues
    // while still holding threadLock, so a waiter -- which cannot wake until
    // that lock is released -- would otherwise observe an empty registry and a
    // model that has just been put back, and delete it anyway.
    StampAndStripLocked(m);
    inFlightCV.wait(l, [this, m]() {
        auto self = std::this_thread::get_id();
        for (const auto& e : inFlightModels) {
            if (e.m == m && e.tid != self) {
                return false;
            }
        }
        return true;
    });
    // Belt and suspenders.  The stamp should have prevented any requeue while
    // we waited; strip again so the model is gone from the schedule even if
    // some future path finds another way to put it back.
    StampAndStripLocked(m);
}

void PixelOverlayManager::addPeriodicUpdate(int32_t initialDelayMS, PixelOverlayModel* m) {
    std::unique_lock<std::mutex> l(threadLock);
    // Checked under threadLock so the check and the push below are one step
    // against removeAutoOverlayModel(), which retires the model before it
    // drains the schedule under this lock. Without it a reference holder
    // setting an effect afterwards (the bulk data PUT stops the running one
    // with a 25ms requeue) put the model back, to be run after it was freed.
    if (isRetired(m)) {
        return;
    }
    if (updateThread == nullptr) {
        threadKeepRunning = true;
        updateThread = new std::thread(&PixelOverlayManager::doOverlayModelEffects, this);
    }
    if (initialDelayMS > 0) {
        uint64_t nextTime = GetMonotonicTimeMS();
        nextTime += initialDelayMS;
        updates[nextTime].push_back(m);
    } else {
        afterOverlayModels.push_back(m);
    }
    l.unlock();
    threadCV.notify_all();
}
