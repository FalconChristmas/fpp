/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2026 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include "fpp-pch.h"

#include "AudioLevelMonitor.h"

#ifdef HAS_AUDIO_LEVEL_MONITOR

#include <algorithm>
#include <chrono>
#include <cmath>

#include "../fpp-json.h"
#include "common_mini.h"
#include "log.h"

AudioLevelMonitor AudioLevelMonitor::INSTANCE;

// How often the level element reports, and therefore the ceiling on how fast a
// meter can move. 100ms is well below what reads as laggy and keeps the message
// traffic trivial.
static constexpr int LEVEL_INTERVAL_NS = 100000000;

// Floor of the meter scale. Programme material sits well above this; anything
// quieter is indistinguishable from silence on a bar a few pixels tall.
static constexpr double METER_FLOOR_DB = -60.0;

AudioLevelMonitor::~AudioLevelMonitor() {
    Shutdown();
}

// Builds and starts a meter's pipeline.  Never called with m_lock held: it
// talks to the PipeWire daemon (pipewiresrc connects as the state rises), and
// the status websocket reads levels under m_lock.
bool AudioLevelMonitor::BuildMeter(const std::string& node, bool isSink, Meter& m) {
    // Node names are validated by the callers that accept them from outside
    // (the HTTP endpoint), but this builds a pipeline description string, so
    // anything unexpected is a reason to refuse rather than to quote around.
    if (node.empty() ||
        node.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                               "0123456789_.-") != std::string::npos) {
        LogWarn(VB_MEDIAOUT, "AudioLevelMonitor: refusing node with unexpected name: %s\n", node.c_str());
        return false;
    }

    // Capturing what a sink is playing needs stream.capture.sink; a playback
    // stream is captured by targeting it directly and must NOT have it set.
    //
    // Getting this wrong is not visibly an error: pipewiresrc cannot resolve
    // the target, silently falls back to the default sink, and reports a
    // plausible level for entirely the wrong node. That is what made every
    // meter read the same signal and move together. (There is no ".monitor"
    // node to target either -- that name is a PulseAudio compatibility
    // construct and matches nothing in the PipeWire graph.)
    // GStreamer may not have been initialised yet: metering can be switched on
    // before anything has played, and gst_parse_launch() segfaults rather than
    // failing when it is called first. Same guard AES67Manager and
    // OpusRTPManager use.
    if (!gst_is_initialized()) {
        gst_init(nullptr, nullptr);
    }

    // The stream-properties value is a GstStructure and must be quoted, or the
    // comma inside it terminates the property and the rest is parsed as another
    // element.
    std::string desc = "pipewiresrc target-object=" + node;
    if (isSink) {
        desc += " stream-properties=\"props,stream.capture.sink=true\"";
    }
    desc += " ! audioconvert ! audio/x-raw,channels=1,rate=8000 ! " +
            std::string("level interval=") + std::to_string(LEVEL_INTERVAL_NS) +
            " post-messages=true ! fakesink sync=false";

    GError* err = nullptr;
    GstElement* pipeline = gst_parse_launch(desc.c_str(), &err);
    if (!pipeline || err) {
        LogWarn(VB_MEDIAOUT, "AudioLevelMonitor: could not build meter for %s: %s\n",
                node.c_str(), err ? err->message : "unknown error");
        if (err) {
            g_error_free(err);
        }
        if (pipeline) {
            gst_object_unref(pipeline);
        }
        return false;
    }

    m.isSink = isSink;
    m.pipeline = pipeline;
    m.bus = gst_element_get_bus(pipeline);
    m.updatedMS = GetMonotonicTimeMS();
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    LogDebug(VB_MEDIAOUT, "AudioLevelMonitor: metering %s\n", node.c_str());
    return true;
}

// Stops and frees a meter taken out of m_meters.  Never called with m_lock
// held, for the same reason as BuildMeter().
void AudioLevelMonitor::DestroyMeter(const std::string& node, Meter& m) {
    if (m.bus) {
        gst_object_unref(m.bus);
        m.bus = nullptr;
    }
    if (m.pipeline) {
        gst_element_set_state(m.pipeline, GST_STATE_NULL);
        gst_object_unref(m.pipeline);
        m.pipeline = nullptr;
    }
    LogDebug(VB_MEDIAOUT, "AudioLevelMonitor: stopped metering %s\n", node.c_str());
}

