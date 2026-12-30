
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
#include "log.h"

#include "../../settings.h"
#include "../PixelOverlayModel.h"

#include <cmath>
#include <mutex>
#include <math.h>
#include <time.h>

#ifdef HAS_GSTREAMER
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#endif

#include "wled.h"

#include "kiss_fftr.h"
#include "../../Warnings.h"
#include "../../mediaoutput/GStreamerOut.h"
#include "../../WLEDAudioSync.h"

uint8_t blendingStyle = 0; // effect blending/transitionig style

uint16_t rand16seed = 0;
time_t localTime = time(nullptr);
uint8_t randomPaletteChangeTime = 0;
bool stateChanged = false;
byte lastRandomIndex = 0;
char* ledmapNames[WLED_MAX_LEDMAPS] = { nullptr };
uint16_t ledMaps = 0xFFFF;
std::vector<BusConfig> busConfigs;
uint8_t errorFlag = 0;

uint8_t briS = (128);      // default brightness
uint8_t bri = (briS);      // global brightness (set)
uint8_t briOld = (0);      // global brightness while in transition loop (previous iteration)
uint8_t briT = (0);        // global brightness during transition
uint8_t briLast = (128);   // brightness before turned off. Used for toggle function
uint8_t whiteLast = (128); // white channel before turned off. Used for toggle function in ir.cpp

bool useHarmonicRandomPalette = true;
bool useGlobalLedBuffer = false;
uint8_t realtimeMode = 0;
bool realtimeRespectLedMaps = true;

char settingsPIN[5] = ""; // PIN for settings pages
bool correctPIN = 0;
unsigned long lastEditTime = 0;

FakeFL FastLED;
Bus BusManager::bus;
WLEDFileSystem WLED_FS;

