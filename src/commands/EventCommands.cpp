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

#include <cmath>
#include <functional>

#include "../Sequence.h"
#include "../Timers.h"
#include "../common.h"
#include "../effects.h"
#include "../log.h"
#include "../overlays/PixelOverlay.h"
#include "../overlays/PixelOverlayModel.h"
#include "../scripts.h"
#include "../settings.h"

#include "EventCommands.h"

// A slot is a whole number 1..255 ("3.0" and spaces round it are fine);
// anything else is 0, which is what a preset with no slot holds.
static int ParsePresetSlot(const std::string& s) {
    char* end = nullptr;
    double v = strtod(s.c_str(), &end);
    while (end && isspace((unsigned char)*end)) {
        end++;
    }
    if (end == s.c_str() || *end != '\0' || v != floor(v) || v < 1 || v > 255) {
        return 0;
    }
    return (int)v;
}

TriggerPresetCommand::TriggerPresetCommand() :
    Command("Trigger Command Preset") {
    args.push_back(CommandArg("name", "datalist", "Preset Name").setContentListUrl("api/commandPresets?names=true"));
}

std::unique_ptr<Command::Result> TriggerPresetCommand::run(const std::vector<std::string>& args) {
    if (args.size() != 1) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }
    if (CommandManager::INSTANCE.TriggerPreset(args[0]))
        return std::make_unique<Command::Result>("Preset Triggered");
    else
        return std::make_unique<Command::ErrorResult>("Not found");
}

TriggerPresetInFutureCommand::TriggerPresetInFutureCommand() :
    Command("Trigger Command Preset In Future") {
    args.push_back(CommandArg("id", "string", "Identifier")
                       .setHelp("Optional. Leave blank to schedule an independent timer. A name lets a later trigger with the same name replace this one before it fires."));
    args.push_back(CommandArg("ms", "int", "MS In Future").setRange(0, 86400000));
    args.push_back(CommandArg("name", "datalist", "Preset Name").setContentListUrl("api/commandPresets?names=true"));
}
std::unique_ptr<Command::Result> TriggerPresetInFutureCommand::run(const std::vector<std::string>& args) {
    if (args.size() != 3) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }
    long long t = GetTimeMS();
    int val = std::atoi(args[1].c_str());
    long long tv = t + val;
    LogDebug(VB_COMMAND, "\"Trigger Command Preset In Future\" identifier \"%s\" scheduling preset \"%s\" to trigger in %dms\n",
            args[0].c_str(), args[2].c_str(), val);
    // The identifier lets a later trigger with the same one replace a pending
    // timer. Kept in its own namespace so a user id can't take over one of
    // fppd's own timers ("FileMonitor", "SequencePresets"). A blank id stays
    // blank so blank triggers never replace each other.
    std::string id = args[0].empty() ? "" : "preset:" + args[0];
    Timers::INSTANCE.addTimer(id, tv, args[2]);
    return std::make_unique<Command::Result>("Timer Started");
}

TriggerPresetSlotCommand::TriggerPresetSlotCommand() :
    Command("Trigger Command Preset Slot") {
    args.push_back(CommandArg("slot", "int", "Preset Slot").setRange(1, 255));
}
std::unique_ptr<Command::Result> TriggerPresetSlotCommand::run(const std::vector<std::string>& args) {
    if (args.size() != 1) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }
    int val = ParsePresetSlot(args[0]);
    if (val == 0) {
        return std::make_unique<Command::ErrorResult>("Invalid preset slot \"" + args[0] + "\"");
    }
    if (CommandManager::INSTANCE.TriggerPreset(val))
        return std::make_unique<Command::Result>("Preset Triggered");
    return std::make_unique<Command::Result>("No preset in slot " + std::to_string(val));
}

TriggerMultiplePresetSlotsCommand::TriggerMultiplePresetSlotsCommand() :
    Command("Trigger Multiple Command Preset Slots") {
    args.push_back(CommandArg("SlotA", "int", "Preset Slot A").setRange(1, 255));
    args.push_back(CommandArg("SlotB", "int", "Preset Slot B").setRange(1, 255));
    args.push_back(CommandArg("SlotC", "int", "Preset Slot C").setRange(1, 255));
    args.push_back(CommandArg("SlotD", "int", "Preset Slot D").setRange(1, 255));
}
std::unique_ptr<Command::Result> TriggerMultiplePresetSlotsCommand::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }
    std::string slotList;
    for (auto& a : args) {
        if (a.length() > 0) {
            slotList += (slotList.empty() ? "" : ", ") + a;
        }
    }
    LogDebug(VB_COMMAND, "\"Trigger Multiple Command Preset Slots\" command triggering slots: %s\n", slotList.c_str());
    for (auto& a : args) {
        if (a.length() > 0) {
            int slot = ParsePresetSlot(a);
            if (slot == 0) {
                LogWarn(VB_COMMAND, "\"Trigger Multiple Command Preset Slots\" skipping invalid slot \"%s\"\n", a.c_str());
                continue;
            }
            CommandManager::INSTANCE.TriggerPreset(slot);
        }
    }
    return std::make_unique<Command::Result>("Presets Triggered");
}

