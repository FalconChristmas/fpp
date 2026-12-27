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

#include <Magick++/Blob.h>
#include <Magick++/Color.h>
#include <Magick++/Geometry.h>
#include <Magick++/Image.h>
#include <Magick++/Include.h>
#include <Magick++/TypeMetric.h>
#include <magick/image.h>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <climits> // INT_MAX bounds the Bars effect args
#include <atomic>
#include <cmath> // std::ceil/std::lround in the image scaling helpers
#include <cstdint>
#include <cstdlib>
#include <list>
#include <map>
#include <string.h>
#include <string>
#include <utility>
#include <vector>

#include "../Warnings.h"
#include "../commands/Commands.h"
#include "../common.h"
#include "../log.h"
#include "../settings.h" // FPP_DIR_IMAGE for the Image effect

#include "PixelOverlay.h"
#include "PixelOverlayModel.h"
#include "TextColorizer.h"
#include "WLEDEffects.h"

#include "PixelOverlayEffects.h"

// Map the long-form scroll directions used in the UI onto the short codes
// ImageMovementEffect understands.  Shared by the Text and Image effects.
static const std::string MapOverlayPosition(const std::string& p) {
    if (p == "Center") {
        return p;
    } else if (p == "Right to Left" || p == "R2L") {
        return "R2L";
    } else if (p == "Left to Right" || p == "L2R") {
        return "L2R";
    } else if (p == "Bottom to Top" || p == "B2T") {
        return "B2T";
    } else if (p == "Top to Bottom" || p == "T2B") {
        return "T2B";
    }
    return "Center";
}

bool IsOverlayImageFile(const std::string& path) {
    static const char* const IMAGE_EXTENSIONS[] = {
        ".bmp", ".gif", ".jpeg", ".jpg", ".png", ".ppm", ".tga", ".tif", ".tiff", ".webp"
    };
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return false;
    }
    std::string ext = std::filesystem::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    for (const char* known : IMAGE_EXTENSIONS) {
        if (ext == known) {
            return true;
        }
    }
    return false;
}

void ScaleOverlayImage(Magick::Image& image, int w, int h, const std::string& mode) {
    if (w <= 0 || h <= 0 || image.columns() == 0 || image.rows() == 0) {
        return;
    }
    image.modifyImage();

    if (mode == "Stretch") {
        // aspect(true) is Magick's '!' flag: resize to exactly this geometry
        // rather than fitting inside it.
        Magick::Geometry g(w, h);
        g.aspect(true);
        image.resize(g);
        return;
    }

    if (mode == "Crop to Fill") {
        // Cover the box: the larger of the two scale factors is the one that
        // leaves no gap on either axis.  The overflow is then cropped centred.
        double sx = (double)w / (double)image.columns();
        double sy = (double)h / (double)image.rows();
        double s = std::max(sx, sy);
        Magick::Geometry g((size_t)std::ceil(image.columns() * s),
                           (size_t)std::ceil(image.rows() * s));
        g.aspect(true);
        image.resize(g);

        int xoff = ((int)image.columns() - w) / 2;
        int yoff = ((int)image.rows() - h) / 2;
        image.crop(Magick::Geometry(w, h, xoff < 0 ? 0 : xoff, yoff < 0 ? 0 : yoff));
        return;
    }

    if (mode != "Scale to Fit") {
        return; // "None" or unrecognized - leave the image alone
    }

    // Resize to slightly larger since trying to get exact can leave us off by
    // one pixel.  Going slightly larger lets us crop to exact size below.
    image.resize(Magick::Geometry(w + 4, h + 4, 0, 0));

    int cols = image.columns();
    int rows = image.rows();

    if (cols < w) // center horizontally
    {
        int diff = w - cols;

        image.borderColor(Magick::Color("black"));
        image.border(Magick::Geometry(diff / 2 + 1, 1, 0, 0));
    } else if (rows < h) // center vertically
    {
        int diff = h - rows;

        image.borderColor(Magick::Color("black"));
        image.border(Magick::Geometry(1, diff / 2 + 1, 0, 0));
    }

    image.crop(Magick::Geometry(w, h, 1, 1));
}

// Preserve aspect while matching the axis the image is NOT scrolling along, so
// a scrolling banner fills the model's height (or width) and runs off the ends.
static void scaleToCrossAxis(Magick::Image& image, int w, int h, bool horizontal) {
    if (image.columns() == 0 || image.rows() == 0) {
        return;
    }
    int nw, nh;
    if (horizontal) {
        nh = h;
        nw = (int)std::lround((double)image.columns() * h / (double)image.rows());
    } else {
        nw = w;
        nh = (int)std::lround((double)image.rows() * w / (double)image.columns());
    }
    nw = std::max(nw, 1);
    nh = std::max(nh, 1);

    image.modifyImage();
    Magick::Geometry g(nw, nh);
    g.aspect(true);
    image.resize(g);
}

// Extract an image into a freshly malloc'd RGB (3 bytes/pixel) buffer sized
// columns*rows*3.  The caller owns the buffer; ImageMovementEffect frees the
// one it is handed.  Returns nullptr on allocation/pixel-cache failure.
static uint8_t* imageToRGBBuffer(Magick::Image& image) {
    image.modifyImage();

    int cols = image.columns();
    int rows = image.rows();
    if (cols <= 0 || rows <= 0) {
        return nullptr;
    }

    const MagickLib::PixelPacket* pixel_cache = image.getConstPixels(0, 0, cols, rows);
    if (!pixel_cache) {
        return nullptr;
    }

    uint8_t* newData = (uint8_t*)malloc((size_t)cols * rows * 3);
    if (!newData) {
        return nullptr;
    }

    for (int yi = 0; yi < rows; yi++) {
        int idx = yi * cols;
        int nidx = yi * cols * 3;

        for (int xi = 0; xi < cols; xi++) {
            const MagickLib::PixelPacket* ptr2 = &pixel_cache[idx + xi];
            uint8_t* np = &newData[nidx + (xi * 3)];

            float r = Magick::Color::scaleQuantumToDouble(ptr2->red);
            float g = Magick::Color::scaleQuantumToDouble(ptr2->green);
            float b = Magick::Color::scaleQuantumToDouble(ptr2->blue);
            r *= 255;
            g *= 255;
            b *= 255;
            np[0] = r;
            np[1] = g;
            np[2] = b;
        }
    }
    return newData;
}

// Push a full model-sized RGB frame at the model, expanding to RGBW first if
// the model wants more than 3 bytes per pixel.
static void setModelDataFromRGB(PixelOverlayModel* m, const uint8_t* rgb) {
    int bpp = m->getBytesPerPixel();
    if (bpp == 3) {
        m->setData(rgb);
        return;
    }
    int pixels = m->getWidth() * m->getHeight();
    std::vector<uint8_t> expanded((size_t)pixels * bpp, 0);
    for (int p = 0; p < pixels; p++) {
        expanded[p * bpp] = rgb[p * 3];
        expanded[p * bpp + 1] = rgb[p * 3 + 1];
        expanded[p * bpp + 2] = rgb[p * 3 + 2];
    }
    m->setData(expanded.data());
}

bool DrawEncodedImageOnModel(PixelOverlayModel* m, const void* data, size_t len,
                             const std::string& scaling, int boxW, int boxH,
                             int xOffset, int yOffset, bool center,
                             const PixelOverlayState& st, bool toOverlayBuffer,
                             std::string& err) {
    if (!m || !data || len == 0) {
        err = "empty image body";
        return false;
    }

    Magick::Image image;
    try {
        image.quiet(true); // squelch warning exceptions
        Magick::Blob blob(data, len);
        image.read(blob);
        image.autoOrient();
        image.type(Magick::TrueColorType);
        image.depth(8);
        ScaleOverlayImage(image, boxW, boxH, scaling);
    } catch (Magick::Exception& error_) {
        err = std::string("could not decode image: ") + error_.what();
        return false;
    } catch (const std::exception& ex) {
        // Not everything thrown here is a Magick::Exception (std::bad_alloc,
        // for one), and an escape would unwind through the HTTP handler while
        // it holds the models lock.
        err = std::string("could not decode image: ") + ex.what();
        return false;
    }

    int cols = image.columns();
    int rows = image.rows();
    uint8_t* rgb = imageToRGBBuffer(image);
    if (!rgb) {
        err = "could not read pixels from the decoded image";
        return false;
    }

    int x = xOffset;
    int y = yOffset;
    if (center) {
        x += (boxW - cols) / 2;
        y += (boxH - rows) / 2;
    }

    bool ok = toOverlayBuffer ? m->blitOverlayBuffer(rgb, cols, rows, 3, x, y)
                              : m->blitData(rgb, cols, rows, 3, x, y, st);
    free(rgb);
    if (!ok) {
        err = "the image landed entirely outside the model";
    }
    return ok;
}

static uint32_t applyColorPct(uint32_t c, float pct) {
    uint32_t r = (c >> 16) & 0xFF;
    uint32_t g = (c >> 8) & 0xFF;
    uint32_t b = c & 0xFF;

    float t = r;
    t *= pct;
    r = (int)t;
    t = g;
    t *= pct;
    g = (int)t;
    t = b;
    t *= pct;
    b = (int)t;
    return (r << 16) + (g << 8) + b;
}