int hour(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_hour;
}
int minute(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_min;
}
int second(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_sec;
}
int day(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_mday;
}
// TimeLib semantics, which the WLED effects were written against: month()
// is 1-12, year() the full year, weekday() 1-7 with Sunday = 1. These
// returned tm_mon and tm_year as-is, so January printed "Err" and #YYYY "126".
int month(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_mon + 1;
}
int year(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_year + 1900;
}
int weekday(time_t t) {
    struct tm tm;
    localtime_r(&t, &tm);
    return tm.tm_wday + 1;
}
static const char* monthShortNames_P[] = { "Err", "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static const char* monthNames_P[] = { "Err", "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
// Index 0 is "Err"; anything outside the table maps there too rather than
// handing sprintf a pointer from past the end of the array.
const char* monthStr(uint8_t m) {
    return monthNames_P[m <= 12 ? m : 0];
}
const char* monthShortStr(uint8_t m) {
    return monthShortNames_P[m <= 12 ? m : 0];
}

static const char* datStrShort_P[] = { "Err", "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char* datStr_P[] = { "Err", "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
const char* dayStr(uint8_t day) {
    return datStr_P[day <= 7 ? day : 0];
}
const char* dayShortStr(uint8_t day) {
    return datStrShort_P[day <= 7 ? day : 0];
}

uint16_t XY(uint8_t x, uint8_t y) {
    return x;
}
uint32_t get_millisecond_timer() {
    return GetMonotonicTimeMS();
}

// RMS average
static float fftAddAvgRMS(int from, int to, float* samples) {
    double result = 0.0;
    for (int i = from; i <= to; i++) {
        result += samples[i] * samples[i];
    }
    return sqrtf(result / float(to - from + 1));
}

static float fftAddAvg(int from, int to, float* samples) {
    if (from == to)
        return samples[from];               // small optimization
    return fftAddAvgRMS(from, to, samples); // use SMS
}

/*
static void GenerateSinWave(std::array<float, NUM_SAMPLES> &samples, float sampleRate, float frequency = 440)
{
    float sampleDurationSeconds = 1.0 / sampleRate;
    for (int i = 0; i < NUM_SAMPLES; ++i) {
        double sampleTime = (float)(i) * sampleDurationSeconds;
        samples[i] = std::sin(2.0 * 3.14159 * frequency * sampleTime);
    }
}
void HammingWindow(std::array<float, NUM_SAMPLES> &samples)
{
    static const double a0 = 25.0 / 46.0;
    static const double a1 = 1 - a0;
    for (int i = 0; i < NUM_SAMPLES; ++i)
        samples[i] *= a0 - a1 * cos((2.0 * 3.14159 * i) / NUM_SAMPLES);
}
*/

class WLEDAudioReactiveSoundSource {
public:
    WLEDAudioReactiveSoundSource() {
    }
    ~WLEDAudioReactiveSoundSource() {
#ifdef HAS_GSTREAMER
        if (gstPipeline) {
            gst_element_set_state(gstPipeline, GST_STATE_NULL);
            gst_object_unref(gstPipeline);
            gstPipeline = nullptr;
        }
#endif
    }
    static void InputAudioCallback(WLEDAudioReactiveSoundSource* p, uint8_t* stream, int len) {
        int16_t* data = (int16_t*)stream;
        int numSamples = len / sizeof(int16_t);
        int start = 0;
        if (numSamples > NUM_SAMPLES) {
            numSamples = NUM_SAMPLES;
            start = numSamples - NUM_SAMPLES;
        }
        p->inputSamples.fill(0);
        for (int i = 0; i < numSamples; i++) {
            p->inputSamples[i] = data[start + i] / 32768.0f;
        }
    }

#ifdef HAS_GSTREAMER
    // Open a PipeWire audio source via GStreamer pipewiresrc.
    // dev is the PipeWire node.name (e.g. "alsa_input.usb-0d8c_USB_Sound_Device-00.analog-stereo")
    void openGStreamerCapture(const std::string& dev) {
        GStreamerOutput::EnsureGStreamerInit();

        // Build pipeline: pipewiresrc target-object=<node> ! audioconvert ! audioresample !
        //   audio/x-raw,format=S16LE,channels=1,rate=44100 ! appsink name=wledsink
        // The node name is set as a property after parsing, never pasted into
        // the description: it comes from the WLEDAudioInput setting (writable
        // over the network), and pasted in, "x ! filesrc location=... ! ..."
        // added elements that read or wrote any file as root.
        std::string pipelineStr =
            "pipewiresrc name=wledsrc ! audioconvert ! audioresample ! "
            "audio/x-raw,format=S16LE,channels=1,rate=44100 ! "
            "appsink name=wledsink max-buffers=2 drop=true";

        GError* error = nullptr;
        gstPipeline = gst_parse_launch(pipelineStr.c_str(), &error);
        if (error) {
            WarningHolder::AddWarning(52, "WLED Sound Reactive - GStreamer pipeline error: " + std::string(error->message));
            LogErr(VB_MEDIAOUT, "WLED GStreamer capture pipeline error: %s\n", error->message);
            g_error_free(error);
            if (gstPipeline) {
                gst_object_unref(gstPipeline);
                gstPipeline = nullptr;
            }
            return;
        }
        if (GstElement* src = gst_bin_get_by_name(GST_BIN(gstPipeline), "wledsrc")) {
            g_object_set(src, "target-object", dev.c_str(), nullptr);
            gst_object_unref(src);
        }

        GstElement* appsink = gst_bin_get_by_name(GST_BIN(gstPipeline), "wledsink");
        if (!appsink) {
            WarningHolder::AddWarning(52, "WLED Sound Reactive - Could not find appsink in pipeline");
            gst_object_unref(gstPipeline);
            gstPipeline = nullptr;
            return;
        }
        gst_app_sink_set_emit_signals(GST_APP_SINK(appsink), FALSE);
        gstAppsink = appsink;

        // On the system clock, not the GstPipeWireClock pipewiresrc offers,
        // as the RTSP audio bridge and Opus sender do: that clock reads the
        // stream's driver position and stops advancing when the stream's
        // time reports no rate, and the appsink waits on it before taking
        // each buffer, so audio sync sent nothing more and reactive effects
        // went still.
        GstClock* sysClock = gst_system_clock_obtain();
        gst_pipeline_use_clock(GST_PIPELINE(gstPipeline), sysClock);
        gst_object_unref(sysClock);

        GstStateChangeReturn ret = gst_element_set_state(gstPipeline, GST_STATE_PLAYING);
        if (ret == GST_STATE_CHANGE_FAILURE) {
            WarningHolder::AddWarning(52, "WLED Sound Reactive - Could not start GStreamer capture pipeline for: " + dev);
            LogErr(VB_MEDIAOUT, "WLED GStreamer capture: failed to start pipeline for %s\n", dev.c_str());
            gst_object_unref(appsink);
            gstAppsink = nullptr;
            gst_object_unref(gstPipeline);
            gstPipeline = nullptr;
            return;
        }

        inputSampleRate = 44100;
        gstCaptureActive = true;
        LogInfo(VB_MEDIAOUT, "WLED GStreamer capture: opened PipeWire source '%s'\n", dev.c_str());
    }

    bool pullGStreamerSamples() {
        if (!gstAppsink)
            return false;

        GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(gstAppsink), 0);
        if (!sample)
            return false;

        GstBuffer* buffer = gst_sample_get_buffer(sample);
        GstMapInfo map;
        if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
            int16_t* data = (int16_t*)map.data;
            int numSamples = map.size / sizeof(int16_t);
            int start = 0;
            if (numSamples > NUM_SAMPLES) {
                start = numSamples - NUM_SAMPLES;
                numSamples = NUM_SAMPLES;
            }
            inputSamples.fill(0);
            // Normalize S16 to +/-1.0. computeAudioFrame() assumes that range
            // -- the "Playing Media" tap feeds it F32LE samples already scaled
            // that way. Handing it raw int16 puts every value 32768x too high,
            // which pins volumeSmth and all 16 FFT bins at 255 and stops
            // samplePeak ever firing, so reactive effects sit flat.
            for (int i = 0; i < numSamples; i++) {
                inputSamples[i] = data[start + i] / 32768.0f;
            }
            gst_buffer_unmap(buffer, &map);
        }
        gst_sample_unref(sample);
        return true;
    }

    void openGStreamerAlsaCapture(const std::string& dev) {
        GStreamerOutput::EnsureGStreamerInit();

        // Build pipeline: alsasrc device=<dev> ! audioconvert ! audioresample !
        //   audio/x-raw,format=S16LE,channels=1,rate=44100 ! appsink
        // The device is set as a property, not pasted into the description;
        // see openGStreamerCapture().
        std::string pipelineStr =
            "alsasrc name=wledsrc ! audioconvert ! audioresample ! "
            "audio/x-raw,format=S16LE,channels=1,rate=44100 ! "
            "appsink name=wledsink max-buffers=2 drop=true";

        GError* error = nullptr;
        gstPipeline = gst_parse_launch(pipelineStr.c_str(), &error);
        if (error) {
            WarningHolder::AddWarning(52, "WLED Sound Reactive - Could not open Audio Input Device: " + dev + "  Error: " + std::string(error->message));
            LogErr(VB_MEDIAOUT, "WLED GStreamer ALSA capture pipeline error: %s\n", error->message);
            g_error_free(error);
            if (gstPipeline) {
                gst_object_unref(gstPipeline);
                gstPipeline = nullptr;
            }
            return;
        }
        if (GstElement* src = gst_bin_get_by_name(GST_BIN(gstPipeline), "wledsrc")) {
            g_object_set(src, "device", dev.c_str(), nullptr);
            gst_object_unref(src);
        }

        GstElement* appsink = gst_bin_get_by_name(GST_BIN(gstPipeline), "wledsink");
        if (!appsink) {
            WarningHolder::AddWarning(52, "WLED Sound Reactive - Could not find appsink in pipeline");
            gst_object_unref(gstPipeline);
            gstPipeline = nullptr;
            return;
        }
        gst_app_sink_set_emit_signals(GST_APP_SINK(appsink), FALSE);
        gstAppsink = appsink;

        GstStateChangeReturn ret = gst_element_set_state(gstPipeline, GST_STATE_PLAYING);
        if (ret == GST_STATE_CHANGE_FAILURE) {
            WarningHolder::AddWarning(52, "WLED Sound Reactive - Could not start ALSA capture for: " + dev);
            LogErr(VB_MEDIAOUT, "WLED GStreamer ALSA capture: failed to start pipeline for %s\n", dev.c_str());
            gst_object_unref(appsink);
            gstAppsink = nullptr;
            gst_object_unref(gstPipeline);
            gstPipeline = nullptr;
            return;
        }

        inputSampleRate = 44100;
        gstCaptureActive = true;
        LogInfo(VB_MEDIAOUT, "WLED GStreamer ALSA capture: opened device '%s'\n", dev.c_str());
    }
#endif

    void openAudioDevice(const std::string& dev) {
#ifdef HAS_GSTREAMER
        // In PipeWire mode, dev is a PipeWire node.name — use GStreamer pipewiresrc
        if (isPipeWireBackend()) {
            openGStreamerCapture(dev);
            return;
        }
        // ALSA mode — use GStreamer alsasrc
        openGStreamerAlsaCapture(dev);
#else
        WarningHolder::AddWarning(52, "WLED Sound Reactive - Audio capture requires GStreamer");
#endif
    }

    bool getAudioSamples(std::array<float, NUM_SAMPLES>& samples, int& sampleRate) {
        // Called from the overlay effect thread (reactive effects) and the
        // WLEDAudioSync thread: both opened the capture on first use (one
        // pipeline leaked) and filled inputSamples at once.  Every pull is
        // non-blocking, so holding this over the call costs little.
        std::lock_guard<std::mutex> lk(sourceLock);
        if (sourceType == -1) {
            std::string source = getSetting("WLEDAudioInput", "-- Playing Media --");
            if (source == "-- Playing Media --") {
                sourceType = 0;
            } else {
                sourceType = 1;
                openAudioDevice(source);
            }
        }
        bool retValue = false;
        if (sourceType == 0) {
            // Playing Media — use GStreamer
#ifdef HAS_GSTREAMER
            retValue = GStreamerOutput::GetAudioSamples(&samples[0], NUM_SAMPLES, sampleRate);
#endif
        } else if (sourceType == 1) {
            // Audio Input — GStreamer capture (PipeWire or ALSA)
#ifdef HAS_GSTREAMER
            if (gstCaptureActive) {
                retValue = pullGStreamerSamples();
                if (retValue) {
                    samples = inputSamples;
                    sampleRate = inputSampleRate;
                }
                return retValue;
            }
#endif
        }
        return retValue;
    }

    std::mutex sourceLock;
    int sourceType = -1;
    std::array<float, NUM_SAMPLES> inputSamples;
    int inputSampleRate = 44100;
#ifdef HAS_GSTREAMER
    GstElement* gstPipeline = nullptr;
    GstElement* gstAppsink = nullptr;
    bool gstCaptureActive = false;
#endif

} WLED_SOUND_SOURCE;

