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

#include "BBBUtils.h"
#include <sys/mman.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>

#include "../common.h"

static BeagleBoneType BBB_TYPE = Unknown;
BeagleBoneType getBeagleBoneType() {
    if (BBB_TYPE == Unknown) {
        FILE* file = fopen("/proc/device-tree/model", "r");
        if (file) {
            char buf[256];
            fgets(buf, 256, file);
            fclose(file);
            if (strcmp(buf, "SanCloud BeagleBone Enhanced") == 0) {
                BBB_TYPE = SanCloudEnhanced;
            } else if (strcmp(&buf[10], "PocketBeagle") == 0) {
                BBB_TYPE = PocketBeagle;
            } else if (strcmp(buf, "BeagleBoard.org PocketBeagle2") == 0) {
                BBB_TYPE = PocketBeagle;
            } else if (strcmp(buf, "BeagleBoard.org BeaglePlay") == 0) {
                BBB_TYPE = BeaglePlay;
            } else if (strcmp(&buf[10], "BeagleBone Black Wireless") == 0) {
                BBB_TYPE = BlackWireless;
            } else if (strcmp(&buf[10], "BeagleBone Green Wireless") == 0) {
                BBB_TYPE = GreenWireless;
            } else if (strcmp(&buf[10], "BeagleBone Green") == 0) {
                BBB_TYPE = Green;
            } else {
                BBB_TYPE = Black;
            }
        } else {
            BBB_TYPE = Black;
        }
    }
    return BBB_TYPE;
}

static std::vector<BBBPinCapabilities> BBB_PINS;

// 1MHz frequence
// #define HZ 1000000.0f
#define HZ 10000.0f

// static uint32_t bbGPIOMap[] = { 3, 0, 1, 2 };
static uint32_t bbGPIOMap[] = { 0, 0, 0, 0 };
static const char* bbbPWMDeviceName = "/sys/class/pwm/pwmchip";
static FILE* bbbPWMDutyFiles[] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };

static volatile bool registersMemMapped = false;

static int getBBBPWMChipNum(int pwm) {
    static const char* bbbPWMChipNums[] = { "48300200", "48302200", "48304200" };
    char buf[256];
    for (int x = 0; x < 10; x++) {
        snprintf(buf, sizeof(buf), "/sys/bus/platform/drivers/ehrpwm/%s.pwm/pwm/pwmchip%d", bbbPWMChipNums[pwm], x);
        if (access(buf, F_OK) == 0) {
            return x;
        }
    }
    return 0;
}