class StopRunningEffect : public RunningEffect {
public:
    StopRunningEffect(PixelOverlayModel* m, const std::string& n, bool ad) :
        RunningEffect(m),
        effectName(n),
        autoDisable(ad) {
    }
    StopRunningEffect(PixelOverlayModel* m, const std::string& n, const std::string& ad) :
        RunningEffect(m),
        effectName(n),
        autoDisable(false) {
        PixelOverlayState st(ad);
        if (st.getState() != PixelOverlayState::PixelState::Disabled) {
            autoDisable = true;
        }
    }
    const std::string& name() const override {
        return effectName;
    }
    virtual int32_t update() override {
        model->clearOverlayBuffer();
        model->flushOverlayBuffer();
        if (stopped) {
            if (autoDisable) {
                model->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
            }
            return EFFECT_DONE;
        }
        stopped = true;
        return EFFECT_AFTER_NEXT_OUTPUT;
    }
    bool stopped = false;
    std::string effectName;
    bool autoDisable;
};

class ColorFadeEffect : public PixelOverlayEffect {
public:
    ColorFadeEffect() :
        PixelOverlayEffect("Color Fade") {
        args.push_back(CommandArg("Color", "color", "Color").setDefaultValue("#FF0000"));
        args.push_back(CommandArg("fadeIn", "int", "Fade In MS").setRange(0, 10000));
        args.push_back(CommandArg("fadeOut", "int", "Fade Out MS").setRange(0, 10000));
    }

    class CFRunningEffect : public RunningEffect {
    public:
        CFRunningEffect(PixelOverlayModel* m, const std::string& ae, const std::vector<std::string>& args) :
            RunningEffect(m),
            autoEnable(false) {
            color = PixelOverlayManager::mapColor(args[0]);
            // Neither declares a default, so a caller that doesn't set them
            // (the WLED API, a preset saved without them) sends "", which
            // std::stol threw on.  Unset or unreadable is no fade.
            fadeIn = (int)std::clamp(std::strtol(args[1].c_str(), nullptr, 10), 0L, 3600000L);
            fadeOut = (int)std::clamp(std::strtol(args[2].c_str(), nullptr, 10), 0L, 3600000L);

            PixelOverlayState st(ae);
            if (st.getState() != PixelOverlayState::PixelState::Disabled) {
                autoEnable = true;
                model->setState(st);
            }
            startTime = GetMonotonicTimeMS();
            done = false;
            if (fadeIn == 0) {
                fill(color);
            } else {
                fill(0);
            }
        }
        const std::string& name() const override {
            static std::string NAME = "Color Fade";
            return NAME;
        }
        virtual void toJson(Json::Value& v) const override {
            v["name"] = name();
            v["color"] = color;
            v["fadeIn"] = fadeIn;
            v["fadeOut"] = fadeOut;
        };

        void fill(uint32_t c) {
            model->fill((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
        }
        virtual int32_t update() override {
            long long nowTime = GetMonotonicTimeMS();
            nowTime -= startTime;

            if (nowTime < fadeIn) {
                // fading in
                float f = nowTime;
                f /= fadeIn;
                uint32_t c = applyColorPct(color, f);
                fill(c);
            } else if ((nowTime >= fadeIn) && (nowTime <= (fadeIn + fadeOut))) {
                // fading out
                nowTime -= fadeIn;
                float f = nowTime;
                f /= fadeOut;
                f = 1.0f - f;
                uint32_t c = applyColorPct(color, f);
                fill(c);
            } else if (!done && autoEnable) {
                // end
                if (!fadeOut) {
                    fill(color);
                } else {
                    fill(0x000000);
                }
                done = true;
                return EFFECT_AFTER_NEXT_OUTPUT;
            } else {
                if (autoEnable) {
                    model->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
                } else if (!fadeOut) {
                    fill(color);
                } else {
                    fill(0x000000);
                }
                return 0;
            }
            return 25;
        }
        uint32_t color = 0xFFFFFF;
        long long startTime = 0;
        int fadeIn = 0;
        int fadeOut = 0;
        bool autoEnable;
        bool done;
    };

    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        if (args.size() != 3) {
            LogInfo(VB_CHANNELOUT, "ColorFadeEffect: not enough args\n");
            return false;
        }
        CFRunningEffect* re = new CFRunningEffect(model, autoEnable, args);
        model->setRunningEffect(re, 1);
        return true;
    }
};

class BarsEffect : public PixelOverlayEffect {
public:
    BarsEffect() :
        PixelOverlayEffect("Bars") {
        args.push_back(CommandArg("Direction", "string", "Direction").setContentList({ "Up", "Down", "Left", "Right" }));
        args.push_back(CommandArg("time", "int", "Time (ms)").setRange(1, 60000).setDefaultValue("2000"));
        args.push_back(CommandArg("iterations", "range", "Iterations").setRange(1, 30).setDefaultValue("1"));
        args.push_back(CommandArg("colorRep", "range", "Color Rep.").setRange(1, 5).setDefaultValue("1"));
        args.push_back(CommandArg("colors", "range", "Num Colors").setRange(1, 5).setDefaultValue("3"));
        args.push_back(CommandArg("Color1", "color", "Color 1").setDefaultValue("#FF0000"));
        args.push_back(CommandArg("Color2", "color", "Color 2").setDefaultValue("#00FF00"));
        args.push_back(CommandArg("Color3", "color", "Color 3").setDefaultValue("#0000FF"));
        args.push_back(CommandArg("Color4", "color", "Color 4").setDefaultValue("#FFFFFF"));
        args.push_back(CommandArg("Color5", "color", "Color 5").setDefaultValue("#000000"));
    }
    class BarsRunningEffect : public RunningEffect {
    public:
        BarsRunningEffect(PixelOverlayModel* m, const std::string& ae, const std::vector<std::string>& args) :
            RunningEffect(m),
            autoEnable(false) {
            if (args[0] == "Up") {
                direction = DirectionEnum::UP;
            } else if (args[0] == "Down") {
                direction = DirectionEnum::DOWN;
            } else if (args[0] == "Right") {
                direction = DirectionEnum::RIGHT;
            } else {
                direction = DirectionEnum::LEFT;
            }
            // Every numeric arg is held to what update()/apply() can survive;
            // the UI's ranges are not enforced for API, MQTT or preset callers.
            // duration 0 made the position NaN and indexed `colors` with it,
            // a huge iterations count made the subtract-one wrap loop spin
            // forever (f -= 1 is a no-op past 2^24) with effectLock held, and
            // numColors 0 left `colors` empty for apply() to index.
            static const char* DEFAULT_COLORS[MAX_COLORS] = { "#FF0000", "#00FF00", "#0000FF", "#FFFFFF", "#000000" };
            duration = std::clamp(argToLong(args, 1, 2000), 1L, (long)INT_MAX);
            iterations = std::clamp(argToLong(args, 2, 1), 1L, (long)INT_MAX);
            int colorRep = std::clamp(argToLong(args, 3, 1), 1L, (long)MAX_COLOR_REP);
            int numColors = std::clamp(argToLong(args, 4, 3), 1L, (long)MAX_COLORS);
            while (colorRep) {
                for (int x = 0; x < numColors; x++) {
                    size_t i = 5 + x;
                    colors.push_back(PixelOverlayManager::mapColor(i < args.size() ? args[i] : DEFAULT_COLORS[x]));
                }
                colorRep--;
            }
            PixelOverlayState st(ae);
            if (st.getState() != PixelOverlayState::PixelState::Disabled) {
                autoEnable = true;
                model->setState(st);
            }
            startTime = GetMonotonicTimeMS();
            done = false;
            apply(0.0f);
        }
        static constexpr int MAX_COLORS = 5;
        static constexpr int MAX_COLOR_REP = 100;
        static long argToLong(const std::vector<std::string>& args, size_t i, long dflt) {
            if (i >= args.size()) {
                return dflt;
            }
            char* end = nullptr;
            long v = strtol(args[i].c_str(), &end, 10);
            return end == args[i].c_str() ? dflt : v;
        }

        const std::string& name() const override {
            static std::string NAME = "Bars";
            return NAME;
        }
        virtual void toJson(Json::Value& v) const override {
            v["name"] = name();
            switch (direction) {
            case DirectionEnum::UP:
                v["direction"] = "Up";
                break;
            case DirectionEnum::DOWN:
                v["direction"] = "Down";
                break;
            case DirectionEnum::LEFT:
                v["direction"] = "Left";
                break;
            case DirectionEnum::RIGHT:
                v["direction"] = "Right";
                break;
            }
            v["duration"] = duration;
            v["iterations"] = iterations;
            v["colors"] = Json::Value(Json::arrayValue);
            for (auto& c : colors) {
                v["colors"].append(c);
            }
        };

