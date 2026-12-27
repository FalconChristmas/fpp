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

#include "../log.h"

#include "SingleChase.h"

/*
 *
 */
TestPatternSingleChase::TestPatternSingleChase() :
    m_chaseSize(0),
    m_chaseStep(0),
    m_chaseValue(255) {
    LogExcess(VB_CHANNELOUT, "TestPatternSingleChase::TestPatternSingleChase()\n");
    m_testPatternName = "SingleChase";
}

/*
 *
 */
TestPatternSingleChase::~TestPatternSingleChase() {
    LogExcess(VB_CHANNELOUT, "TestPatternSingleChase::~TestPatternSingleChase()\n");
}

/*
 *
 */
int TestPatternSingleChase::Init(Json::Value config) {
    m_configChanged = 0;

    int chaseSize = JsonInt(config, "chaseSize");
    // SetupTest() steps through the channels by the chase size, so a size below
    // 1 looped forever (0) or wrote before the test buffer (negative).  2 is the
    // smallest the API offers.
    if (chaseSize < 2 || chaseSize > FPPD_MAX_CHANNELS) {
        LogWarn(VB_CHANNELOUT, "Single Channel Chase size %d is out of range, using %d\n",
                chaseSize, chaseSize < 2 ? 2 : (int)FPPD_MAX_CHANNELS);
        chaseSize = chaseSize < 2 ? 2 : FPPD_MAX_CHANNELS;
    }
    if (m_chaseSize != chaseSize) {
        m_chaseSize = chaseSize;
        m_configChanged = 1;
    }

    int chaseValue = JsonInt(config, "chaseValue");
    if (m_chaseValue != chaseValue) {
        m_chaseValue = chaseValue;
        m_configChanged = 1;
    }

    return TestPatternBase::Init(config);
}

/*
 *
 */
int TestPatternSingleChase::SetupTest(void) {
    uint8_t* c = (uint8_t*)m_testData;
    bzero(m_testData, m_channelCount);

    for (int i = 0; i < m_channelCount; i += m_chaseSize) {
        *c = m_chaseValue;
        c += m_chaseSize;
    }
    m_chaseStep = 0;

    return TestPatternBase::SetupTest();
}

/*
 *
 */
void TestPatternSingleChase::CycleData(void) {
    memmove(m_testData + 1, m_testData, m_channelCount - 1);

    // Counted, not read back from the channel one chase size in: a range no
    // longer than the chase size has no such channel, and the buffer is char,
    // so where that is signed a level of 128 or more never compared equal.
    // Channel 1 was then never lit again and the test went dark after one walk.
    if (++m_chaseStep >= m_chaseSize) {
        m_chaseStep = 0;
        m_testData[0] = m_chaseValue;
    } else {
        m_testData[0] = 0x00;
    }
}

/*
 *
 */
void TestPatternSingleChase::DumpConfig(void) {
    LogDebug(VB_CHANNELOUT, "TestPatternSingleChase::DumpConfig\n");
    LogDebug(VB_CHANNELOUT, "    chaseSize   : %d\n", m_chaseSize);
    LogDebug(VB_CHANNELOUT, "    chaseValue  : %d (0x%x)\n",
             (unsigned char)m_chaseValue, (unsigned char)m_chaseValue);

    TestPatternBase::DumpConfig();
}
