#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2025 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

// AES67Manager — GStreamer-based AES67 audio-over-IP send/receive
//
// Replaces the previous PipeWire RTP module approach with GStreamer pipelines
// and uses ptp4l (linuxptp) for IEEE 1588 PTP clock synchronization on the
// network, achieving true AES67 compliance.
//
// Features:
//   - Send: pipewiresrc → audioconvert → rtpL24pay → udpsink
//   - Receive: udpsrc → rtpjitterbuffer → rtpL24depay → audioconvert → pipewiresink
//   - ptp4l for IEEE 1588 PTP on the network (grandmaster or follower via BMCA)
//   - Built-in SAP announcer (replaces external fpp_aes67_sap Python daemon)
//   - SAP receiver for inbound stream discovery
//   - Config format: same pipewire-aes67-instances.json (backward-compatible)

#if __has_include(<gst/gst.h>)
#define HAS_AES67_GSTREAMER

#include <gst/gst.h>

#include "fpphttp_types.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ──────────────────────────────────────────────────────────────────────────────
// AES67 Protocol Constants (mirror fpp_aes67_common.py)
// ──────────────────────────────────────────────────────────────────────────────
namespace AES67 {

constexpr int RTP_PAYLOAD_TYPE      = 96;
constexpr int AUDIO_RATE            = 48000;
constexpr int AUDIO_RTP_TTL         = 4;
// 1ms is mandatory for every AES67 device and is the only packet time Dante
// will transmit, so it is the interoperable default.  It is also the only one
// that fits above stereo (see MaxPtimeForChannels), and measured better than
// 4ms here rather than worse: over 180k packets, worst-case transmission
// lateness 0.235ms against 0.64ms at 4ms ptime, because smaller buffers give
// the pacing thread less to slip.  Existing configs keep whatever they have --
// this only applies where no ptime was ever stored.
constexpr int DEFAULT_PTIME_MS      = 1;        // 1ms packet time
constexpr int DEFAULT_PORT          = 5004;
constexpr int DEFAULT_CHANNELS      = 2;

// Warning raised when a pipeline will not start.  WarningHolder::RemoveWarning()
// matches on the id *and* the exact message text, and these warnings have no
// timeout, so the strings have to be shared between the code that raises one
// and the code that retracts it -- otherwise a warning outlives the problem it
// describes and the banner only clears on an fppd restart.
constexpr int WARNING_ID_PIPELINE = 44;
constexpr const char* WARNING_SEND_FAILED = "AES67: audio send stream failed to start";
constexpr const char* WARNING_RECV_FAILED = "AES67: audio receive stream failed to start";

// Warning slot for the PTP daemon itself, kept separate from the pipeline one
// so a clock problem and a stream problem do not overwrite each other.
constexpr int WARNING_ID_PTP = 45;
constexpr const char* WARNING_PTP_NO_LOCK =
    "AES67: PTP did not reach a usable lock before the streams started — "
    "audio may be mistimed until the clock settles";

// The ways PTP can fail to come up at all.  Every one of these describes
// something the user can fix without restarting fppd -- install linuxptp, free
// the interface, make the config path writable -- so every one of them has to
// be retractable, or the banner goes on naming a problem that has already been
// solved.  InitPTP() retracts all four once ptp4l is confirmed running and
// ShutdownPTP() retracts them on the way down; a still-failing start raises
// them again.
constexpr const char* WARNING_PTP_NOT_INSTALLED =
    "AES67: ptp4l not found — install the linuxptp package";
constexpr const char* WARNING_PTP_CONF_WRITE =
    "AES67: could not write PTP configuration file";
constexpr const char* WARNING_PTP_SPAWN_FAILED =
    "AES67: could not start the ptp4l clock-sync process";
constexpr const char* WARNING_PTP_START_FAILED =
    "AES67: PTP clock sync (ptp4l) could not start on the configured interface";

// The PTP interface has no hardware clock, so ptp4l runs free_running and
// does not follow the grandmaster it has selected (see WritePtpConf()).
// Polled: re-raised with a timeout on each watchdog pass while it holds,
// removed once it does not -- this box becomes the grandmaster, the
// grandmaster goes, or PTP stops.
constexpr const char* WARNING_PTP_FREE_RUNNING =
    "AES67: the PTP interface has no hardware clock, so this player is not synced "
    "to the PTP grandmaster (following it would reset the system clock) — "
    "streams are timed from NTP instead";

// AES67 allows up to 8 channels per stream and FPP now carries all of them.
//
// This sat at 2 for a while because anything above stereo produced "Internal
// data stream error" and not one packet, which read as multichannel being
// unimplemented.  It was one missing caps field: above stereo GStreamer needs
// an explicit channel-mask or negotiation fails (see ChannelMaskFor).  The
// PipeWire side was already channel-aware -- the delay chain emits one delay
// node per channel with the right positions at any width.
//
// Verified end to end at 8 channels, 1ms ptime, with an 8-channel source:
// uniform 1152-byte payload, 1000 packets/s, all eight channels carrying
// audio, media clock within 0.1 ppm of PTP, jitter inside the 1ms AES67
// recommends.
//
// The stream's channel count and its output group's channel count are
// separate settings and both have to be set -- the group builds the delay
// chain that feeds this stream.
constexpr int MAX_SUPPORTED_CHANNELS = 8;

// Above this channel count pipewiresrc gets always-copy=true regardless of the
// sourceBufferCopy setting.
//
// Zero-copy hands out PipeWire's own buffers, and one is only returned to the
// pool once everything downstream has dropped its reference.  audiobuffersplit
// fans a graph quantum into ~21 one-millisecond buffers, and past stereo it
// holds them long enough that the source misses cycles: buffers reach udpsink
// already past their PTS, so sync=true cannot pace what is already late and
// sends back-to-back to catch up.  Measured, same box, same audio:
//
//   channels   payload   back-to-back   past the 1ms AES67 recommends
//     2         288B        clean            0.0%
//     4         576B        clean            0.0%
//     6         864B          7%             5.6%
//     8        1152B      32-50%            90.4%
//
// A deeper pool does not substitute: sourceMinBuffers=64 on its own still left
// 64% back-to-back. The copy does -- at 8 channels it restores clean pacing,
// jitter inside the 1ms recommendation, and the full presentation lead.
//
// Stereo keeps the zero-copy path, which is what the long soaks and the
// hardware testing to date actually ran.  The copy is ~1.5MB/s at 8 channels.
constexpr int MULTICHANNEL_NEEDS_BUFFER_COPY = 2;
constexpr int DEFAULT_LATENCY_MS    = 10;

// DSCP codepoints (AES67-2018 / AES-R16 QoS recommendations)
constexpr int AUDIO_DSCP             = 34;      // AF41 -- RTP audio (udpsink qos-dscp)
constexpr int PTP_DSCP                = 46;     // EF   -- PTP event/general messages (ptp4l dscp_event/dscp_general)

// SCHED_FIFO priority for the thread that paces RTP packets onto the wire.
//
// Left at SCHED_OTHER nice 0 this thread misses a timeslice every few
// thousand packets, and each miss is a packet transmitted up to a full ptime
// late.  Measured over 60k packets at 4ms ptime: worst-case lateness 8.6ms
// and 0.08% of packets past the 1ms AES67 recommends, versus 0.64ms worst
// case and none past 1ms once the thread is SCHED_FIFO.  The load average
// was 0.24 on 4 cores in both runs -- this is wakeup latency, not
// contention, so no amount of spare CPU fixes it.
//
// 80 sits deliberately below the 88 PipeWire gives its data-loop: if both
// are ever runnable at once the audio graph must win, because starving it
// underruns every stream on the box, not just this one.  Kernel RT
// throttling (sched_rt_runtime_us, 95% by default) is the backstop.
constexpr int SINK_RT_PRIORITY       = 80;

// How much audio FlushSendPipelines() discards at a track boundary.  Zero:
// it discards nothing, and the mechanism is kept only so this can be raised
// if some source ever does need it.
//
// The flush existed to throw away "stale audio queued between the old track
// stopping and the new one starting", but pipewiresrc is a live source -- it
// delivers the graph in real time and holds no backlog to discard.  There was
// never anything stale there, so the drop only ever cut a hole in a stream
// that was already continuous, and everything downstream was machinery built
// to survive that hole: the drift probe reported it as a "source gap", the
// silence fill patched the timeline over it, and the sink queue had to be
// deep enough to cover it or a receiver heard the wire stop.
//
// Measured across track transitions, same box, same audio:
//
//   flush   source gaps   worst wire gap   worst tx jitter
//   213ms   213-232ms         157.7ms          156.7ms
//    50ms    23.2ms             6.13ms           5.18ms
//     0ms    none (54          1.14ms           0.172ms
//            transitions)
//
// At zero a transition is indistinguishable from steady state and clears the
// 1ms AES67 recommends, not just the 17ms it requires.  It is also the only
// setting where AES67 carries exactly what the local sound card carries, so
// any artefact at a boundary is FPP's own audio rather than something this
// path invented.
constexpr int SOURCE_FLUSH_MS        = 0;

// PTP (IEEE 1588) profile defaults
constexpr int DEFAULT_PTP_DOMAIN     = 0;

// BMCA priority1 values selected by the "ptpRole" setting.  Most professional
// AES67 gear ships priority1=128, so an FPP box left at 128 ties on priority
// and wins on clock identity (lowest MAC) -- silently hijacking the clock
// domain of a console or DSP.  See issue #2848.
constexpr int PTP_PRIORITY_PREFER_MASTER = 127; // deliberately beat the usual 128
constexpr int PTP_PRIORITY_AUTO          = 248; // yield to real gear; still GM when alone

// How long the SAP announcer re-checks the grandmaster every second after
// startup, to catch BMCA settling rather than waiting a whole announce cycle.
constexpr int PTP_CONVERGENCE_WINDOW_S   = 60;

// TTL for the cached pmc query result.  /aes67/status is HTTP-facing and each
// query forks a pmc process, so repeated hits must not fork per request.
constexpr int PTP_QUERY_CACHE_MS         = 1000;

// ─── Waiting for the PTP clock before anchoring anything to it ──────────────
//
// A send pipeline is anchored to PTP time exactly once, when it is built:
// rtpL24pay latches "timestamp-offset" on the segment, so the RTP timeline
// cannot be re-anchored in place afterwards (setting it from a probe on the
// first buffer was measured to do nothing at all).  That makes it a hard
// requirement that the clock read at build time is the clock the stream will
// keep running on.
//
// On a cold boot it was not.  ptp4l was launched, confirmed alive 500ms later,
// and PTP declared "initialized" -- and GetOrCreateMediaClock() only proves
// the PHC can be *read*, which says nothing about whether it has been
// disciplined.  As a follower it has not: the PHC free-runs from whatever the
// NIC came up with, and ptp4l steps it to grandmaster time seconds later, on
// entering SLAVE.  Everything anchored in between is anchored to a time base
// that is about to jump.
//
// Reported on issue #2848 from a Pi 5 into a Yamaha MRX7-D, with the whole
// sequence in the log:
//
//   11:34:37.306  PTP initialized -- media clock using PHC /dev/ptp0
//   11:34:37.340  stream 1 RTP timeline anchored (timestamp-offset 3260165294)
//   11:34:39      selected best master clock 001dc1.fffe.149b4a
//   11:34:40      UNCALIBRATED -> SLAVE, then a first servo sample of
//                 rms 1265019998642539520 -- the pre-step offset
//   11:34:41      rms 1030ns          <- the PHC has now moved under the anchor
//
// The grandmaster's epoch was ~6.81 hours ahead of the Pi's PHC, so the four
// streams declared a playout time 24,472 seconds in the past.  They were not
// silent, which is what made it hard to see: aes67_verify measured 40.8
// packets/s in correctly-spaced bursts separated by 6.5 second holes, a media
// clock of 1857.83 samples/s (-961,298 ppm), and Dante red -- while
// /aes67/status still reported 4/4 pipelines running and PTP synced.  The
// watchdog rebuilt the stack 90 seconds later and everything was correct on
// the first try, because by then the PHC was already disciplined.
//
// So: wait for the clock to settle before building anything on it.
//
// SLAVE alone is not the signal.  The log above shows the step arriving
// *after* the transition, so a wait that stopped at SLAVE would still race it.
// The offset from master is the signal, and reaching it means the step has
// already happened.
constexpr int64_t PTP_LOCK_OFFSET_NS     = 1000000;  // 1ms

// How long InitPTP() will wait for that.  This blocks fppd's startup, so it is
// deliberately short: it only runs on a box with AES67 enabled *and* PTP on,
// and the measured lock on the reference hardware is 3.2s to SLAVE and ~4s to
// microsecond offsets, which this covers with margin.  Timing out is not a
// failure path -- the streams still start, and the step detector below picks
// up a clock that locks later (a grandmaster that boots slower than the Pi is
// an ordinary thing at a commissioning).  Set "ptpLockWaitMs" to 0 in
// pipewire-aes67-instances.json to skip the wait entirely.
constexpr int PTP_LOCK_WAIT_MS           = 5000;

// Poll cadence for that wait.  Each poll forks two pmc queries, so 250ms is
// 40 forks across the whole 5s cap in the worst case, and none at all once the
// clock settles.  PTP_QUERY_CACHE_MS does not help here -- the wait needs the
// live answer, not a second-old one -- so it queries with force.
constexpr int PTP_LOCK_POLL_MS           = 250;

// The step detector, for a clock that moves *after* the pipelines were built:
// a grandmaster that appears late, or a BMCA changeover to a device on a
// different epoch.  Both leave the anchor as wrong as the cold-boot race did,
// and neither can be fixed in place -- so the watchdog rebuilds.
//
// Measured as the change in (PTP - CLOCK_MONOTONIC) between two watchdog
// checks, which is the quantity the anchor actually depends on, so the test is
// "did the anchor become wrong" rather than a proxy for it.  100ms sits in a
// wide gap.  Below it: a free-running PHC against the Pi's own crystal, which
// is the worst case since a disciplined one moves less -- measured on a Pi 5,
// -1.581ms across a 30 second check interval (52.7ppm, in line with the ~56ppm
// the drift loop corrects), so a 63x margin.  Above it: ptp4l is configured to
// step anything at or above 1 second and slew everything below, so every step
// it can make trips this.
constexpr int64_t PTP_STEP_DETECT_NS     = 100000000;  // 100ms

// The send path's source-gap and silence-fill lines are per buffer, and a
// source starved of CPU gaps on nearly every one: ~85 lines a second on a
// PocketBeagle 2, a 260MB fppd.log in a day, and log writes competing for the
// CPU whose shortage caused the gaps.  The first GAP_LOG_IN_FULL of each kind
// are logged in full, which is what the onset diagnostics read; after that
// they are totalled and logged once per GAP_LOG_SUMMARY_MS.
constexpr unsigned GAP_LOG_IN_FULL       = 20;
constexpr int GAP_LOG_SUMMARY_MS         = 10000;

// PTP Announce listener.  No PTP management response carries the
// grandmaster's IP address -- TIME_STATUS_NP names it only by clock identity
// -- so the address is read off the source of the Announce messages ptp4l is
// already following, on the same multicast group and general-message port.
constexpr const char* PTP_MCAST_ADDRESS  = "224.0.1.129";
constexpr int PTP_GENERAL_PORT           = 320;

// An Announce arrives every 2s (logAnnounceInterval 1) and ptp4l declares the
// master gone after 3 missed ones, so an address older than this is no longer
// the live path to the clock and must not be reported as if it were.
constexpr int PTP_ANNOUNCE_STALE_MS      = 10000;

// Anything on the LAN can send Announce and SAP packets, and each one with a
// new identity used to add an entry that only aged out minutes later -- a
// flood of made-up ones grew both maps until the board ran out of memory.
// A real domain has a handful of masters and a real network a few dozen
// streams; past these caps the entry heard from longest ago makes room.
constexpr size_t MAX_PTP_ANNOUNCE_SOURCES = 32;
constexpr size_t MAX_SAP_DISCOVERED       = 256;
// SDP fields kept from an announcement, which can be up to a datagram long.
constexpr size_t MAX_SAP_FIELD_LEN        = 256;

constexpr const char* DEFAULT_MULTICAST_IP = "239.69.0.1";
constexpr const char* AUDIO_FORMAT         = "S24BE";
constexpr const char* SAP_MCAST_ADDRESS    = "239.255.255.255";
constexpr int SAP_PORT                     = 9875;
constexpr int SAP_VERSION                  = 1;
constexpr int SAP_ANNOUNCE_INTERVAL_S      = 30;
constexpr int SAP_TTL                      = 255;

// Largest RTP packet we will emit.  AES67 forbids IP fragmentation, so one
// ptime of audio has to fit in a single datagram: 1500 (Ethernet MTU) - 20
// (IPv4) - 8 (UDP) = 1472 bytes of RTP.  1440 keeps headroom for the RTP
// header and for a VLAN tag or tunnel on the path.  GStreamer's payloader
// defaults to 1400 and SPLITS anything larger, which silently breaks the
// min-ptime=max-ptime contract and emits packets that do not match the
// a=ptime we advertise -- so we always set this explicitly.
constexpr int MAX_RTP_PACKET_BYTES = 1440;

// L24 is 3 bytes per sample per channel.
inline int L24PayloadBytes(int ptime, int channels) {
    return ptime * (AUDIO_RATE / 1000) * channels * 3;
}

// GStreamer channel mask for an AES67 channel count.
//
// Above stereo, caps without a channel-mask do not negotiate: audioconvert
// warns "Upstream caps contain no channel mask" and pipewiresrc's streaming
// thread stops with not-negotiated (-4), surfacing only as "Internal data
// stream error" on the bus and not one packet on the wire.  Mono and stereo
// carry an implicit layout, which is why stereo worked and nothing above it
// did -- and why this looked like multichannel being unimplemented rather
// than one missing caps field.
//
// Bits are GstAudioChannelPosition values, and the layouts match what
// FPPINIT_Audio emits for the delay chain (FL FR / FL FR RL RR / 5.1 / 7.1).
inline guint64 ChannelMaskFor(int channels) {
    switch (channels) {
        case 1: return 0x1;                     // FL (mono is positionless, but harmless)
        case 2: return 0x3;                     // FL FR
        case 4: return 0x33;                    // FL FR RL RR
        case 6: return 0x3F;                    // FL FR FC LFE RL RR
        case 8: return 0xC3F;                   // FL FR FC LFE RL RR SL SR
        default: return 0;                      // unknown: omit the field
    }
}

// Valid AES67 ptimes
inline bool IsValidPtime(int ptime) { return ptime == 1 || ptime == 4; }

// The largest valid ptime whose payload still fits in one datagram at this
// channel count.  At 8 channels, 4ms of L24 is 4608 bytes -- over three
// times the limit -- so anything above stereo is 1ms only:
//
//   ch    1ms     4ms
//    2    288     1152
//    4    576     2304  (too big)
//    6    864     3456  (too big)
//    8   1152     4608  (too big)
//
// 1ms is also the packet time Dante requires when receiving an AES67 flow,
// so it is the safe choice for interoperability as well as for MTU.
inline int MaxPtimeForChannels(int channels) {
    return (L24PayloadBytes(4, channels) + 12 <= MAX_RTP_PACKET_BYTES) ? 4 : 1;
}

// Channel position names for SDP
const char* GetSDPChannelNames(int channels);

} // namespace AES67

