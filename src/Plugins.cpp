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

#include <sys/stat.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <algorithm>
#include <chrono>
#include <thread>
#include <list>
#include <map>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <set>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <unistd.h>
#include <vector>

#include "FileMonitor.h"
#include "Plugin.h"
#include "Warnings.h"
#include "common.h"
#include "config.h"
#include "log.h"
#include "mediadetails.h"
#include "settings.h"
#include "commands/Commands.h"

#include "CurlManager.h"
#include "EPollManager.h"
#include "Timers.h"
#include "Plugins.h"

PluginManager PluginManager::INSTANCE;

// mChannelDataPlugins is the one plugin registry walked off the main loop: the
// channel output thread calls modifySequenceData()/modifyChannelData() every
// frame, while a runtime load or unload edits the list on the main loop and an
// unload then deletes the plugin. The output thread holds this across its whole
// walk, so once detachPlugin() has taken it and dropped a plugin, no frame is
// still inside that plugin's code and it is safe to destroy. File-static rather
// than a member so PluginManager's layout is unchanged for plugins.
static std::mutex channelDataPluginsLock;

// mPlaylistPlugins is walked from whichever thread made the playlist or media
// transition - the main loop, an HTTP or MQTT thread, a scheduler command -
// while a runtime load or unload edits it on the main loop and an unload then
// deletes the plugin. A walk copies the list under this lock, then, just
// before each call, checks under it again that the plugin is still listed and
// counts it as in flight for that one call; finishUnload() waits for a
// plugin's count to drain before deleting it. Checking per call matters: an
// unload that lands mid-walk must keep the plugins later in the copy from
// being entered after their shutdown(), and must wait only on a call that is
// really running, not on a slow callback into some other plugin. Nothing is
// held across the calls themselves: script plugins block in waitpid() for
// seconds, and a callback can start another transition, which walks the list
// again on the same thread. File-static, like channelDataPluginsLock, so
// PluginManager's layout is unchanged for plugins.
static std::mutex playlistPluginsLock;
static std::condition_variable playlistPluginCallDone;
static std::map<FPPPlugins::Plugin*, int> playlistPluginCallsInFlight;

// Plugins whose settings-file watch detachPlugin() has already removed. The
// watch is registered under the plugin's name, and a runtime reload constructs
// the new instance -- registering its watch under that same name -- while the
// old one is still waiting to be deleted. The old one's destructor removing the
// watch again would take the new instance's with it, and the reloaded plugin
// would never hear of a settings change until fppd restarted. File-static, like
// the locks above, so Plugin's layout is unchanged for plugins.
static std::mutex settingsUnwatchedLock;
static std::set<const FPPPlugins::Plugin*> settingsUnwatched;

template<class F>
static void ForEachPlaylistPlugin(const std::vector<FPPPlugins::PlaylistEventPlugin*>& plugins, F&& f) {
    std::vector<FPPPlugins::PlaylistEventPlugin*> snapshot;
    {
        std::lock_guard<std::mutex> lock(playlistPluginsLock);
        snapshot = plugins;
    }
    for (auto a : snapshot) {
        FPPPlugins::Plugin* key = nullptr;
        {
            std::lock_guard<std::mutex> lock(playlistPluginsLock);
            if (std::find(plugins.begin(), plugins.end(), a) == plugins.end()) {
                continue; // unloaded since the copy was taken, maybe freed
            }
            // Only now: the cast reads the object, which is live only while
            // it is still listed.
            key = dynamic_cast<FPPPlugins::Plugin*>(a);
            playlistPluginCallsInFlight[key]++;
        }
        struct Done {
            FPPPlugins::Plugin* key;
            ~Done() {
                std::lock_guard<std::mutex> lock(playlistPluginsLock);
                auto it = playlistPluginCallsInFlight.find(key);
                if (it != playlistPluginCallsInFlight.end() && --it->second <= 0) {
                    playlistPluginCallsInFlight.erase(it);
                    playlistPluginCallDone.notify_all();
                }
            }
        } done{ key };
        f(a);
    }
}

namespace FPPPlugins
{
    static std::map<std::string, std::string> parseSettingsFile(const std::string& dname) {
        std::map<std::string, std::string> settings;
        if (FileExists(dname)) {
            FILE* file = fopen(dname.c_str(), "r");

            if (file != NULL) {
                char* line = NULL;
                size_t len = 0;
                ssize_t read;
                int sIndex = 0;
                while ((read = getline(&line, &len, file)) != -1) {
                    if ((!line) || (!read) || (read == 1)) {
                        continue;
                    }

                    // Split on the first '=' only and drop exactly one pair of
                    // surrounding quotes, as LoadSettings() reads FPP's own
                    // settings file: splitting on every '=' cut values such as
                    // base64 secrets short, and every quote was trimmed.
                    std::string l(line, read);
                    size_t eq = l.find('=');
                    char* key = trimwhitespace(l.substr(0, eq).c_str());
                    if (!strlen(key)) {
                        free(key);
                        continue;
                    }
                    if (eq == std::string::npos) {
                        fprintf(stderr, "Error tokenizing value for %s setting\n", key);
                        free(key);
                        continue;
                    }
                    std::string value = l.substr(eq + 1);
                    TrimWhiteSpace(value);
                    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                        value = value.substr(1, value.size() - 2);
                    }
                    settings[key] = value;
                    free(key);
                }

                if (line) {
                    free(line);
                }
                fclose(file);
            }
        }
        return settings;
    }

    Plugin::Plugin(const std::string& n) :
        name(n) {
        std::string dname = FPP_DIR_CONFIG("/plugin." + name);
        settings = parseSettingsFile(dname);
    }
    Plugin::Plugin(const std::string& n, bool monitorSettings) :
        name(n) {
        if (monitorSettings) {
            std::string dname = FPP_DIR_CONFIG("/plugin." + name);
            settings = parseSettingsFile(dname);
            FileMonitor::INSTANCE.AddFile(name, dname, [this, dname]() {
                std::map<std::string, std::string> newSettings = parseSettingsFile(dname);
                for (auto& s : newSettings) {
                    if (settings.find(s.first) == settings.end() || settings[s.first] != s.second) {
                        LogInfo(VB_PLUGIN, "Plugin %s setting %s changed to %s\n", name.c_str(), s.first.c_str(), s.second.c_str());
                        settings[s.first] = s.second;
                        settingChanged(s.first, s.second);
                    }
                }
            });
        }
    }

    Plugin::~Plugin() {
        {
            std::lock_guard<std::mutex> lock(settingsUnwatchedLock);
            if (settingsUnwatched.erase(this)) {
                return;
            }
        }
        FileMonitor::INSTANCE.RemoveFile(name, FPP_DIR_CONFIG("/plugin." + name));
    }

    void Plugin::reloadSettings() {
        std::string dname = FPP_DIR_CONFIG("/plugin." + name);
        settings = parseSettingsFile(dname);
    }
}
class LifecycleCallback {
public:
    LifecycleCallback(const std::string& name, const std::string& filename) :
        mName(name),
        mFilename(filename) {
    }
    virtual ~LifecycleCallback() {}

    void run(const std::string& lifecycle);

private:
    std::string mName;
    std::string mFilename;
};

class MediaCallback {
public:
    MediaCallback(const std::string& name, const std::string& filename) :
        mName(name),
        mFilename(filename) {
    }
    virtual ~MediaCallback() {}

    void run(const Json::Value& playlist, const MediaDetails& mediaDetails);

private:
    std::string mName;
    std::string mFilename;
};

class PlaylistCallback {
public:
    PlaylistCallback(const std::string& name, const std::string& filename) :
        mName(name),
        mFilename(filename) {
    }
    virtual ~PlaylistCallback() {}

    void run(const Json::Value& playlist, const std::string& action, const std::string& section, int idx);

private:
    std::string mName;
    std::string mFilename;
};

extern MediaDetails mediaDetails;

const char* type_to_string[] = {
    "both",
    "media",
    "sequence",
    "pause",
    "video",
};