void AudioLevelMonitor::Subscribe(const std::vector<Target>& nodes, int ttlMs) {
    // Bounded: this is reachable from the web UI, and each entry is a real
    // pipeline against a real audio device.
    std::map<std::string, bool> wanted;
    for (const auto& t : nodes) {
        if (t.name.empty()) {
            continue;
        }
        if (wanted.size() >= 12 && wanted.find(t.name) == wanted.end()) {
            break;
        }
        wanted[t.name] = t.isSink;
    }

    // Decide under m_lock; build and tear down pipelines outside it (see
    // BuildMeter()).
    std::map<std::string, Meter> dead;
    std::vector<std::pair<std::string, bool>> toStart;
    {
        std::lock_guard<std::mutex> lk(m_lock);
        m_wanted = wanted;
        for (auto it = m_meters.begin(); it != m_meters.end();) {
            auto w = wanted.find(it->first);
            // A node whose kind changed has to be rebuilt: the capture mode is
            // fixed when the pipeline is created.
            if (w == wanted.end() || w->second != it->second.isSink) {
                dead[it->first] = it->second;
                it = m_meters.erase(it);
            } else {
                ++it;
            }
        }
        // Already-running nodes are left as they are: a keepalive must not
        // restart a pipeline and blank the meter every few seconds.  Nor may
        // it start one that an earlier call is still building: on a slow board
        // a build outlasts the keepalive interval, so every keepalive added
        // another set of pipelines, and the load of those slowed the next.
        for (const auto& kv : wanted) {
            if (m_meters.find(kv.first) == m_meters.end() && m_building.insert(kv.first).second) {
                toStart.push_back(kv);
            }
        }
        // The subscription is renewed now, not when the builds are done.
        if (!m_meters.empty()) {
            m_expiresMS = GetMonotonicTimeMS() + std::max(1000, ttlMs);
        }
    }
    for (auto& kv : dead) {
        DestroyMeter(kv.first, kv.second);
    }
    dead.clear();

    std::map<std::string, Meter> built;
    for (const auto& n : toStart) {
        Meter m;
        if (BuildMeter(n.first, n.second, m)) {
            built[n.first] = m;
        }
    }

    bool needThread;
    {
        std::lock_guard<std::mutex> lk(m_lock);
        for (const auto& n : toStart) {
            m_building.erase(n.first);
        }
        for (auto& kv : built) {
            auto w = m_wanted.find(kv.first);
            if (w == m_wanted.end() || w->second != kv.second.isSink) {
                // Unsubscribed, or wanted as the other kind, meanwhile.  The
                // next keepalive builds the right one.
                dead[kv.first] = kv.second;
            } else {
                m_meters[kv.first] = kv.second;
            }
        }
        m_expiresMS = m_meters.empty() ? 0 : GetMonotonicTimeMS() + std::max(1000, ttlMs);
        m_active.store(!m_meters.empty());
        needThread = !m_meters.empty();
    }
    for (auto& kv : dead) {
        DestroyMeter(kv.first, kv.second);
    }

    // Thread lifecycle is handled outside m_lock, and the previous thread is
    // joined before a new one is assigned: the poll thread retires itself once
    // the last meter goes away, and assigning over a still-joinable thread
    // calls std::terminate() -- which aborted fppd the first time metering was
    // switched on, off, and on again.
    if (needThread) {
        std::lock_guard<std::mutex> tlk(m_threadLock);
        if (!m_running.load()) {
            if (m_thread.joinable()) {
                m_thread.join();
            }
            m_running.store(true);
            m_thread = std::thread(&AudioLevelMonitor::PollThread, this);
        }
    }
}