static void setupBBBMemoryMap() {
    if (registersMemMapped) {
        return;
    }

    std::map<std::string, std::pair<int, int>> labelMapping;
    // newer kernels will number the chips differently so we'll use the
    // memory locations to figure out the mapping to the gpio0-3 that we use
    int x = 0;
#ifdef IS_GPIOD_CXX_V2
    // libgpiod v2: iterate through chips by path
    for (int chipNum = 0; chipNum < 10; chipNum++) {
        std::string chipPath = "/dev/gpiochip" + std::to_string(chipNum);
        if (FileExists(chipPath)) {
            try {
                auto chip = gpiod::chip(chipPath);
                std::string lab = chip.get_info().label();
                if (lab.contains("tps65219-gpio")) {
                    labelMapping[lab] = { 0, chipNum };
                } else if (lab.contains("4201000.gpio")) {
                    labelMapping[lab] = { 1, chipNum };
                } else if (lab.contains("600000.gpio")) {
                    labelMapping[lab] = { 2, chipNum };
                } else if (lab.contains("601000.gpio")) {
                    labelMapping[lab] = { 3, chipNum };
                }
            } catch (...) {
                // Chip doesn't exist, continue
                break;
            }
        }
    }
#else
    for (auto&& chip : gpiod::make_chip_iter()) {
        std::string lab = chip.label();
        if (lab.contains("tps65219-gpio")) {
            labelMapping[lab] = { 0, x };
        } else if (lab.contains("4201000.gpio")) {
            labelMapping[lab] = { 1, x };
        } else if (lab.contains("600000.gpio")) {
            labelMapping[lab] = { 2, x };
        } else if (lab.contains("601000.gpio")) {
            labelMapping[lab] = { 3, x };
        }
        x++;
    }
#endif
    const std::string dirName("/sys/class/gpio");
    if (DirectoryExists(dirName)) {
        DIR* dir = opendir(dirName.c_str());
        struct dirent* entry;
        while ((entry = readdir(dir)) != NULL) {
            std::string fn = entry->d_name;
            if (fn.starts_with("gpiochip")) {
                std::string fn2 = dirName + "/" + fn;
                char buf[PATH_MAX + 1];
                realpath(fn2.c_str(), buf);

                std::string lab = GetFileContents(fn2 + "/label");
                TrimWhiteSpace(lab);
                std::string target = buf;
                int start = std::atoi(fn.substr(8).c_str());
#ifdef PLATFORM_BB64
                if (lab.contains("tps65219-gpio")) {
                    labelMapping[lab] = { 0, start };
                } else if (lab.contains("4201000.gpio")) {
                    labelMapping[lab] = { 1, start };
                } else if (lab.contains("600000.gpio")) {
                    labelMapping[lab] = { 2, start };
                } else if (lab.contains("601000.gpio")) {
                    labelMapping[lab] = { 3, start };
                }
#else
                if (target.contains("44e07000.gpio")) {
                    labelMapping[lab] = { 0, start };
                } else if (target.contains("4804c000.gpio")) {
                    labelMapping[lab] = { 1, start };
                } else if (target.contains("481ac000.gpio")) {
                    labelMapping[lab] = { 2, start };
                } else if (target.contains("481ae000.gpio")) {
                    labelMapping[lab] = { 3, start };
                }
#endif
            }
        }
        closedir(dir);
    }
#ifdef IS_GPIOD_CXX_V2
    // libgpiod v2: iterate through chips by path
    int curChip = 0;
    for (int chipNum = 0; chipNum < 10 && curChip < 4; chipNum++) {
        std::string chipPath = "/dev/gpiochip" + std::to_string(chipNum);
        if (!FileExists(chipPath)) {
            break;
        }
        try {
            auto chip = gpiod::chip(chipPath);
            std::string clabel = chip.get_info().label();
            TrimWhiteSpace(clabel);
            if (labelMapping.contains(clabel)) {
                bbGPIOMap[labelMapping[clabel].first] = curChip;
            } else {
#ifdef PLATFORM_BBB
                // if mapping by base fails, try using specific line labels
                auto info = chip.get_line_info(0);
                std::string name = info.name();
                if (name == "NC") {
                    info = chip.get_line_info(13);
                    name = info.name();
                }
                if (name == "[mdio_data]" || name == "P1.28 [I2C2_SCL]") {
                    bbGPIOMap[0] = curChip;
                } else if (name == "P8_25 [mmc1_dat0]" || name == "P2.33") {
                    bbGPIOMap[1] = curChip;
                } else if (name == "P9_15B" || name == "[SYSBOOT 7]" || name == "P2.20") {
                    bbGPIOMap[2] = curChip;
                } else if (name == "[mii col]" || name == "P1.03 [USB1]") {
                    bbGPIOMap[3] = curChip;
                }
#endif
            }
            ++curChip;
        } catch (...) {
            // Chip doesn't exist, continue
            break;
        }
    }
#else
    int curChip = 0;
    for (auto& a : gpiod::make_chip_iter()) {
        // std::string cname = a.name();
        std::string clabel = a.label();
        TrimWhiteSpace(clabel);
        if (labelMapping.contains(clabel)) {
            bbGPIOMap[labelMapping[clabel].first] = curChip;
        } else {
#ifdef PLATFORM_BBB
            // if mapping by base fails, try using specific line labels
            auto line = a.get_line(0);
            if (line.name() == "NC") {
                line.release();
                line = a.get_line(13);
            }
            std::string name = line.name();
            if (name == "[mdio_data]" || name == "P1.28 [I2C2_SCL]") {
                bbGPIOMap[0] = curChip;
            } else if (name == "P8_25 [mmc1_dat0]" || name == "P2.33") {
                bbGPIOMap[1] = curChip;
            } else if (name == "P9_15B" || name == "[SYSBOOT 7]" || name == "P2.20") {
                bbGPIOMap[2] = curChip;
            } else if (name == "[mii col]" || name == "P1.03 [USB1]") {
                bbGPIOMap[3] = curChip;
            }
            line.release();
#endif
        }
        ++curChip;
        if (curChip == 4) {
            break;
        }
    }
#endif
#ifdef PLATFORM_BBB
    // AM335x chip labels and line names may be absent; bus paths identify the hardware bank.
    const char* bankPaths[] = { "/44e07000.gpio/", "/4804c000.gpio/", "/481ac000.gpio/", "/481ae000.gpio/" };
    int discovered[4] = { -1, -1, -1, -1 };
    const std::string busDir("/sys/bus/gpio/devices");
    if (DIR* dir = opendir(busDir.c_str())) {
        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string name(entry->d_name);
            if (!name.starts_with("gpiochip")) {
                continue;
            }
            const char* suffix = name.c_str() + 8;
            char* end = nullptr;
            long chipNum = strtol(suffix, &end, 10);
            if (end == suffix || *end != '\0' || chipNum < 0 || chipNum > 255 || !FileExists("/dev/" + name)) {
                continue;
            }
            char target[PATH_MAX + 1];
            if (!realpath((busDir + "/" + name).c_str(), target)) {
                continue;
            }
            std::string resolvedPath(target);
            for (int bank = 0; bank < 4; bank++) {
                if (resolvedPath.contains(bankPaths[bank])) {
                    discovered[bank] = chipNum;
                    break;
                }
            }
        }
        closedir(dir);
    }
    if (discovered[0] >= 0 && discovered[1] >= 0 && discovered[2] >= 0 && discovered[3] >= 0) {
        for (int bank = 0; bank < 4; bank++) {
            bbGPIOMap[bank] = discovered[bank];
        }
    }