class ScriptFPPPlugin : public FPPPlugins::Plugin, public FPPPlugins::PlaylistEventPlugin {
public:
    ScriptFPPPlugin(const std::string& n, const std::string& filename, const std::string& lst) :
        FPPPlugins::Plugin(n), FPPPlugins::PlaylistEventPlugin(), fileName(filename) {
        std::vector<std::string> types = split(lst, ',');
        for (int i = 0; i < types.size(); i++) {
            if (types[i] == "media") {
                LogDebug(VB_PLUGIN, "Plugin %s supports media callback.\n", name.c_str());
                m_mediaCallback = new MediaCallback(name, filename);
            } else if (types[i] == "playlist") {
                LogDebug(VB_PLUGIN, "Plugin %s supports playlist callback.\n", name.c_str());
                m_playlistCallback = new PlaylistCallback(name, filename);
            } else if (types[i] == "lifecycle") {
                m_lifecycleCallback = new LifecycleCallback(name, filename);
            } else {
                otherTypes.push_back(types[i]);
            }
        }
        lifecycleCallback("startup");
    }
    virtual ~ScriptFPPPlugin() {
        lifecycleCallback("shutdown");
        if (m_mediaCallback)
            delete m_mediaCallback;
        if (m_playlistCallback)
            delete m_playlistCallback;
        if (m_lifecycleCallback)
            delete m_lifecycleCallback;
    }

    bool hasCallback() const {
        return m_mediaCallback != nullptr || m_playlistCallback != nullptr || m_lifecycleCallback != nullptr;
    }

    const std::list<std::string>& getOtherTypes() const {
        return otherTypes;
    }

    virtual void mediaCallback(const Json::Value& playlist, const MediaDetails& mediaDetails) override {
        if (m_mediaCallback) {
            m_mediaCallback->run(playlist, mediaDetails);
        }
    }
    virtual void playlistCallback(const Json::Value& playlist, const std::string& action, const std::string& section, int item) override {
        if (m_playlistCallback) {
            m_playlistCallback->run(playlist, action, section, item);
        }
    }
    virtual void lifecycleCallback(const std::string& lifecycle) {
        if (m_lifecycleCallback) {
            m_lifecycleCallback->run(lifecycle);
        }
    }

private:
    const std::string fileName;

    std::list<std::string> otherTypes;
    MediaCallback* m_mediaCallback = nullptr;
    PlaylistCallback* m_playlistCallback = nullptr;
    LifecycleCallback* m_lifecycleCallback = nullptr;
};

PluginManager::PluginManager() {
}

class ScriptCommand : public Command {
public:
    ScriptCommand(const std::string& dir, Json::Value& json) :
        Command(json["name"].asString()),
        directory(dir),
        description(json) {
        script = json["script"].asString();
        description.removeMember("script");
    }
    bool IsOk() {
        return FileExists(directory + "/" + script);
    }
    virtual Json::Value getDescription() override {
        return description;
    }

    virtual std::unique_ptr<Result> run(const std::vector<std::string>& args) override {
        // Everything the child needs is built before the fork: fppd is
        // threaded, and a child that allocates or logs can block forever on a
        // lock another thread held at the fork (see PlaylistCallback::run()).
        std::string eventScript = directory + "/" + script;
        std::string mediaDir = "MEDIADIR=" + getFPPMediaDir();
        std::string fppDir = "FPPDIR=" + getFPPDDir();
        std::string pluginDir = "SCRIPTDIR=" + directory;
        std::vector<const char*> envs = { mediaDir.c_str(), fppDir.c_str(), pluginDir.c_str(), nullptr };
        std::vector<const char*> sargs;
        sargs.push_back(eventScript.c_str());
        for (auto& a : args) {
            sargs.push_back(a.c_str());
        }
        sargs.push_back(nullptr);
        LogDebug(VB_PLUGIN, "Calling %s for command: %s\n", script.c_str(), name.c_str());

        int pid = fork();
        if (pid == -1) {
            // Usually out of memory.  This runs on whatever thread ran the
            // command, so exiting took all of fppd down for one plugin call.
            LogErr(VB_PLUGIN, "Failed to fork for plugin command %s: %s\n", name.c_str(), FPPstrerror(errno));
            return std::make_unique<Command::ErrorResult>(name + " failed: could not start the script");
        }
        if (pid == 0) {
            execve(eventScript.c_str(), (char* const*)&sargs[0], (char* const*)&envs[0]);
            _exit(EXIT_FAILURE);
        }
        LogExcess(VB_PLUGIN, "Command parent process, resuming work.\n");
        waitpid(pid, nullptr, 0);
        return std::make_unique<Command::Result>(name + " complete");
    }

    std::string directory;
    std::string script;
    Json::Value description;
};

namespace {
// Attributes to a plugin every command that appears in the registry while this
// object is alive. See mPluginCommands in Plugins.h for why ownership is
// deduced this way rather than reported. Scoped rather than open-coded because
// the load path it wraps has several early returns.
class CommandRecorder {
public:
    CommandRecorder(std::map<std::string, std::vector<std::pair<std::string, Command*>>>& into,
                    const std::string& plugin) :
        mInto(into),
        mPlugin(plugin) {
        for (const auto& c : CommandManager::INSTANCE.getRegisteredCommands()) {
            mBefore.insert(c.first);
        }
    }
    ~CommandRecorder() {
        std::vector<std::pair<std::string, Command*>> added;
        for (const auto& c : CommandManager::INSTANCE.getRegisteredCommands()) {
            if (mBefore.find(c.first) == mBefore.end()) {
                added.push_back(c);
            }
        }
        if (!added.empty()) {
            auto& slot = mInto[mPlugin];
            slot.insert(slot.end(), added.begin(), added.end());
            LogDebug(VB_PLUGIN, "Plugin %s registered %d command(s)\n", mPlugin.c_str(), (int)added.size());
        }
    }
    CommandRecorder(const CommandRecorder&) = delete;
    CommandRecorder& operator=(const CommandRecorder&) = delete;

private:
    std::map<std::string, std::vector<std::pair<std::string, Command*>>>& mInto;
    std::string mPlugin;
    std::set<std::string> mBefore;
};
} // namespace

// Registers the commands a plugin declares in commands/descriptions.json. These
// are FPP-owned objects describing scripts in the plugin's directory, and an
// uninstalled plugin should not leave its commands listed - but withdrawing
// them again is not this function's job. They go into the registry through
// addCommand() like any other, so the CommandRecorder wrapping the load
// attributes them to the plugin and unloadPlugin() takes them back from there.
static void LoadPluginCommands(const std::string& dir) {
    std::string commandDir = FPP_DIR_PLUGIN("/" + dir + "/commands/");
    std::string descriptions = commandDir + "/descriptions.json";
    if (FileExists(descriptions)) {
        Json::Value json = LoadJsonFromFile(descriptions, JsonRoot::Array);
        for (Json::ArrayIndex x = 0; x < json.size(); x++) {
            Json::Value jscmd = json[x];
            // Read at fppd startup: an entry ScriptCommand can't read (not an
            // object, or a name or script that isn't a string) is skipped, not
            // thrown on -- one plugin's typo would otherwise stop fppd starting.
            if (!jscmd.isObject() || !jscmd["name"].isString() || jscmd["name"].asString().empty() ||
                !jscmd["script"].isString()) {
                WarningHolder::InvalidConfigEntry("plugins/" + dir + "/commands/descriptions.json",
                                                  "command " + std::to_string(x + 1) + " needs a name and a script");
                continue;
            }
            ScriptCommand* cmd = new ScriptCommand(commandDir, jscmd);
            if (cmd->IsOk()) {
                CommandManager::INSTANCE.addCommand(cmd);
            } else {
                delete cmd;
            }
        }
    }
}

// The "Could not load plugin" warnings that are up, by plugin directory. They
// have no timeout, so this is how they come down: when the plugin loads, before
// a new attempt, and when the plugin is unloaded for an uninstall. An attempt
// that fails raises its own, except for a callbacks script that names nothing to
// load and for a failed pipe() or fork(), which raise none. Stored as they were
// raised, since RemoveWarning() matches on the text. Touched only where plugins
// are loaded and unloaded.
static constexpr int PLUGIN_LOAD_WARNING_ID = 5;
static std::map<std::string, std::set<std::string>> loadWarnings;

static void addLoadWarning(const std::string& dirName, const std::string& warning) {
    loadWarnings[dirName].insert(warning);
    WarningHolder::AddWarning(PLUGIN_LOAD_WARNING_ID, warning);
}
static void clearLoadWarnings(const std::string& dirName) {
    auto it = loadWarnings.find(dirName);
    if (it == loadWarnings.end()) {
        return;
    }
    for (const auto& w : it->second) {
        WarningHolder::RemoveWarning(PLUGIN_LOAD_WARNING_ID, w);
    }
    loadWarnings.erase(it);
}

