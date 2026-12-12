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

#include <netinet/in.h>
#include "fpp-json-fwd.h"
#include <sys/uio.h>
#include <vector>

#include "UDPOutput.h"

#define ARTNET_HEADER_LENGTH 18

class ArtNetOutputData : public UDPOutputData {
public:
    explicit ArtNetOutputData(const Json::Value& config);
    virtual ~ArtNetOutputData();

    virtual bool IsPingable() override;

    virtual void PrepareData(unsigned char* channelData, UDPOutputMessages& msgs) override;
    virtual void PostPrepareData(unsigned char* channelData, UDPOutputMessages& msgs) override;

    virtual void DumpConfig() override;
    virtual void GetRequiredChannelRange(int& min, int& max) override;

    virtual const std::string& GetOutputTypeString() const override;
    virtual void FrameSent() override;

    int universe;
    int universeCount;
    int priority;
    char sequenceNumber;
    // what sequenceNumber becomes once the prepared frame is sent (FrameSent())
    char pendingSequenceNumber = 1;
    bool sequencePending = false;
    // send an ArtSync broadcast after each frame; set from the universes
    // output's "artNetSync" (off unless the user turns it on)
    bool sendSync = false;
    // unicast from the ArtNet port (type 3) goes out on a socket of its own
    // per controller, bound to the ArtNet port (CreateArtNetSendSocket), and
    // is paced like any unicast; set by UDPOutput where that is supported
    bool perDestSocket = false;

    sockaddr_in anAddress;

    std::vector<struct iovec> anIovecs;
    std::vector<unsigned char*> anHeaders;
};