        void mapCoords(int m, int l, int w, int h, int& x, int& y) {
            switch (direction) {
            case DirectionEnum::UP:
                y = m;
                x = l;
                break;
            case DirectionEnum::DOWN:
                y = h - m - 1;
                x = l;
                break;
            case DirectionEnum::LEFT:
                y = l;
                x = m;
                break;
            case DirectionEnum::RIGHT:
                y = l;
                x = w - m - 1;
                break;
            default:
                x = y = 0;
            }
        }

        void apply(float pos) {
            int w, h;
            model->getSize(w, h);
            int max = w;
            int len = h;
            if (direction == DirectionEnum::UP || direction == DirectionEnum::DOWN) {
                max = h;
                len = w;
            }
            float numBars = colors.size();
            for (int m = 0; m < max; m++) {
                float f = m;
                f /= max;
                f += pos;
                if (f > 1.0) {
                    f -= 1.0;
                }
                f *= numBars;
                int cIdx = (int)f;
                if (cIdx < 0 || cIdx >= numBars) {
                    cIdx = 0;
                }
                uint32_t color = colors[cIdx];
                int r = (color >> 16) & 0xFF;
                int g = (color >> 8) & 0xFF;
                int b = color & 0xFF;
                for (int l = 0; l < len; l++) {
                    int x, y;
                    mapCoords(m, l, w, h, x, y);
                    model->setPixelValue(x, y, r, g, b);
                }
            }
        }
        virtual int32_t update() override {
            long long nowTime = GetMonotonicTimeMS();
            nowTime -= startTime;
            if (nowTime <= duration) {
                float f = nowTime;
                f /= duration;
                f *= iterations;
                f = std::fmod(f, 1.0f);
                apply(f);
            } else if (!done && autoEnable) {
                // end
                apply(1.0f);
                done = true;
                return EFFECT_AFTER_NEXT_OUTPUT;
            } else {
                if (autoEnable) {
                    model->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
                } else {
                    apply(1.0f);
                }
                return 0;
            }
            return 25;
        }

        enum class DirectionEnum {
            UP,
            DOWN,
            LEFT,
            RIGHT
        } direction;
        long long startTime = 0;
        int iterations;
        int duration;
        std::vector<uint32_t> colors;
        bool autoEnable;
        bool done;
    };

    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        if (args.size() < 5) {
            LogInfo(VB_CHANNELOUT, "Bars Effect: not enough args\n");
            return false;
        }
        BarsRunningEffect* re = new BarsRunningEffect(model, autoEnable, args);
        model->setRunningEffect(re, 1);
        return true;
    }
};

class ImageMovementEffect : public RunningEffect {
public:
    ImageMovementEffect(PixelOverlayModel* m) :
        RunningEffect(m) {
    }

    virtual ~ImageMovementEffect() {
        if (imageData) {
            free(imageData);
        }
    }
    const std::string& name() const override {
        static std::string NAME = "Image";
        return NAME;
    }
    virtual void toJson(Json::Value& v) const override {
        v["name"] = name();
    }
    void copyImageData(int xoff, int yoff) {
        if (imageData) {
            model->clearOverlayBuffer();
            int h, w;
            model->getSize(w, h);
            int bpp = model->getBytesPerPixel();
            uint8_t* overlayBuf = model->getOverlayBuffer();
            if (!overlayBuf) {
                return;
            }
            for (int y = 0; y < imageDataRows; ++y) {
                int ny = yoff + y;
                if (ny < 0 || ny >= h) {
                    continue;
                }

                // imageData is always RGB (3 bytes per pixel)
                uint8_t* src = imageData + (y * imageDataCols * 3);
                uint8_t* dst = overlayBuf + (ny * w * bpp);
                int pixelsToCopy = imageDataCols;

                if (xoff < 0) {
                    src -= xoff * 3;
                    pixelsToCopy += xoff;
                    if (pixelsToCopy >= w)
                        pixelsToCopy = w;
                } else if (xoff > 0) {
                    dst += xoff * bpp;
                    if (pixelsToCopy > (w - xoff))
                        pixelsToCopy = w - xoff;
                } else {
                    if (pixelsToCopy >= w)
                        pixelsToCopy = w;
                }

                if (pixelsToCopy > 0) {
                    if (bpp == 3) {
                        memcpy(dst, src, pixelsToCopy * 3);
                    } else {
                        // Expand RGB source to RGBW destination
                        for (int p = 0; p < pixelsToCopy; p++) {
                            dst[p * bpp] = src[p * 3];
                            dst[p * bpp + 1] = src[p * 3 + 1];
                            dst[p * bpp + 2] = src[p * 3 + 2];
                            if (bpp > 3) {
                                dst[p * bpp + 3] = 0;
                            }
                        }
                    }
                }
            }
            model->flushOverlayBuffer();
        }
    }
    virtual int32_t update() override {
        if (!done) {
            if (endTimeMS && GetMonotonicTimeMS() >= endTimeMS) {
                // Duration expired mid-scroll.  Wipe the partial frame so a
                // timeout leaves the model blank, matching what the static path
                // does, rather than freezing half an image on the display.
                //
                // Return a timed delay rather than EFFECT_AFTER_NEXT_OUTPUT:
                // the completion handshake below itself waits on an output
                // cycle, and returning AFTER_NEXT_OUTPUT here consumes the one
                // our flush just produced, leaving the effect wedged holding
                // the model enabled forever.  This mirrors what the natural
                // scroll-off end does - flush a frame, return a delay.
                done = true;
                model->clearOverlayBuffer();
                model->flushOverlayBuffer();
                return 1000 / std::max(1, speed);
            }
            if (direction == "R2L") {
                --x;
                if (x <= (-imageDataCols)) {
                    done = true;
                }
            } else if (direction == "L2R") {
                ++x;
                if (x >= model->getWidth()) {
                    done = true;
                }
            } else if (direction == "B2T") {
                --y;
                if (y <= (-imageDataRows)) {
                    done = true;
                }
            } else if (direction == "T2B") {
                ++y;
                if (y >= model->getHeight()) {
                    done = true;
                }
            }
            copyImageData(x, y);
            // A UI/command speed of 0 is in range for both the Text and Image
            // effects; dividing by it raised SIGFPE and took fppd down.
            int msDelay = 1000 / std::max(1, speed);
            return msDelay;
        }
        if (disableWhenDone) {
            if (waitingToSetState) {
                model->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
            } else {
                waitingToSetState = true;
                return EFFECT_AFTER_NEXT_OUTPUT;
            }
        }
        return EFFECT_DONE;
    }

    bool done = false;
    bool waitingToSetState = false;
    uint8_t* imageData = nullptr;
    int imageDataRows = 0;
    int imageDataCols = 0;

    std::string direction;
    int x = 0;
    int y = 0;
    int speed = 0;
    bool disableWhenDone = false;

    // Absolute stop time in ms, or 0 to run until the image scrolls off the
    // model.  Only the Image effect sets this; the Text effect leaves it 0 so
    // its long-standing "scroll once, ignore Duration" behaviour is unchanged.
    long long endTimeMS = 0;
};

// ---------------------------------------------------------------------------
// Text colour treatment
//
// The Text effect originally drew its message in one flat fill colour, and it
// still does exactly that whenever ColorMode is "Single" -- the default, and
// what every command, preset, cue and MQTT topic written before these
// arguments existed resolves to.  Any other mode takes a second path: the
// message is rendered ONCE as a white-on-black coverage mask and the colour is
// painted through that mask by TextColorizer.  Keeping the render and the
// colouring apart is what makes an animated mode affordable -- a repaint is one
// pass over the mask, not another trip through the font rasteriser.
// ---------------------------------------------------------------------------

/** Longest line the per-letter bands are measured glyph by glyph. */
static constexpr size_t MAX_MEASURED_GLYPHS = 160;
/** Repaint interval for an animated still (centred) block of text. */
static constexpr int32_t TEXT_COLOR_FRAME_MS = 25;
/** ColorSpeed that means one full palette cycle per second. */
static constexpr double TEXT_COLOR_SPEED_PER_CYCLE = 20.0;

/** Everything the Text effect's colour arguments resolve to. */
struct TextColorSpec {
    TextColor::Mode mode = TextColor::Mode::Single;
    TextColor::Palette palette;
    int colorSpeed = 0; ///< 0 holds a still frame
    uint32_t seed = 0;  ///< fixes the Random modes' shuffle for one application

    /** True when the painted result changes over time, so it needs repainting. */
    bool animated() const {
        return colorSpeed > 0 && TextColor::IsAnimated(mode);
    }
    /** True for the original one-fill-colour path. */
    bool plain() const {
        return mode == TextColor::Mode::Single;
    }
};

/**
 * Animation position for a spec, wrapped into [0, 1).
 *
 * ColorSpeed 20 is one full palette cycle per second, so the argument's 1..100
 * range runs from a slow drift up to five cycles a second.
 */
static double textColorPhase(const TextColorSpec& spec, long long startMS) {
    if (!spec.animated()) {
        return 0.0;
    }
    double cycles = ((double)(GetMonotonicTimeMS() - startMS) / 1000.0) *
                    ((double)spec.colorSpeed / TEXT_COLOR_SPEED_PER_CYCLE);
    return cycles - std::floor(cycles);
}