void PluginManager::init() {
}
void PluginManager::loadUserPlugins() {
    DIR* dp;
    struct dirent* ep;

    dp = opendir(FPP_DIR_PLUGIN("").c_str());
    if (dp != NULL) {
        while ((ep = readdir(dp))) {
            // Skip ".", "..", and hidden entries. The test is on the LEADING
            // character: a plugin directory is normally named "fpp-Something"
            // and contains no dot at all, so keying off "has a dot anywhere"
            // skips every real plugin instead of the three entries meant to be
            // excluded.
            if (ep->d_name[0] == '.') {
                continue;
            }
            struct stat statbuf;
            std::string dname = FPP_DIR_PLUGIN("/" + ep->d_name);
            lstat(dname.c_str(), &statbuf);
            if (!S_ISDIR(statbuf.st_mode)) {
                dname += "/.linkOK"; // Allow developers to use symlinks if desired
                if (!FileExists(dname))
                    continue;
            }
            if (mLoadedUserPlugins.find(ep->d_name) == mLoadedUserPlugins.end()) {
                loadUserPlugin(ep->d_name);
            }
        }
        closedir(dp);
    } else {
        LogWarn(VB_PLUGIN, "Couldn't open the directory %s: (%d): %s\n", FPP_DIR_PLUGIN("").c_str(), errno, FPPstrerror(errno));
    }

    // After an FPPOS reflash the boot code sets pluginReinstallNeededAfterOS to
    // "1" if plugins were present. The Plugin Manager turns that into the list
    // of plugins still to reinstall and clears it once every one has been
    // reinstalled or uninstalled. Surface the reinstall prompt, and keep it in
    // sync while fppd is running. Native plugins still on the list were not
    // loaded above - see loadUserPlugin().
    static bool reinstallListenerRegistered = false;
    if (!reinstallListenerRegistered) {
        reinstallListenerRegistered = true;
        registerSettingsListener("PluginManager", "pluginReinstallNeededAfterOS",
                                 [this](const std::string&) { checkPluginReinstallWarning(); });
    }
    checkPluginReinstallWarning();

    return;
}

// Warning id shared with the www/warnings-definitions.json "Plugin_Warnings"
// entry (drives the icon/grouping); the Fix button itself is rendered from the
// fixUrl/fixText carried in the warning data.
static constexpr int PLUGIN_REINSTALL_WARNING_ID = 57;
// Not only after an FPPOS upgrade: a File Copy restore of plugins sets it too.
static const std::string PLUGIN_REINSTALL_WARNING_MSG = "Plugins must be reinstalled";

void PluginManager::checkPluginReinstallWarning() {
    if (getSetting("pluginReinstallNeededAfterOS") != "") {
        WarningHolder::AddWarning(PLUGIN_REINSTALL_WARNING_ID, PLUGIN_REINSTALL_WARNING_MSG,
                                  "plugins.php?action=reinstallAll", "Reinstall All Plugins");
    } else {
        WarningHolder::RemoveWarning(PLUGIN_REINSTALL_WARNING_ID, PLUGIN_REINSTALL_WARNING_MSG);
    }
}

PluginManager::~PluginManager() {
    Cleanup();
}
void PluginManager::Cleanup() {
    // Give API-providing plugins their unregister callback before destroying
    // them: that is where they remove (and may delete) the Command objects
    // they added to CommandManager. Without this, those commands are still
    // registered when CommandManager::Cleanup() bulk-deletes everything it
    // holds, and a plugin destructor that also deletes them double-frees.
    unregisterApis();
    mAPIProviderPlugins.clear();
    // Anything still settling from an unload will never get another timer tick
    // now, so finish it here rather than leaking the object (and, for an opted-in
    // plugin, the mapping) on the way out.
    while (!mPendingUnloads.empty()) {
        PendingUnload p = std::move(mPendingUnloads.back());
        mPendingUnloads.pop_back();
        finishUnload(p);
    }
    // A playlist or media callback can still be inside a plugin on another
    // thread: the MQTT thread handling a playlist command, or a command thread.
    // Nothing waited for those, so the deletes below could free a plugin (a
    // script plugin blocks in waitpid() for as long as its script runs) while
    // it was still running.  Detach them all, as an unload does, and wait for
    // the calls in flight -- briefly: shutdown has a budget.  A plugin still
    // busy past that is left alive, and so is every plugin library, since its
    // code may still be running: each path from here ends in exec or _exit.
    std::set<FPPPlugins::Plugin*> busy;
    {
        std::unique_lock<std::mutex> lock(playlistPluginsLock);
        mPlaylistPlugins.clear();
        if (!playlistPluginCallDone.wait_for(lock, std::chrono::seconds(2), []() {
                return playlistPluginCallsInFlight.empty();
            })) {
            for (auto& [plugin, n] : playlistPluginCallsInFlight) {
                busy.insert(plugin);
            }
        }
    }
    for (auto* a : busy) {
        LogWarn(VB_PLUGIN, "Plugin %s is still in a playlist callback at shutdown; leaving it\n",
                a->getName().c_str());
    }
    // Inbound HTTP is disarmed above and the routes have drained, so no request
    // is inside plugin code. Now let each plugin stop its own activity - threads,
    // timers, connections - while it is still a whole object. Destructors are too
    // late for that: a thread calling in during destruction reads a plugin that
    // is half gone.
    for (auto& a : mPlugins) {
        if (!busy.count(a)) {
            a->shutdown();
        }
    }
    // A request still in flight holds a callback whose code - the
    // std::function manager that destroys it - lives in the plugin library
    // that issued it, and the libraries are dlclose()d below. Destroying such a
    // callback afterwards (fppd's own cancelAll() later in shutdown) jumps into
    // unmapped memory. Drop them all now, while every library is still mapped,
    // as unloadPlugin() does for one plugin. Every request, not just the ones
    // tagged with a plugin's name: an untagged one is just as much the
    // plugin's, and nothing of FPP's own still needs a reply this late.
    CurlManager::INSTANCE.cancelAll();
    while (!mPlugins.empty()) {
        if (!busy.count(mPlugins.back())) {
            delete mPlugins.back();
        }
        mPlugins.pop_back();
    }
    mPluginDirNames.clear();
    // Delete any commands that plugins registered but did not remove in
    // unregisterApis(). Those commands have vtables in the plugin library.
    // CommandManager::Cleanup() must run before dlclose() so that the virtual
    // destructor dispatch doesn't hit unmapped memory. The call is idempotent
    // (guarded by an atomic flag), so the subsequent call in main() is a no-op.
    CommandManager::INSTANCE.Cleanup();
    if (busy.empty()) {
        for (auto& a : mShlibHandles) {
            dlclose(a);
        }
    }
    mShlibHandles.clear();
}

FPPPlugins::Plugin* PluginManager::findPlugin(const std::string& name, const std::string& shlibName) {
    for (auto& a : mPlugins) {
        if (a->getName() == name) {
            return a;
        }
    }
    std::string libName = "lib" + (shlibName == "" ? name : shlibName) + SHLIB_EXT;
    FPPPlugins::Plugin* p = loadSHLIBPlugin(libName, name);
    if (!p) {
        if (DirectoryExists(FPP_DIR_PLUGIN("/" + name)) && (mLoadedUserPlugins.find(name) == mLoadedUserPlugins.end())) {
            loadUserPlugin(name);
        }
        for (auto& a : mPlugins) {
            if (a->getName() == name) {
                return a;
            }
        }
    }
    if (!p) {
        LogErr(VB_PLUGIN, "Failed to load plugin: %s     Error: %s\n", libName.c_str(), dlerror());
    }
    return p;
}
bool PluginManager::awaitingReinstallAfterOS(const std::string& dirName) {
    std::string v = getSetting("pluginReinstallNeededAfterOS");
    TrimWhiteSpace(v);
    if (v.empty()) {
        return false;
    }
    // Boot writes "1" (every installed plugin); the Plugin Manager turns that
    // into the comma-separated list of plugins still to reinstall.
    if (v == "1") {
        return true;
    }
    for (auto& p : split(v, ',')) {
        TrimWhiteSpace(p);
        if (p == dirName) {
            return true;
        }
    }
    return false;
}