// Free-function entry points (declared in wled.h) so external callers
// — notably WLEDAudioSync — can pull a sample buffer and run the same
// FFT pipeline the WLED reactive effects use, without holding a
// WS2812FXExt instance.
bool fetchAudioSamples(std::array<float, NUM_SAMPLES>& samples, int& sampleRate) {
    return WLED_SOUND_SOURCE.getAudioSamples(samples, sampleRate);
}

void computeAudioFrame(const std::array<float, NUM_SAMPLES>& samples,
                       int sampleRate,
                       AudioFrame& out) {
    // The FFT config (with its scratch buffer) and the volume smoothing below
    // are statics, used by every strip's service() and by the WLED Audio
    // Sync sender on its own thread; concurrent calls corrupted each other's
    // spectrum. Recursive: service() already holds it.
    std::lock_guard<std::recursive_mutex> l(WS2812FXExt::lock());
    static kiss_fftr_cfg cfg = kiss_fftr_alloc(NUM_SAMPLES, false, 0, 0);
    kiss_fft_cpx fft_out[NUM_SAMPLES];
    kiss_fftr(cfg, (kiss_fft_scalar*)samples.data(), fft_out);

    // Log-bin into 16 octave-ish buckets, mirroring WLED's binning. The loop
    // below fills buckets 0..17 (it stops when it would start an 18th) - at
    // 44.1/48kHz the top ~20 bins land in 17 - and only 0..15 are reported.
    std::array<float, 18> res{};
    float rate = sampleRate;
    int curBucket = 0;
    double freqnext = 440.0 * exp2f(((float)((1 + 1) * 8) - 69.0) / 12.0);
    int end = freqnext * (float)NUM_SAMPLES / rate;
    float binHzRange = rate / (float)NUM_SAMPLES;

    float maxValue = 0;
    int maxBin = 0;
    int maxBucket = 0;
    for (int bin = 0; bin < (NUM_SAMPLES / 2); ++bin) {
        if (bin > end) {
            curBucket++;
            if (curBucket == 18) break;
            freqnext = 440.0 * exp2f(((double)((curBucket + 1) * 8) - 69.0) / 12.0);
            end = freqnext * (double)NUM_SAMPLES / rate;
        }
        float nv = sqrtf(fft_out[bin].r * fft_out[bin].r + fft_out[bin].i * fft_out[bin].i);
        if (nv > maxValue) {
            maxValue = nv;
            maxBin = bin;
            maxBucket = curBucket;
        }
        res[curBucket] = std::max(res[curBucket], nv);
    }

    float maxRV = 0;
    for (int x = 0; x < 16; x++) {
        int v2 = round(log10(res[x]) * 120.0);
        if (v2 > 255) v2 = 255;
        if (v2 < 0) v2 = 0;
        out.fftResult[x] = static_cast<uint8_t>(v2);
        if (res[x] > maxRV) maxRV = res[x];
    }

    out.FFT_MajorPeak = (maxBin * binHzRange) + (binHzRange / 2);
    out.FFT_Magnitude = maxRV;

    // RMS / peak amplitude for the volume fields.
    float peakAmp = 0.0f;
    for (int i = 0; i < NUM_SAMPLES; ++i) {
        float a = std::fabs(samples[i]);
        if (a > peakAmp) peakAmp = a;
    }
    float instantVolume = std::min(255.0f, peakAmp * 255.0f);

    static float smoothedVolume = 0.0f;
    smoothedVolume = 0.7f * smoothedVolume + 0.3f * instantVolume;

    // Beat detection — same approach as the WLED audioreactive usermod:
    // an above-threshold step over the smoothed baseline marks a beat,
    // held for 50ms with a 100ms refractory window so receivers don't
    // miss it even with slower poll cadences.
    static uint64_t lastPeakMs = 0;
    uint64_t nowMsLocal = GetMonotonicTimeMS();
    uint8_t peakOut = 0;
    if (instantVolume > 12.0f &&
        instantVolume > smoothedVolume + 25.0f &&
        (nowMsLocal - lastPeakMs) >= 100) {
        lastPeakMs = nowMsLocal;
    }
    if (nowMsLocal - lastPeakMs < 50) peakOut = 1;

    out.volumeSmth = smoothedVolume;
    out.volumeRaw  = static_cast<uint16_t>(instantVolume);
    out.samplePeak = peakOut;
}

