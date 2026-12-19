#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the CC-BY-ND as described in the
 * included LICENSE.CC-BY-ND file.  This file may be modified for
 * personal use, but modified copies MAY NOT be redistributed in any form.
 */

#include <array>
#include <string>
#include "fpp-json-fwd.h"
#include <vector>

#include "channeloutput/ChannelOutput.h"
#include "channeloutput/PixelString.h"
#include "channeloutput/stringtesters/PixelStringTester.h"
#include "util/BBBPruUtils.h"

#define MAX_WS2811_TIMINGS 128

// structure of the data at the start of the PRU ram
// that the pru program expects to see
typedef struct {
    // in the DDR shared with the PRU
    uint32_t address_dma;

    // write data length to start, 0xFFFF to abort
    volatile uint32_t command;
    volatile uint32_t response;

    uint16_t timings[MAX_WS2811_TIMINGS];
} __attribute__((__packed__)) BBB48StringData;

class BBB48StringOutput : public ChannelOutput {
public:
    BBB48StringOutput(unsigned int startChannel, unsigned int channelCount);
    virtual ~BBB48StringOutput();

    virtual std::string GetOutputType() const {
        return "BBB Pixel Strings";
    }

    virtual int Init(Json::Value config) override;
    virtual int Close(void) override;

    virtual int SendData(unsigned char* channelData) override;
    virtual void PrepData(unsigned char* channelData) override;
    virtual void DumpConfig(void) override;

    virtual void GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) override;

    virtual void OverlayTestData(unsigned char* channelData, int cycleNum, float percentOfCycle, int testType, const Json::Value& config) override;
    virtual bool SupportsTesting() const { return true; }

private:
    void StopPRU(bool wait = true, int timeoutMs = 25);
    int StartPRU(bool both);
    int sendBlankFrame();
    int frameTimeMs() const;
    void releaseDataPins();

    std::string m_subType;

    class FrameData {
    public:
        std::vector<int> gpioStringMap;
        // The two frame buffers the PRU reads, in the shared DDR region.
        // Write-only from the ARM: the region is not cache coherent with the
        // PRU, so anything that reads a buffer pulls its lines into the cache
        // and the next frame's writes to them never reach DDR (GH #3200).
        uint8_t* lastData = nullptr;
        uint8_t* curData = nullptr;
        // The frame is formatted and compared here, in ordinary memory, then
        // copied to the PRU memories and to curData.
        std::vector<uint8_t> fmtCur;
        std::vector<uint8_t> fmtLast;
        uint32_t frameSize = 0;
        int maxStringLen = 0;
        bool copyToPru = true;
        uint32_t outputStringLen = 0;
        // the Falcon V4 config packet for the chain heads this PRU drives,
        // pre-transposed into the frame's byte-lane format; empty when none
        std::vector<uint8_t> falconPacketLanes;
    } m_gpio0Data, m_gpioData;
    std::vector<PixelString*> m_strings;
    // the header pins the strings are clocked out on; released pulled low
    // in Close(), not with m_usedGPIOS, which ChannelOutput leaves floating
    std::list<std::string> m_dataPins;
    // per string, per virtual string: nonzero when chMap[i+3] == chMap[i]+3
    // for the whole map, letting prepData skip the map indirection
    std::vector<std::vector<uint8_t>> m_vsAffine;

    uint32_t m_curFrame;
    int m_stallCount;
    uint32_t m_licensedOutputs;

    BBBPru* m_pru;
    BBB48StringData* m_pruData;

    BBBPru* m_pru0;
    BBB48StringData* m_pru0Data;

    int m_testCycle = -1;
    int m_testType = 0;
    float m_testPercent = 0.0f;
    PixelStringTestPorts m_testPorts; // the ports the test lights
    std::list<std::string> m_autoCreatedModelNames;

    // Falcon V4 (send-only) smart receiver support: the chains, and the
    // m_strings index of each chain's first port.  The config packet rides
    // in each FrameData's falconPacketLanes, appended to the frame and sent
    // by the firmware every twelfth frame.
    class FalconV5Support* falconV5Support = nullptr;
    std::vector<int> m_falconChainHeads;
    bool m_sendFalconPacket = false;

    void prepData(FrameData& d, unsigned char* channelData);
    void sendData(FrameData& d, uint32_t* dptr, bool force = false);
    void createOutputLengths(FrameData& d, const std::string& pfx, std::vector<std::string>& args);
    void groupFalconV4Chains();
    void setupFalconV4Lanes(FrameData& d, const std::vector<std::array<uint8_t, 64>>& packets,
                            Json::Value& root, std::vector<std::string>& args);
    void setupFalconV4Support(Json::Value& root, std::vector<std::string>& args1, std::vector<std::string>& args0);
};