FPPPlugins::Plugin* PluginManager::loadUserPlugin(const std::string& name, bool explicitLoad) {
    LogDebug(VB_PLUGIN, "Found Plugin: (%s)\n", name.c_str());
    // A plugin that has only commands, or whose last load failed after they were
    // registered, still has them listed: they are read afresh below.
    withdrawCommands(name);
    clearLoadWarnings(name);
    // Covers the whole load, so it catches both the commands FPP registers from
    // the plugin's descriptions.json below and the ones a C++ plugin registers
    // from its own constructor, which runs inside loadSHLIBPlugin().
    CommandRecorder recordCommands(mPluginCommands, name);
    std::string filename = FPP_DIR_PLUGIN("/" + name + "/callbacks");
    bool found = false;

    if (FileExists(filename)) {
        printf("Found callback with no extension");
        found = true;
    } else {
        std::vector<std::string> extensions;
        extensions.push_back(std::string(".sh"));
        extensions.push_back(std::string(".pl"));
        extensions.push_back(std::string(".php"));
        extensions.push_back(std::string(".py"));

        for (std::vector<std::string>::iterator i = extensions.begin(); i != extensions.end(); ++i) {
            std::string tmpFilename = filename + *i;
            if (FileExists(tmpFilename.c_str())) {
                filename += *i;
                found = true;
            }
        }
    }
    // Registered with CommandManager, so the CommandRecorder above attributes
    // these to the plugin along with everything else it adds.
    LoadPluginCommands(name);

    std::string eventScript = FPP_DIR + "/scripts/eventScript";
    if (!found) {
        LogExcess(VB_PLUGIN, "No callbacks supported by plugin: '%s'\n", name.c_str());
        return nullptr;
    }
    LogDebug(VB_PLUGIN, "Processing Callbacks (%s) for plugin: '%s'\n", filename.c_str(), name.c_str());

    int output_pipe[2], pid, bytes_read;
    char readbuffer[128];
    std::string callback_list = "";

    // A failure here (out of memory or fds) skips this one plugin rather
    // than exiting fppd over it.
    if (pipe(output_pipe) == -1) {
        LogErr(VB_PLUGIN, "Plugin %s: failed to make a pipe for %s --list: %s; not loading it\n",
               name.c_str(), filename.c_str(), FPPstrerror(errno));
        return nullptr;
    }

    if ((pid = fork()) == -1) {
        LogErr(VB_PLUGIN, "Plugin %s: failed to fork for %s --list: %s; not loading it\n",
               name.c_str(), filename.c_str(), FPPstrerror(errno));
        close(output_pipe[0]);
        close(output_pipe[1]);
        return nullptr;
    }

    if (pid == 0) {
        // Its own process group, so a timeout below can end the script and
        // anything it started.
        setpgid(0, 0);
        dup2(output_pipe[1], STDOUT_FILENO);
        close(output_pipe[1]);
        close(output_pipe[0]);
        execl(eventScript.c_str(), "eventScript", filename.c_str(), "--list", NULL);
        _exit(EXIT_FAILURE);
    } else {
        close(output_pipe[1]);

        // This runs at startup, so a plugin whose script never answers (stuck
        // on a network, say) would keep fppd from ever starting. Give it a
        // while, then give up on the plugin.
        constexpr int LIST_TIMEOUT_MS = 10000;
        long long deadline = GetMonotonicTimeMS() + LIST_TIMEOUT_MS;
        bool timedOut = false;
        while (true) {
            long long left = deadline - GetMonotonicTimeMS();
            struct pollfd pfd = { output_pipe[0], POLLIN, 0 };
            int pr = left > 0 ? poll(&pfd, 1, (int)left) : 0;
            if (pr < 0 && errno == EINTR) {
                continue;
            }
            if (pr <= 0) {
                timedOut = (pr == 0);
                break;
            }
            bytes_read = read(output_pipe[0], readbuffer, sizeof(readbuffer) - 1);

            if (bytes_read <= 0)
                break;

            readbuffer[bytes_read] = '\0';
            callback_list += readbuffer;
        }
        close(output_pipe[0]);

        if (timedOut) {
            kill(-pid, SIGKILL);
            waitpid(pid, NULL, 0);
            LogErr(VB_PLUGIN, "Plugin %s: %s --list did not answer within %d seconds; not loading it\n",
                   name.c_str(), filename.c_str(), LIST_TIMEOUT_MS / 1000);
            addLoadWarning(name, "Could not load plugin " + name);
            return nullptr;
        }

        TrimWhiteSpace(callback_list);

        LogExcess(VB_PLUGIN, "Callback output: (%s)\n", callback_list.c_str());
        waitpid(pid, NULL, 0);
    }

    ScriptFPPPlugin* spl = new ScriptFPPPlugin(name, filename, callback_list);
    if (spl->hasCallback()) {
        mLoadedUserPlugins.emplace(name);
        mPluginDirNames[spl] = name;
        addPlugin(spl);
        return spl;
    } else {
        for (auto& a : spl->getOtherTypes()) {
            if (startsWith(a, "c++")) {
                std::string shlibName = FPP_DIR_PLUGIN("/" + name + "/lib" + name + SHLIB_EXT);
                if (a[3] == ':') {
                    shlibName = FPP_DIR_PLUGIN("/" + name + "/" + a.substr(4));
                }
                delete spl;
                mLoadedUserPlugins.emplace(name);
                // An FPPOS reflash replaces FPP but keeps the plugin clones, so
                // this library was built against the previous FPP's headers.
                // The API version check cannot be relied on to refuse it - it
                // only catches what someone remembered to bump for, and 10.2
                // shipped layout changes without a bump - and a stale library
                // that does load can crash fppd in its constructor (a boot
                // loop) or in shutdown() when the Plugin Manager unloads it to
                // reinstall. So do not load it at all until it is rebuilt; the
                // reinstall warning is already up, and the Plugin Manager's
                // post-rebuild load request comes through with explicitLoad.
                if (!explicitLoad && awaitingReinstallAfterOS(name)) {
                    LogWarn(VB_PLUGIN, "Not loading plugin %s: FPPOS was upgraded and it has not been reinstalled, "
                                       "so %s was built against the previous FPP\n",
                            name.c_str(), shlibName.c_str());
                    return nullptr;
                }
                auto* p = loadSHLIBPlugin(shlibName, name);
                if (p == nullptr) {
                    addLoadWarning(name, "Could not load plugin " + name);
                }
                return p;
            }
        }
        delete spl;
    }
    return nullptr;
}