TriggerMultiplePresetsCommand::TriggerMultiplePresetsCommand() :
    Command("Trigger Multiple Command Presets") {
    args.push_back(CommandArg("NameA", "datalist", "Preset Name 1").setContentListUrl("api/commandPresets?names=true"));
    args.push_back(CommandArg("NameB", "datalist", "Preset Name 2").setContentListUrl("api/commandPresets?names=true"));
    args.push_back(CommandArg("NameC", "datalist", "Preset Name 3").setContentListUrl("api/commandPresets?names=true"));
    args.push_back(CommandArg("NameD", "datalist", "Preset Name 4").setContentListUrl("api/commandPresets?names=true"));
    args.push_back(CommandArg("NameE", "datalist", "Preset Name 5").setContentListUrl("api/commandPresets?names=true"));
    args.push_back(CommandArg("NameF", "datalist", "Preset Name 6").setContentListUrl("api/commandPresets?names=true"));
}
std::unique_ptr<Command::Result> TriggerMultiplePresetsCommand::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }
    std::string nameList;
    for (auto& a : args) {
        if (!a.empty()) {
            nameList += (nameList.empty() ? "" : ", ") + a;
        }
    }
    LogDebug(VB_COMMAND, "\"Trigger Multiple Command Presets\" command triggering presets: %s\n", nameList.c_str());
    for (auto& a : args) {
        if (!a.empty()) {
            CommandManager::INSTANCE.TriggerPreset(a);
        }
    }
    return std::make_unique<Command::Result>("Presets Triggered");
}

RunScriptEvent::RunScriptEvent() :
    Command("Run Script") {
    args.push_back(CommandArg("script", "string", "Script Name").setContentListUrl("api/scripts"));
    args.push_back(CommandArg("args", "string", "Script Arguments").setAdjustable());
    args.push_back(CommandArg("env", "string", "Environment Variables"));
}
std::unique_ptr<Command::Result> RunScriptEvent::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }
    std::string script = args[0];
    std::string scriptArgs = "";
    std::vector<std::pair<std::string, std::string>> envVars;
    if (args.size() > 1) {
        scriptArgs = args[1];
    }
    if (args.size() > 2) {
        std::vector<std::string> s = splitWithQuotes(args[2], ',');
        for (auto& a : s) {
            size_t idx = a.find('=');
            // skip an entry with no "=" or no name, such as the empty one the UI sends
            if (idx == std::string::npos || idx == 0) {
                continue;
            }
            envVars.push_back(std::pair<std::string, std::string>(a.substr(0, idx), a.substr(idx + 1)));
        }
    }

    if (RunScript(script, scriptArgs, envVars) < 1) {
        return std::make_unique<Command::ErrorResult>("Script Not Started");
    }
    return std::make_unique<Command::Result>("Script Started");
}

StartEffectCommand::StartEffectCommand() :
    Command("Effect Start") {
    args.push_back(CommandArg("effect", "string", "Effect Name").setContentListUrl("api/effects"));
    args.push_back(CommandArg("startChannel", "int", "Start Channel"));
    args.push_back(CommandArg("loop", "bool", "Loop Effect").setDefaultValue("true"));
    args.push_back(CommandArg("bg", "bool", "Background")
                       .setHelp("Lets the effect keep running underneath a playlist, so it resumes "
                                "when the playlist finishes rather than being cut off"));
    args.push_back(CommandArg("ifNotRunning", "bool", "If Not Running", true)
                       .setDefaultValue("false")
                       .setHelp("Checks to see if this exact item is already running and "
                                "prevents it from running again."));
    args.push_back(CommandArg("Model", "string", "Model").setContentListUrl("api/models?simple=true", true));
}
std::unique_ptr<Command::Result> StartEffectCommand::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }

    int startChannel = 0;
    bool loop = false;
    bool bg = false;
    bool iNR = false;
    bool isRunning = false;
    std::string Model = "";

    if (args.size() > 1) {
        startChannel = std::atoi(args[1].c_str());
    }
    if (args.size() > 2) {
        loop = args[2] == "true" || args[2] == "1";
    }
    if (args.size() > 3) {
        bg = args[3] == "true" || args[3] == "1";
    }
    if (args.size() > 4) {
        iNR = args[4] == "true" || args[4] == "1";
    }
    if (args.size() > 5) {
        Model = args[5].c_str();
        if (Model != "") {
            // A reference, not getModel()'s raw pointer: an output reload
            // can free the model between the lookup and its use below.
            auto m_model = PixelOverlayManager::INSTANCE.getModelShared(Model);
            if (!m_model) {
                LogErr(VB_COMMAND, "Invalid Pixel Overlay Model: '%s'\n", Model.c_str());
            } else {
                if (args[1] == "")
                    startChannel = 1;
                LogDebug(VB_COMMAND, "Overlay Model start channel modified to be : '%i'\n", m_model->getStartChannel() + startChannel);
                startChannel = m_model->getStartChannel() + startChannel;
            }
        }
    }

    const Json::Value RunningEffects = GetRunningEffectsJson();

    if (iNR) {
        for (int x = 0; x < RunningEffects.size(); x++) {
            Json::Value v = RunningEffects[x];
            if (v["name"].asString() == args[0]) {
                isRunning = true;
                LogDebug(VB_COMMAND, "Effect Already running, configured not to start it again\n");
                return std::make_unique<Command::Result>("Effect NOT Started");
            }
        }
    }

    if (StartEffect(args[0], startChannel, loop, bg) < 0) {
        return std::make_unique<Command::ErrorResult>("Effect could not be started: " + args[0]);
    }
    return std::make_unique<Command::Result>("Effect Started");
}

