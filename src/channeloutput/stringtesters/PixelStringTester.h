#pragma once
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

#include <cstdint>
#include <vector>

#include "fpp-json-fwd.h"

class PixelString;
class VirtualString;

class PixelStringTester {
protected:
    PixelStringTester() {}
    virtual ~PixelStringTester() {}

    void fillInSmartReceiver(PixelString* ps, VirtualString& vs, uint8_t* inChannelData, uint32_t &offset, uint8_t* &outChannelData) const;
    
public:
    virtual void prepareTestData(int cycleCount, float percentOfCycle) {}
    virtual uint8_t* createTestData(PixelString* string, int cycleCount, float percentOfCycle, uint8_t* inChannelData, uint32_t &newLen) = 0;

    static PixelStringTester* getPixelStringTester(int i);
};

// Which ports an "Output Specific" test lights.  The test's extra config may
// carry "ports": an array of 0-based port numbers (each PixelString's
// m_portNumber).  Only those ports show the test; every other port keeps
// sending its normal channel data, so props can be found one port at a time.
// No "ports" member tests every port, which is what every caller did before.
class PixelStringTestPorts {
public:
    // Called with the config of every test frame (cheap: a few dozen ints).
    void set(const Json::Value& config);
    bool includes(int port) const {
        return m_all || (port >= 0 && port < (int)m_ports.size() && m_ports[port]);
    }

private:
    bool m_all = true;
    std::vector<bool> m_ports;
};
