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

#include "fpp-json.h"

#include "../common.h"
#include "../log.h"

#include "FBMatrix.h"
#include "ChannelOutputSetup.h"
#include "overlays/PixelOverlay.h"
#include "overlays/PixelOverlayModelSub.h"

#include "../Plugin.h"

class FBMatrixPlugin : public FPPPlugins::Plugin, public FPPPlugins::ChannelOutputPlugin {
public:
    FBMatrixPlugin() :
        FPPPlugins::Plugin("FBMatrix") {
    }
    virtual ChannelOutput* createChannelOutput(unsigned int startChannel, unsigned int channelCount) override {
        return new FBMatrixOutput(startChannel, channelCount);
    }
};

extern "C" {
FPPPlugins::Plugin* createPlugin() {
    return new FBMatrixPlugin();
}
}

/*
 *
 */
FBMatrixOutput::FBMatrixOutput(unsigned int startChannel,
                               unsigned int channelCount) :
    ChannelOutput(startChannel, channelCount) {
    LogDebug(VB_CHANNELOUT, "FBMatrixOutput::FBMatrixOutput(%u, %u)\n",
             startChannel, channelCount);
}

/*
 *
 */
FBMatrixOutput::~FBMatrixOutput() {
    LogDebug(VB_CHANNELOUT, "FBMatrixOutput::~FBMatrixOutput()\n");

    // Close() normally does this, but Init() can return failure after the
    // listener is registered, and a failed output is deleted without a Close().
    // A listener left pointing at a freed FBMatrixOutput is the very bug this
    // is here to prevent, one level up.
    if (!m_modelListenerName.empty()) {
        PixelOverlayManager::INSTANCE.removeModelListener(modelName, m_modelListenerName);
        m_modelListenerName.clear();
    }

    if (buffer)
        delete[] buffer;
}

