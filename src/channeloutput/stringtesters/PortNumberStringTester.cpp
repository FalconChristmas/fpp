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

#include "PortNumberStringTester.h"
#include "../PixelString.h"

// On a smart receiver port the receiver is shown after the port number: this
// many pixels off, then one white pixel for A, two for B and so on.
constexpr int RECEIVER_GAP = 2;

uint8_t* OutputPortNumberPixelStringTester::createTestData(PixelString* ps, int cycleCount, float percentOfCycle, uint8_t* inChannelData, uint32_t& newLen) {
    newLen = ps->m_outputBytes;
    uint8_t* data = ps->m_outputBuffer;
    uint8_t* out = ps->pixelDataStart();
    uint32_t inCh = 0;
    unsigned char clr[3];
    switch (cycleCount % 3) {
    case 0:
        clr[2] = clr[1] = 0;
        clr[0] = 255;
        break;
    case 1:
        clr[0] = clr[2] = 0;
        clr[1] = 255;
        break;
    default:
        clr[0] = clr[1] = 0;
        clr[2] = 255;
        break;
    }
    int curPixel = 0;
    int receiver = 0;
    const int portPixels = ps->m_portNumber + 1;
    for (auto& vs : ps->m_virtualStrings) {
        if (vs.receiverNum == -1) {
            for (int x = 0; x < vs.startNulls * vs.channelsPerNode(); ++x) {
                *out++ = 0;
                ++inCh;
            }
            for (int x = 0; x < vs.pixelCount; ++x) {
                bool white = curPixel < portPixels;
                bool off = false;
                if (ps->m_isSmartReceiver && !white) {
                    int past = curPixel - portPixels;
                    off = past < RECEIVER_GAP;
                    white = !off && past <= RECEIVER_GAP + receiver;
                }
                if (off) {
                    for (int y = 0; y < vs.channelsPerNode(); ++y) {
                        *out = vs.brightnessMap[0];
                        ++out;
                        ++inCh;
                    }
                } else if (white) {
                    uint8_t brightness = vs.brightnessMap[255];
                    for (int y = 0; y < vs.channelsPerNode(); ++y) {
                        *out = brightness;
                        ++out;
                        ++inCh;
                    }
                } else {
                    if (vs.colorOrder.whiteOffset() == 0) {
                        ++out;
                    }
                    for (int y = 0; y < std::min(vs.channelsPerNode(), 3); ++y) {
                        *out = vs.brightnessMap[clr[y]];
                        out++;
                    }
                    if (vs.colorOrder.whiteOffset() == 3) {
                        ++out;
                    }
                    inCh += vs.channelsPerNode();
                }
                ++curPixel;
            }
            for (int x = 0; x < vs.endNulls * vs.channelsPerNode(); ++x) {
                *out++ = 0;
                ++inCh;
            }
        } else {
            // The receivers of a port share its data line, but each one drives
            // its own string: number the pixels from the start of each.
            curPixel = 0;
            receiver = vs.receiverNum;
            fillInSmartReceiver(ps, vs, inChannelData, inCh, out);
        }
    }
    return data;
}

OutputPortNumberPixelStringTester OutputPortNumberPixelStringTester::INSTANCE;
