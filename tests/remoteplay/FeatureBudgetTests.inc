// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 20 stream "gpu", round 2: the budget of Detail restore and Turn assist (include/veyra/pipeline/PushFeatureBudget.h).
// SIMULATED pair sequences: margins, tails and slacks as numbers; nothing here measures a card.
#include "veyra/pipeline/PushFeatureBudget.h"
#include <cmath>
#include <cstdio>
#include <limits>

namespace feature_budget_tests {
using namespace veyra::pipeline;
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
constexpr double kInterval = 1000.0 / 90.0;   // 3X of 30 FPS content
// One pair with both wanted and no slack known; returns the choice.
inline PushFeatureBudget::Choice pair(PushFeatureBudget& b, bool detail = true, bool turn = true, double slack = kNaN) {
    return b.choose(detail, turn, slack, 2, kInterval);
}
inline std::array<double, kPushFeatureCount> none() { return {-1.0, -1.0}; }
}  // namespace feature_budget_tests

TEST(feature_budget_runs_everything_while_nothing_is_tight) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    for (int i = 0; i < 300; ++i) {
        const auto c = pair(b);
        CHECK(c.detail && c.turn);
        b.noteMargin(b.serial(), 3.0);                          // ready 3 ms before its deadline
        b.notePair(b.serial(), 8.0, 16.0, {5.0, 0.5}, {2.5, -1.0});
    }
    CHECK(b.counters().ran[0] == 300 && b.counters().ran[1] == 300 && b.counters().aside[0] == 0 && b.counters().steppedAside == 0);
    // Nothing reported at all (a source without deadlines): never tight.
    PushFeatureBudget quiet;
    for (int i = 0; i < 100; ++i) CHECK(pair(quiet).detail);
    // Neither wanted: nothing runs, nothing is counted.
    const auto off = pair(b, false, false);
    CHECK(!off.detail && !off.turn && b.counters().ran[0] == 300);
}

TEST(feature_budget_detail_steps_aside_first_then_turn) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    pair(b);
    const auto first = b.serial();
    pair(b);
    const auto second = b.serial();   // chosen before the step: its tightness says nothing about it
    b.noteMargin(first, 0.4);         // tight: ready 0.4 ms before its deadline
    CHECK(b.aside() == 1 && b.counters().steppedAside == 1 && b.counters().tightMargins == 1);
    auto c = pair(b);
    CHECK(!c.detail && c.turn);       // Detail restore sits out, Turn assist still runs
    const auto third = b.serial();
    b.noteMargin(second, -2.0);       // late, but chosen before the step: re-arms the hold only
    CHECK(b.aside() == 1 && b.counters().steppedAside == 1 && b.counters().tightMargins == 2);
    b.noteMargin(third, 0.2);         // a pair chosen after the step (Turn assist alone) is tight too
    CHECK(b.aside() == 2 && b.counters().steppedAside == 2);
    c = pair(b);
    CHECK(!c.detail && !c.turn);      // the pair is generated as with both switched off
    CHECK(b.counters().aside[0] == 2 && b.counters().aside[1] == 1);
}

TEST(feature_budget_holds_then_brings_back_one_at_a_time_last_out_first_in) {
    using namespace feature_budget_tests;
    PushFeatureBudgetRules r;
    PushFeatureBudget b(r);
    pair(b);
    b.noteMargin(b.serial(), 0.0);
    pair(b);
    b.noteMargin(b.serial(), 0.0);
    CHECK(b.aside() == 2);
    // Roomy pairs without either: the hold still keeps both aside for holdPairs pairs.
    unsigned pairsAside = 0;
    for (;;) {
        const auto c = pair(b);
        b.noteMargin(b.serial(), 8.0);
        b.notePair(b.serial(), 5.0, 9.0, none(), none());
        if (c.turn) break;
        CHECK(!c.detail);
        ++pairsAside;
        CHECK(pairsAside < 1000);
    }
    CHECK(pairsAside >= r.holdPairs && pairsAside >= r.resumeWindow);
    CHECK(b.aside() == 1 && b.counters().cameBack == 1);   // Turn assist (the last out) came back first
    // Detail restore comes back after another hold, the pairs having room for its cost.
    unsigned more = 0;
    for (;;) {
        const auto c = pair(b);
        b.noteMargin(b.serial(), 8.0);
        b.notePair(b.serial(), 5.0, 9.5, {-1.0, 0.4}, none());
        if (c.detail) break;
        CHECK(c.turn);
        ++more;
        CHECK(more < 1000);
    }
    CHECK(more >= r.holdPairs && b.aside() == 0 && b.counters().cameBack == 2);
}