// Drains each pipeline's bus for level messages. A thread rather than bus
// callbacks so this owns no GLib main loop -- fppd has no shared one to attach
// to, and adding a second is a bigger commitment than a 20ms poll.
void AudioLevelMonitor::PollThread() {
    while (m_running.load()) {
        std::map<std::string, Meter> expired;
        {
            std::lock_guard<std::mutex> lk(m_lock);

            // Nobody has re-subscribed: tear everything down. This is what
            // keeps a closed browser tab from metering forever.  The
            // pipelines are stopped below, once m_lock is released.
            if (!m_meters.empty() && GetMonotonicTimeMS() > m_expiresMS) {
                expired.swap(m_meters);
                m_active.store(false);
            }

            for (auto& kv : m_meters) {
                GstMessage* msg = nullptr;
                while ((msg = gst_bus_pop_filtered(kv.second.bus,
                                                   (GstMessageType)(GST_MESSAGE_ELEMENT | GST_MESSAGE_ERROR))) != nullptr) {
                    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR) {
                        GError* err = nullptr;
                        gst_message_parse_error(msg, &err, nullptr);
                        LogWarn(VB_MEDIAOUT, "AudioLevelMonitor: %s: %s\n", kv.first.c_str(),
                                err ? err->message : "pipeline error");
                        if (err) {
                            g_error_free(err);
                        }
                        gst_message_unref(msg);
                        continue;
                    }

                    const GstStructure* st = gst_message_get_structure(msg);
                    if (st && gst_structure_has_name(st, "level")) {
                        // The level element historically reported per-channel
                        // values as GValueArray (GLib) and newer GStreamer as
                        // GstValueArray. Modern GLib deprecates GValueArray in
                        // favour of GArray (G_TYPE_ARRAY), so check GArray first,
                        // then GstValueArray, then fall back to GValueArray via
                        // runtime lookup (avoids G_TYPE_VALUE_ARRAY deprecated
                        // macro which triggers "Deprecated pre-processor symbol"
                        // via _GLIB_GNUC_DO_PRAGMA(GCC warning) not suppressible
                        // by -Wdeprecated-declarations).
                        const GValue* arr = gst_structure_get_value(st, "rms");
                        const GValue* v = nullptr;
                        if (arr && G_VALUE_HOLDS(arr, G_TYPE_ARRAY)) {
                            GArray* va = (GArray*)g_value_get_boxed(arr);
                            if (va && va->len > 0) {
                                v = &g_array_index(va, GValue, 0);
                            }
                        } else if (arr && GST_VALUE_HOLDS_ARRAY(arr) && gst_value_array_get_size(arr) > 0) {
                            v = gst_value_array_get_value(arr, 0);
                        } else if (arr) {
                            static GType gvaType = 0;
                            if (gvaType == 0) {
                                gvaType = g_type_from_name("GValueArray");
                            }
                            if (gvaType != 0 && G_VALUE_HOLDS(arr, gvaType)) {
                                GValueArray* va = (GValueArray*)g_value_get_boxed(arr);
                                if (va && va->n_values > 0) {
                                    v = &va->values[0];
                                }
                            }
                        }
                        if (v && G_VALUE_HOLDS_DOUBLE(v)) {
                            kv.second.rmsDb = g_value_get_double(v);
                            kv.second.updatedMS = GetMonotonicTimeMS();
                        }
                    }
                    gst_message_unref(msg);
                }
            }

            if (m_meters.empty()) {
                m_running.store(false);
            }
        }
        for (auto& kv : expired) {
            DestroyMeter(kv.first, kv.second);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

Json::Value AudioLevelMonitor::GetLevels() {
    Json::Value out(Json::objectValue);
    std::lock_guard<std::mutex> lk(m_lock);
    long long now = GetMonotonicTimeMS();
    for (const auto& kv : m_meters) {
        // A pipeline that has stopped reporting (device gone, node removed)
        // reads as silent rather than freezing at its last value.
        double db = (now - kv.second.updatedMS) > 1000 ? METER_FLOOR_DB : kv.second.rmsDb;
        double pct = ((db - METER_FLOOR_DB) / -METER_FLOOR_DB) * 100.0;
        out[kv.first] = (int)std::lround(std::clamp(pct, 0.0, 100.0));
    }
    return out;
}

void AudioLevelMonitor::Shutdown() {
    m_running.store(false);
    {
        std::lock_guard<std::mutex> tlk(m_threadLock);
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }
    std::map<std::string, Meter> all;
    {
        std::lock_guard<std::mutex> lk(m_lock);
        all.swap(m_meters);
        m_wanted.clear(); // a build still running drops its meter
        m_active.store(false);
    }
    for (auto& kv : all) {
        DestroyMeter(kv.first, kv.second);
    }
}

#endif