StartFSEQAsEffectCommand::StartFSEQAsEffectCommand() :
    Command("FSEQ Effect Start") {
    args.push_back(CommandArg("effect", "string", "FSEQ Name").setContentListUrl("api/sequence"));
    args.push_back(CommandArg("loop", "bool", "Loop Effect").setDefaultValue("true"));
    args.push_back(CommandArg("bg", "bool", "Background")
                       .setHelp("Lets the effect keep running underneath a playlist, so it resumes "
                                "when the playlist finishes rather than being cut off"));
    args.push_back(CommandArg("ifNotRunning", "bool", "If Not Running", true)
                       .setDefaultValue("false")
                       .setHelp("Checks to see if this exact item is already running and "
                                "prevents it from running again."));
    args.push_back(CommandArg("restartIfRunning", "bool", "Restart If Running", true)
                       .setDefaultValue("false")
                       .setHelp("If this exact item is already running, restart it from the "
                                "beginning in place instead of starting a second instance. "
                                "Ignored if 'If Not Running' is also set."));
}
std::unique_ptr<Command::Result> StartFSEQAsEffectCommand::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }

    bool loop = false;
    bool bg = false;
    bool iNR = false;
    bool restartIfRunning = false;

    if (args.size() > 1) {
        loop = args[1] == "true" || args[1] == "1";
    }
    if (args.size() > 2) {
        bg = args[2] == "true" || args[2] == "1";
    }
    if (args.size() > 3) {
        iNR = args[3] == "true" || args[3] == "1";
    }
    if (args.size() > 4) {
        restartIfRunning = args[4] == "true" || args[4] == "1";
    }

    if (iNR || restartIfRunning) {
        const Json::Value RunningEffects = GetRunningEffectsJson();
        for (int x = 0; x < RunningEffects.size(); x++) {
            Json::Value v = RunningEffects[x];
            if (v["name"].asString() == args[0]) {
                if (iNR) {
                    LogDebug(VB_COMMAND, "Effect Already running, configured not to start it again\n");
                    return std::make_unique<Command::Result>("Effect NOT Started");
                }
                // restartIfRunning: jump the already-running instance back to frame 0
                // in place rather than tearing it down and opening a new one - reuses
                // its existing read-ahead thread instead of spinning up another.
                if (RestartEffect(v["id"].asInt(), args[0])) {
                    return std::make_unique<Command::Result>("Effect Restarted");
                }
            }
        }
    }

    if (StartFSEQAsEffect(args[0], loop, bg) < 0) {
        return std::make_unique<Command::ErrorResult>("Effect could not be started: " + args[0]);
    }
    return std::make_unique<Command::Result>("Effect Started");
}

StopEffectCommand::StopEffectCommand() :
    Command("Effect Stop", "Stop the specified effect.") {
    args.push_back(CommandArg("effect", "string", "Effect Name").setContentListUrl("api/effects"));
}
std::unique_ptr<Command::Result> StopEffectCommand::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }

    StopEffect(args[0]);
    return std::make_unique<Command::Result>("Effect Stopped");
}

StopAllEffectsCommand::StopAllEffectsCommand() :
    Command("Effects Stop", "Stop all running effects.") {
}
std::unique_ptr<Command::Result> StopAllEffectsCommand::run(const std::vector<std::string>& args) {
    StopAllEffects();
    return std::make_unique<Command::Result>("Effects Stopped");
}