TEST(feature_budget_no_comeback_without_room_for_the_features_cost) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    pair(b, true, false);
    b.noteMargin(b.serial(), 0.5);
    CHECK(b.aside() == 1);
    // Tails of 7 ms without Detail restore: 7 + its default tail cost 3 + margin 2 > 11.1 ms: it stays aside.
    for (int i = 0; i < 400; ++i) {
        const auto c = pair(b, true, false);
        CHECK(!c.detail);
        b.noteMargin(b.serial(), 6.0);
        b.notePair(b.serial(), 7.0, 10.0, none(), none());
    }
    CHECK(b.aside() == 1 && b.counters().cameBack == 0);
    // The tails fall to 5 ms: 5 + 3 + 2 <= 11.1: it comes back (once the samples of the new level fill the window).
    bool back = false;
    for (int i = 0; i < 400 && !back; ++i) {
        back = pair(b, true, false).detail;
        b.noteMargin(b.serial(), 6.0);
        b.notePair(b.serial(), 5.0, 10.0, none(), none());
    }
    CHECK(back && b.counters().cameBack == 1);
    // Measured costs replace the defaults after 8 pairs that ran it: the 95th percentile.
    for (int i = 0; i < 20; ++i) {
        pair(b, true, false);
        b.notePair(b.serial(), 5.0, 10.0, {double(4 + i % 2), -1.0}, {2.0, -1.0});
    }
    CHECK(b.cost(PushFeature::Detail) == 5.0 && b.tailCost(PushFeature::Detail) == 2.0 && b.cost(PushFeature::Turn) == 1.0);
}

TEST(feature_budget_tail_and_slack_make_a_pair_tight) {
    using namespace feature_budget_tests;
    // The measured tail of a pair that ran a feature within 1 ms of the frames' spacing: tight.
    PushFeatureBudget tail;
    pair(tail);
    tail.notePair(tail.serial(), kInterval - 0.5, 18.0, {6.0, 0.5}, {3.0, -1.0});
    CHECK(tail.aside() == 1 && tail.counters().tightTails == 1);
    // A tail just inside the spacing with a millisecond to spare is not.
    PushFeatureBudget fits;
    pair(fits);
    fits.notePair(fits.serial(), kInterval - 1.5, 18.0, {6.0, 0.5}, {3.0, -1.0});
    CHECK(fits.aside() == 0);
    // The admission's slack below 0 (a pair that arrived late): this pair already sits Detail restore out.
    PushFeatureBudget slack;
    const auto c = pair(slack, true, true, -3.0);
    CHECK(!c.detail && c.turn && slack.counters().tightSlacks == 1);
    // An unknown slack never makes a pair tight.
    PushFeatureBudget unknown;
    CHECK(pair(unknown, true, true, kNaN).detail && unknown.aside() == 0);
    // A tight margin of a pair that ran neither feature is not the features' doing.
    PushFeatureBudget neither;
    neither.choose(false, false, kNaN, 2, kInterval);
    neither.noteMargin(neither.serial(), -5.0);
    CHECK(neither.aside() == 0 && neither.counters().tightMargins == 0);
}