// ──────────────────────────────────────────────────────────────────────────────
// Instance configuration — mirrors the JSON schema
// ──────────────────────────────────────────────────────────────────────────────
struct AES67Instance {
    int id = 0;
    std::string name;
    bool enabled = true;
    std::string mode = "send";           // "send" | "receive" | "both"
    std::string multicastIP = AES67::DEFAULT_MULTICAST_IP;
    int port = AES67::DEFAULT_PORT;
    int channels = AES67::DEFAULT_CHANNELS;
    std::string interface;               // network interface (e.g., "eth0")
    std::string sessionName;
    int latency = AES67::DEFAULT_LATENCY_MS;
    bool sapEnabled = true;
    int ptime = AES67::DEFAULT_PTIME_MS;
};

struct AES67Config {
    std::vector<AES67Instance> instances;
    bool ptpEnabled = true;
    std::string ptpInterface = "eth0";
    int ptpDomain = AES67::DEFAULT_PTP_DOMAIN;

    // BMCA participation:
    //   "auto"     (default) -- priority1 248: still becomes grandmaster when
    //                           it is the only clock on the domain, but yields
    //                           to gear that wants the role.
    //   "follower" -- ptp4l slaveOnly: never becomes grandmaster.
    //   "master"   -- priority1 127: prefer to win the election.
    std::string ptpRole = "auto";