FPPPlugins::Plugin* PluginManager::loadSHLIBPlugin(const std::string& shlibName, const std::string& dirName) {
    // If this path was loaded before and the file behind it has since been
    // replaced - an upgrade between an unloadPlugin() and a loadPlugin() - it
    // cannot simply be reopened. dlopen() matches an already-loaded object by
    // NAME before it ever compares the file, so the same path hands back the
    // copy still mapped and the new build is ignored: the upgrade appears to
    // succeed while the old code keeps running. Give the new file a name of its
    // own to open, then unlink that name - the mapping keeps the inode alive, so
    // nothing is left behind on disk.
    //
    // An UNCHANGED file has the opposite problem once that has happened: the
    // plain path is still bound to the first build ever loaded from it, so
    // opening it by that name brings the original build back - a second reload
    // after an upgrade silently reverted to the pre-upgrade code. Reopen it
    // under the name it was last opened as, which the loader matches to the
    // build that is actually current.
    std::string openPath = shlibName;
    struct stat sb;
    bool haveStat = (stat(shlibName.c_str(), &sb) == 0);
    auto known = mLoadedShlibInodes.find(shlibName);
    if (haveStat && known != mLoadedShlibInodes.end() && known->second.inode == sb.st_ino) {
        openPath = known->second.openedAs;
    } else if (haveStat && known != mLoadedShlibInodes.end()) {
        static int generation = 0;
        std::string genPath = shlibName + ".gen" + std::to_string(++generation);
        unlink(genPath.c_str());
        if (link(shlibName.c_str(), genPath.c_str()) == 0) {
            openPath = genPath;
        } else {
            LogWarn(VB_PLUGIN, "%s was replaced on disk but a private name could not be made (%s); "
                               "the previously loaded build stays in use until fppd restarts\n",
                    shlibName.c_str(), FPPstrerror(errno));
        }
    }

    void* handle = dlopen(openPath.c_str(), RTLD_NOW);
    if (openPath != shlibName) {
        unlink(openPath.c_str());
    }
    if (handle != nullptr && haveStat) {
        mLoadedShlibInodes[shlibName] = { sb.st_ino, openPath };
    }
    if (handle == nullptr) {
        if (!FileExists(shlibName) && !FileExists(getFPPDDir("/" + shlibName))) {
            LogErr(VB_PLUGIN, "Failed to find shlib %s\n", shlibName.c_str());
        }
        char* er = dlerror();
        LogErr(VB_PLUGIN, "Failed to load shlib: %s\n", er);
        return nullptr;
    }
    FPPPlugins::Plugin* (*fptr)();
    *(void**)(&fptr) = dlsym(handle, "createPlugin");
    if (fptr == nullptr) {
        LogErr(VB_PLUGIN, "Failed to find  createPlugin() function in shlib %s\n", shlibName.c_str());
        addLoadWarning(dirName, "Could not load plugin " + shlibName + " (missing createPlugin entry point)");
        dlclose(handle);
        return nullptr;
    }

    // Check plugin API version to prevent crashes from ABI-incompatible plugins.
    //
    // dlsym() on a handle searches the object AND its DT_NEEDED dependencies, and
    // every plugin links -lfpp. libfpp.so also defines this weak symbol (Plugin.h
    // emits it into every TU that includes it), so a plugin predating the version
    // mechanism resolves straight through to FPP's own copy and reports a version
    // that trivially matches. Verified on Debian 13/aarch64: without the
    // provenance check below, a .so defining no version symbol is accepted.
    // So confirm the symbol actually lives in the plugin by comparing the shared
    // object it was found in against the one createPlugin() came from - that entry
    // point is never defined by libfpp, so it identifies the plugin itself.
    int (*vfptr)();
    *(void**)(&vfptr) = dlsym(handle, "fpp_plugin_api_version");
    Dl_info versionInfo;
    Dl_info pluginInfo;
    bool ownVersionSymbol = vfptr != nullptr &&
                            dladdr((void*)vfptr, &versionInfo) != 0 &&
                            dladdr((void*)fptr, &pluginInfo) != 0 &&
                            versionInfo.dli_fbase == pluginInfo.dli_fbase;
    if (!ownVersionSymbol) {
        LogErr(VB_PLUGIN, "Plugin %s was compiled against an older FPP API and is not compatible. Please update and rebuild the plugin.\n", shlibName.c_str());
        addLoadWarning(dirName, "Could not load plugin " + shlibName + " (built against an older FPP API - rebuild required)");
        dlclose(handle);
        return nullptr;
    }
    int pluginVersion = vfptr();
    if (pluginVersion != FPP_PLUGIN_API_VERSION) {
        LogErr(VB_PLUGIN, "Plugin %s API version %d does not match FPP API version %d. Please update and rebuild the plugin.\n", shlibName.c_str(), pluginVersion, FPP_PLUGIN_API_VERSION);
        addLoadWarning(dirName, "Could not load plugin " + shlibName + " (API version mismatch - rebuild required)");
        dlclose(handle);
        return nullptr;
    }

    // Second, independent gate: compare the plugin's compiled-in sizeof() for
    // the two types it shares layout with against ours. The version number
    // above only helps if somebody remembers to bump it, and twice now a member
    // was added to CommandArg without one - a plugin then push_backs onto
    // Command::args with its own smaller node size while Command::~Command
    // destroys those nodes with the larger one, running ~string past the end of
    // the plugin's allocation. This catches that even when the versions agree.
    // Both types are pimpl'd as of version 5 so these should now never move,
    // which makes this cheap to keep and loud if the freeze ever slips.
    //
    // Same provenance trick as above, but inverted: here a symbol resolving to
    // libfpp's own copy is the expected case for a plugin that never includes
    // Commands.h. It registers no commands, so there is no layout to disagree
    // about and nothing to check.
    auto abiSizeMatches = [&](const char* symbol, unsigned int coreSize, const char* what) {
        unsigned int (*sfptr)();
        *(void**)(&sfptr) = dlsym(handle, symbol);
        Dl_info sizeInfo;
        if (sfptr == nullptr || dladdr((void*)sfptr, &sizeInfo) == 0 ||
            sizeInfo.dli_fbase != pluginInfo.dli_fbase) {
            return true; // not the plugin's own symbol - nothing to compare
        }
        unsigned int pluginSize = sfptr();
        if (pluginSize == coreSize) {
            return true;
        }
        LogErr(VB_PLUGIN, "Plugin %s was built with a %u byte %s but FPP uses %u bytes. Please update and rebuild the plugin.\n",
               shlibName.c_str(), pluginSize, what, coreSize);
        addLoadWarning(dirName, "Could not load plugin " + shlibName + " (" + what + " ABI mismatch - rebuild required)");
        return false;
    };
    if (!abiSizeMatches("fpp_command_arg_abi_size", (unsigned int)sizeof(Command::CommandArg), "Command::CommandArg") ||
        !abiSizeMatches("fpp_command_abi_size", (unsigned int)sizeof(Command), "Command") ||
        // The VB_* macros resolve to a member offset within FPPLogger::INSTANCE,
        // so a plugin that disagrees about this layout passes _LogWrite() a
        // reference into the wrong facility - see the LAYOUT RULE in log.h.
        !abiSizeMatches("fpp_logger_instance_abi_size", (unsigned int)sizeof(FPPLoggerInstance), "FPPLoggerInstance") ||
        !abiSizeMatches("fpp_logger_abi_span", fpp_logger_abi_span(), "FPPLogger facility layout")) {
        dlclose(handle);
        return nullptr;
    }

    FPPPlugins::Plugin* p = fptr();
    if (p == nullptr) {
        LogErr(VB_PLUGIN, "Failed to create plugin from shlib %s\n", shlibName.c_str());
        addLoadWarning(dirName, "Could not load plugin " + shlibName + " (createPlugin returned no plugin)");
        dlclose(handle);
        return nullptr;
    }
    mShlibHandles.push_back(handle);
    clearLoadWarnings(dirName); // from an earlier attempt: findPlugin() comes straight here
    addPlugin(p);

    // Opt-in: only a plugin that declares itself safe gets dlclose()d on unload.
    // Same provenance check as the ABI gates above - the symbol has to be the
    // plugin's own, not one picked up from a dependency.
    bool supportsUnload = false;
    int (*unloadFptr)();
    *(void**)(&unloadFptr) = dlsym(handle, "fpp_plugin_supports_unload");
    Dl_info unloadInfo;
    if (unloadFptr != nullptr && dladdr((void*)unloadFptr, &unloadInfo) != 0 &&
        unloadInfo.dli_fbase == pluginInfo.dli_fbase) {
        supportsUnload = (unloadFptr() == 1);
    }
    mPluginDirNames[p] = dirName;
    mPluginLibraries[dirName] = { handle, supportsUnload };
    LogDebug(VB_PLUGIN, "Plugin %s %s unloading\n", p->getName().c_str(),
             supportsUnload ? "supports" : "does not support");
    return p;
}
bool PluginManager::hasPlugins() {
    return !mPlugins.empty();
}
void PluginManager::addPlugin(FPPPlugins::Plugin* p) {
    mPlugins.push_back(p);

    FPPPlugin::PlaylistEventPlugin* pep = dynamic_cast<FPPPlugin::PlaylistEventPlugin*>(p);
    if (pep) {
        std::lock_guard<std::mutex> lock(playlistPluginsLock);
        mPlaylistPlugins.push_back(pep);
    }
    FPPPlugin::ChannelOutputPlugin* coep = dynamic_cast<FPPPlugin::ChannelOutputPlugin*>(p);
    if (coep) {
        mChannelOutputPlugins.push_back(coep);
    }
    FPPPlugin::ChannelDataPlugin* cdp = dynamic_cast<FPPPlugin::ChannelDataPlugin*>(p);
    if (cdp) {
        std::lock_guard<std::mutex> lock(channelDataPluginsLock);
        mChannelDataPlugins.push_back(cdp);
    }
    FPPPlugin::APIProviderPlugin* app = dynamic_cast<FPPPlugin::APIProviderPlugin*>(p);
    if (app) {
        mAPIProviderPlugins.push_back(app);
    }
}
template<class P, class F>
static void CallIntoPlugin(P* p, const char* what, F&& f);

