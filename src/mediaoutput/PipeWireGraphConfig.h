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

// Questions about the PipeWire graph FPP generates, answered from the conf
// files rather than from the running daemon.  Shared by the network audio
// senders (AES67, Opus RTP), which have to know what the graph will link
// before they create the node it would link to.

#include <string>

// Will anything in FPP's generated PipeWire graph feed this node?
//
// A network sender is a PipeWire *sink*: its pipewiresrc is created with
// node.autoconnect=false, so the only thing that ever links into it is an
// Audio Output Group member carrying node.target = "<nodeName>".  Those group
// members are the whole of the answer, and they live in the confs the group
// pages generate -- 97 for output groups (which is also where Simple mode's
// synthetic group lands) and 96 for input groups, both read by PipeWire at
// daemon startup.
//
// Asking the *running* graph instead cannot work, and not for want of a
// parser: the node does not exist until the pipeline that creates it starts,
// so there is nothing to look for until after the decision has been made.  The
// generated conf is what PipeWire will link when the node does appear, which
// makes it the only thing that can answer this in advance.
//
// A missing 97 conf means the group pages have never generated one, and this
// then cannot tell "nothing feeds it" from "FPP does not manage this graph" --
// so it says fed and lets the pipeline try, which is what every release before
// this one did unconditionally.
bool PipeWireGraphFeedsNode(const std::string& nodeName);

// Buffers a pipewiresrc that captures a node of FPP's graph asks for.
//
// A live pipewiresrc holds every buffer until the pipeline clock reaches its
// graph timestamp plus an offset that GstBaseSrc takes once, from the age of
// the first buffer it dequeues.  If that first buffer is already stale -- the
// streaming thread was still negotiating caps or allocation while PipeWire
// filled the pool -- the source then runs that far behind the graph for the
// life of the pipeline, and every graph cycle that arrives while all the
// buffers are taken is dropped.  It never catches up; only a restart clears it.
//
// The pool is what absorbs that offset, so it decides whether a slow start is
// harmless or a permanent dropout.  Measured against a 1024-sample graph with
// the first dequeue held back:
//
//   min-buffers   first buffer   cycles lost over 15 s
//        2            30 ms          1
//        2            80 ms        159   (6.8 s of audio)
//        2           200 ms         72   (12.3 s)
//       16            80 ms          0
//       16           200 ms          0
//
// It does not add latency: a buffer waits in the pool only while the source is
// behind.  The AES67 sender reached the same number for its own reasons (see
// AES67Config::sourceMinBuffers).
constexpr int PIPEWIRESRC_MIN_BUFFERS = 16;

// Shortest buffer to hand a pipewiresink that plays network audio into FPP's
// graph.
//
// pipewiresink copies every incoming buffer into one of only 8 pool buffers
// and blocks when they are all queued.  The graph takes one quantum per cycle
// from whatever is queued, so 8 buffers have to hold more than a quantum or the
// node underruns every cycle.  Straight out of an RTP depayloader they are one
// packet each, and at AES67's default 1 ms that is 8 ms against a 23 ms quantum
// (1024 at 44.1 kHz): measured 469 underruns in 15 s, against 1 once the audio
// is re-blocked to this size.  4 ms packets got away with it at that quantum
// but not at the 2048 maximum the graph allows, where 4 and 5 ms blocks
// underran ~12 times a second and 10 ms still ran clean.
constexpr int PIPEWIRESINK_MIN_BLOCK_MS = 10;