#endif
    registersMemMapped = true;
}

// ------------------------------------------------------------------------

BBBPinCapabilities::BBBPinCapabilities(const std::string& n, uint32_t k) :
    GPIODCapabilities(n, k) {
    setupBBBMemoryMap();
    gpioIdx = bbGPIOMap[k / 32];
    gpio = k % 32;
    _pruPin[0] = -1;
    _pruPin[1] = -1;
}
BBBPinCapabilities::BBBPinCapabilities(const std::string& n, uint32_t g, uint32_t o) :
    GPIODCapabilities(n, g) {
    setupBBBMemoryMap();
    gpioIdx = bbGPIOMap[g];
    gpio = o;
    _pruPin[0] = -1;
    _pruPin[1] = -1;
}

#ifdef PLATFORM_BB64
int BBBPinCapabilities::mappedGPIOIdx() const {
    int mp = 0;
    for (int x = 0; x < 4; x++) {
        if (bbGPIOMap[x] == gpioIdx) {
            mp = x;
        }
    }
    if (mp == 1) {
        // MCU Domain
        return 0;
    }
    if (mp == 3) {
        // gpio1, all pins are in the first 32
        return 3;
    }
    // gpio0, map 32-63 to 1 and 64-95 to 2
    if (gpio < 64) {
        return 1;
    }
    return 2;
}
int BBBPinCapabilities::mappedGPIO() const {
    int mp = 0;
    for (int x = 0; x < 4; x++) {
        if (bbGPIOMap[x] == gpioIdx) {
            mp = x;
        }
    }
    if (mp == 1) {
        // MCU Domain
        return gpio;
    }
    if (mp == 3) {
        // gpio1, all pins are in the first 32
        return gpio;
    }
    // gpio0, map 32-63 to 1 and 64-95 to 2
    if (gpio < 64) {
        return gpio - 32;
    }
    return gpio - 64;
}
#else
int BBBPinCapabilities::mappedGPIOIdx() const {
    for (int x = 0; x < 4; x++) {
        if (bbGPIOMap[x] == gpioIdx) {
            return x;
        }
    }
    return gpioIdx;
}
int BBBPinCapabilities::mappedGPIO() const {
    return gpio;
}
#endif

Json::Value BBBPinCapabilities::toJSON() const {
    Json::Value ret = PinCapabilities::toJSON();
#ifdef PLATFORM_BBB
    if (gpioIdx < 4) {
        // somewhat for compatibility with the old kernel GPIO numbers on the BBB's
        int kgpio = mappedGPIOIdx() * 32 + gpio;
        ret["gpio"] = kgpio;
    }
#endif
    if (_pruPin[0] != -1) {
        ret["pru"] = 0;
        ret["pruPin"] = _pruPin[0];
        ret["pru0Pin"] = _pruPin[0];
    }
    if (_pruPin[1] != -1) {
        ret["pru"] = 1;
        ret["pruPin"] = _pruPin[1];
        ret["pru1Pin"] = _pruPin[1];
    }
    return ret;
}

bool BBBPinCapabilities::supportPWM() const {
    return pwm != -1;
}
void BBBPinCapabilities::releasePin() const {
    GPIODCapabilities::releasePin();
    if (FileExists("/usr/bin/pinctrl") && name[0] == 'P' && (name[2] == '_' || name[2] == '-')) {
        char pinName[16];
        snprintf(pinName, sizeof(pinName), "%s", name.c_str());
        if (pinName[2] == '-') {
            pinName[2] = '_';
        }

        char buf[256];
        snprintf(buf, sizeof(buf), "/usr/bin/pinctrl -s %s reset", pinName);
        system(buf);
    }
}

// releasePin() leaves a line floating: "reset" is an input with no pull, and
// freeing an AM335x GPIO line turns it back into an input.  On a pixel data
// line the cape's buffer turns whatever a floating line picks up into data
// that the strings latch and go on showing (issue #3287).  Here the pad is
// pulled down while the line is still driven low, and only then is the line
// freed, so nothing leaves it undriven in between.  The pull-down is in the
// pad register, so it lasts after fppd exits, until the pin is configured
// again.
void BBBPinCapabilities::releasePinPulledLow() const {
    setValue(false);
    if (FileExists("/usr/bin/pinctrl") && name[0] == 'P' && (name[2] == '_' || name[2] == '-')) {
        char pinName[16];
        snprintf(pinName, sizeof(pinName), "%s", name.c_str());
        if (pinName[2] == '-') {
            pinName[2] = '_';
        }

        char buf[256];
        snprintf(buf, sizeof(buf), "/usr/bin/pinctrl -s %s gpio_pd", pinName);
        system(buf);
    }
    GPIODCapabilities::releasePin();
}

