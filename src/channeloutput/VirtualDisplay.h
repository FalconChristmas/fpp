#pragma once

#include <mutex>
#include <utility>
#include <vector>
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

#include "VirtualDisplayBase.h"
#include "fpp-json-fwd.h"
#include "overlays/PixelOverlayModel.h"

class VirtualDisplayOutput : public VirtualDisplayBaseOutput {
public:
    VirtualDisplayOutput(unsigned int startChannel, unsigned int channelCount);
    virtual ~VirtualDisplayOutput();

    virtual int Init(Json::Value config) override;
    virtual int Close(void) override;

    virtual int SendData(unsigned char* channelData) override;

private:
    void InitPixelShape();

    std::string m_modelName;
    // The x,y offsets around a pixel's position that are lit for it: a circle,
    // or just (0,0) when m_pixelSize is below 4.  Built once by Init().
    std::vector<std::pair<int, int>> m_pixelShape;
    bool modelCreated = false;
    // Followed through a model listener under m_modelLock: an auto-created
    // model belongs to another output, which deletes and re-creates it when
    // its config reloads.
    PixelOverlayModel* m_model = nullptr;
    std::mutex m_modelLock;
    std::string m_modelListenerName;
};