void PluginManager::mediaCallback(const Json::Value& playlist, const MediaDetails& mediaDetails) {
    ForEachPlaylistPlugin(mPlaylistPlugins, [&](FPPPlugins::PlaylistEventPlugin* a) {
        CallIntoPlugin(a, "mediaCallback", [&]() { a->mediaCallback(playlist, mediaDetails); });
    });
}
void PluginManager::registerApis() {
    for (auto a : mAPIProviderPlugins) {
        // Some plugins register their commands here rather than in their
        // constructor, so this needs recording too - see mPluginCommands.
        auto* plugin = dynamic_cast<FPPPlugins::Plugin*>(a);
        std::optional<CommandRecorder> recordCommands;
        if (plugin) {
            recordCommands.emplace(mPluginCommands, dirNameFor(plugin));
        }
        a->registerApis();
    }
}
void PluginManager::unregisterApis() {
    for (auto a : mAPIProviderPlugins) {
        a->unregisterApis();
    }
}
void PluginManager::modifySequenceData(int ms, uint8_t* seqData) {
    std::lock_guard<std::mutex> lock(channelDataPluginsLock);
    for (auto a : mChannelDataPlugins) {
        a->modifySequenceData(ms, seqData);
    }
}
void PluginManager::modifyChannelData(int ms, uint8_t* seqData) {
    std::lock_guard<std::mutex> lock(channelDataPluginsLock);
    for (auto a : mChannelDataPlugins) {
        a->modifyChannelData(ms, seqData);
    }
}
void PluginManager::addControlCallbacks(std::map<int, std::function<bool(int)>>& callbacks) {
    for (auto a : mAPIProviderPlugins) {
        // Record which descriptors this plugin added, so unloadPlugin() can take
        // them back out of the epoll loop. The callbacks it installs are
        // std::functions whose code lives in the plugin, so leaving one
        // registered after the plugin is gone is a call into nothing.
        std::set<int> before;
        for (const auto& c : callbacks) {
            before.insert(c.first);
        }
        auto* plugin = dynamic_cast<FPPPlugins::Plugin*>(a);
        {
            // Several plugins register their commands from here - see
            // mPluginCommands. Scoped so it records before the fds are.
            std::optional<CommandRecorder> recordCommands;
            if (plugin) {
                recordCommands.emplace(mPluginCommands, dirNameFor(plugin));
            }
            a->addControlCallbacks(callbacks);
        }
        if (!plugin) {
            continue;
        }
        for (const auto& c : callbacks) {
            if (before.find(c.first) == before.end()) {
                mPluginControlFds[dirNameFor(plugin)].push_back(c.first);
            }
        }
    }
}

// ---- Runtime load/unload ---------------------------------------------------

// The directory a plugin was installed from. Falls back to the plugin's own
// name for anything not loaded through loadUserPlugin() - a script plugin, or a
// shlib reached through findPlugin() - where the two are the same by
// construction. See mPluginDirNames in Plugins.h for why this exists.
std::string PluginManager::dirNameFor(FPPPlugins::Plugin* plugin) const {
    auto it = mPluginDirNames.find(plugin);
    return it != mPluginDirNames.end() ? it->second : plugin->getName();
}

// Resolves the name the Plugin Manager and the REST endpoints use - the
// directory - to the loaded plugin, whatever the plugin calls itself.
FPPPlugins::Plugin* PluginManager::findPluginByDir(const std::string& dirName) const {
    for (auto& a : mPlugins) {
        if (dirNameFor(a) == dirName) {
            return a;
        }
    }
    return nullptr;
}

void PluginManager::noteChannelOutputCreated(FPPPlugins::ChannelOutputPlugin* plugin) {
    if (auto* p = dynamic_cast<FPPPlugins::Plugin*>(plugin)) {
        mPluginsWithOutputs.insert(dirNameFor(p));
    }
}

bool PluginManager::isPluginLoaded(const std::string& name) {
    return findPluginByDir(name) != nullptr;
}

void PluginManager::startPlugin(FPPPlugins::Plugin* plugin) {
    auto* api = dynamic_cast<FPPPlugins::APIProviderPlugin*>(plugin);
    if (!api) {
        return;
    }
    // The boot path records these in registerApis()/addControlCallbacks(); a
    // runtime load comes through here instead and has to do the same.
    const std::string dirName = dirNameFor(plugin);
    CommandRecorder recordCommands(mPluginCommands, dirName);
    api->registerApis();

    // At boot these land in a map fppd hands to EPollManager once everything has
    // registered. That map is long gone by the time a plugin loads at runtime,
    // so collect into a local one and register the descriptors directly.
    std::map<int, std::function<bool(int)>> callbacks;
    api->addControlCallbacks(callbacks);
    for (auto& c : callbacks) {
        EPollManager::INSTANCE.addFileDescriptor(c.first, c.second);
        mPluginControlFds[dirName].push_back(c.first);
    }
}

void PluginManager::detachPlugin(FPPPlugins::Plugin* plugin) {
    auto drop = [plugin](auto& vec) {
        for (auto it = vec.begin(); it != vec.end();) {
            if (dynamic_cast<FPPPlugins::Plugin*>(*it) == plugin) {
                it = vec.erase(it);
            } else {
                ++it;
            }
        }
    };
    {
        std::lock_guard<std::mutex> lock(playlistPluginsLock);
        drop(mPlaylistPlugins);
    }
    drop(mChannelOutputPlugins);
    {
        std::lock_guard<std::mutex> lock(channelDataPluginsLock);
        drop(mChannelDataPlugins);
    }
    drop(mAPIProviderPlugins);
    for (auto it = mPlugins.begin(); it != mPlugins.end(); ++it) {
        if (*it == plugin) {
            mPlugins.erase(it);
            break;
        }
    }
    // The settings watch calls settingChanged() on the plugin, so it goes too --
    // and it has to go now, while nothing else holds this name: a reload
    // registers the new instance's watch under it before the old one is
    // deleted. See settingsUnwatched.
    FileMonitor::INSTANCE.RemoveFile(plugin->getName(), FPP_DIR_CONFIG("/plugin." + plugin->getName()));
    {
        std::lock_guard<std::mutex> lock(settingsUnwatchedLock);
        settingsUnwatched.insert(plugin);
    }
}

bool PluginManager::loadPlugin(const std::string& name, std::string& error) {
    if (isPluginLoaded(name)) {
        return true; // already running; nothing to do
    }
    if (!DirectoryExists(FPP_DIR_PLUGIN("/" + name))) {
        error = "no plugin directory for " + name;
        return false;
    }
    // Plenty of plugins have no callbacks script - web pages, or commands in a
    // descriptions.json, which loadUserPlugin() registers. No plugin object is
    // a success for those, not a failure: reporting it as one told the user to
    // restart FPPD to enable something that needs no restart.
    std::string callbacks = FPP_DIR_PLUGIN("/" + name + "/callbacks");
    bool haveCallbacks = FileExists(callbacks);
    for (const char* ext : { ".sh", ".pl", ".php", ".py" }) {
        haveCallbacks = haveCallbacks || FileExists(callbacks + ext);
    }

    // A previous unloadPlugin() left the name in this set (the library stays
    // mapped), so clear it or loadUserPlugin() will not look at the plugin again.
    mLoadedUserPlugins.erase(name);

    FPPPlugins::Plugin* p = loadUserPlugin(name, true);
    if (!p && !haveCallbacks) {
        LogDebug(VB_PLUGIN, "Plugin %s has no callbacks; only its commands, if any, were loaded\n", name.c_str());
        return true;
    }
    if (!p) {
        // loadUserPlugin() logs the specific reason - a missing callbacks script,
        // an ABI-version refusal from loadSHLIBPlugin(), a createPlugin() that
        // returned nothing.
        error = "plugin " + name + " did not load - see the log";
        return false;
    }
    startPlugin(p);
    LogInfo(VB_PLUGIN, "Loaded plugin %s\n", name.c_str());
    return true;
}