int BBBPinCapabilities::configPin(const std::string& m,
                                  bool directionOut,
                                  const std::string& desc) const {
    std::string mode = m;
    int rc = 0;  // the gpio request's result; pinmux-only modes can't fail here
    bool enableI2C = mode == "i2c";
    if (i2cBus >= 0 && !enableI2C) {
        enableOledScreen(i2cBus, false);
    }

    char pinName[16];
    char dir_name[256];
    snprintf(pinName, sizeof(pinName), "%s", name.c_str());
    if (pinName[2] == '-') {
        pinName[2] = '_';
    }

    if (m == "gpio_od") {
        // Open-drain GPIO for bit-banged I2C. Mux the pad ONCE as bidirectional
        // GPIO with pull-up: gpio_pu keeps the receiver (RXACTIVE / INPUT_EN)
        // enabled so a released open-drain line stays readable. The open-drain
        // drive itself lives in the gpiod layer. Do NOT use gpio_out here (it
        // disables the receiver and breaks ACK/reads) and do NOT re-mux per bit.
#ifdef PLATFORM_BBB
        snprintf(dir_name, sizeof(dir_name),
                 "/sys/devices/platform/ocp/ocp:%s_pinmux/state", pinName);
        FILE* sdir = fopen(dir_name, "w");
        if (sdir) {
            fprintf(sdir, "gpio_pu\n");
            fclose(sdir);
        }
#endif
        if (FileExists("/usr/bin/pinctrl") && pinName[0] == 'P' && pinName[2] == '_') {
            char buf[256];
            snprintf(buf, sizeof(buf), "/usr/bin/pinctrl -s %s gpio_pu", pinName);
            system(buf);
        }
        return GPIODCapabilities::configPin("gpio_od", false, desc);
    }

#ifdef PLATFORM_BBB
    // On the AM335x beagles, each pin is only attached to one PRU
    if (mode == "pru0out" || mode == "pru1out") {
        mode = "pruout";
    }
    if (mode == "pru0in" || mode == "pru1in") {
        mode = "pruin";
    }

    snprintf(dir_name, sizeof(dir_name),
             "/sys/devices/platform/ocp/ocp:%s_pinmux/state",
             pinName);
    FILE* dir = fopen(dir_name, "w");
    if (dir) {
        fprintf(dir, "%s\n", mode.c_str());
        fclose(dir);
    }
#endif

    if (mode == "i2c") {
        // GPIODCapabilities::configPin("gpio", false, desc);
    } else if (mode == "pwm") {
        // GPIODCapabilities::configPin("gpio", false, desc);
    } else if (mode == "pruout" || mode == "pru0out" || mode == "pru1out") {
        GPIODCapabilities::configPin("gpio", false, desc);
    } else if (mode == "pruin" || mode == "pru0in" || mode == "pru1in") {
#ifdef PLATFORM_BB64
        GPIODCapabilities::configPin("gpio", false, desc);
#endif
    } else if (mode == "uart") {
#ifdef PLATFORM_BB64
        GPIODCapabilities::configPin("gpio", false, desc);
#endif
    } else {
        // gpio
        rc = GPIODCapabilities::configPin(m, directionOut, desc);
    }

    if (FileExists("/usr/bin/pinctrl") && pinName[0] == 'P' && pinName[2] == '_') {
        char buf[256];
        // Use the normalized "mode", not the original "m": on am335x the pinctrl
        // tool only knows "pruout"/"pruin" (each pin binds to a single PRU) and
        // pru0out/pru1out were already collapsed to pruout above. On AM62x the
        // tool takes pru0out/pru1out and "mode" is left un-normalized, so this is
        // correct on both platforms. Passing the raw pru0out/pru1out here made
        // pinctrl reject the mode ("Unknown mode") and left the pin as gpio.
        std::string pm = mode;
        if (m == "default") {
            pm = "gpio";
        }
        if (m == "gpio" && directionOut) {
            pm = "gpio_out";
        }
        snprintf(buf, 256, "/usr/bin/pinctrl -s %s %s", pinName, pm.c_str());
        // printf("%s\n", buf);
        system(buf);
    }

    if (i2cBus >= 0 && enableI2C) {
        enableOledScreen(i2cBus, true);
    }
    return rc;
}