WS2812FXExt::WS2812FXExt() :
    WS2812FX() {
    pushCurrent(this);
    finalizeInit();
    popCurrent();
}
WS2812FXExt::WS2812FXExt(PixelOverlayModel* m, int map, int b,
                         uint8_t mode, uint8_t s, uint8_t i, uint8_t pal,
                         uint32_t c1, uint32_t c2, uint32_t c3,
                         uint8_t custom1, uint8_t custom2, uint8_t custom3,
                         int check1, int check2, int check3,
                         const std::string& text,
                         const PolarMode polarMode) :
    WS2812FX(), model(m), mapping(map), brightness(b) {
    WS2812FXExt::pushCurrent(this);

    // A Radial/Angular mapping asks the model for a polar view of its buffer.
    // It can decline -- no xLights layout on this player, this model missing
    // from it, too little geometry -- and then this behaves as Horizontal,
    // which is what an unrecognised mapping has always done.
    if (polarMode != PolarMode::None) {
        polar = m->getPolarMap(polarMode);
        if (polar == nullptr) {
            mapping = 0;
        }
    }
    Panel p;
    int segW, segH;
    if (polar) {
        // The segment IS the polar buffer: x = radius, y = angle (or the other
        // way round for the Angular modes). getLength() below must agree with
        // this or effects index past the LUT.
        segW = polar->width;
        segH = polar->height;
    } else if (mapping == 0 || mapping == 2) {
        segW = m->getWidth();
        segH = m->getHeight();
    } else {
        segW = m->getHeight();
        segH = m->getWidth();
    }
    // WLED takes a 1 x N segment as one pixel long; N x 1 is the same to busPixelXY().
    if (segW == 1 && segH > 1) {
        std::swap(segW, segH);
    }
    _segments.push_back(Segment(0, segW, 0, segH));
    p.width = segW;
    p.height = segH;
    isMatrix = segW > 1 && segH > 1;
    // Start in the chosen colors and palette: a change made with a transition
    // time fades from what the segment had, which here is WLED's default orange.
    const uint16_t transition = getTransition();
    setTransition(0);
    _segments[0].setMode(mode, true);
    _segments[0].speed = s;
    _segments[0].intensity = i;
    _segments[0].palette = pal;
    _segments[0].custom1 = custom1;
    _segments[0].custom2 = custom2;
    _segments[0].custom3 = custom3;
    _segments[0].check1 = check1;
    _segments[0].check2 = check2;
    _segments[0].check3 = check3;
    if (text != "") {
        // Not setName(): that caps the name at WLED_MAX_SEGNAME_LEN, and the
        // Scrolling Text effect takes its message from here. malloc, not
        // new[], because ~Segment free()s it.
        _segments[0].name = strdup(text.c_str());
    }
    _segments[0].refreshLightCapabilities();

    _segments[0].setColor(0, c1);
    _segments[0].setColor(1, c2);
    _segments[0].setColor(2, c3);
    setTransition(transition);

    um_data.u_size = UDATA_ELEMENTS;
    um_data.u_type = &udata_types[0];
    um_data.u_data = &udata_ptrs[0];
    um_data.u_data[0] = &volumeSmth; //*used (New)
    um_data.u_type[0] = UMT_FLOAT;
    um_data.u_data[1] = &volumeRaw; // used (New)
    um_data.u_type[1] = UMT_UINT16;
    um_data.u_data[2] = &fftResult[0]; //*used (Blurz, DJ Light, Noisemove, GEQ_base, 2D Funky Plank, Akemi)
    um_data.u_type[2] = UMT_BYTE_ARR;
    um_data.u_data[3] = &samplePeak; //*used (Puddlepeak, Ripplepeak, Waterfall)
    um_data.u_type[3] = UMT_BYTE;
    um_data.u_data[4] = &FFT_MajorPeak; //*used (Ripplepeak, Freqmap, Freqmatrix, Freqpixels, Freqwave, Gravfreq, Rocktaves, Waterfall)
    um_data.u_type[4] = UMT_FLOAT;
    um_data.u_data[5] = &my_magnitude; // used (New)
    um_data.u_type[5] = UMT_FLOAT;
    um_data.u_data[6] = &maxVol; // assigned in effect function from UI element!!! (Puddlepeak, Ripplepeak, Waterfall)
    um_data.u_type[6] = UMT_BYTE;
    um_data.u_data[7] = &binNum; // assigned in effect function from UI element!!! (Puddlepeak, Ripplepeak, Waterfall)
    um_data.u_type[7] = UMT_BYTE;

    /*
    micDataReal = 0.0f;
    volumeRaw = 0;
    volumeSmth = 0;
    sampleAgc = 0;
    sampleAvg = 0;
    sampleRaw = 0;
    rawSampleAgc = 0;
    my_magnitude = 0;
    FFT_Magnitude = 0;
    FFT_MajorPeak = 1;
    multAgc = 1;
    // reset FFT data
    memset(fftCalc, 0, sizeof(fftCalc));
    memset(fftAvg, 0, sizeof(fftAvg));
    memset(fftResult, 0, sizeof(fftResult));
    for (int i = (init ? 0 : 1); i < NUM_GEQ_CHANNELS; i += 2)
        fftResult[i] = 16; // make a tiny pattern
    inputLevel = 128;
      autoResetPeak();
    */

    panel.push_back(p);
    // Already current (pushed at the top). This used to push a second time,
    // which made the strip its own parent: the two pops that followed (here
    // and in the caller) left it current on this thread forever, dangling
    // once the effect was deleted, and clearInstance() then looped on it.
    finalizeInit();
    ownMaxWidth = Segment::maxWidth;
    ownMaxHeight = Segment::maxHeight;
    popCurrent();
}