/**
 * Collapse a rendered RGB frame to an 8-bit coverage mask.  The colour modes
 * draw the glyphs white on black, so the brightest channel IS the coverage the
 * font rasteriser produced, anti-aliased edges included.
 */
static void rgbToCoverageMask(const uint8_t* rgb, size_t pixels, uint8_t* mask) {
    for (size_t i = 0; i < pixels; ++i) {
        const uint8_t* p = rgb + i * 3;
        mask[i] = std::max({ p[0], p[1], p[2] });
    }
}

static Magick::Color magickColor(int r, int g, int b) {
    return Magick::Color(Magick::Color::scaleDoubleToQuantum(r / 255.0),
                         Magick::Color::scaleDoubleToQuantum(g / 255.0),
                         Magick::Color::scaleDoubleToQuantum(b / 255.0));
}

/** Split on newlines, always yielding at least one (possibly empty) line. */
static std::vector<std::string> splitTextLines(const std::string& msg) {
    std::vector<std::string> lines;
    size_t last = 0;
    for (size_t x = 0; x < msg.length(); x++) {
        if (msg[x] == '\n') {
            lines.push_back(msg.substr(last, x - last));
            last = x + 1;
        }
    }
    lines.push_back(msg.substr(last));
    return lines;
}

static bool isTextSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

static std::string trimTextLine(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && isTextSpace(s[b])) {
        ++b;
    }
    while (e > b && isTextSpace(s[e - 1])) {
        --e;
    }
    return s.substr(b, e - b);
}

/** Byte offsets of each UTF-8 character boundary, including 0 and size(). */
static std::vector<size_t> utf8Boundaries(const std::string& s) {
    std::vector<size_t> b;
    b.push_back(0);
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        i = std::min(s.size(), i + len);
        b.push_back(i);
    }
    return b;
}

static bool boundaryIsSpace(const std::string& s, const std::vector<size_t>& bounds, size_t k) {
    return (bounds[k + 1] - bounds[k]) == 1 && isTextSpace(s[bounds[k]]);
}

/**
 * Cumulative text width at every character boundary of `line`.
 *
 * One fontTypeMetrics() call per character is the only way to get this out of
 * GraphicsMagick, so a long line is divided evenly instead: per-letter bands on
 * a hundred-character banner are decorative rather than exact, and a hundred
 * font passes on a Pi are not worth the difference.
 */
static std::vector<double> measurePrefixWidths(Magick::Image& img, const std::string& line,
                                               const std::vector<size_t>& bounds) {
    size_t n = bounds.size() - 1;
    std::vector<double> prefix(n + 1, 0.0);
    if (n == 0) {
        return prefix;
    }
    Magick::TypeMetric tm;
    img.fontTypeMetrics(line, &tm);
    double total = tm.textWidth();

    if (n > MAX_MEASURED_GLYPHS) {
        for (size_t k = 0; k <= n; ++k) {
            prefix[k] = total * (double)k / (double)n;
        }
        return prefix;
    }
    for (size_t k = 1; k < n; ++k) {
        img.fontTypeMetrics(line.substr(0, bounds[k]), &tm);
        prefix[k] = tm.textWidth();
    }
    prefix[n] = total;
    // A prefix that ends in a space measures trimmed, which would run the ramp
    // backwards; forcing it monotonic keeps a span from inverting.
    for (size_t k = 1; k <= n; ++k) {
        prefix[k] = std::max(prefix[k], prefix[k - 1]);
    }
    return prefix;
}

/**
 * Work out the ink box and, for the modes that need them, the span rectangles
 * a Per Letter / Per Word / Per Line mode paints through.
 *
 * Lines and their extents come from the rendered PIXELS rather than the font:
 * runs of rows holding ink are the lines, and each line's first and last lit
 * column bound it.  Only the one thing pixels cannot answer -- where inside a
 * line one letter ends and the next begins -- is measured with font metrics,
 * and even that is rescaled onto the line's real ink extent, so a centring or
 * side-bearing discrepancy cannot walk the bands off the glyphs.
 */
static TextColor::Layout buildTextLayout(const uint8_t* mask, int w, int h,
                                         Magick::Image& img,
                                         const std::vector<std::string>& lines,
                                         TextColor::Mode mode) {
    TextColor::Layout layout;
    if (!TextColor::InkBounds(mask, w, h, layout)) {
        return layout; // nothing rendered; Colorize handles the empty case
    }
    if (!TextColor::NeedsLetterSpans(mode) && !TextColor::NeedsWordSpans(mode) &&
        !TextColor::NeedsLineSpans(mode)) {
        return layout;
    }

    auto runs = TextColor::InkRowRuns(mask, w, h);
    if (runs.empty()) {
        return layout;
    }

    if (TextColor::NeedsLineSpans(mode)) {
        int idx = 0;
        for (const auto& r : runs) {
            layout.spans.push_back({ idx++, layout.x, layout.x + layout.w, r.first, r.second + 1 });
        }
        layout.spanCount = idx;
        return layout;
    }

    // Letters and words have to be matched back to the source line that drew
    // them.  Blank lines contribute no ink, so they are dropped first.
    std::vector<std::string> inked;
    for (const auto& l : lines) {
        std::string t = trimTextLine(l);
        if (!t.empty()) {
            inked.push_back(t);
        }
    }
    if (inked.size() != runs.size()) {
        // Adjacent lines whose ascenders and descenders touch merge into one
        // run.  Rather than guess at the pairing, hand back no spans at all:
        // Colorize paints a gradient instead, which still shows the palette.
        return layout;
    }

    int idx = 0;
    for (size_t li = 0; li < inked.size(); ++li) {
        int y0 = runs[li].first;
        int y1 = runs[li].second + 1;
        int ix0 = 0;
        int ix1 = 0;
        if (!TextColor::InkColumnExtent(mask, w, h, y0, y1, ix0, ix1)) {
            continue;
        }

        const std::string& line = inked[li];
        std::vector<size_t> bounds = utf8Boundaries(line);
        std::vector<double> prefix;
        try {
            prefix = measurePrefixWidths(img, line, bounds);
        } catch (...) {
            // A font that will not report metrics leaves the spans short;
            // Colorize falls back to a gradient rather than painting a partly
            // banded line.
            layout.spans.clear();
            layout.spanCount = 0;
            return layout;
        }
        double total = prefix.back();
        if (total <= 0.0) {
            continue;
        }
        double scale = (double)(ix1 - ix0 + 1) / total;

        size_t nchars = bounds.size() - 1;
        size_t k = 0;
        while (k < nchars) {
            size_t end = k + 1;
            if (TextColor::NeedsWordSpans(mode)) {
                while (end < nchars && !boundaryIsSpace(line, bounds, end)) {
                    ++end;
                }
            }
            // Absorb the following run of spaces so consecutive spans tile with
            // no gap - an anti-aliased edge that bleeds past its own glyph then
            // still lands on a span rather than on the fallback colour.
            size_t ext = end;
            while (ext < nchars && boundaryIsSpace(line, bounds, ext)) {
                ++ext;
            }
            int sx0 = ix0 + (int)std::lround(prefix[k] * scale);
            int sx1 = ix0 + (int)std::lround(prefix[ext] * scale);
            if (sx1 <= sx0) {
                sx1 = sx0 + 1;
            }
            layout.spans.push_back({ idx++, sx0, sx1, y0, y1 });
            k = ext;
        }
    }
    layout.spanCount = std::max(1, idx);
    return layout;
}

/**
 * Repaints a still (Position: Center) block of text through an animated colour
 * mode.  The glyphs never move, so the coverage mask is built once by the
 * effect and every frame after that is a pass over it - no font work and no
 * GraphicsMagick call at all.
 */
class TextColorAnimationEffect : public RunningEffect {
public:
    TextColorAnimationEffect(PixelOverlayModel* m) :
        RunningEffect(m) {
    }
    const std::string& name() const override {
        static std::string NAME = "Text";
        return NAME;
    }
    virtual int32_t update() override {
        if (endTimeMS && GetMonotonicTimeMS() >= endTimeMS) {
            // The same two-step teardown StopRunningEffect performs: blank the
            // model, let one output cycle push that out, and only then drop the
            // state we auto-enabled.
            model->clearOverlayBuffer();
            model->flushOverlayBuffer();
            if (stopped) {
                if (disableWhenDone) {
                    model->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
                }
                return EFFECT_DONE;
            }
            stopped = true;
            return EFFECT_AFTER_NEXT_OUTPUT;
        }
        paint();
        return TEXT_COLOR_FRAME_MS;
    }
    void paint() {
        if (mask.empty() || rgb.size() != mask.size() * 3) {
            return;
        }
        TextColor::Colorize(mask.data(), width, height, layout, spec.mode, spec.palette,
                            textColorPhase(spec, startMS), true, spec.seed, rgb.data());
        setModelDataFromRGB(model, rgb.data());
    }