    // How long InitPTP() waits for ptp4l to reach a settled clock before the
    // send pipelines are anchored to it.  See AES67::PTP_LOCK_WAIT_MS for why
    // the wait exists and why it is short; 0 skips it, which restores the
    // pre-#2848 behaviour and is only useful for reproducing that failure.
    int ptpLockWaitMs = AES67::PTP_LOCK_WAIT_MS;

    // Hold a sender idle until something in the audio graph actually feeds it.
    //
    // A send instance is a PipeWire *sink*: its pipewiresrc is created with
    // node.autoconnect=false, so nothing links into it unless an Audio Output
    // Group member names it as node.target.  With nothing linked the pipeline
    // cannot preroll, and gst_element_set_state() sits there for 30 seconds
    // before returning FAILURE -- per instance, on every Apply.  That is the
    // chicken and egg a new instance walks straight into: it cannot be added
    // to a group until it has been saved, and saving it costs half a minute
    // of dead UI and a "stream failed to start" warning for a stream the user
    // has not finished configuring yet.
    //
    // So when nothing feeds it, do not start it at all: the instance stays
    // configured, ApplyConfig() returns promptly, GetStatus() reports it as
    // waiting rather than failed, and the next apply -- which the Audio Output
    // Groups page performs anyway, by restarting the stack -- starts it for
    // real.  See GraphFeedsSendNode().
    //
    // Set false in pipewire-aes67-instances.json for a graph FPP did not
    // generate (a hand-written PipeWire conf, or nodes linked by hand with
    // pw-link), where the group config cannot answer the question.
    bool requireGroupSource = true;

    // Diagnostic switches for the AES67 send path.  Both default on; set
    // either to false in pipewire-aes67-instances.json and hit Apply to take
    // that change out of the pipeline without rebuilding, which is what makes
    // a sender problem bisectable against real receiver hardware.
    //
    //   ptpMediaClock -- drive the pipeline from PTP time and derive the RTP
    //       timestamps from it (AES67 "a=mediaclk:direct=0").
    //   sourcePacing  -- ask PipeWire for a packet-sized quantum so RTP leaves
    //       evenly instead of one graph quantum at a time.
    bool ptpMediaClock = true;
    // Default OFF, and do not turn it on without solving what follows.
    //
    // It does fix the transmit cadence -- no gaps over 8ms in a 500-packet
    // capture, and a Dante receiver's subscription state goes green -- but the
    // audio is severely distorted, on both a 44100 and a genuine 48000 graph
    // (confirmed on Yamaha MRX7-D hardware, issue #2848).  The fractional
    // quantum theory (192/48000 being 176.4 samples at 44100) is therefore
    // wrong: it distorts just as badly where the request divides exactly.
    //
    // The cause is still unknown.  It is not packet loss or timeline damage:
    // sequence is unbroken, timestamp increments are exact, and the payload is
    // statistically normal music with no splices at packet boundaries.  The
    // corruption is inside the packets, which is why no packet-level metric
    // catches it.
    //
    // Note the priority this deserves: the bursty default path plays cleanly on
    // real hardware even at the MRX7-D's minimum 0.25ms receive latency, so the
    // cadence this would fix is not currently blocking anything.
    //
    // Prefer sinkPacing below, which fixes the same cadence without touching
    // the graph and measurably does not distort.  The distortion this one
    // causes is now measurable too -- scripts/aes67_verify decodes the RTP
    // payload and correlates it against the source file, which is the check
    // that was missing when the note above was written.
    bool sourcePacing = false;

    // Pace the packets at the sink instead of at the source.
    //
    // The default path bursts: pipewiresrc hands over one graph quantum at a
    // time and udpsink (sync=false) puts the whole lot on the wire in
    // microseconds.  Measured on a 1024-sample/44100 graph that is 5.8 packets
    // back-to-back every 23.22ms -- 83% of packets arrive under 1ms after the
    // one before, then nothing for 23ms.
    //
    // Which receivers that breaks depends entirely on how they clock playout.
    // Hardware that places samples by RTP timestamp against its own PTP time
    // does not care when a packet arrived, only that it arrived before its
    // deadline -- which is why a Yamaha MRX7-D plays this cleanly even at
    // 0.25ms.  Software monitors generally play out by arrival into a small
    // jitter buffer, so a 23ms silence underruns them every quantum and the
    // audio fragments.  Both reports on issue #2848 are the same defect seen
    // from those two sides.
    //
    // sourcePacing fixes the cadence by shrinking the quantum, but it shrinks
    // it for the whole graph -- the sound card included -- and the audio comes
    // out distorted.  This does not touch the graph: the queue below gives the
    // sink its own thread, so it can wait for each packet's running time
    // without the backpressure reaching the live source.  That backpressure is
    // what cost ~36% of the stream the last time sync=true was tried without a
    // queue in between.
    //
    // sinkPacingMs is how long each packet is held back so that it is still in
    // the future when the sink gets it.  It must exceed one graph quantum
    // (23.22ms at 1024/44100) or every buffer arrives late and goes out
    // immediately, which is the burst all over again.  40ms leaves real margin
    // on top of that on purpose: too small a value does not fail loudly, it
    // silently reverts to bursting, which is expensive to diagnose.  It costs
    // sender latency, but the receiver no longer has to absorb the burst as
    // link offset.
    //
    // Measured on a 1024/44100 graph, 4ms ptime, against the source audio:
    //
    //                      default path        sinkPacing
    //   median gap         0.028ms             3.999ms
    //   packets per burst  5.8                 1.00
    //   back-to-back       83%                 0.0%
    //   content vs source  0.995 correlation   1.000 correlation
    //
    // Unlike sourcePacing it does not touch the graph, so it does not distort.
    //
    // It is NOT yet a fix on its own, and default OFF for a concrete reason:
    // the queue drains.  The sink releases packets on the PTP clock while the
    // audio arrives on the sound card crystal, and on this hardware those are
    // 56ppm apart (see adaptiveResample).  Starting from a 40-60ms queue that
    // is 12-18 minutes to empty, which matches what was measured: cadence held
    // at exactly 4.000ms and 250.2 packets/s for ~15 minutes, then the queue
    // touched 0 and in that same instant the median gap went to 0.031ms, 60%
    // of packets went back-to-back and the rate fell to 187.6/s.  It does not
    // recover -- with nothing buffered every packet arrives past its send time
    // and udpsink dumps them all immediately.
    //
    // So sink pacing is correct but not self-sufficient: it needs the audio
    // rate locked to the PTP clock, i.e. a working adaptiveResample, or the
    // queue empties and it fails worse than not pacing at all.  Raising
    // sinkPacingMs only buys time proportionally; it does not fix a systematic
    // rate difference.
    //
    // Verified with scripts/aes67_verify, not yet against Dante or Yamaha
    // hardware.
    // Default ON since 2026-09: this is the validated configuration, proven on
    // a Pi 5 against a Yamaha MRX7-D / Brooklyn II grandmaster (2.5h and 5h50m
    // continuous, follower mode, Dante Controller green) as well as a 4h soak
    // here.  The four are not independent -- see the incoherence warnings in
    // ParseConfig -- so they move together.  Only AES67 send pipelines are
    // affected; a box with no AES67 instance sees no change.
    bool sinkPacing = true;
    int sinkPacingMs = 40;

