#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Slipstream (a private derivative of PushFPS, which is built on Veyra): a game that holds a picture, seen
// through a capture format that does not oversample it. Pure; also builds with g++.
//
// The case: a console game capped at 30 fps, captured at 30 frames a second (3840x2160 NV12 on a 5 Gbit/s
// USB card, which has no uncompressed format above 30). When the game cannot hold 30 it shows a picture for
// 50 or 67 ms, and the capture hands over the same picture twice. With duplicate removal on, the repeat is
// dropped and the next picture is paired with the one before the hold.
//
// What the engine did with that pair (field logs of 7 and 8 December 2026, Package 21 = PushFPS 4.7.1, 3X):
// ContentDedup gave the new picture the time its cadence predicted, a whole capture slot before its sample,
// as if the picture had been on time and merely sampled late. That is right when a transport oversamples
// the content (40 fps in 60 Hz) and wrong here: a 30 Hz transport samples a 30 fps game once a picture, so a
// repeat can only be the game holding it. The presentation anchor moved a slot earlier with that time, every
// deadline of the pair was already past when it arrived, and the pair after it had the same trouble until
// the learned phase had risen by a slot: two generated frames expired at every hold (136 of 136 in the
// session), the screen showed three long holds in a row with jumps between them, and the delay stood about
// 30 ms higher for three seconds (phase 17 -> 48 -> 17 ms after each of them).
//
// What this does instead:
// 1. slipstreamNotOversampled: on such a transport a kept picture keeps its sample time, so the pair across
//    a hold is as long as the hold was seen to be (67 ms) and nothing moves the anchor.
// 2. SlipstreamHitchReserve: a pair that long has its first generated frame further before the real frame
//    than a normal pair has, by LivePairLatency::spacingExcess; that much more delay shows the whole pair at
//    the speed it was played at the source. The first hold raises the reserve to it at once (the screen waits
//    for the late picture, which nothing can avoid, and then continues without a jump). While the reserve
//    stands, a further hold costs no wait at all: its pair is shown at twice the usual spacing and on time.
//    The reserve is kept for kHold100ns after the last hold and then given back a step a pair, the same step
//    the learned phase comes down by, so smooth play carries none of it. It is delay, about two thirds of a
//    source frame at 3X (22 ms), and it is only there while the game is dropping frames.
// Exact timing cannot be rebuilt from a 30 Hz capture: a hold of 50 ms and one of 67 ms look the same, and
// a 50 ms hold that falls between two samples is not seen at all. The pair is timed as 67 ms.
#include <algorithm>
#include <cstdint>

namespace veyra::engine {
// A transport of 40 Hz or less: live game content has 30 pictures a second or more, so such a transport
// never shows one picture twice unless the source held it.
inline constexpr int64_t kSlipstreamHoldTransport100ns = 250000;
// hint: the content period the user chose (0 = automatic). With one, the transport does not oversample the
// content when its slot is no shorter than that period (an eighth for jitter).
inline bool slipstreamNotOversampled(int64_t transport, int64_t hint) {
    if (transport <= 0) return false;
    return hint > 0 ? hint * 8 <= transport * 9 : transport >= kSlipstreamHoldTransport100ns;
}

class SlipstreamHitchReserve {
    int64_t reserve_ = 0, heldUntil_ = 0;
    uint64_t hitches_ = 0, raised_ = 0;
public:
    static constexpr int64_t kHold100ns = 100000000;   // 10 s after the last hold
    void reset() { reserve_ = 0; heldUntil_ = 0; }
    int64_t value() const { return reserve_; }
    uint64_t hitches() const { return hitches_; }
    uint64_t raised() const { return raised_; }
    // Once for every new pair, before its delay is chosen. step: what the reserve gives back a pair once
    // the hold time is over.
    int64_t advance(int64_t now, int64_t step) {
        if (reserve_ > 0 && now >= heldUntil_) reserve_ = std::max<int64_t>(0, reserve_ - std::max<int64_t>(1, step));
        return reserve_;
    }
    // A pair across a hold. ownExcess: what its first generated frame needs beyond a normal pair's;
    // limit: the most the reserve may hold.
    int64_t hitch(int64_t now, int64_t ownExcess, int64_t limit) {
        if (ownExcess <= 0 || limit <= 0) return reserve_;
        ++hitches_;
        heldUntil_ = now + kHold100ns;
        const auto want = std::min(ownExcess, limit);
        if (want > reserve_) { reserve_ = want; ++raised_; }
        return reserve_;
    }
};
}