// Backstop for commands the plugin did not take back itself. A C++ plugin
// owns what it registers and is expected to withdraw and delete it in
// shutdown() (see Plugin.h) - this is the safety net for one that forgets,
// plus the only owner of the commands FPP itself registered from a script
// plugin's descriptions.json. A Command subclass declared in a plugin has
// its vtable in that plugin's .so, so anything left has to go before the
// library does.
void PluginManager::withdrawCommands(const std::string& name) {
    auto cmds = mPluginCommands.find(name);
    if (cmds != mPluginCommands.end()) {
        // What is registered under each name NOW, so a command the plugin
        // already withdrew itself (in shutdown(), which has just run) is not
        // deleted twice, and one that something else has since re-registered
        // under the same name is left to its new owner.
        std::map<std::string, Command*> current;
        for (const auto& c : CommandManager::INSTANCE.getRegisteredCommands()) {
            current.emplace(c.first, c.second);
        }
        std::vector<std::string> leftBehind;
        for (const auto& c : cmds->second) {
            auto it = current.find(c.first);
            if (it == current.end() || it->second != c.second) {
                continue;
            }
            if (dynamic_cast<ScriptCommand*>(c.second)) {
                // FPP's own class, so it may outlive this call: a script can
                // run for any length of time, and its run must finish on a
                // live object.
                CommandManager::INSTANCE.retireCommand(c.second);
            } else {
                CommandManager::INSTANCE.removeCommand(c.first); // unregisters only
                delete c.second;
                leftBehind.push_back(c.first);
            }
        }
        // Say so rather than quietly covering for it: a C++ plugin reaching this
        // has a shutdown() that does not withdraw what it registered, and the
        // net only reaches the commands added while it was loading. (Not the
        // ScriptCommands: FPP registered those from a descriptions.json, which a
        // C++ plugin may have too, and owns them.)
        if (!leftBehind.empty() && mPluginLibraries.find(name) != mPluginLibraries.end()) {
            std::string list;
            for (const auto& n : leftBehind) {
                list += (list.empty() ? "" : ", ") + n;
            }
            LogWarn(VB_PLUGIN, "Plugin %s left %d command(s) registered at unload (%s); it should withdraw and delete them in shutdown()\n",
                    name.c_str(), (int)leftBehind.size(), list.c_str());
        }
        mPluginCommands.erase(cmds);
    }
}

bool PluginManager::unloadPlugin(const std::string& name, std::string& error) {
    // By directory name, which is what the Plugin Manager and the REST
    // endpoints pass - a plugin is free to call itself something else.
    FPPPlugins::Plugin* plugin = findPluginByDir(name);
    if (!plugin) {
        // Nothing of it is running, but FPP registers the commands in a
        // plugin's descriptions.json whether or not it has more to load.
        withdrawCommands(name);
        clearLoadWarnings(name);
        return true;
    }
    // A channel output the plugin created is owned by the output system, not by
    // the plugin, and may be mid-show. Nothing here can take it back, so refuse
    // rather than leave an output running against a destroyed plugin. Keyed on
    // having actually produced one - merely implementing ChannelOutputPlugin
    // says nothing, since the FPPPlugin convenience base inherits all four
    // plugin interfaces.
    if (mPluginsWithOutputs.find(name) != mPluginsWithOutputs.end()) {
        error = name + " provides a channel output in use and can only be removed by restarting";
        return false;
    }

    // Order matters: stop inbound HTTP first (unregisterApis does not return
    // until no request is inside the plugin's handlers and they are destroyed),
    // then let the plugin stop its own threads and timers while it is still a
    // whole object, then stop calling it, then destroy it.
    if (auto* api = dynamic_cast<FPPPlugins::APIProviderPlugin*>(plugin)) {
        api->unregisterApis();
    }
    // Withdraw the plugin's epoll descriptors BEFORE shutdown(), while they are
    // still open: a plugin that closes them itself in shutdown() would make the
    // EPOLL_CTL_DEL fail, and the callback - which lives in the plugin - has to
    // come out of the map either way.
    auto fds = mPluginControlFds.find(name);
    if (fds != mPluginControlFds.end()) {
        for (int fd : fds->second) {
            EPollManager::INSTANCE.removeFileDescriptor(fd);
        }
        mPluginControlFds.erase(fds);
    }

    std::function<bool()> ready = plugin->shutdown();

    // Anything the plugin still has in flight holds a callback that lives in its
    // library. shutdown() cannot cancel those - they are owned by CurlManager -
    // so drop them here. Requests the plugin did not tag with its name are
    // invisible to this, which is exactly why unmapping is opt-in below.
    CurlManager::INSTANCE.cancelRequests(name);

    withdrawCommands(name);

    // Detach now: from here nothing calls into the plugin, so as far as the rest
    // of FPP is concerned it is unloaded, whatever the settling time says.
    detachPlugin(plugin);
    mLoadedUserPlugins.erase(name);

    // Unmapping is opt-in. A plugin that declared FPP_PLUGIN_SUPPORTS_UNLOAD has
    // asserted it leaves nothing behind pointing into its library; without that
    // the mapping stays, which costs address space and nothing else.
    void* handle = nullptr;
    bool unmap = false;
    auto lib = mPluginLibraries.find(name);
    bool hadLibrary = (lib != mPluginLibraries.end());
    if (lib != mPluginLibraries.end()) {
        if (lib->second.supportsUnload) {
            handle = lib->second.handle;
            unmap = true;
            for (auto it = mShlibHandles.begin(); it != mShlibHandles.end(); ++it) {
                if (*it == handle) {
                    mShlibHandles.erase(it); // or Cleanup() would dlclose it a second time
                    break;
                }
            }
            mPluginLibraries.erase(lib);
            // The library leaves the link map when it is closed, so a later load
            // of the same path opens whatever is on disk - no generation link
            // needed for it.
            for (auto it = mLoadedShlibInodes.begin(); it != mLoadedShlibInodes.end();) {
                it = (it->first.find("/" + name + "/") != std::string::npos) ? mLoadedShlibInodes.erase(it) : ++it;
            }
        }
    }

    PendingUnload pending;
    pending.plugin = plugin;
    pending.handle = handle;
    pending.unmap = unmap;
    pending.hadLibrary = hadLibrary;
    pending.name = name;
    pending.ready = std::move(ready);
    // Cap the wait so a predicate that never returns true delays teardown
    // rather than holding the plugin forever.
    pending.deadlineMS = GetMonotonicTimeMS() + 60000;

    if (!pending.ready) {
        finishUnload(pending);
        return true;
    }
    // Still finishing. A load arriving in the meantime is fine: it constructs a
    // fresh object, and the dlopen it does raises the library's reference count
    // above what this later drops.
    mPendingUnloads.push_back(std::move(pending));
    LogInfo(VB_PLUGIN, "Unloaded plugin %s (waiting for it to finish)\n", name.c_str());
    pollPendingUnload(name);
    return true;
}

// Re-arms itself once a second until the plugin says it is done. Safe to
// reschedule from inside the callback: a one-shot timer is removed from the list
// before it fires, so addTimer() here adds a fresh entry rather than mutating
// the one being run.
void PluginManager::pollPendingUnload(const std::string& name) {
    Timers::INSTANCE.addTimer("PluginUnload-" + name, GetTimeMS() + 1000, [this, name]() {
        for (auto it = mPendingUnloads.begin(); it != mPendingUnloads.end(); ++it) {
            if (it->name != name) {
                continue;
            }
            bool done = false;
            long long now = GetMonotonicTimeMS();
            if (now >= it->deadlineMS) {
                LogWarn(VB_PLUGIN, "Plugin %s never reported finished; tearing down anyway\n", name.c_str());
                done = true;
            } else {
                // The predicate is the plugin's code, which is why this runs
                // while the library is still mapped.
                try {
                    done = it->ready();
                } catch (...) {
                    LogWarn(VB_PLUGIN, "Plugin %s threw while reporting readiness; tearing down\n", name.c_str());
                    done = true;
                }
            }
            if (done) {
                PendingUnload p = std::move(*it);
                mPendingUnloads.erase(it);
                finishUnload(p);
            } else {
                pollPendingUnload(name);
            }
            return;
        }
    });
}