int FBMatrixOutput::Init(Json::Value config) {
    LogDebug(VB_CHANNELOUT, "FBMatrixOutput::Init()\n");

    if (config.isMember("modelName"))
        modelName = config["modelName"].asString();

    LogDebug(VB_CHANNELOUT, "FBMatrix::Init: modelName='%s', empty=%d\n", modelName.c_str(), modelName == "");

    if (modelName == "") {
        int width = 0;
        int height = 0;
        std::string device;

        if ((config.isMember("width")) &&
            (config.isMember("height")) &&
            (config.isMember("device"))) {
            width = config["width"].asInt();
            height = config["height"].asInt();
            device = config["device"].asString();

            replaceStart(device, "/dev/");
            modelName = "FB - ";
            modelName += device;

            LogDebug(VB_CHANNELOUT, "FBMatrix: Checking for existing model '%s', hasModel=%d\n",
                     modelName.c_str(), PixelOverlayManager::INSTANCE.getModel(modelName) != nullptr);

            // Delete existing model if it exists, so we can recreate with PixelSize
            if (PixelOverlayManager::INSTANCE.getModel(modelName)) {
                LogDebug(VB_CHANNELOUT, "FBMatrix: Removing existing model '%s' to recreate with PixelSize\n", modelName.c_str());
                PixelOverlayManager::INSTANCE.removeAutoOverlayModel(modelName);
            }

            if (width && height && (device != "")) {
                Json::Value val;
                val["Name"] = modelName;
                val["Type"] = "FB";
                val["Width"] = width;
                val["Height"] = height;
                val["Device"] = device;
                val["autoCreated"] = true;
                
                // Pass through pixelSize if specified in config
                if (config.isMember("pixelSize")) {
                    int ps = config["pixelSize"].asInt();
                    val["PixelSize"] = ps;
                    LogDebug(VB_CHANNELOUT, "FBMatrix: Setting PixelSize=%d for model '%s'\n", ps, modelName.c_str());
                } else {
                    LogDebug(VB_CHANNELOUT, "FBMatrix: No pixelSize in config for model '%s'\n", modelName.c_str());
                }

                PixelOverlayManager::INSTANCE.addModel(val);
                OverlayModelsChanged();
                m_autoCreatedFBModelName = modelName;
            } else {
                LogErr(VB_CHANNELOUT, "Empty Pixel Overlay Model name\n");
                AddOutputConfigWarning(35, "VirtualMatrix: Empty Pixel Overlay Model name");
                return 0;
            }
        } else {
            LogErr(VB_CHANNELOUT, "Empty Pixel Overlay Model name\n");
            AddOutputConfigWarning(35, "VirtualMatrix: Empty Pixel Overlay Model name");
            return 0;
        }
    }

    // Track the model rather than caching a bare pointer: an auto-created FB
    // model is destroyed by removeAutoOverlayModel() whenever the outputs are
    // reloaded, and the channel output thread can be inside PrepData()/
    // SendData() at that moment.
    m_modelListenerName = "FBMatrix" + std::to_string((uintptr_t)this);
    PixelOverlayManager::INSTANCE.addModelListener(modelName, m_modelListenerName,
        [this](PixelOverlayModel* m) {
            std::lock_guard<std::mutex> lock(m_modelLock);
            // buffer is sized for the model we saw in Init(), and SendData()
            // hands it to model->setData(), which copies the *model's*
            // width * height worth of bytes out of it.  A model re-created
            // under the same name with other dimensions (a second
            // VirtualMatrix on the same device, whose Init() replaces
            // "FB - <device>") would turn that into a heap over-read, so only
            // follow a replacement that still matches this output.
            if (m && (m->getWidth() != width || m->getHeight() != height)) {
                LogWarn(VB_CHANNELOUT, "FBMatrix: model '%s' is now %dx%d, this output is %dx%d; detaching\n",
                        modelName.c_str(), m->getWidth(), m->getHeight(), width, height);
                m = nullptr;
            }
            model = m;
        });
    model = PixelOverlayManager::INSTANCE.getModel(modelName);

    if (!model) {
        LogErr(VB_CHANNELOUT, "Invalid Pixel Overlay Model: '%s'\n", modelName.c_str());
        AddOutputConfigWarning(35, "VirtualMatrix: Invalid Pixel Overlay Model: " + modelName);
        return 0;
    }

    // A submodel draws through its parent, and only a framebuffer draws from
    // SendData(): any other parent, or a grid submodel (which scatters to
    // channels), would write sequence channels after the outputs ahead of
    // this one had sent them.  A parent not loaded yet is checked when it
    // arrives (PixelOverlayModelSub::readyForPassThrough()).
    if (model->getType() == "Sub") {
        std::string why;
        PixelOverlayModel* root = model;
        for (int depth = 0; root && root->getType() == "Sub"; depth++) {
            PixelOverlayModelSub* s = static_cast<PixelOverlayModelSub*>(root);
            if (s->isGridMode()) {
                why = "is an xLights submodel, which a Virtual Matrix cannot draw";
                break;
            }
            if (depth >= 16) {
                why = "has a parent chain that leads back to it";
                break;
            }
            root = PixelOverlayManager::INSTANCE.getModel(s->getParentName());
        }
        if (why.empty() && root && root->getType() != "FB") {
            why = "is a submodel of '" + root->getName() + "', which is not a framebuffer";
        }
        if (!why.empty()) {
            LogErr(VB_CHANNELOUT, "Pixel Overlay Model '%s' %s\n", modelName.c_str(), why.c_str());
            AddOutputConfigWarning(35, "VirtualMatrix: model " + modelName + " " + why);
            model = nullptr;
            return 0;
        }
    }

    // buffer is 3 byte RGB and SendData() hands it to setData(), which reads
    // the model's own bytes per pixel (4 for an RGBW submodel)
    if (model->getBytesPerPixel() != 3) {
        LogErr(VB_CHANNELOUT, "Pixel Overlay Model '%s' is not RGB\n", modelName.c_str());
        AddOutputConfigWarning(35, "VirtualMatrix: model " + modelName + " is not an RGB model");
        model = nullptr;
        return 0;
    }

    width = model->getWidth();
    height = model->getHeight();

    // Calculate channel count from the model size
    m_channelCount = width * height * 3;

    inverted = config["invert"].asInt();
    flipHorizontal = config["flipHorizontal"].asInt();

    if (m_channelCount != (width * height * 3)) {
        LogErr(VB_CHANNELOUT, "Error, channel count is incorrect\n");
        AddOutputConfigWarning(35, "VirtualMatrix: Invalid Pixel Overlay Model: " + modelName);
        return 0;
    }

    buffer = new unsigned char[width * height * 3];

    if (PixelOverlayManager::INSTANCE.isAutoCreatePixelOverlayModels()) {
        std::string dd = "VirtualMatrix";
        if (config.isMember("description")) {
            dd = config["description"].asString();
        }
        std::string desc = dd;
        int count = 0;
        while (PixelOverlayManager::INSTANCE.getModel(desc) != nullptr) {
            count++;
            desc = dd + "-" + std::to_string(count);
        }
        PixelOverlayManager::INSTANCE.addAutoOverlayModel(desc,
                                                          m_startChannel, m_channelCount, 3,
                                                          "H", "TL",
                                                          height, 1);
        m_autoCreatedModelName = desc;
    }
    return ChannelOutput::Init(config);
}

