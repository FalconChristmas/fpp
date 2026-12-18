/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the GPL v2 as described in the
 * included LICENSE.GPL file.
 */

#include "fpp-pch.h"

#include <vector>

#include "PixelStringTester.h"

#include "PixelCountStringTester.h"
#include "PixelFadeStringTester.h"
#include "PortNumberStringTester.h"
#include "../PixelString.h"

void PixelStringTester::fillInSmartReceiver(PixelString* ps, VirtualString& vs, uint8_t* inChannelData, uint32_t& offset, uint8_t*& outChannelData) const {
    for (int x = 0; x < vs.pixelCount * vs.channelsPerNode(); ++x) {
        int cn = ps->m_outputMap[offset];
        const uint8_t* brightness = ps->m_brightnessMaps[offset++];
        *outChannelData = brightness[inChannelData[cn]];
        ++outChannelData;
    }
}

PixelStringTester* PixelStringTester::getPixelStringTester(int i) {
    static std::vector<PixelStringTester*> TESTERS = {
        nullptr, // 0 position is OFF
        &OutputPortNumberPixelStringTester::INSTANCE,
        &PixelCountPixelStringTester::INSTANCE_BYPORT,
        &PixelCountPixelStringTester::INSTANCE_BYSTRING,
        &PixelFadeStringTester::INSTANCE_RED,
        &PixelFadeStringTester::INSTANCE_GREEN,
        &PixelFadeStringTester::INSTANCE_BLUE,
        &PixelFadeStringTester::INSTANCE_WHITE
    };
    if (i < TESTERS.size()) {
        return TESTERS[i];
    }
    if (i == 999) {
        return &CurrentBasedPixelCountPixelStringTester::INSTANCE;
    }
    return nullptr;
}

void PixelStringTestPorts::set(const Json::Value& config) {
    if (!config.isObject() || !config.isMember("ports") || !config["ports"].isArray()) {
        m_all = true;
        return;
    }
    // An array, even an empty one, is the exact set: an empty array lights no
    // port rather than falling back to all of them.
    m_all = false;
    const Json::Value& ports = config["ports"];
    std::fill(m_ports.begin(), m_ports.end(), false);
    for (Json::ArrayIndex i = 0; i < ports.size(); ++i) {
        int p = -1;
        if (ports[i].isIntegral()) {
            p = ports[i].asInt();
        } else if (ports[i].isString()) {
            // API callers may send ["0","4"]; a bad string is just skipped
            const std::string str = ports[i].asString();
            char* end = nullptr;
            long v = strtol(str.c_str(), &end, 10);
            if (!str.empty() && end && *end == 0) {
                p = (int)v;
            }
        }
        // ports beyond any real driver's count are ignored, so a bad value
        // cannot make this allocate without bound
        if (p >= 0 && p < 4096) {
            if (p >= (int)m_ports.size()) {
                m_ports.resize(p + 1, false);
            }
            m_ports[p] = true;
        }
    }
}