TEST(feature_budget_backs_off_when_it_keeps_failing) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    bool last = true;
    unsigned changes = 0;
    for (int i = 0; i < 600; ++i) {
        const auto c = pair(b, true, false);
        if (c.detail != last) { ++changes; last = c.detail; }
        // Every fourth pair tight when it ran Detail restore, the others roomy: a card it does not fit.
        b.noteMargin(b.serial(), i % 4 == 0 ? 0.5 : 6.0);
        b.notePair(b.serial(), 4.0, 9.0, {6.0, -1.0}, {3.0, -1.0});
    }
    // Off at once, back after 60 pairs, off within 60 pairs of it: the hold doubles each time (60, 120, 240, 480).
    CHECK(changes <= 8 && b.holdScale() >= 8);
    // A feature that then stays back for 4 holds starts again from one hold.
    PushFeatureBudget recover;
    pair(recover, true, false);
    recover.noteMargin(recover.serial(), 0.0);
    for (int i = 0; i < 70; ++i) { pair(recover, true, false); recover.notePair(recover.serial(), 4.0, 9.0, none(), none()); }
    CHECK(recover.aside() == 0);
    for (int i = 0; i < 250; ++i) { pair(recover, true, false); recover.noteMargin(recover.serial(), 6.0); }
    recover.noteMargin(recover.serial(), 0.0);
    CHECK(recover.aside() == 1 && recover.holdScale() == 1);
    // Only Turn assist wanted: it is the one that steps aside.
    PushFeatureBudget turnOnly;
    pair(turnOnly, false, true);
    turnOnly.noteMargin(turnOnly.serial(), 0.0);
    const auto c = pair(turnOnly, false, true);
    CHECK(!c.turn && !c.detail && turnOnly.aside() == 1);
    // Switched off: the state is cleared; switched on again it starts running.
    pair(turnOnly, false, false);
    CHECK(turnOnly.aside() == 0 && pair(turnOnly, false, true).turn);
}

// Round 3 (review 1 D1): Detail restore alone on a card it does not fit (the third pair after it starts running is late),
// while the admission's slack still carries its cost for `lag` pairs after it last ran (the model's 95th percentile over
// 1-2 s). The reviewer's sequence (/tmp/review_s15/sim2.cpp): before the fix lag 30 gave 131 on/off changes in 6000 pairs
// (200 s at 30 FPS; about 3 pairs on every 3 s), lag 60 gave 99, the back-off never above 1.
namespace feature_budget_tests {
struct LagRun { unsigned changes = 0, onPairs = 0, holdScale = 0; std::uint64_t stepped = 0; };
inline LagRun detailAloneWithLaggingSlack(int lag) {
    PushFeatureBudget b;
    LagRun out;
    bool last = true;
    int lagLeft = 0, runLength = 0;
    for (int i = 0; i < 6000; ++i) {
        const double slack = lagLeft > 0 ? -1.0 : 12.0;
        const auto c = b.choose(true, false, slack, 2, kInterval);
        if (c.detail != last) { ++out.changes; last = c.detail; runLength = 0; }
        if (c.detail) { ++out.onPairs; ++runLength; lagLeft = lag; } else if (lagLeft > 0) --lagLeft;
        b.noteMargin(b.serial(), c.detail && runLength >= 3 ? 0.3 : 6.0);
        b.notePair(b.serial(), 4.0, 9.0, {c.detail ? 6.0 : -1.0, -1.0}, {c.detail ? 3.0 : -1.0, -1.0});
    }
    out.holdScale = b.holdScale();
    out.stepped = b.counters().steppedAside;
    return out;
}
}  // namespace feature_budget_tests

TEST(feature_budget_lagging_slack_keeps_the_back_off) {
    using namespace feature_budget_tests;
    for (const int lag : {0, 30, 60}) {
        const auto r = detailAloneWithLaggingSlack(lag);
        std::printf("[feature-budget-sim] SIMULATED Detail restore alone, slack lags %d pairs: on/off changes=%u in 6000 pairs, on=%u pairs, holdScale=%u, steppedAside=%llu\n",
                    lag, r.changes, r.onPairs, r.holdScale, static_cast<unsigned long long>(r.stepped));
        CHECK(r.changes <= 20 && r.holdScale == 16 && r.stepped <= 10);
    }
}

