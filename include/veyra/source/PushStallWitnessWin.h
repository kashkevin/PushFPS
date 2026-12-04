// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Stream "s10-stall": the Windows half of the capture-stall witness (portable part: veyra/engine/PushStallWitness.h).
// Runs only while a capture card source runs (acquire / release from CaptureCardSource start / close): a sampler thread
// at the lowest priority reads system counters once a second into a ring (with VEYRA_EXP_RP_STALL_WITNESS_DEEP=1 also a
// normal-priority probe thread that measures its own wake delay every 10 ms), and a stall reported by the capture callback makes the sampler write [stall-witness] (private,
// with image names) and [capture-stall-cause] (numbers only). The capture callback's calls are lock-free and allocation-
// free. VEYRA_TEST_RP_LEGACY_STALL_WITNESS=1 (or PACKAGE15=1) turns all of it off. Windows sources only.
#include <cstddef>
#include <cstdint>

namespace veyra::source::stall_witness {
// False when the legacy switch restores Package 15 (read once).
bool enabled();
// Start / stop the sampler (reference counted; call from the capture source's start / close, never from a callback).
void acquire();
void release();
// The calling thread's cycle count (QueryThreadCycleTime), 0 when the witness is off. Capture callback thread.
std::uint64_t threadCycles();
// One capture callback: arrival step, timestamp step, entry-to-copied time and its thread cycles, the nominal interval, the
// source's callback counter (1 = it (re)started: the copy baseline is forgotten) and the sample's size in bytes (a new size
// forgets it too). Lock-free; capture callback thread only.
void onCallback(double arrivalDeltaMs, double ptsDeltaMs, double copyMs, std::uint64_t copyCycles, double intervalMs, std::uint64_t received, std::uint64_t bytes);
// The engine thread picked a frame up this long after the callback received it. Lock-free.
void onEnginePickup(double ms);
// Stream "s14-present" (B4 evidence, veyra/engine/PushGapEvidence.h): evidence for which part held the pictures back at a
// gap. The capture source names the picture's width (pixels per thumbnail point) and what the capture audio is, and gives
// the driver's own dropped-frame count over the connect (IAMDroppedFrames, read by the source on its own thread at start
// and at close, before release(); -1 when the driver offers none: review 1 S2, the witness makes no driver call and holds
// no capture-graph reference). onThumb: the 64 x 36 luma points of one callback's picture (point (x, y) at
// luma[y * pitch + x * step]), its callback count, flags (bit 0 discontinuity, bits 8.. IMediaSample2 flags) and the
// capture thread's cycles since the previous callback ended. Capture callback thread only; lock-free, no allocation;
// nothing while the witness is off.
void setCaptureWidth(unsigned width);
void setAudioBinding(int code);   // what the capture audio is: engine::pushGapAudioSourceName
void setDriverDropped(long long overConnect);
void onThumb(const std::uint8_t* luma, std::size_t pitch, std::size_t step, std::uint64_t number, std::uint32_t flags, std::uint64_t betweenCycles);
}  // namespace veyra::source::stall_witness