    std::vector<uint8_t> mask;
    std::vector<uint8_t> rgb;
    TextColor::Layout layout;
    TextColorSpec spec;
    int width = 0;
    int height = 0;
    long long startMS = 0;
    long long endTimeMS = 0;
    bool disableWhenDone = false;
    bool stopped = false;
};

// Whether the effect disables its model when it ends.
static bool disablesModelWhenDone(const RunningEffect* e) {
    if (auto s = dynamic_cast<const StopRunningEffect*>(e)) {
        return s->autoDisable;
    } else if (auto i = dynamic_cast<const ImageMovementEffect*>(e)) {
        return i->disableWhenDone; // the Text effect's scroll too
    } else if (auto t = dynamic_cast<const TextColorAnimationEffect*>(e)) {
        return t->disableWhenDone;
    } else if (auto f = dynamic_cast<const ColorFadeEffect::CFRunningEffect*>(e)) {
        return f->autoEnable;
    } else if (auto b = dynamic_cast<const BarsEffect::BarsRunningEffect*>(e)) {
        return b->autoEnable;
    }
    return WLEDEffect::disablesModelWhenDone(e);
}

// Auto Enable for a Text or Image effect about to take the model over: enables
// a disabled model, and returns whether the effect has to disable it when it
// ends.  That is so for a model it enabled, and for one the effect it replaces
// would have disabled: a second message sent before the first was over found
// the model enabled and left it that way, and an enabled model with nothing on
// it keeps the show off its lights.
//
// The effect lock must be held until the running effect has been replaced, or
// that one could end, and disable the model, in between.
static bool autoEnableModel(PixelOverlayModel* m, const std::string& autoEnable) {
    PixelOverlayState st(autoEnable);
    if (st.getState() == PixelOverlayState::PixelState::Disabled) {
        return false;
    }
    if (m->getState().getState() == PixelOverlayState::PixelState::Disabled) {
        m->setState(st);
        return true;
    }
    return disablesModelWhenDone(m->getRunningEffect());
}

class TextEffect : public PixelOverlayEffect {
public:
    TextEffect() :
        PixelOverlayEffect("Text") {
        args.push_back(CommandArg("Color", "color", "Color").setDefaultValue("#FF0000"));
        args.push_back(CommandArg("Font", "string", "Font").setContentListUrl("api/overlays/fonts", false));
        args.push_back(CommandArg("FontSize", "range", "FontSize").setRange(4, 100).setDefaultValue("18"));
        args.push_back(CommandArg("FontAntiAlias", "bool", "Anti-Aliased").setDefaultValue("false"));
        args.push_back(CommandArg("Position", "string", "Position").setContentList({ "Center", "Right to Left", "Left to Right", "Bottom to Top", "Top to Bottom" }));
        args.push_back(CommandArg("Speed", "range", "Scroll Speed").setRange(0, 200).setDefaultValue("10"));
        args.push_back(CommandArg("Duration", "int", "Duration").setRange(-1, 2000).setDefaultValue("0"));

        // keep text as last argument if possible as the MQTT commands will, by default, use the payload of the mqtt
        // msg as the last argument.  Thus, this allows all of the above to be topic paths, but the text to be
        // sent in the payload
        args.push_back(CommandArg("Text", "string", "Text").setAdjustable());

        // ---- colour treatment -------------------------------------------
        // Deliberately AFTER Text, even though the form reads better with them
        // next to Color.  Effect arguments are positional: every saved preset,
        // playlist entry, cue and MQTT topic naming this effect carries exactly
        // the eight arguments above IN THAT ORDER, and the MQTT convention of
        // putting the message in the payload works by appending it as the last
        // argument of a topic that carried the other seven.  Inserting anything
        // ahead of Text silently re-points all of them.  Appended and optional,
        // they are simply absent for those callers and resolve to "Single",
        // which is the behaviour this effect always had.
        args.push_back(CommandArg("ColorMode", "string", "Color Mode", true)
                           .setContentList(TextColor::ModeNames())
                           .setDefaultValue("Single")
                           .setSection("Color Effects")
                           .setChildren(colorModeChildren())
                           .setHelp("<ul class='mb-0 ps-3 text-start'>"
                                    "<li><b>Single</b>: the whole message in Color.</li>"
                                    "<li><b>Gradient</b>: blend across the text, horizontally, "
                                    "vertically or corner to corner.</li>"
                                    "<li><b>Per Letter / Word / Line</b>: step through the palette, "
                                    "one colour per letter, word or line.</li>"
                                    "<li><b>Random Letter / Word</b>: as above but shuffled.</li>"
                                    "<li><b>Sparkle</b>: glitter the letters with bright flecks.</li>"
                                    "<li><b>Chase</b>: run a bright highlight along the text.</li>"
                                    "</ul>Sparkle and Chase need a Color Speed above 0 to move."));
        args.push_back(CommandArg("Palette", "string", "Palette", true)
                           .setContentList(TextColor::PaletteNames())
                           .setDefaultValue("Custom")
                           .setSection("Color Effects")
                           .setHelp("Where the colours come from. <b>Custom</b> uses Color plus the "
                                    "extra colours below; <b>Rainbow</b> sweeps the whole hue circle; "
                                    "the rest are ready-made sets."));
        args.push_back(CommandArg("NumColors", "range", "Num Colors", true)
                           .setRange(1, 5)
                           .setDefaultValue("2")
                           .setSection("Color Effects")
                           .setHelp("How many colours the Custom palette uses, counting Color as the "
                                    "first. Ignored by the named palettes."));
        args.push_back(CommandArg("Color2", "color", "Color 2", true).setDefaultValue("#0000FF").setSection("Color Effects"));
        args.push_back(CommandArg("Color3", "color", "Color 3", true).setDefaultValue("#00FF00").setSection("Color Effects"));
        args.push_back(CommandArg("Color4", "color", "Color 4", true).setDefaultValue("#FFFF00").setSection("Color Effects"));
        args.push_back(CommandArg("Color5", "color", "Color 5", true).setDefaultValue("#FF00FF").setSection("Color Effects"));
        args.push_back(CommandArg("ColorSpeed", "range", "Color Speed", true)
                           .setRange(0, 100)
                           .setDefaultValue("0")
                           .setSection("Color Effects")
                           .setHelp("How fast the colours move through the text. 0 holds a still "
                                    "frame; 20 is one full pass a second. Scrolling text animates its "
                                    "colours on the scroll's own frame rate, so a very low Scroll "
                                    "Speed also makes the colour change step."));
    }

    /** Which arguments are only worth showing once a colour mode is chosen. */
    static std::map<std::string, std::vector<std::string>> colorModeChildren() {
        static const std::vector<std::string> SHOWN = {
            "Palette", "NumColors", "Color2", "Color3", "Color4", "Color5", "ColorSpeed"
        };
        std::map<std::string, std::vector<std::string>> m;
        for (const auto& n : TextColor::ModeNames()) {
            m[n] = (n == "Single") ? std::vector<std::string>() : SHOWN;
        }
        return m;
    }

    class TextMovementEffect : public ImageMovementEffect {
    public:
        TextMovementEffect(PixelOverlayModel* m) :
            ImageMovementEffect(m) {
        }

        const std::string& name() const override {
            static std::string NAME = "Text";
            return NAME;
        }

        /**
         * Scrolling already re-blits every frame, so an animated colour mode
         * only has to repaint the glyph buffer first.  colorMask is empty for
         * Single (and for a still colour mode), in which case imageData is what
         * doText() painted once and nothing here touches it.
         *
         * Only the part of the message on the model is repainted: the strip
         * is as wide as the whole message, and this runs on every scroll
         * step.  The base update() below moves the text one pixel before it
         * copies, so the window is widened by a pixel each way.  Text off the
         * model keeps stale colours, and is repainted here before it scrolls
         * on.
         */
        virtual int32_t update() override {
            if (imageData && !colorMask.empty() && colorSpec.animated()) {
                int w, h;
                model->getSize(w, h);
                TextColor::ColorizeRegion(colorMask.data(), imageDataCols, imageDataRows, colorLayout,
                                          colorSpec.mode, colorSpec.palette,
                                          textColorPhase(colorSpec, colorStartMS), true,
                                          colorSpec.seed, imageData,
                                          -x - 1, -y - 1, w - x + 1, h - y + 1,
                                          colorSpanScratch);
            }
            return ImageMovementEffect::update();
        }

        std::vector<uint8_t> colorMask;
        TextColor::Layout colorLayout;
        std::vector<int32_t> colorSpanScratch;
        TextColorSpec colorSpec;
        long long colorStartMS = 0;
    };

