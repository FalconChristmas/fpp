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

// PLUGIN ABI: native plugins compile against this header and are loaded with
// dlopen(), so parts of it are baked into binaries FPP did not build.
//   - EventHandler's vtable: plugins call Publish() through MosquittoClient.
//   - Events::AddCallback()/RemoveCallback() signatures (called by symbol).
// Any such change must bump FPP_PLUGIN_API_VERSION in Plugin.h. Without the
// bump, a plugin built against the previous header still loads and silently
// uses the old layout - FPP 10.2 shipped exactly that and crash-looped fppd.
// See .claude/PLUGIN-ABI.md for which plugins use what.
#include <ctime>
#include <functional>
#include <string>
#include <time.h>

#define MQTT_READY_TOPIC_NAME "ready"

class EventHandler {
public:
    EventHandler();
    virtual ~EventHandler();

    virtual bool Publish(const std::string& topic, const std::string& data) = 0;
    virtual bool Publish(const std::string& subTopic, const int valueconst) = 0;

    virtual void RegisterCallback(const std::string& topic) = 0;
    virtual void RemoveCallback(const std::string& topic) = 0;

    virtual void PrepareForShutdown() = 0;
};

class Events {
public:
    static void Ready();

    static bool HasEventHandlers();
    static void AddEventHandler(EventHandler* handler);
    static void RemoveEventHandler(EventHandler* handler);

    static bool Publish(const std::string& topic, const std::string& data);
    static bool Publish(const std::string& subTopic, const int valueconst);

    static void AddCallback(const std::string& topic, std::function<void(const std::string& topic, const std::string& payload)>& callback);
    static void RemoveCallback(const std::string& topic);

    static void PrepareForShutdown();

    // The "system_info" payload, or empty until it has been read.
    static std::string GetSystemInfo();

    static void InvokeCallback(const std::string& topic, const std::string& topic_in, const std::string& payload);

private:
    static void RunPublishThread();
};

class EventNotifier {
public:
    int frequency;
    time_t next_time = std::time(0);
    virtual void notify() = 0;
    EventNotifier(int freq) { this->frequency = freq; }
    ~EventNotifier() {}
};