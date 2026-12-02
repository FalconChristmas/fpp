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

#include "../common.h"
#include "../log.h"

#include "OutputTester.h"
#include "channeloutput/ChannelOutputSetup.h"

OutputTester::OutputTester() {
    // ChannelTester reuses a running pattern only when its name matches the
    // new test's mode.  Without this every Test Start built a new tester, so
    // re-issuing a test with only different ports restarted the pattern.
    m_testPatternName = "Outputs";
}
OutputTester::~OutputTester() {
}
// The extra config with its "ports" list taken out, to tell a change of
// ports from a change of anything else.
static Json::Value WithoutPorts(const Json::Value& v) {
    Json::Value r = v;
    if (r.isObject()) {
        r.removeMember("ports");
    }
    return r;
}

int OutputTester::Init(Json::Value config) {
    int newType = JsonInt(config, "type");
    std::set<std::string> newOutputs;
    std::string s = JsonString(config, "outputs");
    if (s != "--ALL--" && s != "") {
        newOutputs.insert(s);
    }
    // A test started without a config has none: a re-issued Test Start
    // reuses this object, so keeping the last one would keep, for example,
    // the ports an earlier test was limited to.
    Json::Value newExtra = config.isMember("config") ? config["config"] : Json::Value();

    // A (re)started test counts its cycles from 0: the string testers and the
    // outputs key their start off cycle 0.  The exception is a test that only
    // changes which ports it lights (the Pixel Strings page re-issues it as
    // ports are ticked): it keeps its place, so a fade or the Port Number
    // colour carries on instead of starting over on every tick.
    bool portsOnly = m_testEnabled && newType == testType && newOutputs == outputTypes &&
                     JsonInt(config, "cycleMS") == m_cycleMS &&
                     WithoutPorts(newExtra) == WithoutPorts(extraConfig);
    if (!portsOnly) {
        cycleCount = 0;
        startMS = GetMonotonicTimeMS();
    }
    testType = newType;
    outputTypes = newOutputs;
    extraConfig = newExtra;
    return TestPatternBase::Init(config);
}
int OutputTester::SetupTest(void) {
    return TestPatternBase::SetupTest();
}
void OutputTester::CycleData(void) {
    // cycled in OverlayTestData(): TestPatternBase only cycles a pattern with
    // channels of its own to copy, and this one has none -- each output draws
    // its own test
}
int OutputTester::OverlayTestData(char* channelData) {
    if (m_testEnabled) {
        uint64_t now = GetMonotonicTimeMS(); // the same clock as startMS, which never steps
        if (m_cycleMS > 0 && now >= startMS + m_cycleMS) {
            cycleCount++;
            startMS = now;
        }
        int offset = now - startMS;
        float pct = offset;
        pct /= m_cycleMS;
        OverlayOutputTestData(outputTypes, (unsigned char*)channelData, cycleCount, pct, testType, extraConfig);
    } else {
        OverlayOutputTestData(outputTypes, (unsigned char*)channelData, 0, 0, 0, extraConfig);
    }
    return TestPatternBase::OverlayTestData(channelData);
}
void OutputTester::DumpConfig(void) {
    LogDebug(VB_CHANNELOUT, "OutputTester::DumpConfig\n");
    LogDebug(VB_CHANNELOUT, "    testType     : %d\n", testType);
    TestPatternBase::DumpConfig();
}