// Round 3 (review 1 D2): both wanted; Turn assist alone fits; the slack stays negative for 45 pairs after Detail restore
// last ran. The reviewer's sequence (/tmp/review_s15/sim1.cpp, scenario B): before the fix Turn assist sat out 3744 of
// 6000 pairs (72 changes) for Detail restore's cost.
TEST(feature_budget_lagging_slack_does_not_evict_turn_assist) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    int lagLeft = 0;
    bool lastDetail = true, lastTurn = true;
    unsigned detailChanges = 0, turnChanges = 0, turnOff = 0;
    for (int i = 0; i < 6000; ++i) {
        const double slack = lagLeft > 0 ? -1.0 : 12.0;
        const auto c = b.choose(true, true, slack, 2, kInterval);
        if (c.detail != lastDetail) { ++detailChanges; lastDetail = c.detail; }
        if (c.turn != lastTurn) { ++turnChanges; lastTurn = c.turn; }
        if (!c.turn) ++turnOff;
        if (c.detail) lagLeft = 45; else if (lagLeft > 0) --lagLeft;
        b.notePair(b.serial(), 4.0, 9.0, {c.detail ? 6.0 : -1.0, c.turn ? 0.6 : -1.0}, {c.detail ? 3.0 : -1.0, -1.0});
    }
    std::printf("[feature-budget-sim] SIMULATED both wanted, slack lags 45 pairs after Detail restore: Turn assist off %u of 6000 pairs (%u changes), "
                "Detail restore changes=%u, holdScale=%u, steppedAside=%llu\n",
                turnOff, turnChanges, detailChanges, b.holdScale(), static_cast<unsigned long long>(b.counters().steppedAside));
    CHECK(turnOff == 0 && turnChanges == 0 && detailChanges <= 20 && b.holdScale() == 16);
}

// Round 3 (review 1 D6): which features are aside is a set. Detail restore aside, then switched off: Turn assist, which
// never stepped aside, keeps running (the reviewer's sim3: 59 of 200 pairs out before). Turn assist aside alone, then
// Detail restore switched on: Detail restore joins it, and they come back by the rules, Turn assist first.
TEST(feature_budget_aside_is_a_set_of_features) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    pair(b);
    b.noteMargin(b.serial(), 0.2);
    auto c = pair(b);
    CHECK(!c.detail && c.turn && b.asideBits() == pushFeatureBit(PushFeature::Detail));
    unsigned turnOff = 0;
    for (int i = 0; i < 200; ++i) {
        c = pair(b, false, true);
        b.noteMargin(b.serial(), 6.0);
        b.notePair(b.serial(), 4.0, 9.0, {-1.0, 0.5}, none());
        if (!c.turn) ++turnOff;
    }
    std::printf("[feature-budget-sim] SIMULATED Detail restore aside then switched off: Turn assist sat out %u of the next 200 pairs\n", turnOff);
    CHECK(turnOff == 0 && b.aside() == 0);
    PushFeatureBudget t;
    pair(t, false, true);
    t.noteMargin(t.serial(), 0.0);
    CHECK(t.asideBits() == pushFeatureBit(PushFeature::Turn));
    c = pair(t, true, true);   // Detail restore switched on (or its passes ready) while Turn assist is aside
    CHECK(!c.detail && !c.turn && t.aside() == 2);
    bool turnBack = false, detailBack = false;
    for (int i = 0; i < 2000 && !detailBack; ++i) {
        c = pair(t, true, true);
        t.noteMargin(t.serial(), 8.0);
        t.notePair(t.serial(), 4.0, 9.0, {c.detail ? 5.0 : -1.0, c.turn ? 0.5 : -1.0}, none());
        if (c.turn && !turnBack) { turnBack = true; CHECK(!c.detail); }
        detailBack = c.detail;
    }
    CHECK(turnBack && detailBack && t.counters().cameBack == 2);
}

