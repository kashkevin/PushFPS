// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Stream "s13-lat" (Package 18; review 1 MUST 2): is a capture pair part of a stall of the CAPTURE CARD, for Smoothness
// Mode's "a capture stall is not GPU trouble" rule (PushSmoothness.h)? Only the card's own lateness may count:
//  - the gap is the time between two callbacks of the card, not between two pairs the engine processed. The engine
//    passes each pair's callback time and the source's frame number (it advances once per callback, also for frames the
//    mailbox replaced before the engine read them): a gap that spans k callbacks is k callbacks of gap / k each. An
//    engine that reads every fourth frame (133 ms between processed pairs at 30 FPS) sees callbacks 33 ms apart: no
//    stall. A graph rebuild (0.9 s without a processed pair, 27 callbacks) likewise.
//  - a pair the engine itself read late (more than one content interval between its callback and its decision) is the
//    engine's stall (PushCaptureStallRide's own rule) and never a card stall.
//  - a pair without a callback time (a re-read picture) changes nothing: the previous callback stays the reference.
//  - reset() on a new settings revision: the first pair of a new graph has no gap.
// The stall itself is PushCaptureStallRide's (PushLowDelay.h): a callback more than 3 content intervals after the
// previous one, the burst after it (callbacks closer than half an interval), and one pair more.
// Portable, header-only, O(1). Tests: tests/remoteplay/SmoothnessTests.inc.
#include "veyra/engine/PushLowDelay.h"
#include <cstdint>

namespace veyra::engine {

class PushSmoothCardStall {
public:
    void reset() { *this = PushSmoothCardStall{}; }
    // arrival100ns: the card's callback time of this pair's real frame (0: none); frameNumber: the source's count of
    // callbacks up to this frame (0: unknown); decision100ns: now; interval100ns: the content interval.
    bool pair(std::int64_t arrival100ns, std::uint64_t frameNumber, std::int64_t decision100ns, std::int64_t interval100ns) {
        if (arrival100ns <= 0) return false;
        const std::int64_t delta = lastArrival_ > 0 ? arrival100ns - lastArrival_ : 0;
        const std::uint64_t callbacks = lastNumber_ > 0 && frameNumber > lastNumber_ ? frameNumber - lastNumber_ : 1;
        lastArrival_ = arrival100ns;
        lastNumber_ = frameNumber;
        const std::int64_t perCallback = delta > 0 ? delta / static_cast<std::int64_t>(callbacks) : 0;
        const std::int64_t lag = decision100ns > arrival100ns ? decision100ns - arrival100ns : 0;
        const bool in = ride_.pair(perCallback, interval100ns, lag);
        const bool card = in && !ride_.lastWasEngine();
        if (card && perCallback > PushCaptureStallRide::kGapIntervals * interval100ns) ++stalls_;
        return card;
    }
    std::uint64_t stalls() const { return stalls_; }   // gaps of the card seen (not their burst pairs)

private:
    PushCaptureStallRide ride_;
    std::int64_t lastArrival_ = 0;
    std::uint64_t lastNumber_ = 0, stalls_ = 0;
};

}  // namespace veyra::engine