    // Reconcile the audio clock with the PTP clock by inserting or dropping
    // samples, instead of by varying a resampler's rate.
    //
    // The drift is a fixed ~56ppm between the sound card's crystal and the
    // NIC's PHC (see adaptiveResample), and both variable-rate elements that
    // could correct it have been measured and rejected -- "speed" and "pitch"
    // each accept a rate property and neither applies it to a live stream.
    //
    // "audiorate" attacks it from the other side.  It does not resample: it
    // compares each buffer's timestamp against the sample count it has already
    // emitted and inserts or drops samples to make the two agree.  Since
    // pipewiresrc timestamps buffers on the pipeline clock (the PHC) while the
    // sample count comes from the card, that difference IS the drift, so the
    // correction needs no control loop, no gains and no dead time -- the thing
    // that made the previous attempt oscillate.
    //
    // It also settles the actuation question directly: "add" and "drop" are
    // readable sample counters, so whether it is doing anything is a fact
    // rather than an inference from a property read-back.  At 56ppm expect
    // ~2.7 samples/s of correction.
    //
    // rateMatchToleranceNs is how far the two may diverge before it acts.  0
    // corrects continuously; the element's own default of 40ms lets the error
    // build and then dumps a 40ms correction, which is plainly audible.
    //
    // MEASURED, AND IT DOES NOT WORK.  Keep it default OFF.  audiorate is the
    // third rejected actuator, after "speed" and "pitch", and it fails
    // differently from both -- it actuates, but wrongly, and then unrecoverably:
    //
    //   - It over-corrects by more than an order of magnitude.  Steady state it
    //     inserted ~40 samples/s (833ppm) where 2.7 samples/s (56ppm) was
    //     needed.  It is reconciling per-buffer timestamp rounding, not drift,
    //     and no tolerance from 0 to 5ms changed that.
    //   - After ~11 minutes it enters permanent runaway, inserting ~12,000
    //     samples/s -- a quarter of the stream becomes fabricated silence, and
    //     it never recovers.  Reproduced twice, at 10-12 and 11 minutes, on an
    //     otherwise healthy system.  The shape fits a single forward jump in
    //     the timeline leaving a deficit it then chases forever.
    //
    // What this experiment DID establish, and the reason the switch is kept:
    // with the rate corrected, sinkPacing's queue stops draining.  Over 28
    // minutes the cadence held at 4.00ms with uniform 1152-byte payloads and
    // 250.0 packets/s, and the queue oscillated 56-80ms with no downward trend,
    // against a collapse at ~15 minutes without it.  So "correct the sample
    // rate, then pace at the sink" is the right architecture; what is missing
    // is only a correct rate corrector.
    //
    // That corrector needs to (a) apply a slow, near-constant ~56ppm
    // correction rather than tracking per-buffer jitter, (b) preserve exact
    // ptime blocking, and (c) reset rather than accumulate across a timeline
    // discontinuity.  No stock GStreamer element on the Pi image does all
    // three, so it likely has to be written -- a fractional-delay resampler
    // with its own read pointer, which keeps every output buffer exactly one
    // packet long while consuming slightly more or fewer input samples.
    bool rateMatch = false;
    guint64 rateMatchToleranceNs = 0;

    // Correct the sound card / PHC rate difference with libsamplerate, which
    // is what the three rejected elements above were each trying to be.
    //
    // See the DriftResampleProbe comment in AES67Manager.cpp for the control
    // law.  In short: the ratio is computed directly from (input frames / PHC
    // seconds) rather than servoed towards a target, because that quantity is
    // the difference between two crystals and is therefore near-constant --
    // which is why this does not oscillate the way the earlier loops did.
    //
    // Requires libsamplerate at build time; without it the switch does nothing
    // and the send path behaves exactly as before.
    //
    // MEASURED.  The resampler itself is transparent and the correction is
    // right, but this is default OFF because it does not survive past ~11
    // minutes -- see below.
    //
    // Transparency, measured warp-insensitively by comparing power spectra
    // against the source file (a 57ppm warp moves a bin by 0.006%, so a PSD
    // sees straight through it): OFF gives mean -3.01 dB / stdev 0.00 dB, ON
    // gives mean -3.01 dB / stdev 0.09 dB.  Indistinguishable.
    //
    // Do NOT judge this with correlation against the source: the stream is
    // deliberately time-warped, so a fixed alignment cannot match a whole
    // window and correlation reads ~0.93 on audio that is provably clean.  It
    // recovers as the window shrinks -- 0.42 at 2s, 0.85 at 100ms, tracking
    // intra-window slip -- which is a property of the measurement, not the
    // audio.
    //
    // Correction: trim converges to +57ppm and holds, leaving ~2.5ppm residual
    // against 56ppm uncorrected, with the alignment slipping exactly -5.5
    // samples per 2s as intended.
    //
    // With sinkPacing this produced the first fully correct AES67 stream in
    // this file's history: 4.000ms cadence, 1.00 packets per burst, 250.1
    // packets/s, uniform 1152-byte payloads, pacing queue stable at 56-80ms.
    // That held for 9-11 minutes and then degraded -- send rate falling to
    // 155/s with ragged payloads, and the media timeline stepping by +/-23.2ms,
    // which is exactly one graph quantum at 1024/44100.
    //
    // That degradation is NOT this code.  The same ~11 minute onset appeared
    // with audiorate, and sinkPacing alone collapsed at ~15 minutes; the media
    // file is 220 minutes long and playback was never restarted, so it is
    // neither a track boundary nor a restart.  Something starves the AES67
    // branch after ten-odd minutes of playback and that is the next thing to
    // find -- it is very likely the original "sounds fine then goes fragmented"
    // report on #2848, which every fix so far has merely postponed.
    // Default ON since 2026-09: this is the validated configuration, proven on
    // a Pi 5 against a Yamaha MRX7-D / Brooklyn II grandmaster (2.5h and 5h50m
    // continuous, follower mode, Dante Controller green) as well as a 4h soak
    // here.  The four are not independent -- see the incoherence warnings in
    // ParseConfig -- so they move together.  Only AES67 send pipelines are
    // affected; a box with no AES67 instance sees no change.
    bool driftResample = true;

    // Count bytes in at pipewiresrc and out at udpsink, and log both rates.
    //
    // Diagnostic for the send rate collapsing partway through a long playback
    // (250/s to 188/s at ~11 minutes, then to 151/s at ~19 minutes, with
    // PipeWire reporting no xruns and CPU, memory, thread and fd counts all
    // flat).  Since PipeWire says it is delivering, the audio is going missing
    // between pipewiresrc and udpsink, and these two counters say which side
    // of the pipeline loses it.
    bool pipelineStats = false;

    // Take audio from PipeWire at the graph's own rate and convert to the AES67
    // rate inside GStreamer, instead of asking PipeWire to deliver 48kHz from a
    // 44.1kHz graph.
    //
    // This is the fault behind "AES67 sounds fine, then goes fragmented".  With
    // a 44100 graph, pipewiresrc negotiates 48000 and PipeWire resamples for
    // that node alone; measured at the pipewiresrc pad, delivery holds at
    // 287,968 B/s for 13 minutes, then steps to exactly 0.750x, then to 0.600x,
    // and stays there.  PipeWire reports no xruns for the node throughout, and
    // CPU, memory, threads, fds, temperature and the graph quantum are all flat
    // across the whole run.
    //
    // Our own pipeline is not involved: byte counters at pipewiresrc and
    // udpsink track each other at a constant 1.010 ratio the entire time, so
    // nothing downstream loses a sample -- there is simply less audio arriving.
    // The physical sinks are unaffected because they run at the graph rate and
    // are never resampled, which is exactly why the sound card stays clean
    // while the AES67 stream falls apart.
    //
    // Default OFF: this was written as a candidate fix for the collapse and it
    // is not one -- delivery degrades identically whether the source is taken
    // at 48kHz or at the graph's own rate.  PipeWire's per-node resampling is
    // not at fault either way; pw-record's own 48k-from-44.1k stream runs at
    // 99.9% of realtime indefinitely.  Kept as a knob, not a fix.
    bool nativeSourceRate = false;

    // Copy each buffer out of PipeWire's pool instead of referencing it, and
    // negotiate a deeper pool.
    //
    // Candidate fix for the send rate collapsing partway through playback.
    // Delivery to pipewiresrc steps to exactly 3/4 then 3/5 of nominal and
    // stays there, with no xruns on the node and every resource metric flat --
    // the shape of PipeWire skipping cycles because no buffer is free to fill.
    // pipewiresrc negotiates min-buffers=2 and, with always-copy off, a buffer
    // is only returned to the pool once everything downstream has dropped its
    // reference, so anything that holds one starves the next cycle.
    //
    // Ruled out first, so this is not a guess at the level above: the graph is
    // healthy (recording the sound card's monitor gives 99.9% of realtime while
    // AES67 is at 52%), our own pipeline loses nothing (byte counters at
    // pipewiresrc and udpsink hold a constant 1.010 ratio), and it is not
    // per-node resampling (it degrades identically at the graph's native rate,
    // and pw-record's own 48k-from-44.1k stream is unaffected).
    // THIS is the fix.  Isolated by A/B: a 16 buffer pool on its own holds the
    // send rate flat for 26 minutes, with always-copy off and the source still
    // taken at 48kHz.  So the copy is not needed -- the pool was simply too
    // shallow to absorb normal downstream reference-holding, and PipeWire
    // skipped the cycles it could not fill.
    //
    // always-copy remains available for the case where something downstream
    // genuinely retains buffers, at the cost of a memcpy per buffer.
    //
    // Above stereo that case is real, so the pipeline turns the copy on by
    // itself -- see MULTICHANNEL_NEEDS_BUFFER_COPY.  Setting this true forces
    // it on at any channel count; it is never forced off.
    bool sourceBufferCopy = false;
    int sourceMinBuffers = 16;