bool BBBPinCapabilities::setupPWM(int maxValue) const {
    if (pwm != -1 && (bbbPWMDutyFiles[pwm * 2 + subPwm] == nullptr)) {
        // set pin
        setupBBBMemoryMap();

        configPin("pwm", true, "PWM");
        int chipNum = getBBBPWMChipNum(pwm);
        char dir_name[128];
        snprintf(dir_name, sizeof(dir_name), "%s%d/export", bbbPWMDeviceName, chipNum);
        FILE* dir = fopen(dir_name, "w");
        if (!dir) {
            return false;
        }
        fprintf(dir, "%d", subPwm);
        fclose(dir);

        snprintf(dir_name, sizeof(dir_name), "%s%d/pwm%d/period",
                 bbbPWMDeviceName, chipNum, subPwm);
        dir = fopen(dir_name, "w");
        if (!dir) {
            return false;
        }
        fprintf(dir, "%d", maxValue);
        fclose(dir);

        snprintf(dir_name, sizeof(dir_name), "%s%d/pwm%d/duty_cycle",
                 bbbPWMDeviceName, chipNum, subPwm);
        dir = fopen(dir_name, "w");
        if (!dir) {
            return false;
        }
        fprintf(dir, "0");
        fflush(dir);
        bbbPWMDutyFiles[pwm * 2 + subPwm] = dir;

        snprintf(dir_name, sizeof(dir_name), "%s%d/pwm%d/enable",
                 bbbPWMDeviceName, chipNum, subPwm);
        dir = fopen(dir_name, "w");
        if (!dir) {
            return false;
        }
        fprintf(dir, "1");
        fclose(dir);
        return true;
    }
    return false;
}

void BBBPinCapabilities::setPWMValue(int value) const {
    if (pwm != -1 && bbbPWMDutyFiles[pwm * 2 + subPwm]) {
        setupBBBMemoryMap();
        fprintf(bbbPWMDutyFiles[pwm * 2 + subPwm], "%d", value);
        fflush(bbbPWMDutyFiles[pwm * 2 + subPwm]);
    }
}
// PWM locations
#define PWMSS0_BASE 0x48300000
#define PWMSS1_BASE 0x48302000
#define PWMSS2_BASE 0x48304000

int BBBPinCapabilities::getPWMRegisterAddress() const {
    // need to add 0x200 to the base address to get the
    // address to the eHRPWM register which is what we really use
    if (pwm == 0) {
        return PWMSS0_BASE + 0x200;
    } else if (pwm == 1) {
        return PWMSS1_BASE + 0x200;
    } else if (pwm == 2) {
        return PWMSS2_BASE + 0x200;
    }
    return 0;
}

class NullBBBPinCapabilities : public BBBPinCapabilities {
public:
    NullBBBPinCapabilities() :
        BBBPinCapabilities("-none-", 0, 0) {}
    virtual const PinCapabilities* ptr() const override { return nullptr; }
};
static NullBBBPinCapabilities NULL_BBB_INSTANCE;

const PinCapabilities& BBBPinProvider::getPinByName(const std::string& name) {
    for (auto& a : BBB_PINS) {
        if (a.name == name) {
            return a;
        }
    }
    return NULL_BBB_INSTANCE;
}

const PinCapabilities& BBBPinProvider::getPinByGPIO(int chip, int gpio) {
#ifdef PLATFORM_BBB
    if (chip == 0) {
        chip = gpio / 32;
        gpio = gpio % 32;
    }
#endif
    for (auto& a : BBB_PINS) {
        if (a.gpioIdx == chip && a.gpio == gpio) {
            return a;
        }
    }
    return NULL_BBB_INSTANCE;
}