    // GraphicsMagick throws on a font it cannot load, an allocation it cannot
    // make, and so on. The command dispatcher would catch it now, but not
    // before the model was left auto-enabled with nothing to turn it off.
    void doText(PixelOverlayModel* m,
                const std::string& msg,
                int r, int g, int b,
                const std::string& font,
                int fontSize,
                bool antialias,
                const std::string& position,
                int pixelsPerSecond,
                const std::string& autoEnable,
                int duration,
                const TextColorSpec& colorSpec) {
        const bool wasDisabled = m->getState().getState() == PixelOverlayState::PixelState::Disabled;
        try {
            doTextImpl(m, msg, r, g, b, font, fontSize, antialias, position, pixelsPerSecond,
                       autoEnable, duration, colorSpec);
        } catch (const std::exception& e) {
            LogErr(VB_CHANNELOUT, "Text Overlay Effect - could not render text: %s\n", e.what());
            if (wasDisabled && m->getState().getState() != PixelOverlayState::PixelState::Disabled) {
                m->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
            }
        }
    }
    void doTextImpl(PixelOverlayModel* m,
                    const std::string& msg,
                    int r, int g, int b,
                    const std::string& font,
                    int fontSize,
                    bool antialias,
                    const std::string& position,
                    int pixelsPerSecond,
                    const std::string& autoEnable,
                    int duration,
                    const TextColorSpec& colorSpec) {
        // Normalize a literal "\n" (backslash followed by 'n', as typed into a
        // single-line text field) into a real newline byte so it is treated the
        // same as an actual embedded newline for both sizing and rendering below.
        // A doubled backslash ("\\") escapes to a single literal backslash, so
        // text containing a literal "\n" sequence (e.g. a Windows path like
        // "c:\network") can be entered as "c:\\network" without being split.
        std::string normalizedMsg;
        normalizedMsg.reserve(msg.length());
        for (int x = 0; x < msg.length(); x++) {
            if (msg[x] == '\\' && (x < msg.length() - 1) && msg[x + 1] == 'n') {
                normalizedMsg += '\n';
                x++;
            } else if (msg[x] == '\\' && (x < msg.length() - 1) && msg[x + 1] == '\\') {
                normalizedMsg += '\\';
                x++;
            } else {
                normalizedMsg += msg[x];
            }
        }

        // Owned, so every return and any Magick throw below frees it.
        std::unique_ptr<Magick::Image> image = std::make_unique<Magick::Image>(Magick::Geometry(m->getWidth(), m->getHeight()), Magick::Color("black"));
        image->quiet(true);
        image->depth(8);
        image->font(font);
        image->fontPointsize(fontSize);
        image->antiAlias(antialias);

        std::vector<std::string> lines = splitTextLines(normalizedMsg);
        int maxWid = 0;
        int totalHi = 0;
        // Left holding the LAST line's metrics, which is what the Top to Bottom
        // start position below is measured from.
        Magick::TypeMetric metrics;
        for (const auto& line : lines) {
            image->fontTypeMetrics(line, &metrics);
            maxWid = std::max(maxWid, (int)metrics.textWidth());
            totalHi += (int)metrics.textHeight();
        }

        // Empty text (or text consisting only of newlines) measures as zero width,
        // which would make the scrolling branch below construct an invalid image.
        maxWid = std::max(maxWid, 1);
        totalHi = std::max(totalHi, 1);

        // Single draws straight in its fill colour, exactly as this effect
        // always has; every other mode draws white and is painted afterwards.
        const bool plainColor = colorSpec.plain();
        Magick::Color fill = plainColor ? magickColor(r, g, b) : magickColor(255, 255, 255);

        if (position == "Centered" || position == "Center") {
            image->magick("RGB");
            // one shot, just draw the text and return
            image->fillColor(fill);
            image->antiAlias(antialias);
            image->strokeAntiAlias(antialias);
            image->annotate(normalizedMsg, Magick::CenterGravity);
            Magick::Blob blob;
            image->write(&blob);

            int w = m->getWidth();
            int h = m->getHeight();
            size_t pixels = (size_t)w * h;
            if (blob.length() < pixels * 3) {
                // magick("RGB") + depth(8) should always give exactly this, but
                // everything below reads every byte of it, so short-changing it
                // would be an out-of-bounds read rather than a stretched image.
                LogErr(VB_CHANNELOUT, "Text Overlay Effect - rendered %zu bytes, expected %zu\n",
                       blob.length(), pixels * 3);
                image.reset();
                return;
            }

            // Before anything is drawn: a still frame is written straight to the
            // model, so a repainting Text effect from an earlier run has to go
            // first or it simply paints back over us.
            const bool disableWhenDone = takeOverForStillText(m, autoEnable);

            if (plainColor) {
                setModelDataFromRGB(m, (const uint8_t*)blob.data());
                if (disableWhenDone) {
                    int nd = 25;
                    if (duration > 0) {
                        nd = duration * 1000;
                    }
                    m->setRunningEffect(new StopRunningEffect(m, "Text", disableWhenDone), nd);
                }
                image.reset();
                return;
            }

            std::vector<uint8_t> mask(pixels);
            rgbToCoverageMask((const uint8_t*)blob.data(), pixels, mask.data());
            TextColor::Layout layout = buildTextLayout(mask.data(), w, h, *image, lines, colorSpec.mode);
            image.reset();

            std::vector<uint8_t> rgb(pixels * 3);
            TextColor::Colorize(mask.data(), w, h, layout, colorSpec.mode, colorSpec.palette,
                                0.0, colorSpec.animated(), colorSpec.seed, rgb.data());

            if (!colorSpec.animated()) {
                setModelDataFromRGB(m, rgb.data());
                if (disableWhenDone) {
                    int nd = 25;
                    if (duration > 0) {
                        nd = duration * 1000;
                    }
                    m->setRunningEffect(new StopRunningEffect(m, "Text", disableWhenDone), nd);
                }
                return;
            }

            TextColorAnimationEffect* ef = new TextColorAnimationEffect(m);
            ef->mask = std::move(mask);
            ef->rgb = std::move(rgb);
            ef->layout = std::move(layout);
            ef->spec = colorSpec;
            ef->width = w;
            ef->height = h;
            ef->startMS = GetMonotonicTimeMS();
            ef->disableWhenDone = disableWhenDone;
            // Duration bounds an auto-enabled run only, which is the rule the
            // still centred path has always followed - without auto-enable the
            // text stays up until something else replaces it.
            if (disableWhenDone) {
                ef->endTimeMS = ef->startMS + (duration > 0 ? (long long)duration * 1000 : 25);
            }
            m->setRunningEffect(ef, 1);
        } else {
            image.reset();
            // movement
            // The strip is as wide as the whole message, so its size is the
            // caller's to choose: a long MQTT payload or a huge FontSize asked
            // GraphicsMagick for gigabytes (8 bytes a pixel), more than a
            // BeagleBone has. 4M pixels is a 64-row banner some 65000 wide.
            constexpr int64_t MAX_TEXT_PIXELS = 4 * 1024 * 1024;
            if ((int64_t)maxWid * totalHi > MAX_TEXT_PIXELS) {
                LogErr(VB_CHANNELOUT, "Text Overlay Effect - text renders %dx%d, over the %lld pixel limit; not drawing it\n",
                       maxWid, totalHi, (long long)MAX_TEXT_PIXELS);
                return;
            }
            Magick::Image image2(Magick::Geometry(maxWid, totalHi), Magick::Color("black"));
            image2.quiet(true);
            image2.depth(8);
            image2.font(font);
            image2.fontPointsize(fontSize);
            image2.antiAlias(antialias);

            image2.fillColor(fill);
            image2.antiAlias(antialias);
            image2.strokeAntiAlias(antialias);
            image2.annotate(normalizedMsg, Magick::CenterGravity);

            double y = (m->getHeight() / 2.0) - ((totalHi) / 2.0);
            double x = (m->getWidth() / 2.0) - (maxWid / 2.0);
            if (position == "R2L") {
                x = m->getWidth();
            } else if (position == "L2R") {
                x = -maxWid;
            } else if (position == "B2T") {
                y = m->getHeight();
            } else if (position == "T2B") {
                y = -metrics.ascent();
            }
            uint8_t* newData = imageToRGBBuffer(image2);
            if (!newData) {
                LogErr(VB_CHANNELOUT, "Text Overlay Effect - could not read rendered text pixels\n");
                return;
            }

            int cols = image2.columns();
            int rows = image2.rows();
            std::vector<uint8_t> mask;
            TextColor::Layout layout;
            if (!plainColor) {
                mask.resize((size_t)cols * rows);
                rgbToCoverageMask(newData, mask.size(), mask.data());
                layout = buildTextLayout(mask.data(), cols, rows, image2, lines, colorSpec.mode);
                TextColor::Colorize(mask.data(), cols, rows, layout, colorSpec.mode,
                                    colorSpec.palette, 0.0, colorSpec.animated(),
                                    colorSpec.seed, newData);
                if (!colorSpec.animated()) {
                    // Nothing will repaint, so the mask is dead weight in the
                    // running effect - imageData already holds the final pixels.
                    mask.clear();
                }
            }

            std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
            const bool disableWhenDone = autoEnableModel(m, autoEnable);
            TextMovementEffect* ef = dynamic_cast<TextMovementEffect*>(m->getRunningEffect());
            if (ef == nullptr || ef->done) {
                // One that is done has scrolled off and is only waiting to
                // disable the model.
                ef = new TextMovementEffect(m);
                ef->x = (int)x;
                ef->y = (int)y;
            }
            ef->speed = pixelsPerSecond;
            ef->disableWhenDone = disableWhenDone;
            ef->direction = position;
            // Scroll Speed's range starts at 0, and this is the same SIGFPE
            // ImageMovementEffect::update() already had to guard against - the
            // first tick was being scheduled here, before that guard ever ran.
            int32_t t = 1000 / std::max(1, pixelsPerSecond);
            if (t == 0) {
                t = 1;
            }
            uint8_t* old = ef->imageData;
            ef->imageData = newData;
            ef->imageDataCols = cols;
            ef->imageDataRows = rows;
            ef->colorMask = std::move(mask);
            ef->colorLayout = std::move(layout);
            ef->colorSpec = colorSpec;
            ef->colorStartMS = GetMonotonicTimeMS();
            ef->copyImageData(ef->x, ef->y);
            m->setRunningEffect(ef, t);
            lock.unlock();
            free(old);
        }
    }