    // Schedule the capture node from PTP instead of from the sound card.
    //
    // This is the producer-side half of the pool problem.  pipewiresrc receives
    // into sourceMinBuffers slots that PipeWire fills at the graph's rate --
    // the card crystal, ~54ppm slow of PTP here -- while the pipeline drains
    // them against the PTP clock.  driftResample corrects the rate downstream
    // of the pool, so it cannot refill it; the pool empties after (N-1) quanta
    // and the source then skips a cycle per rotation for good.
    //
    // PipeWire supports exactly this case.  A support.node.driver clocked from
    // the NIC's PHC drives any node that joins its node.group, and PipeWire
    // rate-matches at the boundary with the card-driven graph using the
    // adapter's DLL-driven adaptive resampler -- upstream of our pool rather
    // than downstream of it.  It is the same mechanism pipewire-aes67.conf
    // uses, where the comment on aes67.driver-group calls it "force rate
    // matching on the AES67 node rather than other nodes".
    //
    // Requires a driver node to exist with a matching group; FPP ships one in
    // 98-fpp-ptp-driver.conf.  Harmless if absent -- the node keeps the graph
    // driver and behaves exactly as before.
    // Run the pipeline on the graph's clock and use PTP only for the media
    // clock and the RTP timestamps.
    //
    // MEASURED, AND IT IS THE WRONG ARCHITECTURE.  Keep it default OFF.
    //
    // It does fix the source side -- the ring stops draining, because
    // pipewiresrc no longer pulls on PTP time while PipeWire fills at the card's
    // rate.  But rtpL24pay derives RTP timestamps from the pipeline's running
    // time, so moving the pipeline off PTP unanchors the whole RTP timeline:
    // presentation timing measured -36,135,744 ms, and aes67_verify put the
    // media clock at -56.3ppm, i.e. not locked at all.  A ts-offset servo does
    // not rescue that; the timestamps themselves would have to be re-derived.
    //
    // The deeper reason not to pursue it: it keeps the sound card as clock
    // master and bolts PTP on beside it, and that is the opposite of how AES67
    // is done.  In professional practice the audio sample clock is slaved to
    // PTP -- Dante and RAVENNA interfaces derive their word clock from the
    // network.  The Linux reference implementation (bondagit/aes67-linux-daemon)
    // uses Merging's MergingRavennaALSA.ko, a kernel module presenting a virtual
    // ALSA device that IS the PTP clock domain; everything else adapts to it.
    // That is the same shape as PipeWire's node.group = pipewire.ptp0, which
    // means the "graph takeover" that approach causes -- the sound cards moving
    // onto the PTP driver and being rate-matched -- is not a side effect to be
    // avoided.  It is the intended behaviour, and the point of a clock domain.
    // Default ON since 2026-09: this is the validated configuration, proven on
    // a Pi 5 against a Yamaha MRX7-D / Brooklyn II grandmaster (2.5h and 5h50m
    // continuous, follower mode, Dante Controller green) as well as a 4h soak
    // here.  The four are not independent -- see the incoherence warnings in
    // ParseConfig -- so they move together.  Only AES67 send pipelines are
    // affected; a box with no AES67 instance sees no change.
    bool splitClockDomains = true;

    // Transmit lead the splitClockDomains servo holds, in milliseconds.
    //
    // How far ahead of its own declared playout time each packet goes on the
    // wire.  Bounded from both directions, and the window is narrower than it
    // looks.
    //
    // Too small and the sender's own jitter eats the margin: a packet that
    // slips past its playout time arrives late, and a conformant receiver
    // discards it and plays silence -- that is the -23.7ms failure that
    // silenced a Yamaha MRX7-D in issue #2848.
    //
    // Too large and the packet arrives before the receiver has anywhere to put
    // it.  The lead has to be held in the receiver's playout buffer, and that
    // buffer is sized by the device's link offset -- so the ceiling is set by
    // the smallest buffer on the network, not by anything here.  The 20ms this
    // used to default to was chosen against a Dante/RAVENNA link offset of
    // 0.25-5ms "with a wide margin", which was the wrong reading: the margin is
    // the buffer, and 20ms overruns it.  It survived a Brooklyn II, which has
    // the depth to absorb it, and failed on the Ultimo-class receivers that do
    // not -- reported as late and missing packets, on a stream whose payload,
    // sequence, timestamps and pacing all measured clean.
    //
    // 3ms sits inside both bounds and is verified on both: Ultimo and Brooklyn
    // II receiving the same stream, where 20ms worked only on the Brooklyn.  It
    // still clears the sender's measured worst-case transmission lateness --
    // 0.235ms at 1ms ptime over 180k packets, 0.64ms at 4ms -- by an order of
    // magnitude.  What it no longer clears is a pacing thread that failed to
    // reach SCHED_FIFO, which can transmit a whole ptime late; that already
    // warns at pipeline start, and now it matters.
    //
    // Global, not per-instance: one lead for every stream on the box.  Raising
    // it for a receiver with a deep buffer raises it for the shallow ones too.
    int targetLeadMs = 3;

    // Mix a permanent silence source in with the captured audio.
    //
    // The AES67 media clock is a sample count, so audio that never arrives puts
    // the timeline permanently behind PTP -- it cannot be corrected later,
    // because the samples are not late, they are absent.  FPP tearing down and
    // rebuilding its media pipeline at a track change leaves a ~232ms hole, and
    // measured with a 25s file on repeat that ran the media clock to -6589ppm:
    // AES67 drifting ahead of the local sound card by ~180ms per track, and
    // accumulating.  The listener hears tracks butted together on AES67 while
    // the sound card has the pause.
    //
    // Silence is the additive identity, so mixing a constant silence source
    // with the real audio needs no arbitration: silence alone when nothing is
    // playing, the audio itself when something is.  Proven by hand -- linking a
    // silence source alongside the media took the media clock from -6589ppm to
    // +0.9ppm.  That was done in FPP's routing matrix and killed the audio, so
    // it belongs here in our own pipeline instead, where nothing else is
    // arbitrating the links.
    // Default ON since 2026-09: this is the validated configuration, proven on
    // a Pi 5 against a Yamaha MRX7-D / Brooklyn II grandmaster (2.5h and 5h50m
    // continuous, follower mode, Dante Controller green) as well as a 4h soak
    // here.  The four are not independent -- see the incoherence warnings in
    // ParseConfig -- so they move together.  Only AES67 send pipelines are
    // affected; a box with no AES67 instance sees no change.
    bool sourceSilenceFloor = true;

    bool sourcePtpGroup = false;
    std::string sourcePtpGroupName = "pipewire.ptp0";

    // Schedule the capture node asynchronously from its producer.  Required
    // whenever sourcePtpGroup is on: crossing driver domains without it stalls
    // the stream outright.  See the comment at the node.async call site.
    bool sourceAsync = true;

    // Adaptive resampling: continuously trim the send stream's rate so the
    // media timeline advances at exactly PTP rate.
    //
    // Without it the audio is clocked by the sound card's crystal while the RTP
    // timestamps advance on PTP, so the two walk apart -- measured at -111ppm,
    // i.e. 6.7ms per minute.  A receiver holding 5ms (the Yamaha MRX7-D's
    // maximum) runs out in under a minute and mutes; at its 0.25ms minimum, in
    // seconds.  That is why AES67 audio plays cleanly right after a restart and
    // then dies, which cost a lot of confusing test reports on #2848.
    // Default OFF: the loop is implemented but NOT yet working.  With the
    // gains it shipped with it drove the stream to +890ppm (worse than the
    // -111ppm it corrects); with the gains fixed it now makes no correction at
    // all -- measured -112.6ppm against a -110.9ppm uncorrected baseline.
    //
    // Next step is to find out which half is broken, which needs the
    // per-iteration numbers this loop already logs at debug level: either
    // gst_element_query_position() is not reporting the post-"speed" media
    // timeline (so `ratio` is always ~1 and no correction is ever computed), or
    // the speed property is not taking effect on a running pipeline.  Check
    // `ratio` in the log first: if it tracks the real drift the measurement is
    // fine and the element is at fault, and vice versa.
    //
    // UPDATE: the "speed" element is not a working actuator.  Driven from 0 to
    // the full -500ppm clamp on a live stereo stream, the measured drift moved
    // by ~35ppm (-80 -> -45) where ~500ppm was asked for.  It accepts the
    // property and reads it back -- which is what earlier notes here wrongly
    // took as proof of actuation -- but does not apply it to a live source,
    // having been written for changing playback rate of seekable media.
    //
    // The measurement half of the loop IS sound: on a stereo stream it reads a
    // steady -40 to -100ppm, consistent with the -110.9ppm measured
    // independently from packet captures.  So what needs replacing is the
    // actuator, not the control loop.
    //
    // "pitch" (soundtouch) was the next candidate and it is also not usable:
    //
    //   - It does not actuate either.  Over six actuations the trim ramped
    //     83ppm (+11.8 -> -71.4) while the measured ratio just wandered around
    //     -50ppm with +/-35ppm of noise -- no systematic response, the same
    //     signature "speed" gave.
    //   - It destroys the transmit cadence.  soundtouch emits in large internal
    //     blocks, so everything downstream arrives late in clumps: with pitch in
    //     the chain, 16.05 packets per burst and 93.8% back-to-back with the
    //     pacing queue pinned at 0, against 1.00 packets and 0.0% with it
    //     removed (A/B on the same track, same build).
    //
    // Why this matters more than it looks: this is not a nice-to-have.  The
    // drift is two free-running crystals -- the NIC's PHC against the sound
    // card's -- measured at -55.8ppm over 10s, -56.36ppm over 60s and -56.9ppm
    // from packet captures, three independent methods agreeing to ~1ppm.  When
    // FPP is PTP master (as it is by default with no other grandmaster on the
    // network) ptp4l never disciplines the PHC at all, so there is nothing to
    // lock to and no PTP setting can remove this.  It also drains the sinkPacing
    // queue, so both the drift and the pacing failure are this one cause.
    //
    // What is still needed is a variable-rate resampler that (a) actually
    // responds to a rate property on a live stream and (b) preserves buffer
    // cadence.  Neither "speed" nor "pitch" does both.
    bool adaptiveResample = false;
};