WS2812FXExt::~WS2812FXExt() {
    um_data.u_type = nullptr;
    um_data.u_data = nullptr;
}

thread_local WS2812FXExt* currentStrip = nullptr;
WS2812FXExt* WS2812FXExt::getInstance() {
    WS2812FXExt* cs = currentStrip;
    if (cs == nullptr) {
        cs = new WS2812FXExt();
        currentStrip = cs;
    }
    return cs;
}
void WS2812FXExt::clearInstance() {
    while (currentStrip) {
        WS2812FXExt* e = currentStrip;
        currentStrip = currentStrip->parent;
        delete e;
    }
}

std::recursive_mutex& WS2812FXExt::lock() {
    static std::recursive_mutex m;
    return m;
}

void WS2812FXExt::pushCurrent(WS2812FXExt* e) {
    if (e) {
        e->parent = currentStrip;
        currentStrip = e;
        if (e->ownMaxWidth) {
            // Another strip's construction may have reset the shared matrix
            // geometry since this one was built; setPixelColorXY() indexes
            // with it.
            Segment::maxWidth = e->ownMaxWidth;
            Segment::maxHeight = e->ownMaxHeight;
        }
    } else if (currentStrip) {
        currentStrip = currentStrip->parent;
    }
}
void WS2812FXExt::popCurrent() {
    if (currentStrip) {
        currentStrip = currentStrip->parent;
    }
}

