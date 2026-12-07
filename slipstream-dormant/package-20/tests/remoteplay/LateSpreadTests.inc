// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 20, stream "s15-time": a late first generated frame's lateness spread over the rest of its pair
// (engine/PushLateSpread.h). Generic numbers only: the owner's distribution is simulated privately (S15_TIME.md).
#include "veyra/engine/PushLateSpread.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

TEST(late_spread_moves_only_the_later_generated_frames_by_a_falling_share) {
    using veyra::engine::PushLateSpread;
    PushLateSpread s;
    // 3X (g1, g2, real): g1 2 ms late -> g2 1 ms later; g1 itself, the real frame and other batches unchanged.
    s.firstPresented(7, 2.0, 3, true, true);
    CHECK(s.shift100ns(7, 2) == 10000);
    CHECK(s.shift100ns(7, 1) == 0 && s.shift100ns(7, 0) == 0 && s.shift100ns(7, 3) == 0 && s.shift100ns(8, 2) == 0);
    CHECK(s.pairs() == 1 && std::abs(s.meanLateMs() - 2.0) < 1e-9);
    // 4X (g1, g2, g3, real): 3 ms -> g2 2 ms, g3 1 ms later.
    s.firstPresented(9, 3.0, 4, true, true);
    CHECK(s.shift100ns(9, 2) == 20000 && s.shift100ns(9, 3) == 10000 && s.shift100ns(9, 4) == 0);
    CHECK(s.shift100ns(7, 2) == 0);   // a new pair replaces the old one
    // Nothing moves: 2X (no later generated frame), under 0.5 ms, over 5 ms (a stall), a fixed refresh, the rollback.
    s.firstPresented(10, 2.0, 2, true, true);
    CHECK(s.shift100ns(10, 1) == 0 && s.shift100ns(10, 2) == 0);
    s.firstPresented(11, 0.4, 3, true, true);
    CHECK(s.shift100ns(11, 2) == 0);
    s.firstPresented(12, 5.5, 3, true, true);
    CHECK(s.shift100ns(12, 2) == 0);
    s.firstPresented(13, 2.0, 3, false, true);
    CHECK(s.shift100ns(13, 2) == 0);
    s.firstPresented(14, 2.0, 3, true, false);
    CHECK(s.shift100ns(14, 2) == 0);
    s.firstPresented(15, std::nan(""), 3, true, true);
    CHECK(s.shift100ns(15, 2) == 0);
    CHECK(s.pairs() == 2);
    s.shiftedPresented(1.0);
    s.shiftedPresented(2.0);
    CHECK(s.shiftedFrames() == 2 && std::abs(s.meanShiftMs() - 1.5) < 1e-9);
}

TEST(late_spread_halves_the_short_interval_and_never_moves_the_real_frame) {
    // SIMULATED with generic numbers (not his log): 3X at 90 FPS on a refresh that follows the frames; 9 % of pairs have their
    // first generated frame late by 1-2 ms (the range most of his late frames were in, S14 A3), the rest on time. Each pair's
    // real frame is shown at its deadline either way; with the spread the second generated frame goes out L / 2 later.
    // Grid = intervals within 1 ms of T. The same random sequence for both runs.
    using veyra::engine::PushLateSpread;
    const double T = 1000.0 / 90.0;
    struct Result { double grid = 0, p99 = 0, shortest = 0; };
    const auto run = [T](bool on, double lateMin, double lateMax) {
        std::uint64_t seed = 2026;
        const auto next = [&seed] { seed = seed * 6364136223846793005ULL + 1442695040888963407ULL; return double((seed >> 11) & ((1ULL << 53) - 1)) / double(1ULL << 53); };
        PushLateSpread s;
        std::vector<double> shown, intervals;
        bool realKept = true;
        for (std::uint64_t pair = 1; pair <= 3000; ++pair) {
            const double d1 = double(pair) * 3 * T;                       // the first generated frame's deadline
            const double late = next() < 0.09 ? lateMin + (lateMax - lateMin) * next() : 0.0;
            shown.push_back(d1 + late);
            s.firstPresented(pair, late, 3, true, on);
            shown.push_back(d1 + T + double(s.shift100ns(pair, 2)) / 10000.0);
            shown.push_back(d1 + 2 * T + double(s.shift100ns(pair, 0)) / 10000.0);   // the real frame (subframe 0)
            realKept = realKept && shown.back() == d1 + 2 * T;
        }
        CHECK(realKept);
        for (std::size_t i = 1; i < shown.size(); ++i) intervals.push_back(shown[i] - shown[i - 1]);
        std::size_t onGrid = 0;
        for (const double v : intervals) onGrid += std::abs(v - T) <= 1.0 ? 1 : 0;
        std::sort(intervals.begin(), intervals.end());
        Result r;
        r.grid = 100.0 * double(onGrid) / double(intervals.size());
        r.p99 = intervals[intervals.size() * 99 / 100];
        r.shortest = intervals.front();
        std::printf("SIMULATED (generic) late %.0f-%.0f ms, spread %s: grid %.2f %%, P99 %.3f ms, shortest %.3f ms\n", lateMin, lateMax, on ? "on " : "off",
                    r.grid, r.p99, r.shortest);
        return r;
    };
    const Result off = run(false, 1.0, 2.0), on = run(true, 1.0, 2.0);
    CHECK(on.grid > off.grid + 2.5);          // one interval off the grid per late frame instead of two
    CHECK(std::abs(on.p99 - off.p99) < 1e-9); // the long interval stays: the frame was not ready earlier
    CHECK(off.shortest < T - 1.5 && on.shortest >= T - 1.0 - 1e-9);
    // Late by 2-3 ms: the two shorter intervals are each just over the 1 ms grid (T - L/2) instead of one at T - L: the grid
    // share does not improve there, the shortest interval does (half the jump).
    const Result off3 = run(false, 2.0, 3.0), on3 = run(true, 2.0, 3.0);
    CHECK(off3.shortest < T - 2.5 && on3.shortest >= T - 1.5 - 1e-9);
    CHECK(std::abs(on3.p99 - off3.p99) < 1e-9);
}