// ──────────────────────────────────────────────────────────────────────────────
// Pipeline wrapper — one per send or receive direction of an instance
// ──────────────────────────────────────────────────────────────────────────────
struct AES67Pipeline {
    int instanceId = 0;
    bool isSend = true;
    GstElement* pipeline = nullptr;
    GstElement* rtpbin = nullptr;
    GstBus* bus = nullptr;          // polled by watchdog (no GLib main loop)

    // Pipeline state
    bool running = false;
    std::string errorMessage;
    // Posted an ERROR on its bus.  The pipeline stays in PLAYING with its
    // streaming stopped and says so only once, so the watchdog keeps this
    // until the rebuild replaces the pipeline.
    bool busError = false;

    // Buffer-drop probe: while > 0, the probe drops buffers and subtracts
    // each one's duration.  Used by FlushSendPipelines() to discard stale
    // audio between tracks.
    //
    // This is a DURATION, not a buffer count, and that distinction was the
    // whole of the track-transition fault.  The old code dropped a fixed 10
    // buffers, sized against a 256-sample quantum ("~53ms" per its comment).
    // Nothing runs a 256-sample quantum: at the 1024 both a Pi 5 and this box
    // actually use, 10 buffers is 213ms at 48kHz and 232ms at 44.1kHz -- four
    // times the audio it meant to discard. That self-inflicted gap is what
    // the drift probe then reported as a "source gap" and filled with
    // silence, and what a receiver saw as ~158ms of dead wire once the sink
    // queue had drained through it. Both numbers matched to the millisecond
    // on two different machines.
    std::atomic<gint64> dropRemainingNs = 0;
    GstPad* probePad = nullptr;          // pad where probe is installed
    gulong probeId = 0;                  // installed probe handle (0 = none)

    // Zombie detection: track bytes pushed by udpsink across watchdog cycles.
    // If bytes haven't increased for 2 consecutive checks while pipeline
    // reports PLAYING, the pipewiresrc has lost its PipeWire connection.
    uint64_t lastByteCount = 0;
    int     stallCount = 0;              // consecutive checks with no progress
    // Under-delivery detection.  A stall is easy -- bytes stop entirely -- but
    // the failure that actually bites is partial: after roughly 105-110
    // minutes of pipeline uptime the send rate settles around 90% of nominal
    // with periodic RTP timestamp gaps, and it never recovers on its own, so
    // the stream plays broken until fppd is restarted.  bytes-served keeps
    // climbing throughout, so the stall check above cannot see it.
    //
    // The cause is the source buffer pool draining, and the interval is set by
    // clock drift, not by uptime.  pipewiresrc receives into sourceMinBuffers
    // slots while the pipeline consumes against PTP; the PipeWire graph clock
    // free-runs ~54ppm slow of the NIC's PHC on this hardware, so the pool
    // loses that difference steadily and empties after (N-1) quanta of
    // accumulated slip.  From then on the source skips exactly one graph cycle
    // every N buffers, forever, until the pipeline is rebuilt with a full pool.
    //
    // Measured both ways round, which is what confirmed it:
    //
    //   min-buffers  onset buffer   onset    gap spacing   implied drift
    //   16           273985         97.4m    every 16      54.7 ppm
    //    8           128604         45.7m    every  8      54.4 ppm
    //
    // against 54.2ppm measured directly with phc_ctl.  Onset ratio 2.130 vs
    // 15/7 = 2.143 predicted.  Forcing the graph to 48000 shifts the onset to
    // 98 minutes from 108 -- 10% off in wall time, but the same buffer count,
    // which is what first showed the trigger counts cycles rather than seconds.
    //
    // So sourceMinBuffers is a reservoir, not a fix: it sets how long the
    // stream survives, not whether it degrades.  Raising it buys proportional
    // time and nothing else.  A reporter whose clock drifts ~17ppm sees the
    // same failure at 5h18m for the same reason.
    //
    // Earlier notes here read this as uptime-driven.  That was fitted to runs
    // that happened to contain no restarts; the cadence in fact continues
    // straight through an fppd restart, which is what ruled uptime out.
    std::chrono::steady_clock::time_point lastByteTime{};
    int     lowRateCount = 0;
    int     channels = AES67::DEFAULT_CHANNELS;  // for the expected byte rate
    int     ptime = AES67::DEFAULT_PTIME_MS;     // packets/s, for the header bytes in it
    bool    pacingTuned = false;         // latency-derived shift applied yet?
};

// ──────────────────────────────────────────────────────────────────────────────
// SAP discovered stream (from remote announcements)
// ──────────────────────────────────────────────────────────────────────────────
struct SAPDiscoveredStream {
    uint16_t msgIdHash = 0;
    std::string originAddress;
    std::string sessionName;
    std::string multicastIP;
    int port = 0;
    int channels = 2;
    int ptime = 4;
    std::string ptpClockId;
    uint64_t lastSeenMs = 0;
    int autoCreatedInstanceId = -1;      // ID of auto-created receive pipeline, or -1
};

// ──────────────────────────────────────────────────────────────────────────────
// AES67Manager — singleton managing all AES67 GStreamer pipelines
// ──────────────────────────────────────────────────────────────────────────────
class AES67Manager {
public:
    static AES67Manager& INSTANCE;

    // HTTP API endpoint (registered at /aes67)
    HttpResponsePtr render_GET(const HttpRequestPtr& req);

    // Lifecycle
    bool Init();                         // Called from fppd startup
    void Shutdown();                     // Called from fppd shutdown

    // Apply configuration — reads JSON and rebuilds pipelines
    // Called from PHP API (POST /api/pipewire/aes67/apply) and boot
    bool ApplyConfig();

    // Cleanup — stop all pipelines, remove PipeWire configs
    void Cleanup();

    // Status query — for PHP API (GET /api/pipewire/aes67/status)
    struct Status {
        struct PipelineStatus {
            int instanceId;
            std::string name;
            std::string mode;        // "send" or "receive"
            bool running;
            std::string error;
            // Rate pipewiresrc actually negotiated with the graph, before our
            // resampler.  48000 means the audio reaches AES67 untouched; any
            // other value means we are rate-converting off the sound card's
            // clock.  This is the number that matters for AES67 -- the graph's
            // default.clock.rate does not tell you what this stream is fed,
            // because per-card and per-group rates sit in between.
            int sourceRate = 0;
            // Configured and enabled, but deliberately not started because
            // nothing in the audio graph feeds it -- see
            // AES67Config::requireGroupSource.  Not an error: `note` carries
            // the reason for the UI to render as guidance rather than a
            // failure.
            bool waitingForSource = false;
            std::string note;
        };
        std::vector<PipelineStatus> pipelines;
        bool ptpSynced = false;
        int64_t ptpOffsetNs = 0;     // offset from PTP master
        // False when pmc gave no usable master_offset, so ptpOffsetNs is a
        // default rather than a measurement.  Reported as a null offsetNs
        // rather than a zero that reads as a perfect lock.
        bool ptpOffsetValid = false;
        std::string ptpGrandmasterId;
        // IP the grandmaster's Announce messages come from -- our own
        // interface address when we hold the role.  Empty when no Announce
        // for this identity has been seen recently (see PTP_ANNOUNCE_STALE_MS).
        std::string ptpGrandmasterAddress;
        // True when that address is the boundary clock relaying the domain
        // rather than the grandmaster itself, i.e. stepsRemoved > 0.
        bool ptpGrandmasterViaBoundary = false;
        std::string ptpPortState;    // ptp4l portState (MASTER/SLAVE/LISTENING/...)
        bool ptpIsGrandmaster = false;  // true when *we* hold the grandmaster role
        // False when the current pipelines anchored their RTP timelines to a
        // clock that had not settled, so the anchors may be wrong by however
        // far it has moved since -- the failure on #2848, where every other
        // field here read healthy while the wire was not.  True when the
        // clock was settled, and also when nothing is anchored to PTP.
        bool ptpLockedAtStart = false;
        bool ptpFreeRunning = false;
        // Copied out of m_config under m_configMutex so the HTTP handler can
        // render them without touching shared config itself.
        bool ptpEnabled = false;
        int ptpDomain = 0;
        std::string ptpRole;
        // The graph's clock rate, for context only -- see PipelineStatus::sourceRate
        // for what actually feeds a given AES67 stream.
        int graphSampleRate = 0;
        std::vector<SAPDiscoveredStream> discoveredStreams;
    };
    Status GetStatus();

    // Self-test — validates AES67 subsystem components.
    // Returns JSON with pass/fail for each test.
    struct TestResult {
        std::string testName;
        bool passed;
        std::string message;
    };
    std::vector<TestResult> RunSelfTest();

    // Check if manager is active
    bool IsActive() const { return m_active.load(); }

    // A zero-hop RTP branch on a media pipeline's tee.  The branches are
    // disabled (see GStreamerOutput::AttachAES67Branches()); the type stays
    // for that member.
    struct InlineRTPBranch {
        int instanceId;
        GstElement* queue = nullptr;     // branch entry point (added to caller's bin)
        GstPad* teeSrcPad = nullptr;     // requested pad on tee (must be released)
    };
    void FlushSendPipelines();

    // Apply the master volume to every send pipeline.  A sender's PipeWire
    // node is a capture stream, not a sink, so the master's pactl pass over
    // the output sinks never reaches it; the gain is a volume element in the
    // pipeline instead.  New pipelines take it from getVolume() as they start.
    void SetMasterVolume(int volume);

    AES67Manager();
    virtual ~AES67Manager();

private:

    // Config
    AES67Config m_config;
    std::string m_configPath;
    bool LoadConfig();