    /**
     * Auto Enable for a still, centred message, and drops the effect that
     * would paint over it or disable the model under it.  Returns whether the
     * message has to disable the model when it is over.
     */
    static bool takeOverForStillText(PixelOverlayModel* m, const std::string& autoEnable) {
        std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
        bool disableWhenDone = autoEnableModel(m, autoEnable);
        if (disableWhenDone) {
            m->clearRunningEffect();
        } else {
            retireRunningTextEffect(m);
        }
        return disableWhenDone;
    }

    /**
     * Drop a Text effect that is still REPAINTING, leaving whatever it last
     * drew on the model, so a still centred message is not immediately painted
     * over by a scroll or an animated colour mode left over from an earlier
     * run.
     *
     * A pending StopRunningEffect is deliberately left alone even though it is
     * also named "Text": it is what returns an auto-enabled model to Disabled,
     * and cancelling it would strand the model enabled.  Anything else on the
     * model - an Image scroll, a WLED effect - is likewise left to finish on
     * its own terms.
     */
    static void retireRunningTextEffect(PixelOverlayModel* m) {
        // effectLock is recursive, and clearRunningEffect() takes it the same
        // way setRunningEffect() does, so holding it across the check keeps the
        // decision and the removal atomic.
        std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
        RunningEffect* cur = m->getRunningEffect();
        if (dynamic_cast<TextMovementEffect*>(cur) != nullptr ||
            dynamic_cast<TextColorAnimationEffect*>(cur) != nullptr) {
            m->clearRunningEffect();
        }
    }

    /** args[i] when it was supplied and is not blank, otherwise `dflt`. */
    static std::string argOr(const std::vector<std::string>& args, size_t i, const char* dflt) {
        if (i < args.size() && !args[i].empty()) {
            return args[i];
        }
        return dflt;
    }

    /**
     * The colour arguments can arrive straight off an MQTT topic path or a
     * hand-written preset; a typo falls back to the caller's default rather
     * than mapColor()'s black.
     */
    static uint32_t safeMapColor(const std::string& c, uint32_t dflt) {
        uint32_t color;
        return PixelOverlayManager::parseColor(c, color) ? color : dflt;
    }

    /**
     * Arguments 8 and up are the colour treatment and are all optional: a
     * caller that stops at Text lands on Single with the one Color, which is
     * this effect's original behaviour.
     */
    static TextColorSpec parseColorSpec(const std::vector<std::string>& args, uint32_t baseColor) {
        // Color2..Color5, matching the declared defaults so an MQTT topic that
        // names a mode but no extra colours still gets a usable palette.
        static const char* COLOR_NAMES[] = { "#0000FF", "#00FF00", "#FFFF00", "#FF00FF" };
        static const uint32_t COLOR_VALUES[] = { 0x0000FF, 0x00FF00, 0xFFFF00, 0xFF00FF };
        TextColorSpec spec;
        spec.mode = TextColor::ParseMode(argOr(args, 8, "Single"));
        if (spec.plain()) {
            spec.palette.colors.push_back(baseColor);
            return spec;
        }
        int numColors = std::clamp(std::atoi(argOr(args, 10, "2").c_str()), 1, 5);
        std::vector<uint32_t> custom;
        custom.push_back(baseColor);
        for (int i = 1; i < numColors; ++i) {
            custom.push_back(safeMapColor(argOr(args, 10 + i, COLOR_NAMES[i - 1]), COLOR_VALUES[i - 1]));
        }
        spec.palette = TextColor::BuildPalette(argOr(args, 9, "Custom"), custom);
        spec.colorSpeed = std::clamp(std::atoi(argOr(args, 15, "0").c_str()), 0, 100);
        // One seed per application, so the Random modes hold their shuffle for
        // as long as the text is up instead of re-rolling on every repaint.
        spec.seed = (uint32_t)GetTimeMS();
        return spec;
    }

    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        std::string color = args[0];
        unsigned int cint = PixelOverlayManager::mapColor(color);
        std::string font = PixelOverlayManager::INSTANCE.mapFont(args[1]);
        if (font.empty()) {
            std::string warn = "Text Overlay Effect - Could not find font \'" + args[1] + "\'";
            // Timed: this is about one request, and nothing else would ever
            // take it down -- a retry with a font that exists says nothing.
            WarningHolder::AddWarningTimeout(warn, 60);
            return false;
        }
        int fontSize = std::atoi(args[2].c_str());
        if (fontSize < 4) {
            fontSize = 12;
        }
        // Points; even this renders far taller than any model.
        fontSize = std::min(fontSize, 1000);
        bool aa = args[3] == "true" || args[3] == "1";
        std::string position = MapOverlayPosition(args[4]);
        int pps = std::atoi(args[5].c_str());
        int duration = std::atoi(args[6].c_str());
        std::string msg = args[7];

        doText(model,
               msg,
               (cint >> 16) & 0xFF,
               (cint >> 8) & 0xFF,
               cint & 0xFF,
               font,
               fontSize,
               aa,
               position,
               pps,
               autoEnable,
               duration,
               parseColorSpec(args, cint));
        return true;
    }
};

class ImageEffect : public PixelOverlayEffect {
public:
    ImageEffect() :
        PixelOverlayEffect("Image") {
        args.push_back(CommandArg("Scaling", "string", "Scaling").setContentList({ "Scale to Fit", "Crop to Fill", "Stretch", "None" }).setDefaultValue("Scale to Fit"));
        args.push_back(CommandArg("Position", "string", "Position").setContentList({ "Center", "Right to Left", "Left to Right", "Bottom to Top", "Top to Bottom" }));
        args.push_back(CommandArg("Speed", "range", "Scroll Speed").setRange(0, 200).setDefaultValue("10"));
        args.push_back(CommandArg("Duration", "int", "Duration (0 = leave up)").setRange(0, 2000).setDefaultValue("0"));

        // keep the filename as the last argument so the MQTT commands can, by
        // default, carry it as the payload while everything above is a topic
        // path.  Same reasoning as the Text effect's Text argument.
        args.push_back(CommandArg("Image", "string", "Image").setContentListUrl("api/overlays/images", false).setAdjustable());
    }

    // Compose an arbitrarily sized RGB image into a model-sized RGB frame,
    // centred, clipping whatever falls outside.  Used for the static case so a
    // "None"-scaled or odd-sized image can never run off the end of setData's
    // width*height*bpp buffer.
    void centerIntoFrame(const uint8_t* src, int srcCols, int srcRows,
                         std::vector<uint8_t>& frame, int w, int h) {
        int xoff = (w - srcCols) / 2;
        int yoff = (h - srcRows) / 2;

        for (int y = 0; y < srcRows; y++) {
            int ny = yoff + y;
            if (ny < 0 || ny >= h) {
                continue;
            }
            int sx = 0;
            int dx = xoff;
            int count = srcCols;
            if (dx < 0) {
                sx = -dx;
                count += dx;
                dx = 0;
            }
            if (count > (w - dx)) {
                count = w - dx;
            }
            if (count <= 0) {
                continue;
            }
            memcpy(&frame[((size_t)ny * w + dx) * 3],
                   src + (((size_t)y * srcCols + sx) * 3),
                   (size_t)count * 3);
        }
    }