StopFSEQAsEffectCommand::StopFSEQAsEffectCommand() :
    Command("FSEQ Effect Stop") {
    args.push_back(CommandArg("effect", "string", "FSEQ Name").setContentListUrl("api/sequence"));
}
std::unique_ptr<Command::Result> StopFSEQAsEffectCommand::run(const std::vector<std::string>& args) {
    if (args.empty()) {
        return std::make_unique<Command::ErrorResult>("Not found");
    }

    StopEffect(args[0]);
    return std::make_unique<Command::Result>("Effect Stopped");
}

AllLightsOffCommand::AllLightsOffCommand() :
    Command("All Lights Off", "Turn all lights off once. Whatever is still playing lights them again: use Stop Now to end a playlist, Effects Stop to end effects.") {
}
std::unique_ptr<Command::Result> AllLightsOffCommand::run(const std::vector<std::string>& args) {
    sequence->SendBlankingData();
    return std::make_unique<Command::Result>("All Lights Off");
}

SwitchToPlayerModeCommand::SwitchToPlayerModeCommand() :
    Command("Switch To Player Mode", "Restart FPP in Player Mode.") {
}
std::unique_ptr<Command::Result> SwitchToPlayerModeCommand::run(const std::vector<std::string>& args) {
    std::string cmd(getFPPDDir("/scripts/common setSetting fppMode player"));
    system(cmd.c_str());
    ShutdownFPPD(true);
    return std::make_unique<Command::Result>("Switch To Player Mode");
}

SwitchToRemoteModeCommand::SwitchToRemoteModeCommand() :
    Command("Switch To Remote Mode", "Restart FPP in Remote Mode.") {
}
std::unique_ptr<Command::Result> SwitchToRemoteModeCommand::run(const std::vector<std::string>& args) {
    std::string cmd(getFPPDDir("/scripts/common setSetting fppMode remote"));
    system(cmd.c_str());
    ShutdownFPPD(true);
    return std::make_unique<Command::Result>("Switch To Remote Mode");
}

RebootCommand::RebootCommand() :
    Command("Reboot", "Reboot the Device. Requires confirmation.") {
    args.push_back(CommandArg("confirm", "bool", "Confirm System Reboot"));
}
std::unique_ptr<Command::Result> RebootCommand::run(const std::vector<std::string>& args) {
#ifdef PLATFORM_OSX
    return std::make_unique<Command::ErrorResult>(" Reboot is not supported on this platform (macOS).");
#endif
    if (FileExists("/etc/fpp/container")) {
        return std::make_unique<Command::ErrorResult>(" Reboot is not supported when running in a container.");
    }
    if (args.empty() || (args[0] != "true" && args[0] != "1")) {
        LogWarn(VB_CONTROL, "Reboot Command: rejected, confirmation not given\n");
        return std::make_unique<Command::ErrorResult>(" Confirmation not given. Reboot aborted.");
    }
    LogInfo(VB_CONTROL, "Reboot Command: rebooting Ddevice by FPP Command\n");
    std::string rc;
    urlPost(getLocalWebURL("/api/system/reboot"), "", rc);
    return std::make_unique<Command::Result>("Reboot initiated");
}

ShutdownCommand::ShutdownCommand() :
    Command("Shutdown", "Shut down the OS. Requires confirmation.") {
    args.push_back(CommandArg("confirm", "bool", "Confirm System Shutdown"));
}
std::unique_ptr<Command::Result> ShutdownCommand::run(const std::vector<std::string>& args) {
#ifdef PLATFORM_OSX
    return std::make_unique<Command::ErrorResult>(" Shutdown is not supported on this platform (macOS).");
#endif
    if (FileExists("/etc/fpp/container")) {
        return std::make_unique<Command::ErrorResult>(" Shutdown is not supported when running in a container.");
    }
    if (args.empty() || (args[0] != "true" && args[0] != "1")) {
        LogWarn(VB_CONTROL, "Shutdown Command: rejected, confirmation not given\n");
        return std::make_unique<Command::ErrorResult>(" Confirmation not given. Shutdown aborted.");
    }
    LogInfo(VB_CONTROL, "Shutdown Command: shutting down OS by FPP Command\n");
    std::string rc;
    urlPost(getLocalWebURL("/api/system/shutdown"), "", rc);
    return std::make_unique<Command::Result>("Shutdown initiated");
}

RestartFPPDCommand::RestartFPPDCommand() :
    Command("Restart FPPD", "Restart the FPPD daemon.") {
}
std::unique_ptr<Command::Result> RestartFPPDCommand::run(const std::vector<std::string>& args) {
    LogInfo(VB_CONTROL, "Restart FPPD Command: restarting FPPD by FPP Command\n");
    ShutdownFPPD(true);
    return std::make_unique<Command::Result>("FPPD restart initiated");
}