    // Guards every access to m_config.
    //
    // LoadConfig() clears and refills m_config.instances, which reallocates
    // the vector and reassigns its std::strings.  ApplyConfig() and the SAP
    // threads are safe (ApplyConfig joins those threads before loading), but
    // GetStatus(), RunSelfTest() and the PTP query helpers all run on HTTP or
    // command threads and read m_config concurrently -- iterating a vector
    // that is being reallocated, or reading a std::string that is being
    // reassigned, is a use-after-free.  UIs poll status, so this is the
    // likeliest crash in the field.
    //
    // Held only for the duration of a read or the final swap in LoadConfig(),
    // and NEVER together with m_pipelineMutex -- readers snapshot what they
    // need, release, then take the pipeline lock.  That keeps the two locks
    // unordered with respect to each other and makes deadlock impossible.
    std::mutex m_configMutex;

    // Snapshot accessors -- copy under the lock, use the copy afterwards.
    AES67Config GetConfigSnapshot();
    bool IsPtpEnabled();
    int GetPtpDomain();
    std::string GetPtpInterface();

    // PTP (managed via ptp4l subprocess)
    bool m_ptpInitialized = false;
    pid_t m_ptp4lPid = -1;               // ptp4l child process ID
    pid_t m_phc2sysPid = -1;             // phc2sys child process ID
    // pidfds for the two, or -1 (no pidfd support).  fppd's SA_NOCLDWAIT
    // reaps a child the moment it exits, so its PID can be reused at once;
    // a pidfd always refers to our child, where kill(pid) could hit
    // whatever took the number.
    int m_ptp4lPidfd = -1;
    // m_ptp4lPid and m_ptp4lPidfd: IsPtp4lRunning() reads them from HTTP
    // threads (status, self-test) while the main loop starts and stops
    // ptp4l, and closing the pidfd under a reader polled a closed -- or
    // reused -- descriptor.  Held only to read or swap them, never across a
    // wait for the child.
    mutable std::mutex m_ptp4lProcMutex;
    // ptp4l is running with hardware timestamping, i.e. disciplining the
    // NIC's PHC.  With software timestamping it disciplines CLOCK_REALTIME
    // and leaves the PHC free-running, so only this makes the PHC the
    // domain's time.
    std::atomic<bool> m_ptpHwTimestamping{false};
    int m_phc2sysPidfd = -1;
    void ForgetPtp4l();
    std::string m_ptpConfPath;           // temp config file for ptp4l
    bool InitPTP();
    // Wait (up to ptpLockWaitMs) for the clock to settle before the streams
    // anchor to it, and record whether it did.  Part of InitPTP(), and run on
    // its own when a rebuild keeps the running ptp4l.
    void AnchorToPtpLock();
    // What the running ptp4l was started with.  A rebuild that leaves these
    // alone keeps it: restarting it drops every receiver in the domain off
    // the clock, and with this box as grandmaster that is all of them.
    struct PtpParams {
        std::string interface;
        int domain = 0;
        std::string role;
        bool operator==(const PtpParams& o) const {
            return interface == o.interface && domain == o.domain && role == o.role;
        }
    };
    PtpParams m_ptpStartedWith;
    void ShutdownPTP();
    bool IsPtp4lRunning() const;         // check if ptp4l process is alive
    std::string GetPTPClockId();         // EUI-64 from interface MAC (this node's own identity)
    std::string GetPtp4lState();         // query ptp4l port state via pmc (MASTER/SLAVE/LISTENING/...)

    // Write an AES67-profile ptp4l config.  Split out so the three start
    // attempts (hardware, software, software-without-DSCP) cannot drift apart
    // -- they used to be copy-pasted blocks.
    bool WritePtpConf(const std::string& path, bool hwTimestamping, bool includeDscp);

    // fork/exec ptp4l with the given config.  Returns true if it is still
    // alive shortly afterwards.
    bool StartPtp4l(bool hwTimestamping, bool includeDscp);

    // What one poll of ptp4l says about whether the clock will still move
    // under anything anchored to it.  See the comment above PtpSettledNow()
    // in the .cpp for what each outcome means and why the offset, rather than
    // the port state, is the signal.
    enum class PtpSettleState {
        NotSettled,        // still converging, or the query told us nothing
        Grandmaster,       // we hold the role -- the PHC is the domain's time
        SlaveLocked,       // measured against the GM, correction already applied
        NoGrandmasterYet,  // LISTENING and gmPresent actually read false
        FreeRunning,       // software timestamping: ptp4l never moves the clock
    };

    // One poll of the above.  Factored out of WaitForPtpLock() so the watchdog
    // can ask the same question later without a second copy of the answer to
    // drift out of step with this one.  portState and offsetNs, when given,
    // receive the readings the verdict was reached on, for logging.
    //
    // NoGrandmasterYet is deliberately not folded into "settled" here: while
    // the initial wait is still running, "no announce seen" and "no announce
    // yet" look identical, so only a caller that knows it has waited long
    // enough may treat it as an answer.
    PtpSettleState PtpSettledNow(std::string* portState = nullptr,
                                 int64_t* offsetNs = nullptr);

    // Block until ptp4l reports a clock that will not step under us, or until
    // timeoutMs elapses.  Returns true if it settled.  See
    // AES67::PTP_LOCK_OFFSET_NS for what "settled" means and why waiting for
    // it is a precondition of anchoring anything to PTP.
    bool WaitForPtpLock(int timeoutMs);

    // fppd is stopping, or Shutdown() has run.
    bool IsStopping() const;

    // Restart ptp4l/phc2sys if they have died (link flap, OOM, manual kill),
    // and notice a PTP clock that has stepped out from under the pipelines'
    // RTP anchors.  Returns true when the caller should rebuild everything.
    // Called from WatchdogLoop() alongside the pipeline watchdog.
    bool CheckPtpWatchdog();

    // Retract WARNING_PTP_NO_LOCK once the clock it complains about has
    // settled -- or ask for a rebuild, if settling moved the clock far enough
    // that the anchors really are wrong.  Called from CheckPtpWatchdog();
    // returns true when the caller should rebuild.
    bool ReviewPtpNoLockWarning();

    // Raise/retract WARNING_PTP_NO_LOCK.  Nothing else should touch that
    // warning directly: the banner and the m_ptpNoLockWarned flag have to move
    // together, or the watchdog either never reviews a warning that is up or
    // reviews one that is not.  (The baseline is seeded separately, by
    // ResetPtpStepReference() -- see there.)
    void RaisePtpNoLockWarning();

    // Raise WARNING_PTP_FREE_RUNNING while ptp4l is free-running and has
    // selected a grandmaster other than this box, and take it down otherwise.
    // Called once the streams are anchored and on every watchdog pass.
    void ReviewPtpFreeRunningWarning();

    // ptp4l is running with software timestamping, and so free_running.
    bool PtpFreeRunning() const;
    void ClearPtpNoLockWarning();

    // Step detector state: (PTP - CLOCK_MONOTONIC) as it stood at the last
    // sample.  ResetPtpStepReference() takes one when ApplyConfig() has
    // finished building pipelines, so the first watchdog check 30s later can
    // already catch a step; PtpClockStepped() compares and re-samples, so the
    // comparison is only ever across one watchdog interval and steady drift
    // between the two crystals never accumulates into a false positive.
    // See AES67::PTP_STEP_DETECT_NS.
    int64_t m_ptpMonotonicDeltaNs = 0;
    bool m_ptpMonotonicDeltaValid = false;
    std::mutex m_ptpStepMutex;
    void ResetPtpStepReference();
    bool PtpClockStepped();
    // PTP minus CLOCK_MONOTONIC, or false when there is no PTP clock to read.
    bool PtpMonotonicDelta(int64_t& deltaNs);

    // WARNING_PTP_NO_LOCK bookkeeping.  m_ptpNoLockWarned says the banner is
    // up; the baseline is (PTP - CLOCK_MONOTONIC) as it stood when it went up,
    // which is the clock the pipelines were about to anchor to.
    //
    // The step detector's own reference cannot answer this question: it
    // re-samples on every pass, so it only ever sees one watchdog interval's
    // worth of movement, and a clock that slews half a second into lock over
    // ten minutes moves ~28ms per interval and never trips it.  This baseline
    // is the one that does not move, so total distance travelled since the
    // anchors were built can be measured against it.
    //
    // Guarded by m_ptpStepMutex, except the atomic flag.
    std::atomic<bool> m_ptpNoLockWarned{false};
    int64_t m_ptpNoLockBaselineNs = 0;
    bool m_ptpNoLockBaselineValid = false;

    // Whether the current pipelines' RTP anchors can be trusted: false while
    // they are known to have been built against a clock that had not settled.
    // Set by InitPTP() from the WaitForPtpLock() result, and cleared again by
    // ReviewPtpNoLockWarning() if the clock settles close enough to where the
    // anchors were placed that they turned out fine after all.  Reported as
    // ptp.lockedAtStart, which drives the "streams started before PTP settled"
    // badge -- so it has to stop being false whenever the warning does, or the
    // page keeps promising a rebuild that is no longer coming.
    std::atomic<bool> m_ptpLockedAtStart{false};

    // Query the actual PTP grandmaster (may be a remote clock, not this node)
    // via `pmc GET TIME_STATUS_NP`.  Returns false if ptp4l isn't running or
    // the query fails, leaving the out-params untouched.
    //
    // offsetNs is only meaningful when offsetValid says so: a missing or
    // malformed master_offset leaves it at zero, which is indistinguishable
    // from a perfectly locked clock.  Ask for it anywhere the number is shown
    // or acted on; the grandmaster identity alone does not need it.
    bool QueryPtp4lTimeStatus(bool& gmPresent, std::string& gmIdentity, int64_t& offsetNs,
                              bool* offsetValid = nullptr);