PixelOverlayModel* currentBusModel() {
    return currentStrip ? currentStrip->model : nullptr;
}

// RGBW capability is per-overlay-model, since FPP overlay models can be
// RGB (3bpp) or RGBW (4bpp). Whichever effect happens to be running
// queries the current strip's underlying model to decide.
bool Bus::hasWhite() const {
    auto* m = currentBusModel();
    return m && m->getBytesPerPixel() == 4;
}

// On RGBW models, default to AUTO_BRIGHTER so every existing WLED
// effect benefits from the white channel without needing to know
// about W. Effects that DO write W explicitly (Slow Transition's
// W(SEGCOLOR(0)) reads, future RGBW-aware additions) still work
// because the auto-white pass only fills W when the effect left it
// at zero.
uint8_t Bus::getAutoWhiteMode() const {
    return hasWhite() ? RGBW_MODE_AUTO_BRIGHTER : RGBW_MODE_MANUAL_ONLY;
}

int Bus::getLength() const {
    // Must match the Segment the WS2812FXExt constructor built, or an effect
    // walks off the end of the LUT.
    if (currentStrip->polar) {
        return (int)currentStrip->polar->indexToCell.size();
    }
    if (currentStrip->model) {
        return currentStrip->model->getWidth() * currentStrip->model->getHeight();
    }
    return 1;
}
/*
 * Turn a WLED linear index into a buffer cell of the current model.
 *
 * With a polar mapping this is one LUT lookup -- cheaper than the div/mod pair
 * the ordinary mappings need -- because the ORDER of the LUT already encodes
 * the layout. Returns false for a polar cell no pixel occupies; polar binning
 * is inherently sparse and those cells simply are not painted.
 */