void BBBPinProvider::Init() {
    if (BBB_PINS.empty()) {
#ifdef PLATFORM_BBB
        if (getBeagleBoneType() == PocketBeagle) {
            BBB_PINS.emplace_back("P1-02", 87).setPRU(1, 9);
            BBB_PINS.emplace_back("P1-04", 89).setPRU(1, 11);
            BBB_PINS.emplace_back("P1-06", 5).setI2C(1);
            BBB_PINS.emplace_back("P1-08", 2).setPwm(0, 0).setUART("ttyS2-rx");
            BBB_PINS.emplace_back("P1-10", 3).setPwm(0, 1).setUART("ttyS2-tx");
            BBB_PINS.emplace_back("P1-12", 4).setI2C(1);
            BBB_PINS.emplace_back("P1-20", 20);
            BBB_PINS.emplace_back("P1-26", 12).setI2C(2);
            BBB_PINS.emplace_back("P1-28", 13).setI2C(2);
            BBB_PINS.emplace_back("P1-29", 117).setPRU(0, 7);
            BBB_PINS.emplace_back("P1-30", 43).setPRU(1, 15).setUART("ttyS0-tx");
            BBB_PINS.emplace_back("P1-31", 114).setPRU(0, 4);
            BBB_PINS.emplace_back("P1-32", 42).setPRU(1, 14).setUART("ttyS0-rx");
            BBB_PINS.emplace_back("P1-33", 111).setPRU(0, 1).setPwm(0, 1);
            BBB_PINS.emplace_back("P1-34", 26);
            BBB_PINS.emplace_back("P1-35", 88).setPRU(1, 10);
            BBB_PINS.emplace_back("P1-36", 110).setPRU(0, 0).setPwm(0, 0);
            BBB_PINS.emplace_back("P2-01", 50).setPwm(1, 0);
            BBB_PINS.emplace_back("P2-02", 59);
            BBB_PINS.emplace_back("P2-03", 23).setPwm(2, 1);
            BBB_PINS.emplace_back("P2-04", 58);
            BBB_PINS.emplace_back("P2-05", 30).setUART("ttyS4-rx");
            BBB_PINS.emplace_back("P2-06", 57);
            BBB_PINS.emplace_back("P2-07", 31).setUART("ttyS4-tx");
            BBB_PINS.emplace_back("P2-08", 60);
            BBB_PINS.emplace_back("P2-09", 15).setUART("ttyS1-tx");
            BBB_PINS.emplace_back("P2-10", 52);
            BBB_PINS.emplace_back("P2-11", 14).setUART("ttyS1-rx");
            BBB_PINS.emplace_back("P2-17", 65);
            BBB_PINS.emplace_back("P2-18", 47);
            BBB_PINS.emplace_back("P2-19", 27);
            BBB_PINS.emplace_back("P2-20", 64);
            BBB_PINS.emplace_back("P2-22", 46);
            BBB_PINS.emplace_back("P2-24", 44).setPRU(0, 14);
            BBB_PINS.emplace_back("P2-25", 41).setUART("ttyS4-tx");
            BBB_PINS.emplace_back("P2-27", 40).setUART("ttyS4-rx");
            BBB_PINS.emplace_back("P2-28", 116).setPRU(0, 6);
            BBB_PINS.emplace_back("P2-29", 7).setUART("ttyS3-tx");
            BBB_PINS.emplace_back("P2-30", 113).setPRU(0, 3);
            BBB_PINS.emplace_back("P2-31", 19);
            BBB_PINS.emplace_back("P2-32", 112).setPRU(0, 2);
            BBB_PINS.emplace_back("P2-33", 45).setPRU(0, 15);
            BBB_PINS.emplace_back("P2-34", 115).setPRU(0, 5);
            BBB_PINS.emplace_back("P2-35", 86).setPRU(1, 8);
        } else {
            BBB_PINS.emplace_back("P8-03", 38);
            BBB_PINS.emplace_back("P8-04", 39);
            BBB_PINS.emplace_back("P8-05", 34);
            BBB_PINS.emplace_back("P8-06", 35);
            BBB_PINS.emplace_back("P8-07", 66);
            BBB_PINS.emplace_back("P8-08", 67);
            BBB_PINS.emplace_back("P8-09", 69);
            BBB_PINS.emplace_back("P8-10", 68);
            BBB_PINS.emplace_back("P8-11", 45).setPRU(0, 15);
            BBB_PINS.emplace_back("P8-12", 44).setPRU(0, 14);
            BBB_PINS.emplace_back("P8-13", 23).setPwm(2, 1);
            BBB_PINS.emplace_back("P8-14", 26);
            BBB_PINS.emplace_back("P8-15", 47);
            BBB_PINS.emplace_back("P8-16", 46);
            BBB_PINS.emplace_back("P8-17", 27);
            BBB_PINS.emplace_back("P8-18", 65);
            BBB_PINS.emplace_back("P8-19", 22).setPwm(2, 0);
            BBB_PINS.emplace_back("P8-20", 63).setPRU(1, 13);
            BBB_PINS.emplace_back("P8-21", 62).setPRU(1, 12);
            BBB_PINS.emplace_back("P8-22", 37);
            BBB_PINS.emplace_back("P8-23", 36);
            BBB_PINS.emplace_back("P8-24", 33);
            BBB_PINS.emplace_back("P8-25", 32);
            BBB_PINS.emplace_back("P8-26", 61);
            BBB_PINS.emplace_back("P8-27", 86).setPRU(1, 8);
            BBB_PINS.emplace_back("P8-28", 88).setPRU(1, 10);
            BBB_PINS.emplace_back("P8-29", 87).setPRU(1, 9);
            BBB_PINS.emplace_back("P8-30", 89).setPRU(1, 11);
            BBB_PINS.emplace_back("P8-31", 10);
            BBB_PINS.emplace_back("P8-32", 11);
            BBB_PINS.emplace_back("P8-33", 9);
            BBB_PINS.emplace_back("P8-34", 81).setPwm(1, 1);
            BBB_PINS.emplace_back("P8-35", 8);
            BBB_PINS.emplace_back("P8-36", 80).setPwm(1, 0);
            BBB_PINS.emplace_back("P8-37", 78).setUART("ttyS5-tx");
            BBB_PINS.emplace_back("P8-38", 79).setUART("ttyS5-rx");
            BBB_PINS.emplace_back("P8-39", 76).setPRU(1, 6);
            BBB_PINS.emplace_back("P8-40", 77).setPRU(1, 7);
            BBB_PINS.emplace_back("P8-41", 74).setPRU(1, 4);
            BBB_PINS.emplace_back("P8-42", 75).setPRU(1, 5);
            BBB_PINS.emplace_back("P8-43", 72).setPRU(1, 2);
            BBB_PINS.emplace_back("P8-44", 73).setPRU(1, 3);
            BBB_PINS.emplace_back("P8-45", 70).setPRU(1, 0).setPwm(2, 0);
            BBB_PINS.emplace_back("P8-46", 71).setPRU(1, 1).setPwm(2, 1);
            BBB_PINS.emplace_back("P9-11", 30).setUART("ttyS4-rx");
            BBB_PINS.emplace_back("P9-12", 60);
            BBB_PINS.emplace_back("P9-13", 31).setUART("ttyS4-tx");
            BBB_PINS.emplace_back("P9-14", 50).setPwm(1, 0);
            BBB_PINS.emplace_back("P9-15", 48);
            BBB_PINS.emplace_back("P9-16", 51).setPwm(1, 1);
            BBB_PINS.emplace_back("P9-17", 5).setI2C(1);
            BBB_PINS.emplace_back("P9-18", 4).setI2C(1);
            BBB_PINS.emplace_back("P9-19", 13).setI2C(2);
            BBB_PINS.emplace_back("P9-20", 12).setI2C(2);
            BBB_PINS.emplace_back("P9-21", 3).setPwm(0, 1).setUART("ttyS2-tx");
            BBB_PINS.emplace_back("P9-22", 2).setPwm(0, 0).setUART("ttyS2-rx");
            BBB_PINS.emplace_back("P9-23", 49);
            BBB_PINS.emplace_back("P9-24", 15).setUART("ttyS1-tx");
            BBB_PINS.emplace_back("P9-25", 117).setPRU(0, 7);
            BBB_PINS.emplace_back("P9-26", 14).setUART("ttyS1-rx");
            BBB_PINS.emplace_back("P9-27", 115).setPRU(0, 5);
            BBB_PINS.emplace_back("P9-28", 113).setPRU(0, 3);
            BBB_PINS.emplace_back("P9-29", 111).setPRU(0, 1).setPwm(0, 1);
            BBB_PINS.emplace_back("P9-30", 112).setPRU(0, 2);
            BBB_PINS.emplace_back("P9-31", 110).setPRU(0, 0).setPwm(0, 0);
            BBB_PINS.emplace_back("P9-41", 20);
            BBB_PINS.emplace_back("P9-91", 116).setPRU(0, 6);
            BBB_PINS.emplace_back("P9-42", 7).setUART("ttyS3-tx");
            BBB_PINS.emplace_back("P9-92", 114).setPRU(0, 4);
        }
#endif
#ifdef PLATFORM_BB64
        BeagleBoneType tp = getBeagleBoneType();
        if (tp == PocketBeagle) {
            // The ttyS numbers are the PocketBeagle 2 device tree's serial
            // aliases, not TI's UART numbers: UART0 is ttyS7, UART2 is ttyS6
            // and UART6 is ttyS2 (the console).  ttyS0 is the wakeup UART that
            // the firmware owns, and reaches no header pin.
            BBB_PINS.emplace_back("P1-02", 3, 10).setPRU(1, 0);
            BBB_PINS.emplace_back("P1-04", 3, 12).setPRU(1, 2);
            BBB_PINS.emplace_back("P1-06", 3, 13).setUART("ttyS1-rx");
            BBB_PINS.emplace_back("P1-08", 3, 14).setUART("ttyS1-tx");
            BBB_PINS.emplace_back("P1-10", 3, 7).setUART("ttyS2-rx");
            BBB_PINS.emplace_back("P1-12", 3, 8).setUART("ttyS2-tx");
            BBB_PINS.emplace_back("P1-13", 2, 36).setPRU(0, 13);
            BBB_PINS.emplace_back("P1-19", 3, 1).setPRU(0, 0);
            BBB_PINS.emplace_back("P1-20", 2, 50).setPRU(1, 5).setPRU(0, 13).setUART("ttyS4-tx");
            BBB_PINS.emplace_back("P1-21", 3, 6).setPRU(0, 16);
            BBB_PINS.emplace_back("P1-23", 3, 5).setPRU(0, 4);
            BBB_PINS.emplace_back("P1-25", 3, 4).setPRU(0, 3);
            BBB_PINS.emplace_back("P1-26", 2, 44).setUART("ttyS4-tx").setI2C(2);
            BBB_PINS.emplace_back("P1-27", 3, 3).setPRU(0, 2);
            BBB_PINS.emplace_back("P1-28", 2, 43).setPRU(0, 19).setUART("ttyS4-rx").setI2C(2);
            BBB_PINS.emplace_back("P1-29", 2, 62).setPRU(1, 17).setPRU(0, 7);
            BBB_PINS.emplace_back("P1-30", 3, 21).setUART("ttyS7-tx");
            BBB_PINS.emplace_back("P1-31", 2, 59).setPRU(1, 13).setPRU(0, 4);
            BBB_PINS.emplace_back("P1-32", 3, 20).setUART("ttyS7-rx");
            BBB_PINS.emplace_back("P1-33", 2, 56).setPRU(1, 10).setPRU(0, 1);
            BBB_PINS.emplace_back("P1-33b", 3, 29);
            BBB_PINS.emplace_back("P1-34", 3, 2).setPRU(0, 1);
            BBB_PINS.emplace_back("P1-35", 2, 88).setPRU(1, 1); ///?
            BBB_PINS.emplace_back("P1-36", 2, 55).setPRU(1, 9).setPRU(0, 0);
            BBB_PINS.emplace_back("P1-36b", 3, 28);

            BBB_PINS.emplace_back("P2-01", 3, 11);
            BBB_PINS.emplace_back("P2-02", 2, 45).setUART("ttyS6-rx").setPRU(1, 0).setPRU(0, 8);
            BBB_PINS.emplace_back("P2-03", 3, 9);
            BBB_PINS.emplace_back("P2-04", 2, 46).setUART("ttyS6-tx").setPRU(1, 1).setPRU(0, 9);
            BBB_PINS.emplace_back("P2-05", 3, 24).setUART("ttyS5-rx");
            BBB_PINS.emplace_back("P2-06", 2, 47).setUART("ttyS3-rx").setPRU(1, 2).setPRU(0, 10);
            BBB_PINS.emplace_back("P2-07", 3, 25).setUART("ttyS5-tx");
            BBB_PINS.emplace_back("P2-08", 2, 48).setUART("ttyS3-tx").setPRU(1, 3).setPRU(0, 11);
            BBB_PINS.emplace_back("P2-09", 3, 22).setUART("ttyS6-rx");
            BBB_PINS.emplace_back("P2-10", 2, 91).setPRU(1, 4); ///?
            BBB_PINS.emplace_back("P2-11", 3, 23).setUART("ttyS6-tx");
            BBB_PINS.emplace_back("P2-17", 2, 64).setPRU(1, 19).setPRU(0, 19); ///?
            BBB_PINS.emplace_back("P2-18", 2, 53).setUART("ttyS2-rx").setPRU(1, 16).setPRU(0, 17);
            BBB_PINS.emplace_back("P2-19", 3, 0).setPRU(1, 16);
            BBB_PINS.emplace_back("P2-20", 2, 49).setUART("ttyS4-rx").setPRU(1, 4).setPRU(0, 12);
            BBB_PINS.emplace_back("P2-22", 2, 63).setPRU(1, 18).setPRU(0, 18);
            BBB_PINS.emplace_back("P2-24", 2, 51).setUART("ttyS5-rx").setPRU(1, 6).setPRU(0, 14);
            BBB_PINS.emplace_back("P2-25", 3, 19);
            BBB_PINS.emplace_back("P2-27", 3, 18);
            BBB_PINS.emplace_back("P2-28", 2, 61).setPRU(1, 15).setPRU(0, 6);
            BBB_PINS.emplace_back("P2-29", 2, 40).setPRU(0, 16);
            BBB_PINS.emplace_back("P2-29b", 3, 17);
            BBB_PINS.emplace_back("P2-30", 2, 58).setPRU(1, 12).setPRU(0, 3);
            BBB_PINS.emplace_back("P2-31", 3, 15).setPRU(1, 3);
            BBB_PINS.emplace_back("P2-32", 2, 57).setPRU(1, 11).setPRU(0, 2);
            BBB_PINS.emplace_back("P2-33", 2, 52).setPRU(1, 7).setPRU(0, 15).setUART("ttyS5-tx");
            BBB_PINS.emplace_back("P2-34", 2, 60).setPRU(1, 14).setPRU(0, 5);
            BBB_PINS.emplace_back("P2-35", 2, 54).setUART("ttyS2-tx").setPRU(1, 8).setPRU(0, 16);
            BBB_PINS.emplace_back("P2-36", 3, 16);

            // The BOOT button.  It drives the bootmode pads, so after boot it
            // reads as a plain input: GPIO0_28 is 0 when idle and 1 while held
            // (GPIO0_26 does the same).  GPIO0_18 also follows it, inverted,
            // but only on the Industrial.  The bootmode resistors set the idle
            // level, and the name keeps configPin() from running pinctrl, so a
            // pull-up/down mode can't remux the pad against them.
            BBB_PINS.emplace_back("BOOT", 2, 28);
        } else {
            printf("Unknown type: %d\n", getBeagleBoneType());
        }
#endif
    }
}

std::vector<std::string> BBBPinProvider::getPinNames() {
    std::vector<std::string> ret;
    for (auto& a : BBB_PINS) {
        ret.push_back(a.name);
    }
    return ret;
}
const PinCapabilities& BBBPinProvider::getPinByUART(const std::string& n) {
    for (auto& a : BBB_PINS) {
        if (a.uart == n) {
            return a;
        }
    }
    return NULL_BBB_INSTANCE;
}