    // The AES67 media clock -- PTP time, shared by every send pipeline so they
    // all sit on one timeline.  Created on first use, released in Shutdown().
    // Null when PTP is disabled or no PTP time source could be opened, in
    // which case pipelines fall back to GStreamer's default clock.
    GstClock* m_ptpClock = nullptr;
    std::mutex m_ptpClockMutex;
    GstClock* GetOrCreateMediaClock();
    void ReleaseMediaClock();

    // Grandmaster identity to advertise in SDP / report over HTTP: the remote
    // clock we follow, or our own identity when we hold the role.  Empty when
    // PTP is enabled but no grandmaster has been settled on yet.
    std::string GetActiveGrandmasterId();

    // Cached pmc results -- see AES67::PTP_QUERY_CACHE_MS.
    struct PtpQueryCache {
        std::chrono::steady_clock::time_point when{};
        bool valid = false;
        bool gmPresent = false;
        bool gmPresentValid = false;
        std::string gmIdentity;
        int64_t offsetNs = 0;
        bool offsetValid = false;
        std::string portState;
    };
    PtpQueryCache m_ptpCache;
    std::mutex m_ptpCacheMutex;
    void RefreshPtpCache(bool force = false);

    // Where a grandmaster identity is announcing from.  Populated by the
    // Announce listener below, which is the only source of this: pmc reports
    // clock identities, never addresses, and a clock identity is an EUI-64
    // derived from a MAC that need not belong to the interface carrying PTP,
    // so it cannot be resolved to an address by inspection.
    struct PtpAnnounceSource {
        std::string address;
        bool direct = false;         // sender IS the grandmaster (stepsRemoved 0)
        int64_t lastSeenMs = 0;
    };
    std::map<std::string, PtpAnnounceSource> m_ptpAnnounceSources;  // keyed by GM id
    std::mutex m_ptpAnnounceMutex;
    std::thread m_ptpAnnounceThread;
    std::atomic<bool> m_ptpAnnounceRunning{false};
    void PtpAnnounceListenLoop();
    void HandlePtpAnnounce(const uint8_t* data, size_t len, const std::string& senderAddr);

    // Address the given grandmaster is currently announcing from.  False when
    // nothing recent has been heard from it, leaving the out-params untouched.
    bool GetGrandmasterAddress(const std::string& gmId, std::string& address, bool& viaBoundary);

    // Sink-pacing timestamp shift per instance, updatable once the pipeline
    // reports its real latency.  Owned here so the pad probe can read a live
    // value rather than one baked in before the latency is known.
    std::map<int, std::atomic<GstClockTime>*> m_sinkPacingShift;

    // Drift control loop -- see AES67Config::adaptiveResample.  Runs on its own
    // thread because it has to sample far more often than the 30s watchdog.
    std::thread m_driftThread;
    std::atomic<bool> m_driftRunning{false};
    void DriftControlLoop();

    // Pipeline watchdog — called from WatchdogLoop() to poll bus messages
    // and restart any pipeline that isn't in PLAYING state.
    // Returns true if a full pipeline rebuild is needed.
    bool PollPipelinesWatchdog();
    // Rebuilds asked for by bus errors, for the backoff.  A rebuild restarts
    // ptp4l for the whole domain, so an error that comes straight back must
    // not do that every pass.  Watchdog thread only.
    int m_errorRebuilds = 0;
    // Streams whose pipeline failed to build or start in the last apply
    // (PipeWire not up yet, say).  Nothing else would try them again, so the
    // watchdog rebuilds for them on the bus-error backoff.  Set by
    // ApplyConfig() under m_pipelineMutex.
    int m_failedStarts = 0;
    // PTP enabled but not running (its start, or a watchdog restart, failed):
    // when the watchdog tries again, backing off 30s..5min.  Watchdog thread
    // only; reset by a successful start.
    std::chrono::steady_clock::time_point m_ptpRetryAt{};
    int m_ptpRetryDelayS = 0;
    std::chrono::steady_clock::time_point m_lastErrorRebuild{};

    // Deferred pipeline-rebuild thread — spawned by WatchdogLoop()'s
    // watchdog rebuild path to call ApplyConfig() from a thread other than
    // the one ApplyConfig() needs to join (m_sapAnnounceThread).  Tracked
    // as a member (rather than detached) so Shutdown() can join it before
    // tearing anything else down -- see Shutdown() and WatchdogLoop().
    std::thread m_rebuildThread;

    // Rebuild bookkeeping.  m_rebuildMutex guards m_rebuildThread.  A rebuild
    // is scheduled with the apply generation it was asked for and runs only
    // if nothing has applied, cleaned up or shut down since (see
    // ScheduleRebuild()); m_stopping is set once by Shutdown() and keeps
    // ApplyConfig() from bringing anything back after it.
    std::mutex m_rebuildMutex;
    std::atomic<bool> m_rebuildRunning{false};
    std::atomic<bool> m_stopping{false};
    std::atomic<uint64_t> m_applyGeneration{0};
    void ScheduleRebuild();
    bool ApplyConfigLocked();

    // Serializes the whole tear-down/rebuild sequence in ApplyConfig(),
    // Shutdown() and Cleanup().  ApplyConfig() joins the SAP threads at the
    // top and re-creates them ~70 lines later, after loading config and
    // building pipelines; that window is wide, and ApplyConfig() has three
    // independent callers (the boot sequence, AES67ApplyCommand::run on a
    // command thread, and m_rebuildThread from the watchdog).  Two overlapping
    // calls both pass the join, then both assign m_sapAnnounceThread -- and
    // assigning over a still-joinable std::thread is an unconditional
    // std::terminate().
    //
    // Shutdown() must join m_rebuildThread BEFORE taking this lock: that
    // thread calls ApplyConfig(), so holding the lock across the join would
    // deadlock.
    std::mutex m_applyMutex;

    // Pipeline management
    std::map<int, AES67Pipeline> m_sendPipelines;    // keyed by instance ID
    std::map<int, AES67Pipeline> m_recvPipelines;
    std::mutex m_pipelineMutex;

    // Send instances ApplyConfig() chose not to start because nothing feeds
    // them -- see AES67Config::requireGroupSource.  Instance ID to the reason,
    // which is shown to the user, so phrase it as guidance rather than as an
    // error.  Guarded by m_pipelineMutex alongside the pipeline maps, so a
    // status reader sees the whole picture -- running, failed and waiting --
    // under one lock.
    std::map<int, std::string> m_deferredSenders;

    bool CreateSendPipeline(const AES67Instance& inst);
    bool CreateRecvPipeline(const AES67Instance& inst);
    void StopPipeline(AES67Pipeline& p);
    void StopAllPipelines();

    // Get source IP for the network interface
    std::string GetInterfaceIP(const std::string& iface);

    // SAP announcer thread
    std::thread m_sapAnnounceThread;
    std::atomic<bool> m_sapAnnounceRunning{false};
    void SAPAnnounceLoop();

    // Recovery and PTP supervision; see WatchdogLoop().
    std::thread m_watchdogThread;
    std::atomic<bool> m_watchdogRunning{false};
    void WatchdogLoop();
    void StopWorkerThreads();
    std::string BuildSDP(const AES67Instance& inst, const std::string& sourceIP,
                         const std::string& ptpClockId, uint32_t sdpVersion);
    std::vector<uint8_t> BuildSAPPacket(const std::string& sourceIP,
                                        uint16_t msgIdHash,
                                        const std::string& sdp,
                                        bool isDeletion = false);

    // The SDP for one instance as the announcer would emit it right now, for
    // the /aes67/sdp export.  Deliberately the same BuildSDP() the SAP path
    // uses: a file the user hands to Stream Monitor or VLC has to describe the
    // stream that is actually on the wire, refclk and all, or it is worse than
    // no file at all when the point of it is troubleshooting.
    std::string ExportSDPFor(const AES67Instance& inst, const AES67Config& cfg);

    // RFC 2974 requires the message id hash to change whenever the announced
    // payload changes, so it is computed over the SDP text itself rather than
    // over the instance -- otherwise receivers dedupe an updated announcement
    // as a repeat and never see the corrected refclk.
    uint16_t ComputeSAPHash(const std::string& sdp);

    // SDP o= version for a given announcement body.  Only advances when the
    // announced content actually changes: the msg id hash is derived from the
    // SDP text, so bumping the version on every rebuild would mint a new hash
    // each time and leave SAP receivers listing a phantom stream per restart
    // until their timeout (~10 announce intervals) cleared it.
    //
    // The mapping is persisted so an fppd restart with unchanged config
    // re-announces byte-identical SDP rather than a new session.
    uint32_t SDPVersionFor(const std::string& body);
    void LoadSDPVersion();
    void SaveSDPVersion();
    std::string m_sdpVersionPath;
    std::string m_sdpBodyKey;    // hash of the last announced body
    uint32_t NextSDPVersion();
    // Bumped from the SAP thread on every rebuild and from RunSelfTest() on
    // whichever thread asked for the test, so it cannot be a plain int.
    std::atomic<uint32_t> m_lastSdpVersion{0};

    // SAP receiver thread
    std::thread m_sapRecvThread;
    std::atomic<bool> m_sapRecvRunning{false};
    void SAPReceiveLoop();
    // Keyed by (origin address, message id hash): RFC 2974 identifies an
    // announcement by both, and the 16-bit hash alone collides between
    // senders.
    std::map<std::pair<std::string, uint16_t>, SAPDiscoveredStream> m_discoveredStreams;
    std::mutex m_discoveredMutex;
    void HandleSAPPacket(const uint8_t* data, size_t len,
                         const std::string& senderAddr);

    // State
    std::atomic<bool> m_active{false};
    std::atomic<bool> m_initialized{false};

    // Safe node name (matches fpp_aes67_common.py safe_node_name)
    static std::string SafeNodeName(const std::string& name);
};

#endif // HAS_AES67_GSTREAMER