static inline bool busPixelXY(int i, int& x, int& y) {
    int w = currentStrip->model->getWidth();

    if (currentStrip->polar) {
        const PolarBufferMap* pm = currentStrip->polar;
        if (i < 0 || (size_t)i >= pm->indexToCell.size()) {
            return false;
        }
        uint32_t cell = pm->indexToCell[i];
        if (cell == PolarBufferMap::Empty) {
            return false;
        }
        x = cell % w;
        y = cell / w;
        return true;
    }

    int h = currentStrip->model->getHeight();
    int mapping = currentStrip->mapping;
    if (mapping == 1 || mapping == 3) {
        y = i % h;
        x = i / h;
    } else {
        x = i % w;
        y = i / w;
    }

    if (mapping == 2) {
        y = h - y - 1;
    }
    if (mapping == 3) {
        x = w - x - 1;
    }
    return true;
}

uint32_t Bus::getPixelColor(int i) const {
    int x = 0, y = 0;
    if (!busPixelXY(i, x, y)) {
        return 0;
    }

    int r, g, b, wh;
    currentStrip->model->getOverlayPixelValue(x, y, r, g, b, wh);

    // Undo setPixelColor()'s brightness scale, as WLED does, or effects that
    // read pixels back apply it again each frame. Rounded up, so a pixel
    // written back unchanged stores the same value.
    int brightness = currentStrip->brightness;
    if (brightness != 128) {
        if (brightness <= 0) {
            return 0;
        }
        // No divide per pixel: ARMv6 (Pi Zero) and the BBB have none in hardware.
        static thread_local int lutBrightness = -1;
        static thread_local uint8_t lut[256];
        if (lutBrightness != brightness) {
            for (int v = 0; v < 256; v++) {
                lut[v] = std::min((v * 128 + brightness - 1) / brightness, 255);
            }
            lutBrightness = brightness;
        }
        r = lut[r & 0xFF];
        g = lut[g & 0xFF];
        b = lut[b & 0xFF];
        wh = lut[wh & 0xFF];
    }
    return (wh << 24) | (r << 16) | (g << 8) | b;
}
void Bus::setPixelColor(int i, uint32_t c) {
    int x = 0, y = 0;
    if (!busPixelXY(i, x, y)) {
        return;
    }
    int r = R(c);
    int g = G(c);
    int b = B(c);
    int wh = W(c);

    // RGBW auto-white extraction. Almost every WLED effect emits pure
    // RGB and leaves W=0; on RGBW overlay models we synthesize a W
    // value from the RGB so the white channel actually drives the
    // white LED. The bus reports its mode via getAutoWhiteMode():
    //   AUTO_BRIGHTER  - W = min(R,G,B), RGB unchanged (brighter overall)
    //   AUTO_ACCURATE  - W = min(R,G,B), subtract from RGB (color-faithful)
    //   MAX            - W = max(R,G,B), best for white-only LEDs
    //   MANUAL_ONLY    - leave W as-is (effect controls it directly)
    if (wh == 0 && currentStrip->model && currentStrip->model->getBytesPerPixel() == 4) {
        uint8_t aw = BusManager::bus.getAutoWhiteMode();
        int mn = std::min({r, g, b});
        if (aw == RGBW_MODE_AUTO_BRIGHTER) {
            wh = mn;
        } else if (aw == RGBW_MODE_AUTO_ACCURATE) {
            wh = mn;
            r -= mn; g -= mn; b -= mn;
        } else if (aw == RGBW_MODE_MAX) {
            wh = std::max({r, g, b});
        }
    }

    int brightness = currentStrip->brightness;
    r = r * brightness / 128;
    g = g * brightness / 128;
    b = b * brightness / 128;
    wh = wh * brightness / 128;
    currentStrip->model->setOverlayPixelValue(x, y, min(r, 255), min(g, 255), min(b, 255), min(wh, 255));
}