void PluginManager::finishUnload(PendingUnload& p) {
    // Drop the predicate before the library goes: it is the plugin's code too.
    p.ready = nullptr;
    // Detached already, but a playlist or media callback that took its copy of
    // the list before then may still be inside the plugin on another thread.
    {
        std::unique_lock<std::mutex> lock(playlistPluginsLock);
        if (!playlistPluginCallDone.wait_for(lock, std::chrono::seconds(30), [&p]() {
                return playlistPluginCallsInFlight.find(p.plugin) == playlistPluginCallsInFlight.end();
            })) {
            LogWarn(VB_PLUGIN, "Plugin %s still had a playlist callback running after 30 s; deleting it anyway\n", p.name.c_str());
        }
    }
    mPluginDirNames.erase(p.plugin); // so the map never holds a freed pointer
    delete p.plugin;                 // the plugin's own full teardown
    if (p.unmap && p.handle) {
        dlclose(p.handle);
        LogInfo(VB_PLUGIN, "Unloaded plugin %s (library unmapped)\n", p.name.c_str());
    } else if (p.hadLibrary) {
        LogInfo(VB_PLUGIN, "Unloaded plugin %s (library kept mapped)\n", p.name.c_str());
    } else {
        // A script plugin has no library of its own to keep or drop.
        LogInfo(VB_PLUGIN, "Unloaded plugin %s\n", p.name.c_str());
    }
}
// Plugin callbacks run on the main loop (MultiSync plugin packets arrive from
// any LAN sender) and on API threads.  Nothing above them catches, so a plugin
// that throws would terminate fppd; contain it here and log which plugin it was.
template<class P, class F>
static void CallIntoPlugin(P* p, const char* what, F&& f) {
    try {
        f();
    } catch (...) {
        FPPPlugins::Plugin* named = dynamic_cast<FPPPlugins::Plugin*>(p);
        std::string name = named ? named->getName() : "(unnamed)";
        try {
            throw;
        } catch (const std::exception& ex) {
            LogErr(VB_PLUGIN, "Plugin %s threw from %s: %s\n", name.c_str(), what, ex.what());
        } catch (...) {
            LogErr(VB_PLUGIN, "Plugin %s threw a non-standard exception from %s\n", name.c_str(), what);
        }
    }
}

void PluginManager::multiSyncData(const std::string& pn, uint8_t* data, int len) {
    for (auto a : mPlugins) {
        if (a->getName() == pn) {
            CallIntoPlugin(a, "multiSyncData", [&]() { a->multiSyncData(data, len); });
        }
    }
}
void PluginManager::playlistCallback(const Json::Value& playlist, const std::string& action, const std::string& section, int item) {
    ForEachPlaylistPlugin(mPlaylistPlugins, [&](FPPPlugins::PlaylistEventPlugin* a) {
        CallIntoPlugin(a, "playlistCallback", [&]() { a->playlistCallback(playlist, action, section, item); });
    });
}
void PluginManager::playlistInserted(const std::string& playlist, const int position, int endPosition, bool immediate) {
    ForEachPlaylistPlugin(mPlaylistPlugins, [&](FPPPlugins::PlaylistEventPlugin* a) {
        CallIntoPlugin(a, "playlistInserted", [&]() { a->playlistInserted(playlist, position, endPosition, immediate); });
    });
}

// blocking
void MediaCallback::run(const Json::Value& playlist, const MediaDetails& mediaDetails) {
    // Built before the fork, and the child only execs: see PlaylistCallback::run().
    std::string eventScript = FPP_DIR + "/scripts/eventScript";
    Json::Value root;

    root["type"] = playlist["currentEntry"]["type"];

    root["Sequence"] = playlist["currentEntry"]["type"].asString() == "both" ? playlist["currentEntry"]["sequence"]["sequenceName"].asString().c_str() : "";
    root["Media"] = playlist["currentEntry"]["type"].asString() == "both"
                        ? playlist["currentEntry"]["media"]["mediaFilename"].asString().c_str()
                        : playlist["currentEntry"]["mediaFilename"].asString().c_str();
    if (!mediaDetails.title.empty()) {
        root["title"] = mediaDetails.title;
    }
    if (!mediaDetails.artist.empty()) {
        root["artist"] = mediaDetails.artist;
    }
    if (!mediaDetails.album.empty()) {
        root["album"] = mediaDetails.album;
    }
    if (mediaDetails.year) {
        root["year"] = std::to_string(mediaDetails.year);
    }
    if (!mediaDetails.comment.empty()) {
        root["comment"] = mediaDetails.comment;
    }
    if (mediaDetails.track) {
        root["track"] = std::to_string(mediaDetails.track);
    }
    if (!mediaDetails.genre.empty()) {
        root["genre"] = mediaDetails.genre;
    }
    if (mediaDetails.length) {
        root["length"] = std::to_string(mediaDetails.length);
    }
    if (mediaDetails.seconds) {
        root["seconds"] = std::to_string(mediaDetails.seconds);
    }
    if (mediaDetails.minutes) {
        root["minutes"] = std::to_string(mediaDetails.minutes);
    }
    if (mediaDetails.bitrate) {
        root["bitrate"] = std::to_string(mediaDetails.bitrate);
    }
    if (mediaDetails.sampleRate) {
        root["sampleRate"] = std::to_string(mediaDetails.sampleRate);
    }
    if (mediaDetails.channels) {
        root["channels"] = std::to_string(mediaDetails.channels);
    }

    std::string pluginData = SaveJsonToString(root);
    LogDebug(VB_PLUGIN, "Media plugin data: %s\n", pluginData.c_str());
    int pid;

    if ((pid = fork()) == -1) {
        // Skip this callback, as LifecycleCallback does: exiting from here
        // took fppd down mid-show for one plugin's notification.
        LogErr(VB_PLUGIN, "Failed to fork for %s's media callback: %s\n", mName.c_str(), FPPstrerror(errno));
        return;
    }

    if (pid == 0) {
        execl(eventScript.c_str(), "eventScript", mFilename.c_str(), "--type", "media", "--data", pluginData.c_str(), NULL);
        _exit(EXIT_FAILURE);
    }
    LogExcess(VB_PLUGIN, "Media parent process, resuming work.\n");
    waitpid(pid, NULL, 0);
}

void PlaylistCallback::run(const Json::Value& playlist, const std::string& action, const std::string& section, int idx) {
    // Everything the child needs is built here, before the fork, and the
    // child only execs.  fppd is threaded and these run on any thread (an
    // MQTT stop runs them on mosquitto's): a child that allocated or logged
    // could block forever on a lock another thread held at the moment of the
    // fork -- the logger's, an allocator's -- and this thread then waited for
    // it in waitpid() for good, the main loop with it.
    std::string eventScript = FPP_DIR + "/scripts/eventScript";
    Json::Value root = playlist;
    root["Action"] = action;
    root["Section"] = section;
    root["Item"] = idx;
    std::string pluginData = SaveJsonToString(root);
    LogDebug(VB_PLUGIN, "Calling %s callback for playlist: %s\n", mName.c_str(), mFilename.c_str());
    LogDebug(VB_PLUGIN, "Playlist plugin data: %s\n", pluginData.c_str());

    int pid;
    if ((pid = fork()) == -1) {
        LogErr(VB_PLUGIN, "Failed to fork for %s's playlist callback: %s\n", mName.c_str(), FPPstrerror(errno));
        return;
    }

    if (pid == 0) {
        execl(eventScript.c_str(), "eventScript", mFilename.c_str(), "--type", "playlist", "--data", pluginData.c_str(), NULL);
        _exit(EXIT_FAILURE);
    }
    LogExcess(VB_PLUGIN, "Playlist parent process, resuming work.\n");
    waitpid(pid, NULL, 0);
}
void LifecycleCallback::run(const std::string& lifecycle) {
    // Built before the fork, and the child only execs: see PlaylistCallback::run().
    std::string eventScript = FPP_DIR + "/scripts/eventScript";
    LogDebug(VB_PLUGIN, "Calling %s callback for lifecycle %s: %s\n", mName.c_str(), lifecycle.c_str(), mFilename.c_str());
    int pid;
    if ((pid = fork()) == -1) {
        LogErr(VB_PLUGIN, "Failed to fork for %s's %s callback\n", mName.c_str(), lifecycle.c_str());
        return;
    }

    if (pid == 0) {
        execl(eventScript.c_str(), "eventScript", mFilename.c_str(), "--type", "lifecycle", lifecycle.c_str(), NULL);
        _exit(EXIT_FAILURE);
    } else {
        LogExcess(VB_PLUGIN, "Lifecycle parent process, resuming work.\n");
        // A plugin load or unload at runtime runs this on the main loop, so
        // a script that takes its time (starting or stopping a daemon) held
        // output for as long as it ran.  Wait a bounded time, then let it
        // finish on its own; it isn't killed, since whatever it is starting
        // may be meant to outlive it.
        constexpr int LIFECYCLE_WAIT_MS = 5000;
        long long deadline = GetMonotonicTimeMS() + LIFECYCLE_WAIT_MS;
        while (true) {
            int r = waitpid(pid, NULL, WNOHANG);
            if (r == pid || (r < 0 && errno != EINTR)) {
                break;
            }
            if (GetMonotonicTimeMS() >= deadline) {
                LogWarn(VB_PLUGIN, "Plugin %s: %s callback still running after %d seconds; continuing without it\n",
                        mName.c_str(), lifecycle.c_str(), LIFECYCLE_WAIT_MS / 1000);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
}
