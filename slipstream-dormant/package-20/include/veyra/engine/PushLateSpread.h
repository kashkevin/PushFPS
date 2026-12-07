// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 20 (stream "s15-time", S1): a late first generated frame's lateness spread over the rest of its pair.
//
// His Package 19 log, in front, recommended settings (MEASURED, 448 windows): 3.09 % of all Presents were more than 1 ms late
// and 12 591 of those 12 723 were a pair's FIRST generated frame. The capture callback lands 0-3.6 ms after the smoothed line
// (P50 1.65, P95 3.60) and only a 1 ms margin covers it (S14 A3). On a refresh that follows the frames (variable refresh, his
// panel in front) a frame presented L ms late is shown L ms late: the real frame before it stays T + L, the late frame T - L,
// the next one T. Two intervals off the 1 ms grid, and the short one right after the long one (a hitch pair).
//
// What this changes: when the pair's first generated frame went out L ms late (kMinLateMs <= L <= kMaxLateMs), the pair's
// LATER generated frames go out later by a falling share of L: frame j of M (j = 2 .. M-1, the real frame is M) by
// L x (M - j) / (M - 1). At 3X: the second generated frame L / 2 later, so the intervals become T + L, T - L/2, T - L/2 instead
// of T + L, T - L, T. The real frame keeps its deadline (no delay added to it, nor to the next pair). The long interval
// cannot shrink: the frame was not ready.
// SIMULATED on his callback-offset distribution (uniform 0-3.75 ms + 0.7 ms noise, calibrated to his 3.09 %): grid
// 93.8 -> 96.3 %, interval P99 12.68 -> 12.67 ms, P1 9.55 -> 10.20 ms, P0.1 8.75 -> 9.84 ms (private sim, S15_TIME.md).
//
// Only where the refresh follows the frames (variable refresh or a still refresh clock): on a fixed refresh a frame moved by
// L / 2 can change the refresh it lands on. Not for a 2X pair (no later generated frame), not for a predicted pair's own
// order, not beyond kMaxLateMs (a stall: the schedule stays). The shifted frame is ready: the second generated frame's work
// ends about one generation after the first's (his g2 samples were at least 2.5 ms early, S14 A3).
// Rollback: VEYRA_TEST_RP_LEGACY_LATE_SPREAD = 1 (or PACKAGE19 = 1). Pure and portable; tests: tests/remoteplay/LateSpreadTests.inc.
#include <cstdint>

namespace veyra::engine {

class PushLateSpread {
public:
    static constexpr double kMinLateMs = 0.5, kMaxLateMs = 5.0;
    // The pair's first generated frame (subframe 1 of `frames` presents in the pair, the real frame last) went out lateMs
    // after its deadline. followsFrames: the panel's refresh follows the Presents. enabled: not restored to Package 19.
    void firstPresented(std::uint64_t batch, double lateMs, unsigned frames, bool followsFrames, bool enabled) {
        batch_ = batch;
        late100ns_ = 0;
        frames_ = frames;
        if (!enabled || !followsFrames || frames < 3 || !(lateMs >= kMinLateMs) || lateMs > kMaxLateMs) return;
        late100ns_ = static_cast<std::int64_t>(lateMs * 10000.0);
        ++pairs_;
        lateSumMs_ += lateMs;
    }
    // How much later than its deadline (100 ns) generated subframe `subframe` of this batch goes out: 0 for the first, the
    // real frame (subframe 0) and every frame of another batch.
    std::int64_t shift100ns(std::uint64_t batch, unsigned subframe) const {
        if (batch != batch_ || late100ns_ <= 0 || subframe < 2 || frames_ < 3 || subframe >= frames_) return 0;
        return late100ns_ * static_cast<std::int64_t>(frames_ - subframe) / static_cast<std::int64_t>(frames_ - 1);
    }
    // A shifted frame went out: its own shift, for the evidence.
    void shiftedPresented(double shiftMs) {
        ++frames_shifted_;
        shiftSumMs_ += shiftMs;
    }
    std::uint64_t pairs() const { return pairs_; }   // pairs whose later generated frames were moved
    std::uint64_t shiftedFrames() const { return frames_shifted_; }
    double meanLateMs() const { return pairs_ ? lateSumMs_ / double(pairs_) : -1.0; }
    double meanShiftMs() const { return frames_shifted_ ? shiftSumMs_ / double(frames_shifted_) : -1.0; }
    void reset() { batch_ = 0; late100ns_ = 0; frames_ = 0; }

private:
    std::uint64_t batch_ = 0, pairs_ = 0, frames_shifted_ = 0;
    std::int64_t late100ns_ = 0;
    unsigned frames_ = 0;
    double lateSumMs_ = 0, shiftSumMs_ = 0;
};

}  // namespace veyra::engine