bool UsermodManager::getUMData(um_data_t** um_data, uint8_t mod_id) {
    return false;
}
CRGB getCRGBForBand(int x, uint8_t* fftResult, int pal) {
    CRGB value;
    CHSV hsv;
    if (pal == 71) { // bit hacky to use palette id here, but don't want to litter the code with lots of different methods. TODO: add enum for palette creation type
        if (x == 1) {
            value = CRGB(fftResult[10] / 2, fftResult[4] / 2, fftResult[0] / 2);
        } else if (x == 255) {
            value = CRGB(fftResult[10] / 2, fftResult[0] / 2, fftResult[4] / 2);
        } else {
            value = CRGB(fftResult[0] / 2, fftResult[4] / 2, fftResult[10] / 2);
        }
    } else if (pal == 72) {
        int b = map(x, 0, 255, 0, 8);                                      // convert palette position to lower half of freq band
        hsv = CHSV(fftResult[b], 255, map(fftResult[b], 0, 255, 30, 255)); // pick hue
        hsv2rgb_rainbow(hsv, value);                                       // convert to R,G,B
    }
    return value;
}
void WS2812FXExt::processSamples(std::array<float, NUM_SAMPLES>& samples, int sampleRate) {
    // Delegate the FFT + binning + RMS + beat work to the free helper
    // so WLEDAudioSync's broadcast thread can run the same pipeline
    // without holding a WS2812FXExt instance. We then copy the result
    // into our own per-instance um_data fields for FX.cpp to read.
    AudioFrame f{};
    computeAudioFrame(samples, sampleRate, f);

    uint8_t* dstFft = (uint8_t*)um_data.u_data[2];
    std::memcpy(dstFft, f.fftResult, 16);
    FFT_MajorPeak = f.FFT_MajorPeak;
    my_magnitude  = f.FFT_Magnitude;
    volumeSmth    = f.volumeSmth;
    volumeRaw     = f.volumeRaw;
    samplePeak    = f.samplePeak;

    // maxVol/binNum aren't part of AudioFrame (they're a couple of
    // decorative scalars only a few effects read); recompute cheaply.
    int maxV = 0, maxBucket = 0;
    for (int x = 0; x < 16; x++) {
        if (f.fftResult[x] > maxV) { maxV = f.fftResult[x]; maxBucket = x; }
    }
    maxVol = maxV;
    binNum = maxBucket;

    if (volumeSmth < 1) my_magnitude = 0.001f;
}
// Currently 4 types defined, to be fine tuned and new types added
typedef enum UM_SoundSimulations {
    UMS_BeatSin = 0,
    UMS_WeWillRockYou,
    UMS_10_13,
    UMS_14_3
} um_soundSimulations_t;
um_data_t* WS2812FXExt::getAudioSamples(int simulationId) {
    // Network audio source has highest priority — when WLEDAudioSync
    // is in receive mode and we have a recent packet, drop the local
    // FFT entirely and use the network values. If no recent packet,
    // fall through to the normal local-audio path.
    if (WLEDAudioSync::INSTANCE.InjectCachedFrame(
            fftResult.data(), volumeSmth, volumeRaw, samplePeak,
            my_magnitude, FFT_MajorPeak)) {
        return &um_data;
    }

    std::array<float, NUM_SAMPLES> samples;
    int sampleRate = 0;
    if (WLED_SOUND_SOURCE.getAudioSamples(samples, sampleRate)) {
        processSamples(samples, sampleRate);
    } else {
        // arrays
        auto ms = GetMonotonicTimeMS();

        switch (simulationId) {
        default:
        case UMS_BeatSin:
            for (int i = 0; i < 16; i++)
                fftResult[i] = beatsin8_t(120 / (i + 1), 0, 255);
            // fftResult[i] = (beatsin8_t(120, 0, 255) + (256/16 * i)) % 256;
            volumeSmth = fftResult[8];
            break;
        case UMS_WeWillRockYou:
            if (ms % 2000 < 200) {
                volumeSmth = hw_random8();
                for (int i = 0; i < 5; i++)
                    fftResult[i] = hw_random8();
            } else if (ms % 2000 < 400) {
                volumeSmth = 0;
                for (int i = 0; i < 16; i++)
                    fftResult[i] = 0;
            } else if (ms % 2000 < 600) {
                volumeSmth = hw_random8();
                for (int i = 5; i < 11; i++)
                    fftResult[i] = hw_random8();
            } else if (ms % 2000 < 800) {
                volumeSmth = 0;
                for (int i = 0; i < 16; i++)
                    fftResult[i] = 0;
            } else if (ms % 2000 < 1000) {
                volumeSmth = hw_random8();
                for (int i = 11; i < 16; i++)
                    fftResult[i] = hw_random8();
            } else {
                volumeSmth = 0;
                for (int i = 0; i < 16; i++)
                    fftResult[i] = 0;
            }
            break;
        case UMS_10_13:
            for (int i = 0; i < 16; i++)
                fftResult[i] = perlin8(beatsin8_t(90 / (i + 1), 0, 200) * 15 + (ms >> 10), ms >> 3);
            volumeSmth = fftResult[8];
            break;
        case UMS_14_3:
            for (int i = 0; i < 16; i++)
                fftResult[i] = perlin8(beatsin8_t(120 / (i + 1), 10, 30) * 10 + (ms >> 14), ms >> 3);
            volumeSmth = fftResult[8];
            break;
        }

        samplePeak = hw_random8() > 250;
        FFT_MajorPeak = 21 + (volumeSmth * volumeSmth) / 8.0f; // walk thru full range of 21hz...8200hz
        maxVol = 31;                                           // this gets feedback fro UI
        binNum = 8;                                            // this gets feedback fro UI
        volumeRaw = volumeSmth;
        my_magnitude = 10000.0f / 8.0f; // no idea if 10000 is a good value for FFT_Magnitude ???
        if (volumeSmth < 1)
            my_magnitude = 0.001f; // noise gate closed - mute
    }
    return &um_data;
}

um_data_t* simulateSound(uint8_t simulationId) {
    return strip().getAudioSamples(simulationId);
}
