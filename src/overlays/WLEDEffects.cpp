/*
 * Pixel Overlay Effects for Falcon Player (FPP) ported from WLED
 *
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

#include "PixelOverlay.h"
#include "PixelOverlayModel.h"
#include "WLEDEffects.h"
#include "PolarBufferMap.h"

#include "wled/wled.h"

#include <string_view>

WLEDEffect::WLEDEffect(const std::string& name) :
    PixelOverlayEffect(name) {
}
WLEDEffect::~WLEDEffect() {
}

class WLEDRunningEffect : public RunningEffect {
public:
    WLEDRunningEffect(PixelOverlayModel* m, const std::string& n, const std::string& ad) :
        RunningEffect(m),
        effectName(n),
        autoDisable(false) {
        PixelOverlayState st(ad);
        if (st.getState() != PixelOverlayState::PixelState::Disabled) {
            autoDisable = true;
            model->setState(st);
        }
    }
    const std::string& name() const override {
        return effectName;
    }
    virtual void toJson(Json::Value& v) const override {
        v["name"] = name();
    };
    virtual int32_t doIteration() = 0;

    virtual int32_t update() override {
        if (stopped) {
            if (autoDisable) {
                model->setState(PixelOverlayState(PixelOverlayState::PixelState::Disabled));
            }
            return EFFECT_DONE;
        }
        int r = doIteration();
        if (r <= 0) {
            stopped = true;
            return EFFECT_AFTER_NEXT_OUTPUT;
        }
        return r;
    }
    bool stopped = false;
    std::string effectName;
    bool autoDisable;

    static int parseInt(const std::string& setting) {
        return std::atoi(setting.c_str());
    }
    static int parseBool(const std::string& setting) {
        return setting == "true" || setting == "1";
    }
    static uint32_t parseColor(const std::string& setting) {
        return PixelOverlayManager::mapColor(setting);
    }
    static uint32_t adjustColor(uint32_t color, int brightness) {
        int r = (color >> 16) & 0xFF;
        int g = (color >>  8) & 0xFF;
        int b =  color        & 0xFF;
        int w = (color >> 24) & 0xFF;  // RGBW high byte; 0 for plain #RRGGBB inputs

        r = (r * brightness / 100) & 0xFF;
        g = (g * brightness / 100) & 0xFF;
        b = (b * brightness / 100) & 0xFF;
        w = (w * brightness / 100) & 0xFF;

        return ((uint32_t)w << 24) | (r << 16) | (g << 8) | b;
    }

    void fill(uint32_t color) {
        model->fillOverlayBuffer((color & 0xFF0000) >> 16, (color & 0xFF00) >> 8, color & 0xFF);
    }
    void flush() {
        model->flushOverlayBuffer();
    }
};

class BlinkEffect : public WLEDEffect {
public:
    BlinkEffect() :
        WLEDEffect("Blink") {
        args.push_back(CommandArg("Brightness", "range", "Brightness").setRange(0, 100).setDefaultValue("100"));
        args.push_back(CommandArg("Speed", "range", "Speed").setRange(1, 5000).setDefaultValue("1000"));
        args.push_back(CommandArg("Intensity", "range", "Intensity").setRange(0, 100).setDefaultValue("50"));
        args.push_back(CommandArg("Color1", "color", "Color1").setDefaultValue("#FF0000"));
        args.push_back(CommandArg("Color2", "color", "Color2").setDefaultValue("#000000"));
    }

    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        model->setRunningEffect(new BlinkEffectInternal(model, "Blink", autoEnable, args), 25);
        return true;
    }

    class BlinkEffectInternal : public WLEDRunningEffect {
    public:
        BlinkEffectInternal(PixelOverlayModel* m, const std::string& n, const std::string& ad, const std::vector<std::string>& args) :
            WLEDRunningEffect(m, n, ad) {
            brightness = parseInt(args[0]);
            speed = std::max(1, parseInt(args[1]));
            intensity = std::clamp(parseInt(args[2]), 0, 100);
            color1 = adjustColor(parseColor(args[3]), brightness);
            color2 = adjustColor(parseColor(args[4]), brightness);
        }

        virtual void toJson(Json::Value& v) const override {
            v["name"] = name();
            v["brightness"] = brightness;
            v["speed"] = speed;
            v["intensity"] = intensity;
            v["color1"] = color1;
            v["color2"] = color2;
        }
        virtual int32_t doIteration() override {
            // The next color, or at an end of the Intensity slider the only
            // one: the other's share of the time is 0 there, and returning 0
            // ends the effect.  1 for a share that rounds down to 0.
            isColor2 = intensity == 0 || (intensity < 100 && !isColor2);
            fill(isColor2 ? color2 : color1);
            flush();
            if (intensity == 0 || intensity == 100) {
                return std::max(speed, 25);
            }
            const int time1 = (int64_t)speed * intensity / 100;
            return std::max(1, isColor2 ? speed - time1 : time1);
        }

        int brightness;
        int speed;
        int intensity;
        uint32_t color1;
        uint32_t color2;
        bool isColor2 = true;
    };
};

// APPEND ONLY, NEVER REORDER. The index of a value here is what reaches
// Bus::setPixelColor, and the NAMES are persisted in sequences, cue files and
// plugin configs. Reordering would silently repaint every saved show.
//
// The four Radial/Angular entries lay the buffer out in POLAR order (radius and
// angle) using the model's geometry from config/virtualdisplaymap; see
// PolarBufferMap.h. A player with no xLights layout cannot build one, and
// then the strip behaves as Horizontal. A name not in this list (empty, a
// typo, or from a newer build) is Horizontal too: it is read as index 0.
static std::array<std::string_view, 8> BUFFERMAPS{
    "Horizontal", "Vertical", "Horizontal Flipped", "Vertical Flipped",
    "Radial Out", "Radial In", "Angular CW", "Angular CCW"
};

static std::vector<std::string_view> fillPalettes() {
    // TODO: It would be better to have a span of string_views directly in program memory
    // rather than parsing it from JSON
    std::vector<std::string_view> palettes;

    auto sv = std::string_view(JSON_palette_names);
    // Count the number of quotes
    unsigned quotes = 0;
    std::for_each(sv.begin(), sv.end(), [&quotes](char c) { if (c == '"') ++quotes; });
    palettes.reserve(quotes / 2);

    // Walk the list doing a simple parse of strings in quotes
    auto index = sv.find('"');
    sv.remove_prefix(index + 1);
    while (!sv.empty()) {
        index = sv.find('"');
        palettes.push_back(sv.substr(0, index));
        index = sv.find('"', index + 1);
        if (index == sv.npos)
            break;
        sv.remove_prefix(index + 1);
    }
    return palettes;
}

static const std::vector<std::string_view>& PALETTES() {
    static std::vector<std::string_view> palettes = fillPalettes();
    return palettes;
}

extern float GetChannelOutputRefreshRate();

// Re-use the public WLEDArgRole enum for our internal slot-mapping;
// keeps the WLEDAPIResponder's view of slot semantics in lockstep with
// the per-effect arg layout RawWLEDEffect builds at construction time.
using ArgMapping = WLEDArgRole;

const char* defaultSliderName(int idx, ArgMapping& m) {
    switch (idx) {
    case 0:
        m = ArgMapping::Speed;
        return "Speed";
    case 1:
        m = ArgMapping::Intensity;
        return "Intensity";
    case 2:
        m = ArgMapping::Custom1;
        return "Custom 1";
    case 3:
        m = ArgMapping::Custom2;
        return "Custom 2";
    case 4:
        m = ArgMapping::Custom3;
        return "Custom 3";
    case 5:
        m = ArgMapping::Check1;
        return "Check 1";
    case 6:
        m = ArgMapping::Check2;
        return "Check 2";
    case 7:
        m = ArgMapping::Check3;
        return "Check 3";
    }
    m = ArgMapping::Custom1;
    return "Custom";
}
const char* defaultColorName(int idx, ArgMapping& m, std::string& defVal) {
    if (idx == 0) {
        m = ArgMapping::Color1;
        defVal = "#FF0000";
        return "Color 1";
    }
    if (idx == 1) {
        m = ArgMapping::Color2;
        defVal = "#0000FF";
        return "Color 2";
    }
    m = ArgMapping::Color3;
    defVal = "#000000";
    return "Color 3";
}

class RawWLEDEffect : public WLEDEffect {
public:
    RawWLEDEffect(const std::string& name, const std::string& config, int m) :
        WLEDEffect(name),
        mode(m) {
        args.push_back(CommandArg("BufferMapping", "string", "Buffer Mapping").setContentListRange(BUFFERMAPS));
        argMap.push_back(ArgMapping::Mapping); // always have mapping
        args.push_back(CommandArg("brightness", "range", "Brightness").setRange(0, 255).setDefaultValue("128"));
        argMap.push_back(ArgMapping::Brightness); // always have brightness

        std::string c = config;
        size_t t = c.find("@");
        if (t != std::string::npos) {
            c = c.substr(t + 1);
            std::string sliders = c;
            t = c.find(";");
            if (t != std::string::npos) {
                c = c.substr(t + 1);
                sliders = sliders.substr(0, t);
            }
            std::string pallete = c;
            t = c.find(";");
            if (t != std::string::npos) {
                c = c.substr(t + 1);
                pallete = pallete.substr(0, t);
            }
            std::string palEnable = c;
            t = c.find(";");
            if (t != std::string::npos) {
                c = c.substr(t + 1);
                palEnable = palEnable.substr(0, t);
            }

            int idx = 0;
            // printf("%s        -%s-   -%s-\n", name.c_str(), pallete.c_str(), p2.c_str());
            while (!sliders.empty()) {
                ArgMapping m;
                std::string sname = defaultSliderName(idx, m);
                if (sliders[0] == '!') {
                    sliders = sliders.substr(1);
                    if (!sliders.empty() && sliders[0] == ',') {
                        sliders = sliders.substr(1);
                    }
                } else {
                    size_t comma = sliders.find(',');
                    if (comma != std::string::npos) {
                        sname = sliders.substr(0, comma);
                        sliders = sliders.substr(comma + 1);
                    } else {
                        sname = sliders;
                        sliders = "";
                    }
                }
                // printf("    s%d: %s\n", idx, sname.c_str());
                if (sname != "") {
                    if (m == ArgMapping::Custom3) {
                        // custom3 is
                        int i = extractModeDefaults(mode, "c3");
                        if (i < 0) {
                            i = DEFAULT_C3;
                        }
                        args.push_back(CommandArg(sname, "range", sname).setRange(0, 31).setDefaultValue(std::to_string(i)));
                    } else if (m >= ArgMapping::Check1 && m <= ArgMapping::Check3) {
                        std::string dn = "o1";
                        if (m == ArgMapping::Check2) {
                            dn = "o2";
                        } else if (m == ArgMapping::Check3) {
                            dn = "o3";
                        }
                        int i = extractModeDefaults(mode, dn.c_str());
                        args.push_back(CommandArg(sname, "bool", sname).setDefaultValue(i > 0 ? "1" : "0"));
                    } else {
                        // speed, intensity, custom1, custom2 are full range
                        int defValue = 128;
                        if (m == ArgMapping::Speed) {
                            defValue = extractModeDefaults(mode, "sx");
                        } else if (m == ArgMapping::Intensity) {
                            defValue = extractModeDefaults(mode, "ix");
                        } else if (m == ArgMapping::Custom1) {
                            defValue = extractModeDefaults(mode, "c1");
                        } else if (m == ArgMapping::Custom2) {
                            defValue = extractModeDefaults(mode, "c2");
                        }
                        if (defValue < 0) {
                            defValue = 128;
                        }
                        args.push_back(CommandArg(sname, "range", sname).setRange(0, 255).setDefaultValue(std::to_string(defValue)));
                    }
                    argMap.push_back(m);
                }
                idx++;
            }

            if (palEnable == "!") {
                int i = extractModeDefaults(mode, "pal");
                if (i < 0) {
                    i = 0;
                }
                args.push_back(CommandArg("palette", "string", "Palette").setContentListRange(PALETTES()).setDefaultValue(PALETTES().at(i)));
                argMap.push_back(ArgMapping::Palette); // Palette
            }
            if (!pallete.empty()) {
                idx = 0;
                while (!pallete.empty()) {
                    ArgMapping m;
                    std::string val;
                    std::string cname = defaultColorName(idx, m, val);
                    if (pallete[0] == '!') {
                        pallete = pallete.substr(1);
                        if (!pallete.empty() && pallete[0] == ',') {
                            pallete = pallete.substr(1);
                        }
                    } else {
                        size_t comma = pallete.find(',');
                        if (comma != std::string::npos) {
                            cname = pallete.substr(0, comma);
                            pallete = pallete.substr(comma + 1);
                        } else {
                            cname = pallete;
                            pallete = "";
                        }
                    }
                    // printf("    p%d: %s    %s\n", idx, cname.c_str(), val.c_str());
                    if (cname != "") {
                        args.push_back(CommandArg("color" + std::to_string(idx + 1), "color", cname).setDefaultValue(val));
                        argMap.push_back(m);
                    }
                    idx++;
                }
            } else {
                args.push_back(CommandArg("color1", "color", "Color 1").setDefaultValue("#FF0000"));
                args.push_back(CommandArg("color2", "color", "Color 2").setDefaultValue("#0000FF"));
                args.push_back(CommandArg("color3", "color", "Color 3").setDefaultValue("#000000"));
                argMap.push_back(ArgMapping::Color1); // c1
                argMap.push_back(ArgMapping::Color2); // c2
                argMap.push_back(ArgMapping::Color3); // c3
            }
        } else {
            args.push_back(CommandArg("Speed", "range", "Speed").setRange(0, 255).setDefaultValue("128"));
            args.push_back(CommandArg("Intensity", "range", "Intensity").setRange(0, 255).setDefaultValue("128"));
            argMap.push_back(ArgMapping::Speed);     // speed
            argMap.push_back(ArgMapping::Intensity); // intensity

            args.push_back(CommandArg("palette", "string", "Palette").setContentListRange(PALETTES()).setDefaultValue("Default"));
            args.push_back(CommandArg("color1", "color", "Color1").setDefaultValue("#FF0000"));
            args.push_back(CommandArg("color2", "color", "Color2").setDefaultValue("#0000FF"));
            args.push_back(CommandArg("color3", "color", "Color3").setDefaultValue("#000000"));
            argMap.push_back(ArgMapping::Palette); // Palette
            argMap.push_back(ArgMapping::Color1);  // c1
            argMap.push_back(ArgMapping::Color2);  // c2
            argMap.push_back(ArgMapping::Color3);  // c3
        }
        if (name.find("Text") != std::string::npos) {
            args.push_back(CommandArg("Text", "string", "Text"));
            argMap.push_back(ArgMapping::Text);
        }
    }

    virtual bool apply(PixelOverlayModel* model, const std::string& autoEnable, const std::vector<std::string>& args) override {
        model->setRunningEffect(new RawWLEDEffectInternal(model, name, autoEnable, args, mode, argMap), 25);
        return true;
    }

    class RawWLEDEffectInternal : public WLEDRunningEffect {
    public:
        RawWLEDEffectInternal(PixelOverlayModel* m, const std::string& n, const std::string& ad, const std::vector<std::string>& args, int mode, const std::vector<ArgMapping> am) :
            WLEDRunningEffect(m, n, ad), argMap(am) {
            int mapping = 0;
            bool hasC3 = false;
            int count = args.size();
            if (count > argMap.size()) {
                count = argMap.size();
            }
            for (int x = 0; x < count; x++) {
                switch (argMap[x]) {
                case ArgMapping::Mapping:
                    mapping = std::find(BUFFERMAPS.begin(), BUFFERMAPS.end(), std::string_view(args[x])) - BUFFERMAPS.begin();
                    if (mapping >= (int)BUFFERMAPS.size()) {
                        mapping = 0;
                    }
                    mappingName = args[x];
                    break;
                case ArgMapping::Brightness:
                    brightness = parseInt(args[x]);
                    break;
                case ArgMapping::Speed:
                    speed = parseInt(args[x]);
                    break;
                case ArgMapping::Intensity:
                    intensity = parseInt(args[x]);
                    break;
                case ArgMapping::Custom1:
                    custom1 = parseInt(args[x]);
                    break;
                case ArgMapping::Custom2:
                    custom2 = parseInt(args[x]);
                    break;
                case ArgMapping::Custom3:
                    custom3 = parseInt(args[x]);
                    break;
                case ArgMapping::Check1:
                    check1 = parseBool(args[x]);
                    break;
                case ArgMapping::Check2:
                    check2 = parseBool(args[x]);
                    break;
                case ArgMapping::Check3:
                    check3 = parseBool(args[x]);
                    break;
                case ArgMapping::Palette:
                    palette = args[x];
                    break;
                case ArgMapping::Color1:
                    color1 = parseColor(args[x]);
                    break;
                case ArgMapping::Color2:
                    color2 = parseColor(args[x]);
                    break;
                case ArgMapping::Color3:
                    hasC3 = true;
                    color3 = parseColor(args[x]);
                    break;
                case ArgMapping::Text:
                    text = args[x];
                    break;
                default:
                    printf("Don't know what to do with %d\n", argMap[x]);
                    break;
                }
            }

            int p = 0;
            auto& palettes = PALETTES();
            if (auto it = std::find(palettes.begin(), palettes.end(), (std::string_view)palette); it != palettes.end())
                p = (int)(it - palettes.begin());

            if (!hasC3) {
                color3 = color1;
            }
            // The constructor pushes and pops itself.
            std::lock_guard<std::recursive_mutex> l(WS2812FXExt::lock());
            wled = new WS2812FXExt(m, mapping, brightness,
                                   mode, speed, intensity, p,
                                   color1, color2, color3,
                                   custom1, custom2, custom3,
                                   check1, check2, check3, text,
                                   PolarModeFromName(mappingName));
        }
        virtual ~RawWLEDEffectInternal() {
            std::lock_guard<std::recursive_mutex> l(WS2812FXExt::lock());
            delete wled;
        }

        virtual void toJson(Json::Value& v) const override {
            v["name"] = name();

            for (int x = 0; x < argMap.size(); x++) {
                switch (argMap[x]) {
                case ArgMapping::Mapping:
                    break;
                case ArgMapping::Brightness:
                    v["brightness"] = brightness;
                    break;
                case ArgMapping::Speed:
                    v["speed"] = speed;
                    break;
                case ArgMapping::Intensity:
                    v["intensity"] = intensity;
                    break;
                case ArgMapping::Custom1:
                    v["custom1"] = custom1;
                    break;
                case ArgMapping::Custom2:
                    v["custom2"] = custom2;
                    break;
                case ArgMapping::Custom3:
                    v["custom3"] = custom3;
                    break;
                case ArgMapping::Check1:
                    v["check1"] = check1;
                    break;
                case ArgMapping::Check2:
                    v["check2"] = check2;
                    break;
                case ArgMapping::Check3:
                    v["check3"] = check3;
                    break;
                case ArgMapping::Palette:
                    v["palette"] = palette;
                    break;
                case ArgMapping::Color1:
                    v["color1"] = color1;
                    break;
                case ArgMapping::Color2:
                    v["color2"] = color2;
                    break;
                case ArgMapping::Color3:
                    v["color3"] = color3;
                    break;
                case ArgMapping::Text:
                    v["text"] = text;
                    break;
                }
            }
        }
        virtual int32_t doIteration() override {
            {
                std::lock_guard<std::recursive_mutex> l(WS2812FXExt::lock());
                WS2812FXExt::pushCurrent(wled);
                wled->service();
                WS2812FXExt::popCurrent();
            }

            wled->model->flushOverlayBuffer();
            // no sense updating faster than the output
            float f = 1000.0f / GetChannelOutputRefreshRate();
            int i = f;
            return i;
        }

        int brightness = 128;
        int speed = 128;
        int intensity = 128;
        uint32_t color1 = 0xFF0000;
        uint32_t color2 = 0x0000FF;
        uint32_t color3 = 0x000000;
        std::string palette = "Default";
        int custom1 = 128;
        int custom2 = 128;
        int custom3 = 128;
        int check1 = 0;
        int check2 = 0;
        int check3 = 0;
        std::string text;
        std::string mappingName;

        WS2812FXExt* wled;
        const std::vector<ArgMapping> argMap;
    };

    int mode;
    std::vector<ArgMapping> argMap;

public:
    std::vector<WLEDArgRole> getArgRoles() const override { return argMap; }
};

// Copy Segment mirrors another segment of the same strip, and FPP gives each
// model's effect exactly one segment: whatever its source id, there is
// nothing to copy and it can only fade to black.  The port keeps the mode
// (upstream syncs stay simple); FPP doesn't offer it, so a preset still naming
// it is refused as an unknown effect.
static bool isRetiredWLEDMode(int mode) {
    return mode == FX_MODE_COPY;
}

static WS2812FX* wledInstance() {
    WS2812FX* inst = WS2812FXExt::getInstance();
    if (inst == nullptr) {
        inst = new WS2812FXExt();
    }
    return inst;
}

// FPP's name for WLED mode `x` (its mode data in `ename`), or "" for a
// reserved slot.
static std::string wledEffectName(WS2812FX* inst, int x, std::string& ename) {
    std::string name = "WLED - ";
    ename = inst->getModeData(x);
    if (ename.find("si=0") != std::string::npos) {
        // audio reactive effects, add a note so people know these are special
        name = "WLED♪ - ";
    }
    if (ename == "RSVD") {
        return "";
    }
    while (ename.find('+') != std::string::npos) {
        int idx = ename.find('+');
        ename = ename.substr(0, idx) + "-Plus" + ename.substr(idx + 1);
    }
    if (ename.find('@') != std::string::npos) {
        name += ename.substr(0, ename.find('@'));
    } else {
        name += ename;
    }
    return name;
}

std::list<PixelOverlayEffect*> WLEDEffect::getWLEDEffects() {
    std::list<PixelOverlayEffect*> v;
    v.push_back(new BlinkEffect());

    WS2812FX* inst = wledInstance();
    int i = inst->getModeCount();
    for (int x = 2; x < i; x++) {
        if (isRetiredWLEDMode(x)) {
            continue;
        }
        std::string ename;
        std::string name = wledEffectName(inst, x, ename);
        if (name != "") {
            v.push_back(new RawWLEDEffect(name, ename, x));
        }
    }
    return v;
}

std::list<std::string> WLEDEffect::getRetiredWLEDEffectNames() {
    std::list<std::string> v;
    WS2812FX* inst = wledInstance();
    int i = inst->getModeCount();
    for (int x = 2; x < i; x++) {
        if (isRetiredWLEDMode(x)) {
            std::string ename;
            std::string name = wledEffectName(inst, x, ename);
            if (name != "") {
                v.push_back(name);
            }
        }
    }
    return v;
}
void WLEDEffect::cleanupWLEDEffects() {
    WS2812FXExt::clearInstance();
}