/*
 *
 */
int FBMatrixOutput::Close(void) {
    LogDebug(VB_CHANNELOUT, "FBMatrixOutput::Close()\n");
    if (!m_modelListenerName.empty()) {
        PixelOverlayManager::INSTANCE.removeModelListener(modelName, m_modelListenerName);
        m_modelListenerName.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_modelLock);
        model = nullptr;
    }
    if (!m_autoCreatedModelName.empty()) {
        PixelOverlayManager::INSTANCE.removeAutoOverlayModel(m_autoCreatedModelName);
    }
    if (!m_autoCreatedFBModelName.empty()) {
        PixelOverlayManager::INSTANCE.removeAutoOverlayModel(m_autoCreatedFBModelName);
    }
    return ChannelOutput::Close();
}

void FBMatrixOutput::PrepData(unsigned char* channelData) {
    std::lock_guard<std::mutex> lock(m_modelLock);
    if (!model || !buffer) {
        return;
    }
    channelData += m_startChannel;

    LogExcess(VB_CHANNELOUT, "FBMatrixOutput::SendData(%p)\n",
              channelData);

    int stride = width * 3;

    for (int y = 0; y < height; y++) {
        unsigned char* src = channelData + (y * stride);
        // Vertical flip: write source row y into the mirrored destination row
        int dstRow = inverted ? (height - 1 - y) : y;
        unsigned char* dst = buffer + (dstRow * stride);

        if (flipHorizontal) {
            // Horizontal flip: reverse the pixel order within the row
            unsigned char* sp = src;
            unsigned char* dp = dst + ((width - 1) * 3);
            for (int x = 0; x < width; x++) {
                dp[0] = sp[0];
                dp[1] = sp[1];
                dp[2] = sp[2];
                sp += 3;
                dp -= 3;
            }
        } else {
            memcpy(dst, src, stride);
        }
    }
}

int FBMatrixOutput::SendData(unsigned char* channelData) {
    std::lock_guard<std::mutex> lock(m_modelLock);
    if (!model || !buffer) {
        return m_channelCount;
    }
    if (model->getState() == 0) {
        // Pass-through mode: the model isn't being driven by an active
        // overlay/effect, so push the current sequence channels into it
        // and draw to the framebuffer right here.
        model->setData(buffer);
        // doOverlay() takes the whole sequence buffer: a submodel's parent
        // writes at its own absolute channels, and channelData here is this
        // output's slice, starting m_startChannel in.  (A framebuffer model
        // ignores the argument and draws its own data.)  A submodel only
        // once its parent, found since Init() or re-created, is a framebuffer.
        PixelOverlayModelSub* sub = dynamic_cast<PixelOverlayModelSub*>(model);
        if (!sub || sub->readyForPassThrough()) {
            model->doOverlay(channelData - m_startChannel);
        }
    }
    // else: the model is acting as an overlay (e.g., a Pixel Overlay
    // effect is writing into channelData via flushOverlayBuffer). Don't
    // call setData here — that would overwrite the effect's data with
    // m_seqData every frame and leave the framebuffer mostly black.
    // doOverlays() in ProcessSequenceData() drives the framebuffer in
    // that case via PixelOverlayModelFB::doOverlay().
    return m_channelCount;
}

void FBMatrixOutput::GetRequiredChannelRanges(const std::function<void(int, int)>& addRange) {
    addRange(m_startChannel, m_startChannel + (width * height * 3) - 1);
}

/*
 *
 */
void FBMatrixOutput::DumpConfig(void) {
    LogDebug(VB_CHANNELOUT, "VirtualMatrixOutput::DumpConfig()\n");
    LogDebug(VB_CHANNELOUT, "    model  : %s\n", modelName.c_str());
    LogDebug(VB_CHANNELOUT, "    width  : %d\n", width);
    LogDebug(VB_CHANNELOUT, "    height : %d\n", height);
    LogDebug(VB_CHANNELOUT, "    flipV  : %d\n", inverted);
    LogDebug(VB_CHANNELOUT, "    flipH  : %d\n", flipHorizontal);
}