// Round 3 (review 1 D8): a pair Lower delay runs predicted runs neither feature after all (notRun): its late frame is not
// theirs and steps nothing aside; the pair is not counted as having run them.
TEST(feature_budget_a_pair_run_predicted_is_not_the_features) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    const auto c = pair(b);
    CHECK(c.detail && c.turn && b.counters().ran[0] == 1 && b.counters().ran[1] == 1);
    b.notRun(b.serial());
    b.noteMargin(b.serial(), -3.0);
    b.notePair(b.serial(), kInterval, 20.0, {6.0, 0.5}, {3.0, -1.0});
    CHECK(b.aside() == 0 && b.counters().steppedAside == 0 && b.counters().tightMargins == 0 && b.counters().tightTails == 0);
    CHECK(b.counters().ran[0] == 0 && b.counters().ran[1] == 0 && b.cost(PushFeature::Detail) == b.rules().defaultCostMs[0]);
    // The next pair, which runs them, is judged as before.
    pair(b);
    b.noteMargin(b.serial(), -3.0);
    CHECK(b.aside() == 1 && b.counters().steppedAside == 1);
}

// Round 3: his Package 19b admission samples (Medium, both on) had a negative slack on 5 % of pairs, almost all pairs that
// arrived with little or no time left (remaining time to the deadline below the model's cost even without the features),
// independent from pair to pair. Before this rule such pairs stepped Detail restore and then Turn assist aside and kept
// re-arming the hold (SIMULATED from his samples: Detail restore on 1.8 % of pairs, Turn assist aside 94 %). A late
// arrival now only runs that pair without Detail restore.
TEST(feature_budget_late_arrivals_are_not_the_features) {
    using namespace feature_budget_tests;
    PushFeatureBudget b;
    std::uint32_t lcg = 12345;
    const auto next = [&lcg] { lcg = lcg * 1664525u + 1013904223u; return lcg >> 8; };
    unsigned detailOn = 0, lateSkips = 0, turnOff = 0;
    for (int i = 0; i < 6000; ++i) {
        // 5 % of pairs arrive late: slack -12 ms, below zero even without Detail restore's 6 ms and Turn assist's 1 ms.
        const bool late = next() % 100 < 5;
        const auto c = b.choose(true, true, late ? -12.0 : 9.0, 2, kInterval);
        if (c.detail) ++detailOn; else if (late) ++lateSkips;
        if (!c.turn) ++turnOff;
        b.noteMargin(b.serial(), late ? -4.0 : 6.0);   // its frames are late too, whatever ran
        b.notePair(b.serial(), c.detail ? 7.0 : 4.0, c.detail ? 15.9 : 8.4, {c.detail ? 6.0 : -1.0, c.turn ? 0.6 : -1.0}, {c.detail ? 3.0 : -1.0, -1.0});
    }
    std::printf("[feature-budget-sim] SIMULATED 5 %% late arrivals: Detail restore on %u of 6000 pairs (%u late pairs without it), Turn assist off %u, steppedAside=%llu lateArrivals=%llu\n",
                detailOn, lateSkips, turnOff, static_cast<unsigned long long>(b.counters().steppedAside), static_cast<unsigned long long>(b.counters().lateArrivals));
    CHECK(detailOn + lateSkips == 6000 && turnOff == 0 && b.counters().steppedAside == 0 && b.counters().lateArrivals == lateSkips && detailOn > 5500);
    // A negative slack that the features' cost makes negative is theirs: Detail restore steps aside.
    PushFeatureBudget own;
    const auto c = own.choose(true, true, -3.0, 2, kInterval);   // -3 + 6 (Detail restore's default cost) + 1 >= 0
    CHECK(!c.detail && c.turn && own.aside() == 1 && own.counters().steppedAside == 1 && own.counters().lateArrivals == 0);
}