    bool doImage(PixelOverlayModel* m,
                 const std::string& path,
                 const std::string& scaling,
                 const std::string& position,
                 int pixelsPerSecond,
                 const std::string& autoEnable,
                 int duration) {
        if (path.empty()) {
            WarningHolder::AddWarningTimeout(60, 34, "Image Overlay Effect - no image specified");
            return false;
        }

        std::string fullPath = startsWith(path, "/") ? path : FPP_DIR_IMAGE("/" + path);
        if (!FileExists(fullPath)) {
            WarningHolder::AddWarningTimeout(60, 34, "Image Overlay Effect - file not found: " + fullPath);
            LogErr(VB_CHANNELOUT, "Image Overlay Effect - file not found: %s\n", fullPath.c_str());
            return false;
        }

        int w = m->getWidth();
        int h = m->getHeight();
        bool horizontal = (position == "R2L") || (position == "L2R");

        // Decode and scale before touching the model or the effect slot: a slow
        // read here should not leave a half-applied effect behind.
        Magick::Image image;
        try {
            image.quiet(true); // squelch warning exceptions
            image.read(fullPath);
            image.autoOrient();
            image.type(Magick::TrueColorType);
            image.depth(8);

            if (position == "Center" || scaling != "Scale to Fit") {
                ScaleOverlayImage(image, w, h, scaling);
            } else {
                // Scrolling with aspect preserved: match the axis we are not
                // travelling along and let the other run past the model edge.
                scaleToCrossAxis(image, w, h, horizontal);
            }
        } catch (Magick::Exception& error_) {
            LogErr(VB_CHANNELOUT, "GraphicsMagick exception reading %s: %s\n", fullPath.c_str(), error_.what());
            WarningHolder::AddWarningTimeout(60, 34, "Image Overlay Effect - could not read " + fullPath);
            return false;
        } catch (const std::exception& ex) {
            // Not everything thrown here is a Magick::Exception (std::bad_alloc,
            // filesystem errors), and an escape would unwind through the
            // command dispatch holding the models lock.
            LogErr(VB_CHANNELOUT, "Exception preparing image %s: %s\n", fullPath.c_str(), ex.what());
            WarningHolder::AddWarningTimeout(60, 34, "Image Overlay Effect - could not read " + fullPath);
            return false;
        }

        uint8_t* imageRGB = imageToRGBBuffer(image);
        if (!imageRGB) {
            LogErr(VB_CHANNELOUT, "Image Overlay Effect - could not read pixels from %s\n", fullPath.c_str());
            return false;
        }

        int cols = image.columns();
        int rows = image.rows();

        if (position == "Center") {
            std::vector<uint8_t> frame((size_t)w * h * 3, 0);
            centerIntoFrame(imageRGB, cols, rows, frame, w, h);
            free(imageRGB);

            // We are taking the model over, so drop any effect still running on
            // it: its next tick would clear or overwrite the image we are about
            // to draw.  The Text effect gets this incidentally because it always
            // installs a StopRunningEffect here; with Duration 0 meaning "leave
            // it up" we install nothing, so the eviction has to be explicit.
            // The scrolling path below needs no equivalent - setRunningEffect
            // deletes the previous effect for us.
            bool disableWhenDone;
            {
                std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
                disableWhenDone = autoEnableModel(m, autoEnable);
                if (m->getRunningEffect()) {
                    m->setRunningEffect(nullptr, 25); // one no-op tick, then dropped
                }
            }

            setModelDataFromRGB(m, frame.data());

            // Duration > 0 clears the image (and disables the model if we were
            // the one that enabled it) after that many seconds; 0 leaves it up
            // until something else changes the model.  This deliberately
            // differs from the Text effect, where Duration is honoured only in
            // the auto-enable case and a Duration of 0 wipes the model after
            // 25ms - which for an image means the default arguments would draw
            // and immediately erase.  Text's behaviour is left alone so
            // existing presets do not shift under people.
            if (duration > 0) {
                m->setRunningEffect(new StopRunningEffect(m, "Image", disableWhenDone), duration * 1000);
            }
            return true;
        }

        // Scrolling: hand the pixels to the same mover the Text effect uses.
        double y = (h / 2.0) - (rows / 2.0);
        double x = (w / 2.0) - (cols / 2.0);
        if (position == "R2L") {
            x = w;
        } else if (position == "L2R") {
            x = -cols;
        } else if (position == "B2T") {
            y = h;
        } else if (position == "T2B") {
            y = -rows;
        }

        std::unique_lock<std::recursive_mutex> lock(m->getRunningEffectMutex());
        const bool disableWhenDone = autoEnableModel(m, autoEnable);
        ImageMovementEffect* ef = new ImageMovementEffect(m);
        ef->x = (int)x;
        ef->y = (int)y;
        ef->speed = std::max(1, pixelsPerSecond);
        ef->disableWhenDone = disableWhenDone;
        ef->direction = position;
        if (duration > 0) {
            ef->endTimeMS = GetMonotonicTimeMS() + ((long long)duration * 1000);
        }
        ef->imageData = imageRGB; // effect owns it from here, frees in its dtor
        ef->imageDataCols = cols;
        ef->imageDataRows = rows;
        ef->copyImageData(ef->x, ef->y);

        int32_t t = 1000 / ef->speed;
        if (t == 0) {
            t = 1;
        }
        m->setRunningEffect(ef, t);
        return true;
    }

    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        if (args.size() < 5) {
            LogInfo(VB_CHANNELOUT, "Image Effect: not enough args\n");
            return false;
        }
        std::string scaling = args[0];
        std::string position = MapOverlayPosition(args[1]);
        int pps = std::atoi(args[2].c_str());
        int duration = std::atoi(args[3].c_str());
        std::string file = args[4];

        return doImage(model, file, scaling, position, pps, autoEnable, duration);
    }
};

class StopEffect : public PixelOverlayEffect {
public:
    StopEffect() :
        PixelOverlayEffect("Stop Effects") {
    }
    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        // The deferred stop blanks an enabled model for one output pass before
        // disabling it, so its lights don't hold the effect's last frame.  A
        // disabled model is on no lights, and with nothing else active the
        // output thread is idle, so that pass never came: the stop stayed
        // queued on the model and wiped and disabled whatever next enabled it
        // (a Fill minutes later).  Stop it here instead.
        if (model->getState().getState() == PixelOverlayState::PixelState::Disabled) {
            model->clearRunningEffect();
            model->clearOverlayBuffer();
            model->flushOverlayBuffer();
            return true;
        }
        model->setRunningEffect(new StopRunningEffect(model, "Stop Effects", autoEnable), 25);
        return true;
    }
};

class PixelOverlayEffectHolder {
public:
    PixelOverlayEffectHolder() {
        add(new ColorFadeEffect());
        add(new BarsEffect());
        add(new TextEffect());
        add(new ImageEffect());

        std::list<PixelOverlayEffect*> wled = WLEDEffect::getWLEDEffects();
        for (auto a : wled) {
            add(a);
        }
        effectNames.sort();

        // The WLED JSON API's numbering: the same sorted list with each
        // retired effect still in the place it sorted to, as "RSVD".
        std::list<std::string> retired = WLEDEffect::getRetiredWLEDEffectNames();
        wledAPINames = effectNames;
        wledAPINames.insert(wledAPINames.end(), retired.begin(), retired.end());
        wledAPINames.sort();
        for (auto& n : wledAPINames) {
            if (std::find(retired.begin(), retired.end(), n) != retired.end()) {
                n = "RSVD";
            }
        }

        StopEffect* pe = new StopEffect();
        effectNames.push_front(pe->name);
        wledAPINames.push_front(pe->name);
        effects[pe->name] = pe;
    }
    ~PixelOverlayEffectHolder() {
        for (auto& a : effects) {
            delete a.second;
        }
        effects.clear();
        WLEDEffect::cleanupWLEDEffects();
    }
    void add(PixelOverlayEffect* pe) {
        effects[pe->name] = pe;
        effectNames.push_back(pe->name);
        wledAPINames.push_back(pe->name);
        ++generation;
    }
    void remove(PixelOverlayEffect* pe) {
        effects.erase(pe->name);
        auto it = std::find(effectNames.begin(), effectNames.end(), pe->name);
        if (it != effectNames.end()) {
            effectNames.erase(it);
        }
        it = std::find(wledAPINames.begin(), wledAPINames.end(), pe->name);
        if (it != wledAPINames.end()) {
            wledAPINames.erase(it);
        }
        ++generation;
    }
    PixelOverlayEffect* get(const std::string& n) {
        // find(), not operator[]: GET /api/overlays/effects/<name> reaches
        // this from several HTTP threads at once, and inserting a null entry
        // for each unknown name raced the map (and grew it for good).
        auto it = effects.find(n);
        return it == effects.end() ? nullptr : it->second;
    }
    const std::list<std::string>& names() const {
        return effectNames;
    }
    const std::list<std::string>& apiNames() const {
        return wledAPINames;
    }
    uint64_t gen() const {
        return generation;
    }

private:
    std::map<std::string, PixelOverlayEffect*> effects;
    std::list<std::string> effectNames;
    std::list<std::string> wledAPINames;
    std::atomic<uint64_t> generation{ 0 };
};

static PixelOverlayEffectHolder EFFECTS;

PixelOverlayEffect* PixelOverlayEffect::GetPixelOverlayEffect(const std::string& name) {
    return EFFECTS.get(name);
}

const std::list<std::string>& PixelOverlayEffect::GetPixelOverlayEffects() {
    return EFFECTS.names();
}

const std::list<std::string>& WLEDEffect::getWLEDAPIEffectNames() {
    return EFFECTS.apiNames();
}

uint64_t PixelOverlayEffect::GetPixelOverlayEffectsGeneration() {
    return EFFECTS.gen();
}

void PixelOverlayEffect::AddPixelOverlayEffect(PixelOverlayEffect* effect) {
    EFFECTS.add(effect);
}
void PixelOverlayEffect::RemovePixelOverlayEffect(PixelOverlayEffect* effect) {
    EFFECTS.remove(effect);
}
