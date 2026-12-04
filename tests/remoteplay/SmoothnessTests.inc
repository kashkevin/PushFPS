// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// include/veyra/engine/PushSmoothness.h (stream "smooth") and the VEYRA_EXP_RP_SMOOTH_STEADY option of
// FgCostSettling (FgRecoveryBudget.h). Rates, GPU times and sizes are made up; nothing here is a measurement.
#include "veyra/engine/PushSmoothness.h"
#include "veyra/engine/PushSmoothStall.h"
#include "veyra/engine/FgRecoveryBudget.h"
#include "veyra/engine/PushPipelineHook.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace smooth_tests {
using namespace veyra::engine;
// VFG offers 2..8, DLSS 2/3/4/6, PushFlow 2..4 (DisplayFgBudget.h).
constexpr PushFgMask vfgMask() { PushFgMask m = 0; for (unsigned k = 2; k <= 8; ++k) m |= 1u << k; return m; }
constexpr PushFgMask dlssMask() { return (1u << 2) | (1u << 3) | (1u << 4) | (1u << 6); }
inline bool contains(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
// A cost model whose groups cost `ms` per generated frame (one 2X group measured).
inline PushSmoothCostModel perFrame(double ms) { PushSmoothCostModel m; m.record(1, ms); return m; }
}

TEST(smooth_sr_target_follows_a_1440p_display){
    using veyra::engine::pushSmoothSrTarget;
    // 4K (1) on a 2560x1440 monitor -> 1440p (0); 8K (2) -> 1440p; 5K (3) -> 1440p.
    CHECK(pushSmoothSrTarget(1, 2560, 1440) == 0);
    CHECK(pushSmoothSrTarget(2, 2560, 1440) == 0);
    CHECK(pushSmoothSrTarget(3, 2560, 1440) == 0);
    // A 4K monitor keeps 4K; 8K on it -> 4K; 1440p asked on a 4K monitor stays 1440p (never raised).
    CHECK(pushSmoothSrTarget(1, 3840, 2160) == 1);
    CHECK(pushSmoothSrTarget(2, 3840, 2160) == 1);
    CHECK(pushSmoothSrTarget(0, 3840, 2160) == 0);
    // An ultrawide 3440x1440 is not covered by 2560x1440: 4K stays.
    CHECK(pushSmoothSrTarget(1, 3440, 1440) == 1);
    // A 1080p monitor: the smallest box (1440p) still covers it.
    CHECK(pushSmoothSrTarget(1, 1920, 1080) == 0);
    // Unknown display or target: unchanged.
    CHECK(pushSmoothSrTarget(1, 0, 0) == 1);
    CHECK(pushSmoothSrTarget(9, 2560, 1440) == 9);
}

TEST(smooth_cap_fit_picks_3x_for_59_94_on_179_95){
    using namespace smooth_tests;
    // The existing rule: ceil(179.95 / 59.94) = 4. With the 2 % tolerance 3X reaches the cap.
    CHECK(static_cast<unsigned>(std::ceil(179.95 / 59.94 - 1e-6)) == 4u);
    CHECK(pushSmoothCapMultiplier(6, 59.94, 179.95, vfgMask()) == 3u);
    CHECK(pushSmoothCapMultiplier(6, 60.0, 179.95, vfgMask()) == 3u);
    CHECK(pushSmoothCapMultiplier(6, 60.03, 179.95, vfgMask()) == 3u);
    // A 120 cap: 2X; a 30 fps game on 180: 6X (29.97 x 6 = 179.8).
    CHECK(pushSmoothCapMultiplier(6, 59.94, 120.0, vfgMask()) == 2u);
    CHECK(pushSmoothCapMultiplier(6, 29.97, 179.95, vfgMask()) == 6u);
    // DLSS has no 5X: a 36 fps game for 180 takes 6X (the smallest offered that reaches it).
    CHECK(pushSmoothCapMultiplier(6, 36.0, 180.0, dlssMask()) == 6u);
    // Never above the ceiling: nothing reaches 240 from 30 under 6X -> the largest offered (6).
    CHECK(pushSmoothCapMultiplier(6, 30.0, 240.0, vfgMask()) == 6u);
    // Unknown rates: the ceiling (the caller keeps its own rule).
    CHECK(pushSmoothCapMultiplier(6, 0.0, 180.0, vfgMask()) == 6u);
    CHECK(pushSmoothCapMultiplier(6, 60.0, 0.0, vfgMask()) == 6u);
}

TEST(smooth_preferred_never_exceeds_target_cap_or_refresh){
    using namespace smooth_tests;
    CHECK(pushSmoothPreferred(120, 59.94, 0, 179.95, 6, vfgMask()) == 2u);
    CHECK(pushSmoothPreferred(180, 59.94, 0, 179.95, 6, vfgMask()) == 3u);
    CHECK(pushSmoothPreferred(180, 59.94, 120, 179.95, 6, vfgMask()) == 2u);   // the cap wins
    CHECK(pushSmoothPreferred(180, 59.94, 0, 120.0, 6, vfgMask()) == 2u);      // the refresh wins
    CHECK(pushSmoothPreferred(120, 29.97, 0, 179.95, 6, vfgMask()) == 4u);
    CHECK(pushSmoothPreferred(90, 29.97, 0, 179.95, 6, vfgMask()) == 3u);
    CHECK(pushSmoothPreferred(90, 59.94, 0, 179.95, 6, vfgMask()) == 0u);      // 1.5X is no multiplier
    CHECK(pushSmoothPreferred(180, 29.97, 0, 179.95, 4, dlssMask()) == 4u);    // the ceiling
    CHECK(pushSmoothPreferred(180, 0.0, 0, 179.95, 6, vfgMask()) == 0u);
}

TEST(smooth_mode_starts_at_the_target_and_steps_down_only_after_sustained_trouble){
    using namespace smooth_tests;
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 180; in.contentFps = 59.94; in.refreshHz = 179.95; in.ceiling = 6; in.offered = vfgMask();
    PushSmoothCostModel costs = perFrame(3.0);  // 3 ms per generated frame: 3X = 4 + 6 = 10 ms of 16.7 (0.6)
    in.baseMs = 4.0; in.costs = &costs;
    in.now100ns = 1000000000;
    auto d = mode.update(in);
    CHECK(d.multiplier == 3u && d.changed && d.reason == PushSmoothReason::Start && !d.lowered);
    CHECK(d.load > 0.55 && d.load < 0.65);
    // GPU grows heavy: 5 ms per generated frame -> 4 + 10 = 14 ms (0.84): still under 0.92, no change.
    costs = perFrame(5.0);
    for (int i = 0; i < 40; ++i) { in.now100ns += 1666667; d = mode.update(in); CHECK(d.multiplier == 3u); }
    // One slow sample (6.5 ms -> 17 ms, load 1.02) for one tick: no step down.
    costs = perFrame(6.5); in.now100ns += 2500000; d = mode.update(in); CHECK(d.multiplier == 3u);
    costs = perFrame(5.0); in.now100ns += 2500000; d = mode.update(in); CHECK(d.multiplier == 3u);
    // Sustained (4 ticks in a row): one step down, with the reason.
    costs = perFrame(6.5);
    bool lowered = false;
    for (int i = 0; i < 5; ++i) { in.now100ns += 2500000; d = mode.update(in); lowered = lowered || d.lowered; }
    CHECK(lowered && d.multiplier == 2u && d.reason == PushSmoothReason::GpuHeadroom && mode.stepDowns() == 1u);
    // Never below 2X and never off, however heavy it stays.
    for (int i = 0; i < 40; ++i) { in.now100ns += 2500000; d = mode.update(in); }
    CHECK(d.multiplier == 2u);
}

TEST(smooth_mode_steps_up_after_headroom_with_hysteresis){
    using namespace smooth_tests;
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 180; in.contentFps = 60; in.refreshHz = 180; in.ceiling = 6; in.offered = vfgMask();
    PushSmoothCostModel costs = perFrame(6.5);
    in.baseMs = 4.0; in.costs = &costs; in.now100ns = 1000000000;
    mode.update(in);
    for (int i = 0; i < 8; ++i) { in.now100ns += 2500000; mode.update(in); }
    CHECK(mode.applied() == 2u);
    // Headroom returns (3X predicted 4 + 2 x 2 = 8 ms, 0.48): no step up within 10 s of the step down (it came at the 4th trouble tick, 1 s before downAt).
    costs = perFrame(2.0);
    std::int64_t downAt = in.now100ns;
    unsigned seen = 2;
    while (in.now100ns - downAt < 85000000) { in.now100ns += 2500000; seen = mode.update(in).multiplier; CHECK(seen == 2u); }
    // ... and then it does, once.
    for (int i = 0; i < 40 && seen == 2u; ++i) { in.now100ns += 2500000; seen = mode.update(in).multiplier; }
    CHECK(seen == 3u && mode.stepUps() == 1u && mode.reason() == PushSmoothReason::Recovered);
}

TEST(smooth_mode_counts_rejected_pairs_as_trouble){
    using namespace smooth_tests;
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 120; in.contentFps = 29.97; in.refreshHz = 179.95; in.ceiling = 6; in.offered = vfgMask();
    in.now100ns = 1000000000;  // no GPU times known: only the admission counts can trouble it
    CHECK(mode.update(in).multiplier == 4u);
    for (int i = 0; i < 6; ++i) { in.now100ns += 2500000; in.admitted += 5; in.rejected += 3; mode.update(in); }
    CHECK(mode.applied() == 3u && mode.reason() == PushSmoothReason::RejectedPairs);
    // A target change downwards applies at once.
    in.targetFps = 60; in.now100ns += 100000;
    auto d = mode.update(in);
    CHECK(d.multiplier == 2u && d.lowered && d.reason == PushSmoothReason::Target);
    // Off: multiplier 0 (the existing rules apply again).
    in.targetFps = 0;
    CHECK(mode.update(in).multiplier == 0u && mode.applied() == 0u);
}

TEST(smooth_mode_returns_within_the_gate_when_the_content_rate_falls_again){
    using namespace smooth_tests;
    // Review case: 30 -> 60 -> 30 content (a game that runs at 60 in a menu). With costs measured and comfortable,
    // the return to 6X must take the 0.5 s gate, not the 5 s headroom hold plus the 10 s lock-out (it took 16 s).
    PushSmoothnessMode mode;
    PushSmoothInput in;
    PushSmoothCostModel costs = perFrame(1.0);
    in.targetFps = 180; in.contentFps = 29.97; in.refreshHz = 179.95; in.ceiling = 6; in.offered = vfgMask();
    in.baseMs = 4.0; in.costs = &costs; in.now100ns = 1000000000;
    CHECK(mode.update(in).multiplier == 6u);
    in.contentFps = 59.94;
    for (int i = 0; i < 20; ++i) { in.now100ns += 166667; mode.update(in); }
    CHECK(mode.applied() == 3u && mode.reason() == PushSmoothReason::AtCeiling);
    in.contentFps = 29.97;
    const std::int64_t back = in.now100ns;
    unsigned m = 3;
    while (m != 6u && in.now100ns - back < 100000000) { in.now100ns += 333667; m = mode.update(in).multiplier; }
    CHECK(m == 6u);
    CHECK(in.now100ns - back >= 5000000 && in.now100ns - back < 10000000);   // the 0.5 s gate (one pair late at most)
    CHECK(mode.stepDowns() == 0u && mode.stepUps() == 0u);
}

TEST(smooth_mode_never_sticks_at_2x_after_one_high_reading_without_costs){
    using namespace smooth_tests;
    // Review case: one content reading of 61.5 (184.5 at 3X is above 180 x 1.02) with no costs measured yet: 2X at
    // once, and back to 3X after the gate. It stayed at 2X "hold" because the way up waited for modelled headroom.
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 180; in.contentFps = 60.0; in.refreshHz = 180; in.ceiling = 6; in.offered = vfgMask();
    in.now100ns = 1000000000;
    CHECK(mode.update(in).multiplier == 3u);
    in.contentFps = 61.5; in.now100ns += 166667;
    CHECK(mode.update(in).multiplier == 2u);
    in.contentFps = 60.0;
    for (int i = 0; i < 12; ++i) { in.now100ns += 166667; mode.update(in); }
    CHECK(mode.applied() == 2u);                       // 0.2 s: still in the gate
    for (int i = 0; i < 30; ++i) { in.now100ns += 166667; mode.update(in); }
    CHECK(mode.applied() == 3u);                       // 0.7 s: back
}

TEST(smooth_mode_without_costs_recovers_from_rejections_after_quiet_time){
    using namespace smooth_tests;
    // Trouble without any cost measured (admission rejected pairs): after 5 s without trouble and 10 s after the step
    // down it comes back one level; it never stays at the lower level for good.
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 180; in.contentFps = 60.0; in.refreshHz = 180; in.ceiling = 6; in.offered = vfgMask();
    in.now100ns = 1000000000;
    mode.update(in);
    for (int i = 0; i < 6; ++i) { in.now100ns += 2500000; in.admitted += 10; in.rejected += 5; mode.update(in); }
    CHECK(mode.applied() == 2u && mode.troubleCap() == 2u);
    unsigned m = 2;
    for (int i = 0; i < 80 && m == 2u; ++i) { in.now100ns += 2500000; in.admitted += 15; m = mode.update(in).multiplier; }
    CHECK(m == 3u && mode.reason() == PushSmoothReason::Recovered && mode.troubleCap() == 0u);
}

TEST(smooth_mode_does_not_retry_a_failed_level_after_each_content_flip){
    using namespace smooth_tests;
    // Review case: 6X is too heavy for a 30 fps game (4 + 5 x 5.6 = 32 ms of 33.4: load 0.96), 5X is not (0.79); the
    // game flips between 30 and 60 six times in two minutes. 6X must not come back after each flip: the limit is kept
    // for that content rate.
    PushSmoothnessMode mode;
    PushSmoothInput in;
    PushSmoothCostModel costs = perFrame(5.6);
    in.targetFps = 180; in.contentFps = 29.97; in.refreshHz = 179.95; in.ceiling = 6; in.offered = vfgMask();
    in.baseMs = 4.0; in.costs = &costs; in.now100ns = 1000000000;
    CHECK(mode.update(in).multiplier == 6u);
    for (int i = 0; i < 40; ++i) { in.now100ns += 333667; mode.update(in); }
    CHECK(mode.applied() == 5u && mode.stepDowns() == 1u && mode.troubleCap() == 5u);
    unsigned highest = 0;
    for (int flip = 0; flip < 6; ++flip) {
        in.contentFps = flip % 2 == 0 ? 59.94 : 29.97;
        for (int i = 0; i < 20 * 30; ++i) {          // 20 s per state
            in.now100ns += 333667;
            const unsigned m = mode.update(in).multiplier;
            if (in.contentFps < 40) highest = std::max(highest, m);
        }
        CHECK(mode.applied() == (in.contentFps > 40 ? 3u : 5u));
    }
    CHECK(highest == 5u && mode.stepDowns() == 1u);
}

TEST(smooth_mode_and_load_ignore_a_non_finite_content_rate){
    using namespace smooth_tests;
    // Review bounds case: contentFps = +inf must read as unmeasured, never as a load (static_cast<int64_t>(inf) is UB).
    PushSmoothnessMode mode;
    PushSmoothInput in;
    PushSmoothCostModel costs = perFrame(2.0);
    in.targetFps = 180; in.contentFps = std::numeric_limits<double>::infinity(); in.refreshHz = 180; in.ceiling = 6;
    in.offered = vfgMask(); in.baseMs = 4.0; in.costs = &costs; in.now100ns = 1000000000;
    auto d = mode.update(in);
    CHECK(d.multiplier == 0u && d.reason == PushSmoothReason::Unmeasured && d.load == -1);
    in.contentFps = std::numeric_limits<double>::quiet_NaN();
    CHECK(mode.update(in).multiplier == 0u);
    in.contentFps = 60.0;
    d = mode.update(in);
    CHECK(d.multiplier == 3u && std::isfinite(d.load));
    in.contentFps = std::numeric_limits<double>::infinity();
    d = mode.update(in);
    CHECK(d.multiplier == 3u && d.load == -1);         // keeps what it had, no load
    CHECK(pushSmoothLoad(3, std::numeric_limits<double>::infinity(), 4.0, &costs, 0.5) < 0);
    CHECK(pushSmoothLoad(3, 60.0, std::numeric_limits<double>::infinity(), &costs, 0.5) < 0);
    CHECK(pushSmoothCapMultiplier(6, std::numeric_limits<double>::infinity(), 180.0, vfgMask()) == 6u);
    CHECK(pushSmoothPreferred(180, std::numeric_limits<double>::infinity(), 0, 180, 6, vfgMask()) == 0u);
}

TEST(smooth_cost_model_has_a_fixed_part_and_a_per_frame_part){
    using veyra::engine::PushSmoothCostModel;
    PushSmoothCostModel c;
    CHECK(c.predict(2) < 0);
    // One level measured: all per-frame (2X group of 1 frame at 6 ms -> 2 frames 12 ms): too high, which only delays.
    c.record(1, 6.0);
    CHECK(std::abs(c.predict(2) - 12.0) < 1e-9 && c.predict(0) == 0.0);
    // Two levels: flow once per pair (4 ms) + 2 ms per frame: 1 frame 6 ms, 3 frames 10 ms -> 2 frames 8, 5 frames 14.
    c.record(3, 10.0);
    CHECK(std::abs(c.predict(2) - 8.0) < 1e-9);
    CHECK(std::abs(c.predict(5) - 14.0) < 1e-9);
    // A measured level is used as measured; a later sample moves it by a tenth.
    c.record(3, 20.0);
    CHECK(std::abs(c.measured(3) - 11.0) < 1e-9);
    // Out of range and invalid samples are ignored.
    c.record(0, 1.0); c.record(40, 1.0); c.record(2, -1.0);
    CHECK(c.measured(2) < 0 && c.predict(40) < 0);
    // The load: base 4 + group(2 frames) 8.something + blit 0.5 over 16.67 ms.
    const double load = veyra::engine::pushSmoothLoad(3, 60.0, 4.0, &c, 0.5);
    CHECK(load > 0.5 && load < 1.2);
    CHECK(veyra::engine::pushSmoothLoad(3, 60.0, -1.0, &c, 0.5) < 0);
    CHECK(veyra::engine::pushSmoothLoad(3, 60.0, 4.0, nullptr, 0.5) < 0);
}

TEST(smooth_window_line_carries_sizes_rates_and_stage_times){
    using namespace smooth_tests;
    PushSmoothWindow w;
    PushSmoothCounters c;
    w.restart(0, c);
    CHECK(!w.due(49999999) && w.due(50000000));
    for (int i = 0; i < 300; ++i) {
        w.pair(i < 150 ? 3u : 4u, 59.94);
        w.stage(PushSmoothStage::Span, 12.0 + (i % 10));
        w.stage(PushSmoothStage::Fg, 8.0);
        w.stage(PushSmoothStage::Sr, 2.0);
    }
    c.received = 300; c.unique = 300; c.evaluated = 280; c.rejected = 20; c.generated = 700; c.dropCap = 250;
    PushSmoothConfigInfo info;
    info.backend = "vfg"; info.ceiling = 6; info.sourceW = 1920; info.sourceH = 1080; info.workW = 3840; info.workH = 2160;
    info.displayW = 2560; info.displayH = 1440; info.srTarget = 1; info.srTargetUser = 1;
    PushSmoothLineInputs x;
    x.capFps = 179.95; x.refreshHz = 179.95; x.vrr = 1; x.why = "cap";
    const std::string line = pushSmoothLine(w, info, c, 50000000, x);
    CHECK(contains(line, "window=5.0 backend=vfg ceiling=6X chosen=4X chosenMin=3X chosenMax=4X changes=1 why=cap"));
    CHECK(contains(line, " work=3840x2160 ") && contains(line, " display=2560x1440 "));
    CHECK(contains(line, " uniqueFps=60.00 ") && contains(line, " rejectedPairsFps=4.00 ") && contains(line, " dropCapFps=50.00 "));
    CHECK(contains(line, " gpuFgP50Ms=8.000 ") && contains(line, " gpuSrP95Ms=2.000 ") && contains(line, " gpuCleanP50Ms=-1.000 "));
    CHECK(contains(line, " gpuSpanP95Ms=21.000 ") && contains(line, " gpuFrames=300 "));
    CHECK(contains(line, " pairBudgetMs=16.683 "));
    // 300 spans averaging 16.5 ms over 5 s = 99 %.
    CHECK(contains(line, " gpuLoadPct=99.0 "));
    CHECK(contains(line, " smooth=0 smoothReason=off "));
}

TEST(smooth_steady_settling_needs_two_failed_probes_before_a_hold){
    using veyra::engine::FgCostSettling;
    const std::int64_t pair = 166667;
    // Default: one failed probe after an idle second holds generation off for 2 s (unchanged rule).
    {
        FgCostSettling s; std::int64_t t = 100000000;
        CHECK(!s.observe(false, true, t));
        t += FgCostSettling::kIdle100ns;
        CHECK(s.observe(false, true, t)); CHECK(s.observe(false, true, t += pair));
        s.observe(true, false, t += pair);
        CHECK(s.holding(t + 1) && s.holdUntil() == t + FgCostSettling::kRetry100ns);
    }
    // Steady: the first failure starts a second probe at once; the second failure in a row holds.
    {
        FgCostSettling s; s.setSteady(true); std::int64_t t = 100000000;
        CHECK(!s.observe(false, true, t));
        t += FgCostSettling::kIdle100ns;
        CHECK(s.observe(false, true, t)); CHECK(s.observe(false, true, t += pair));
        s.observe(true, false, t += pair);
        CHECK(!s.holding(t + 1));
        CHECK(s.observe(false, true, t += pair));   // the next evaluation is a warm-up again (a new probe)
        CHECK(s.observe(false, true, t += pair));
        s.observe(true, false, t += pair);
        CHECK(s.holding(t + 1));
        // reset() keeps the option (a settings revision must not turn the experiment off).
        s.reset();
        t += FgCostSettling::kIdle100ns * 4;
        CHECK(!s.observe(false, true, t));
        t += FgCostSettling::kIdle100ns;
        s.observe(false, true, t); s.observe(false, true, t += pair);
        s.observe(true, false, t += pair);
        CHECK(!s.holding(t + 1));
    }
}

TEST(smooth_mode_names_a_target_that_is_not_a_whole_multiple){
    using namespace smooth_tests;
    // Stream "fps": 90 for a 60 fps game is between 1X and 2X; whole multipliers give 120 (2X). The mode runs 2X and
    // says the target is not a multiple, instead of "the game is already close to the target".
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 90; in.contentFps = 59.94; in.refreshHz = 119.998; in.ceiling = 4; in.offered = vfgMask();
    in.now100ns = 1000000000;
    auto d = mode.update(in);
    CHECK(d.multiplier == 2u && d.preferred == 0u && d.reason == PushSmoothReason::TargetNotMultiple);
    CHECK(pushSmoothReasonName(d.reason) == "target-not-a-multiple");
    // A 30 fps game at 90: 3X, even.
    PushSmoothnessMode thirty;
    in.contentFps = 29.97;
    d = thirty.update(in);
    CHECK(d.multiplier == 3u && d.reason == PushSmoothReason::Start);
    // A 60 target for a 60 fps game: the game already fills it (the old reason stays).
    PushSmoothnessMode full;
    in.targetFps = 60; in.contentFps = 59.94;
    d = full.update(in);
    CHECK(d.multiplier == 2u && d.reason == PushSmoothReason::TargetBelow2x);
    // A 90 cap with a 120 target and a 60 fps game: the cap bounds the target, still not a multiple.
    PushSmoothnessMode capped;
    in.targetFps = 120; in.capFps = 90;
    d = capped.update(in);
    CHECK(d.multiplier == 2u && d.reason == PushSmoothReason::TargetNotMultiple);
}

TEST(smooth_cap_reduction_only_lowers_the_existing_rule){
    using namespace smooth_tests;
    // The owner's panel at 119.998 Hz (Package 9 logs) with a measured 59.94 content rate: the existing rule generates
    // 3X for a 120 cap; the default since stream "fps" runs 2X.
    CHECK(pushSmoothCapCeilRule(4, 59.94, 119.998) == 3u);
    CHECK(pushSmoothCapReduction(4, 59.94, 119.998, vfgMask()) == 2u);
    CHECK(pushSmoothCapCeilRule(6, 59.94, 179.95) == 4u);
    CHECK(pushSmoothCapReduction(6, 59.94, 179.95, vfgMask()) == 3u);
    // Where the old rule was already right, nothing changes.
    CHECK(pushSmoothCapReduction(4, 60.0, 119.998, vfgMask()) == pushSmoothCapCeilRule(4, 60.0, 119.998));
    CHECK(pushSmoothCapReduction(6, 29.97, 179.95, vfgMask()) == pushSmoothCapCeilRule(6, 29.97, 179.95));
    CHECK(pushSmoothCapReduction(4, 59.94, 90.0, vfgMask()) == 2u);
    // Never above the existing rule, also where the backend lacks the fitting multiplier (DLSS: no 5X).
    CHECK(pushSmoothCapCeilRule(6, 36.0, 180.0) == 5u && pushSmoothCapReduction(6, 36.0, 180.0, dlssMask()) == 5u);
    for (double content = 20.0; content <= 70.0; content += 0.37)
        for (double cap : {60.0, 90.0, 119.998, 143.9, 179.95, 239.8})
            for (unsigned ceiling = 2; ceiling <= 8; ++ceiling) {
                CHECK(pushSmoothCapReduction(ceiling, content, cap, vfgMask()) <= pushSmoothCapCeilRule(ceiling, content, cap));
                CHECK(pushSmoothCapReduction(ceiling, content, cap, vfgMask()) >= 2u || ceiling < 2);
            }
    // Unknown rates: the ceiling (the engine then keeps the user's multiplier, as before).
    CHECK(pushSmoothCapReduction(4, 0.0, 120.0, vfgMask()) == 4u);
    CHECK(pushSmoothCapReduction(4, std::numeric_limits<double>::infinity(), 120.0, vfgMask()) == 4u);
}

TEST(pipeline_hook_cap_key_for_the_fps_arms){
    // Stream "fps": the kit's 90 FPS arm sets the output cap through VEYRA_TEST_RP_PIPELINE (cap=display|off|30..360).
    using namespace veyra::engine;
    CHECK(pipeHookBaseKey("cap"));
    CHECK(pipeHookBaseValueOk("cap", "90") && pipeHookBaseValueOk("cap", "display") && pipeHookBaseValueOk("cap", "off"));
    CHECK(pipeHookBaseValueOk("cap", "30") && pipeHookBaseValueOk("cap", "360"));
    CHECK(!pipeHookBaseValueOk("cap", "29") && !pipeHookBaseValueOk("cap", "361") && !pipeHookBaseValueOk("cap", "fast") && !pipeHookBaseValueOk("cap", ""));
}

TEST(smooth_cap_reduction_under_vrr_stays_within_the_cap){
    using namespace smooth_tests;
    // Stream sync's finding (Package 9): the console sent 57.5-59.9 FPS. Under a 120 cap with VRR, 2X (115, shown as it
    // comes) instead of 3X (172.5 generated, 52.5 thrown away); without VRR the tolerant rule (3X) stands.
    CHECK(pushSmoothCapReduction(4, 57.5, 119.998, vfgMask(), true) == 2u);
    CHECK(pushSmoothCapReduction(4, 57.5, 119.998, vfgMask(), false) == 3u);
    CHECK(pushSmoothCapReduction(4, 59.94, 119.998, vfgMask(), true) == 2u);
    CHECK(pushSmoothCapReduction(6, 57.5, 179.95, vfgMask(), true) == 3u);
    CHECK(pushSmoothCapReduction(6, 29.97, 179.95, vfgMask(), true) == 6u);
    CHECK(pushSmoothCapReduction(6, 36.0, 180.0, dlssMask(), true) == 4u);   // DLSS 4X = 144 within 180; 6X = 216 is not
    // Never above the existing rule, never below 2X.
    for (double content = 20.0; content <= 70.0; content += 0.37)
        for (double cap : {60.0, 90.0, 119.998, 179.95})
            for (unsigned ceiling = 2; ceiling <= 8; ++ceiling) {
                const unsigned m = pushSmoothCapReduction(ceiling, content, cap, vfgMask(), true);
                CHECK(m <= pushSmoothCapCeilRule(ceiling, content, cap) && m >= 2u);
            }
}

TEST(smooth_cap_fit_state_forgets_on_revision_and_skip){
    using veyra::engine::PushCapFitState;
    PushCapFitState s;
    std::int64_t t = 1000000000;
    // First pair: the lowered value at once.
    CHECK(s.apply(7, 3, 2, t) == 2u);
    // The fit rises (VRR lost, say): held for 0.5 s, never above the existing rule.
    CHECK(s.apply(7, 3, 3, t += 1000000) == 2u);
    CHECK(s.apply(7, 3, 3, t += 3000000) == 2u);
    CHECK(s.apply(7, 3, 3, t += 2000000) == 3u);
    // The existing rule drops under the held value: the minimum, at once.
    CHECK(s.apply(7, 2, 3, t += 100000) == 2u);
    // A settings revision: the held value is forgotten, the new pair's value applies at once.
    CHECK(s.apply(7, 4, 4, t += 100000) == 3u);   // still held at 3 (the rise to 4 is pending)
    CHECK(s.apply(8, 4, 4, t += 100000) == 4u);   // new revision: at once
    // The cap block skipped for a pair (no cap, adaptive, ...): forgotten; the next pair applies at once.
    s.skipped();
    CHECK(!s.held());
    CHECK(s.apply(8, 3, 2, t += 100000) == 2u);
}

TEST(smooth_cap_fit_switch_never_undoes_the_default){
    using veyra::engine::pushSmoothCapFitSwitch;
    // Review case: 57.5 FPS under a 120 cap with VRR: the default chose 2X, the old switch's gate 3X -> 2X stays.
    CHECK(pushSmoothCapFitSwitch(2, 3) == 2u);
    CHECK(pushSmoothCapFitSwitch(3, 2) == 2u);
    CHECK(pushSmoothCapFitSwitch(4, 4) == 4u);
}

TEST(smooth_mode_close_target_is_not_called_a_non_multiple){
    using namespace smooth_tests;
    // Review: a 60 target with a 57.5 FPS source is "close to the target", not "not a multiple".
    PushSmoothnessMode mode;
    PushSmoothInput in;
    in.targetFps = 60; in.contentFps = 57.5; in.refreshHz = 119.998; in.ceiling = 4; in.offered = vfgMask();
    in.now100ns = 1000000000;
    CHECK(mode.update(in).reason == PushSmoothReason::TargetBelow2x);
    PushSmoothnessMode ninety;
    in.targetFps = 90;
    CHECK(ninety.update(in).reason == PushSmoothReason::TargetNotMultiple);
}

// Package 16 ("Lower delay" with Smoothness Mode): a predicted pair (one VFG run + the predicted frame) is its own level,
// never blended into the interpolated groups, and is used only while the predicted schedule runs.
TEST(smooth_cost_model_keeps_predicted_pairs_apart) {
    using namespace veyra::engine;
    PushSmoothCostModel m;
    m.record(2, 4.4);
    m.recordPredicted(2, 9.0);
    CHECK(m.measured(2) == 4.4 && m.measuredPredicted(2) == 9.0);
    CHECK(m.predict(2) == 4.4);            // the schedule does not run: interpolated groups
    m.preferPredicted(true);
    CHECK(m.predict(2) == 9.0);            // it runs: what 3X costs now
    CHECK(m.predict(1) > 0 && m.measuredPredicted(1) < 0);   // other levels: unchanged rules
    PushSmoothCostModel n;
    n.preferPredicted(true);
    n.record(2, 5.0);
    CHECK(n.predict(2) == 5.0);            // nothing predicted measured yet: the interpolated time
    m.reset();
    CHECK(m.measuredPredicted(2) < 0 && m.measured(2) < 0);
}

// ---- Package 18, stream "s13-lat": the owner's log of 30 Nov 2026 (AI picture enhancement on, one layer at 1920x1080,
// NVIDIA VFG Medium 3X at 3840x2160, 30 FPS content, target 90). MEASURED model inputs from his [fg-health] /
// [slipstream-smooth] lines: base cost P95 11.7 ms (19.3 in the stall of 19:30:38-39, 20.9 with two layers), 3X group
// 10.1-10.9 ms, 2X group 4.35 ms, blit 1.05 ms. ASSUMED (review 1 S3): the SHAPE of the stall. His log shows about 19
// pairs in those 1.5 s and ONE rejected pair, and never prints 3X's group time in a stall; the cases below use 45
// pairs, a third of them rejected and a 21 ms group, which is harsher than what he had. That Package 17's model kept
// 2X for 23 s BECAUSE of a stale 3X cost is an inference (it never logged that cost while at 2X), consistent with his
// log. A MODEL's outputs, nothing measured.
namespace smooth_tests {
struct OwnerEnhance {
    PushSmoothnessMode mode;
    PushSmoothCostModel costs;
    PushSmoothInput in;
    bool clock = true;   // false = Package 17 (the model never ages a level)
    explicit OwnerEnhance(PushSmoothConfig c = {}, bool withClock = true) : mode(c), clock(withClock) {
        in.targetFps = 90; in.contentFps = 30.0; in.capFps = 120; in.refreshHz = 179.952; in.ceiling = 3; in.offered = vfgMask();
        in.baseMs = 11.7; in.blitMs = 1.05; in.costs = &costs; in.now100ns = 1000000000;
    }
    // One pair (33.3 ms): the running level's group is measured, the mode decides.
    unsigned pair(double groupMs, bool rejected = false, bool stall = false, std::int64_t step100ns = 333333) {
        in.now100ns += step100ns;
        if (clock) costs.setClock(in.now100ns);
        const unsigned m = mode.applied() ? mode.applied() : 3u;
        if (!rejected) costs.record(m - 1, groupMs);
        if (rejected) ++in.rejected; else ++in.admitted;
        in.captureStall = stall;
        const unsigned before = mode.applied();
        const auto d = mode.update(in);
        if (clock && d.changed && d.lowered && before >= 2 && (d.reason == PushSmoothReason::GpuHeadroom || d.reason == PushSmoothReason::RejectedPairs))
            costs.noteStepDown(before - 1);
        return d.multiplier;
    }
    unsigned run(double seconds, double group3, double group2) {
        unsigned m = mode.applied();
        for (int i = 0; i < int(seconds * 30); ++i) m = pair(mode.applied() == 2 ? group2 : group3);
        return m;
    }
};
}

TEST(smooth_cost_model_refreshes_a_stale_level_from_the_running_one) {
    using namespace veyra::engine;
    PushSmoothCostModel m;
    std::int64_t now = 1000000000;
    m.setClock(now);
    for (int i = 0; i < 40; ++i) m.record(2, 10.5);      // 3X steady
    for (int i = 0; i < 12; ++i) m.record(2, 21.0);      // the stall: GPU spans doubled
    const double inflated = m.measured(2);
    CHECK(inflated > 16.0);
    CHECK(m.predict(2) == inflated);                     // still fresh: its own value
    // 2X runs for 4 s: its group is measured, 3X's is not.
    for (int i = 0; i < 120; ++i) { now += 333333; m.setClock(now); m.record(1, 4.35); }
    CHECK(m.fresh(1) && !m.fresh(2) && m.refreshable(2));
    CHECK(std::abs(m.predict(2) - 8.7) < 1e-6);          // min(inflated, 2 x 4.35)
    CHECK(m.measured(2) == inflated);                    // the measurement itself is kept
    // His step-up gate: (11.7 + group + 1.05) / 33.33 must be under 0.75.
    CHECK(pushSmoothLoad(3, 30.0, 11.7, &m, 1.05) < 0.75);
    // Never raised: a stale level cheaper than the estimate keeps its value.
    PushSmoothCostModel low;
    low.setClock(now);
    low.record(2, 6.0);
    for (int i = 0; i < 120; ++i) { now += 333333; low.setClock(now); low.record(1, 4.35); }
    CHECK(low.predict(2) == 6.0);
    // One retry only: lowered twice by trouble, the level keeps what was measured.
    m.noteStepDown(2);
    CHECK(m.refreshable(2) && std::abs(m.predict(2) - 8.7) < 1e-6);
    m.noteStepDown(2);
    CHECK(!m.refreshable(2) && m.predict(2) == inflated);
    m.reset();
    CHECK(m.predict(2) < 0);
    // Without a clock (Package 17, and every caller that never sets one) nothing ages.
    PushSmoothCostModel old;
    for (int i = 0; i < 12; ++i) old.record(2, 21.0);
    for (int i = 0; i < 120; ++i) old.record(1, 4.35);
    CHECK(old.fresh(2) && old.predict(2) == old.measured(2) && old.predict(2) > 16.0);
    // A stale level with no fresh level beside it keeps its value too.
    PushSmoothCostModel alone;
    alone.setClock(now);
    alone.record(2, 12.0);
    alone.setClock(now + 100000000);
    CHECK(alone.predict(2) == 12.0);
}

TEST(smooth_mode_capture_stall_is_not_gpu_trouble_owner_log) {
    using namespace smooth_tests;
    // Package 18: the stall of 19:30:38-39 (1.5 s of late callbacks: pairs rejected, base P95 19.3 ms) decides nothing.
    OwnerEnhance now18;
    CHECK(now18.run(10.0, 10.5, 4.35) == 3u);
    now18.in.baseMs = 19.3;
    for (int i = 0; i < 45; ++i) now18.pair(21.0, i % 3 == 0, true);   // the stall: a third of the pairs rejected
    CHECK(now18.mode.applied() == 3u && now18.mode.stepDowns() == 0u && now18.mode.quietTicks() >= 4u);
    // The inflated base P95 lingers for its 1 s window after the stall (FgRecoveryBudget): still nothing.
    for (int i = 0; i < 30; ++i) now18.pair(10.5);
    CHECK(now18.mode.applied() == 3u && now18.mode.stepDowns() == 0u);
    now18.in.baseMs = 11.7;
    CHECK(now18.run(20.0, 10.5, 4.35) == 3u && now18.mode.stepDowns() == 0u);

    // Package 17 (no quiet ticks, no clock): the same seconds step down, and 3X's inflated cost keeps the mode at 2X.
    PushSmoothConfig c17; c17.stallQuiet100ns = 0;
    OwnerEnhance was17(c17, false);
    CHECK(was17.run(10.0, 10.5, 4.35) == 3u);
    was17.in.baseMs = 19.3;
    for (int i = 0; i < 45; ++i) was17.pair(21.0, i % 3 == 0, true);
    CHECK(was17.mode.applied() == 2u && was17.mode.stepDowns() == 1u);
    was17.in.baseMs = 11.7;
    CHECK(was17.run(23.0, 10.5, 4.35) == 2u);   // his log: 2X from 19:30:39 until the rebuild of 19:31:02
    CHECK(pushSmoothLoad(3, 30.0, 11.7, &was17.costs, 1.05) > 0.75);

    // Package 18 with the quiet ticks alone switched off: it steps down in the stall, and comes back (10 s lock-out,
    // then 5 s of room at 3X), because 3X's stale cost follows what 2X measures.
    OwnerEnhance refresh(c17, true);
    refresh.run(10.0, 10.5, 4.35);
    refresh.in.baseMs = 19.3;
    for (int i = 0; i < 45; ++i) refresh.pair(21.0, i % 3 == 0, true);
    CHECK(refresh.mode.applied() == 2u);
    refresh.in.baseMs = 11.7;
    CHECK(refresh.run(9.0, 10.5, 4.35) == 2u);    // inside the lock-out
    CHECK(refresh.run(9.0, 10.5, 4.35) == 3u && refresh.mode.stepUps() == 1u);
}

// Review 2 SHOULD 1: his eight card gaps of 19:30:38-39 (152, 201, 176, 190, 139, 177, 134, 264 ms; log 33793-33843),
// each followed by one pair on time, one pair rejected, base P95 19.3 ms, through PushSmoothCardStall (not stall = true).
// lagMs: how long after its callback the engine decided each pair of the burst. Returns the step-downs in the 21 s from
// the burst on (the group cost of the burst is not known from his log: 3X's steady 10.5 ms is used, so this case says
// nothing about how long Package 17 then stayed at 2X).
namespace smooth_tests {
inline std::uint64_t ownerBurst(PushSmoothConfig c, bool package18, double lagMs, std::uint64_t* cardStalls = nullptr) {
    OwnerEnhance e(c, package18);
    PushSmoothCardStall card;
    std::uint64_t number = 1000;
    const auto onePair = [&](std::int64_t step, double group, bool rejected, double lag) {
        const std::int64_t arrival = e.in.now100ns + step;   // pair() moves the clock by step: decisions at the callback
        ++number;
        const bool stall = package18 && card.pair(arrival, number, arrival + std::int64_t(lag * 10000.0), 333333);
        e.pair(group, rejected, stall, step);
    };
    for (int i = 0; i < 300; ++i) onePair(333333, 10.5, false, 1.2);   // 10 s at 3X, his steady values
    if (e.mode.applied() != 3u || e.mode.stepDowns() != 0u) return 99;
    e.in.baseMs = 19.3;
    const int gapsMs[] = {152, 201, 176, 190, 139, 177, 134, 264};
    int n = 0;
    for (int g : gapsMs) {
        onePair(std::int64_t(g) * 10000, 10.5, false, lagMs);
        onePair(333333, 10.5, ++n == 4, lagMs);
    }
    for (int i = 0; i < 3; ++i) onePair(333333, 10.5, false, lagMs);
    for (int i = 0; i < 30; ++i) onePair(333333, e.mode.applied() == 2u ? 4.35 : 10.5, false, 1.2);   // the inflated base P95 lingers 1 s
    e.in.baseMs = 11.7;
    for (int i = 0; i < 600; ++i) onePair(333333, e.mode.applied() == 2u ? 4.35 : 10.5, false, 1.2);
    if (cardStalls) *cardStalls = card.stalls();
    return e.mode.stepDowns();
}
}

TEST(smooth_mode_owner_card_gaps_through_the_classifier) {
    using namespace smooth_tests;
    PushSmoothConfig c17; c17.stallQuiet100ns = 0;
    CHECK(ownerBurst(c17, false, 1.2) == 1u);                 // Package 17: steps down in the burst (his log, 19:30:39)
    std::uint64_t stalls = 0;
    // The engine on time (decided 1.2 ms after the callback, his steady readAgeMs) or slow but within one interval
    // (25 ms: copyMs up to 6.9 in that burst): all eight are the card's gaps; Package 18 does not step down.
    CHECK(ownerBurst({}, true, 1.2, &stalls) == 0u && stalls == 8u);
    CHECK(ownerBurst({}, true, 25.0, &stalls) == 0u && stalls == 8u);
    // The engine more than one content interval late on every pair of the burst: the engine's own stall, never the
    // card's, so the burst counts as trouble and Package 18 steps down as Package 17 did. Which of the two his burst was
    // is unknown until a Package 18 log ([slipstream-smooth] cardStalls, stallQuietTicks).
    CHECK(ownerBurst({}, true, 40.0, &stalls) == 1u && stalls == 0u);
}

TEST(smooth_mode_real_overload_still_steps_down_and_is_retried_once) {
    using namespace smooth_tests;
    // Two layers (his 19:27:56 second): base 20.9 ms, 3X group 11.8 ms: load (20.9 + 11.8 + 1.07) / 33.3 = 1.01.
    OwnerEnhance heavy;
    heavy.in.baseMs = 20.889; heavy.in.blitMs = 1.07;
    heavy.run(1.5, 11.8, 5.9);
    CHECK(heavy.mode.applied() == 2u && heavy.mode.reason() == PushSmoothReason::GpuHeadroom);
    // The base alone keeps 3X out: (20.9 + 2 x 5.9 + 1.07) / 33.3 = 1.01 with the refreshed cost as well.
    CHECK(heavy.run(40.0, 11.8, 5.9) == 2u && heavy.mode.stepUps() == 0u);

    // A capture stall inside a real overload only postpones the step down: 1 s of stall + 1 s of quiet + 4 ticks.
    OwnerEnhance both;
    both.in.baseMs = 20.889;
    for (int i = 0; i < 30; ++i) both.pair(11.8, false, true);
    CHECK(both.mode.applied() == 3u);
    int after = 0;
    while (both.mode.applied() == 3u && after < 400) { both.pair(11.8); ++after; }
    CHECK(both.mode.applied() == 2u && after <= 70);   // 1 s quiet + 4 ticks (30 + 30 pairs) and a tick's rounding

    // A level whose own group is too dear (the second generated frame much dearer than the first) is tried once more,
    // fails, and is then left alone: no step up every 15 s.
    OwnerEnhance dear;
    dear.in.baseMs = 6.0;
    dear.run(2.0, 26.0, 8.5);                     // (6 + 26 + 1.05) / 33.3 = 0.99
    CHECK(dear.mode.applied() == 2u && dear.mode.stepDowns() == 1u);
    // Refreshed estimate 2 x 8.5 = 17: (6 + 17 + 1.05) / 33.3 = 0.72, under the gate: one retry, which fails ...
    dear.run(30.0, 26.0, 8.5);
    CHECK(dear.mode.stepUps() == 1u && dear.mode.stepDowns() == 2u && dear.mode.applied() == 2u);
    // ... and then never again (Package 17's behaviour from here on).
    for (int i = 0; i < 4; ++i) dear.run(30.0, 26.0, 8.5);
    CHECK(dear.mode.stepUps() == 1u && dear.mode.stepDowns() == 2u && dear.mode.applied() == 2u);
}

// ---- review 1 MUST 2: the stall rule is bounded, and only the CARD's own gaps are stalls ---------------------------------
namespace smooth_tests {
// A 30 FPS card with the engine's model at a true overload (his two-layer second: base 20.9 + group 11.8 = load 1.01),
// one pair in five rejected. everyGap: one callback 140 ms late every that many pairs from pair 5 (0: none). Returns the number of
// pairs until Smoothness Mode left 3X (limit: not within `limit` pairs).
// A 140 ms gap of the card at the given offsets of every period pairs (the first period starts at pair 5).
inline int pairsToStepDownPattern(PushSmoothConfig c, bool package18, int period, std::initializer_list<int> offsets, int limit = 1800) {
    OwnerEnhance e(c, package18);
    e.in.baseMs = 20.889; e.in.blitMs = 1.07;
    PushSmoothCardStall card;
    std::int64_t arrival = 5000000000;
    std::uint64_t number = 100;
    for (int i = 1; i <= limit; ++i) {
        bool gap = false;
        if (period > 0 && i >= 5) for (int o : offsets) gap = gap || (i - 5) % period == o;
        const std::int64_t step = gap ? 1400000 : 333333;
        arrival += step; ++number;
        e.in.now100ns = arrival + 12000 - step;   // pair() adds the step: the decision comes 1.2 ms after the callback
        const bool stall = package18 && card.pair(arrival, number, arrival + 12000, 333333);
        e.pair(11.8, i % 5 == 0, stall, step);
        if (e.mode.applied() == 2u) return i;
    }
    return limit + 1;
}
inline int pairsToStepDown(PushSmoothConfig c, bool package18, int everyGap, int limit = 1800) {
    return pairsToStepDownPattern(c, package18, everyGap, {0}, limit);
}
}

TEST(smooth_card_stall_is_the_cards_gap_never_the_engines) {
    using namespace veyra::engine;
    const std::int64_t T = 333333;
    PushSmoothCardStall card;
    std::int64_t arrival = 1000000000; std::uint64_t number = 10;
    const auto next = [&](std::int64_t delta, std::uint64_t callbacks, std::int64_t lag = 12000) {
        arrival += delta; number += callbacks;
        return card.pair(arrival, number, arrival + lag, T);
    };
    CHECK(!next(T, 1) && !next(T, 1));
    // The card's own callback 140 ms late: a stall, and one grace pair after it.
    CHECK(next(1400000, 1) && card.stalls() == 1u);
    CHECK(next(T, 1));
    CHECK(!next(T, 1));
    // The engine read every fourth frame (133 ms between processed pairs, the callbacks on time): not a stall.
    for (int i = 0; i < 50; ++i) CHECK(!next(4 * T, 4));
    // A rebuild: 0.9 s and 27 callbacks without a processed pair: not a stall.
    CHECK(!next(27 * T, 27) && card.stalls() == 1u);
    // A pair the engine itself read 60 ms late is the engine's, not the card's.
    CHECK(!next(T, 1, 600000) && card.stalls() == 1u);
    // A re-read picture (no callback time) changes nothing: the next real gap is still measured from the last callback.
    CHECK(!card.pair(0, 0, arrival + 5 * T, T));
    CHECK(!next(T, 1));
    CHECK(next(1500000, 1) && card.stalls() == 2u);
    // A new revision: no gap for the first pair, whatever the time and the frame number.
    card.reset();
    CHECK(!card.pair(arrival + 9000000, number, arrival + 9012000, T));
    // Without frame numbers (0) a gap counts as one callback (the old behaviour of the ride).
    PushSmoothCardStall plain;
    CHECK(!plain.pair(1000000000, 0, 1000012000, T) && plain.pair(1001400000, 0, 1001412000, T));
}

TEST(smooth_mode_stall_rule_is_bounded_under_a_true_overload) {
    using namespace smooth_tests;
    PushSmoothConfig c17; c17.stallQuiet100ns = 0;
    const int was = pairsToStepDown(c17, false, 0);
    CHECK(was >= 28 && was <= 36);                       // Package 17: four 250 ms ticks of trouble
    CHECK(pairsToStepDown({}, true, 0) == was);          // no stall: the same pair
    // One 140 ms gap of the card every 30 / 60 / 63 / 70 pairs, for ever (review 1's simulation: Package 18 as first
    // built never stepped down). Bound: 12 undecided ticks + 4 deciding ticks = 4 s = 120 pairs, plus a tick's rounding:
    // at most 4 x Package 17.
    for (int every : {30, 60, 63, 70}) {
        const int now = pairsToStepDown({}, true, every);
        CHECK(now > was && now <= 4 * was);                      // later than Package 17, never more than 4 x (132 pairs)
        CHECK(pairsToStepDown(c17, false, every) <= was + 12);   // Package 17 with the same gaps, for reference
    }
    // Review 2 NEW-M1: a decided tick between two quiet runs no longer starts the undecided count again. The reviewer's
    // patterns (2 gaps every 46 pairs at 0 and 5: 367 pairs with the first bounded version; 3 gaps every 96 pairs at 0, 8
    // and 48: 376) and a scan of every period and second gap step down within the same bound.
    CHECK(pairsToStepDownPattern({}, true, 46, {0, 5}) <= 4 * was);
    CHECK(pairsToStepDownPattern({}, true, 96, {0, 8, 48}) <= 4 * was);
    int worst = 0;
    for (int period = 8; period <= 120; ++period)
        for (int second = -1; second < period; second += period > 40 ? 3 : 1)
            worst = std::max(worst, second <= 0 ? pairsToStepDownPattern({}, true, period, {0}) : pairsToStepDownPattern({}, true, period, {0, second}));
    std::printf("    stall-rule bound: Package 17 %d pairs, worst card-gap pattern %d pairs (bound 4 x = %d)\n", was, worst, 4 * was);
    CHECK(worst <= 4 * was);
    // The owner-log case is unchanged by the bound: one burst of 1.5 s decides nothing (see the case above).
    // The bound itself: a stall on EVERY pair still steps down, after 12 + 4 ticks.
    OwnerEnhance always;
    always.in.baseMs = 20.889;
    int n = 0;
    while (always.mode.applied() != 2u && n < 400) { always.pair(11.8, n % 5 == 0, true); ++n; }
    CHECK(n >= 100 && n <= 4 * was && always.mode.quietTicks() == 12u);
    // ... and after the step down the next run of stall ticks is bounded again (no state left over).
    always.mode.reset();
}

TEST(smooth_mode_engine_lag_and_rebuild_gaps_are_not_card_stalls) {
    using namespace smooth_tests;
    // The engine at 133 ms per processed pair (frames replaced in the mailbox), base 90 ms, half the pairs rejected:
    // the card is on time, so Package 18 decides exactly as Package 17.
    const auto slowEngine = [](bool package18) {
        PushSmoothConfig c; if (!package18) c.stallQuiet100ns = 0;
        OwnerEnhance e(c, package18);
        e.in.baseMs = 90.0;
        PushSmoothCardStall card;
        std::int64_t arrival = 5000000000; std::uint64_t number = 100;
        for (int i = 1; i <= 450; ++i) {
            arrival += 4 * 333333; number += 4;
            e.in.now100ns = arrival + 12000 - 4 * 333333;
            const bool stall = package18 && card.pair(arrival, number, arrival + 12000, 333333);
            CHECK(!stall);
            e.pair(40.0, i % 2 == 0, stall, 4 * 333333);
            if (e.mode.applied() == 2u) return i;
        }
        return 451;
    };
    const int was = slowEngine(false), now = slowEngine(true);
    CHECK(was <= 12 && now == was);
    // A 0.9 s rebuild gap, then a true overload: with the new revision's reset, and also without it (the frame number
    // says 27 callbacks came meanwhile), the first pair is no stall and the step down comes as in Package 17.
    PushSmoothConfig c17; c17.stallQuiet100ns = 0;
    const int reference = pairsToStepDown(c17, false, 0);
    for (bool reset : {true, false}) {
        OwnerEnhance e;
        e.in.baseMs = 20.889; e.in.blitMs = 1.07;
        PushSmoothCardStall card;
        std::int64_t arrival = 5000000000; std::uint64_t number = 100;
        CHECK(!card.pair(arrival, number, arrival + 12000, 333333));
        if (reset) card.reset();
        arrival += 27 * 333333; number += 27;
        int n = 0;
        while (e.mode.applied() != 2u && n < 400) {
            ++n;
            arrival += 333333; ++number;
            e.in.now100ns = arrival + 12000 - 333333;
            const bool stall = card.pair(arrival, number, arrival + 12000, 333333);
            CHECK(!stall);
            e.pair(11.8, n % 5 == 0, stall);
        }
        CHECK(n <= reference + 2);
    }
}

TEST(smooth_mode_quiet_ticks_restart_the_calm_run_for_a_step_up) {
    using namespace smooth_tests;
    // Review 1 S5: undecided seconds must not count as "room at the level above". After a real step down, a capture
    // stall every 3 s keeps restarting the 5 s calm run: no step up while that lasts; without stalls it comes.
    PushSmoothConfig c17q; c17q.stallQuiet100ns = 0;
    OwnerEnhance e(c17q, true);                    // quiet off for the step down itself
    e.run(10.0, 10.5, 4.35);
    e.in.baseMs = 19.3;
    for (int i = 0; i < 45; ++i) e.pair(21.0, i % 3 == 0, false);
    CHECK(e.mode.applied() == 2u);
    OwnerEnhance q;                                // the same with the quiet rule on, stepped down by a long overload
    q.in.baseMs = 30.0;
    q.run(3.0, 10.5, 4.35);
    CHECK(q.mode.applied() == 2u);
    q.in.baseMs = 11.7;
    for (int second = 0; second < 30; ++second)
        for (int i = 0; i < 30; ++i) q.pair(4.35, false, second % 3 == 0 && i == 0);
    CHECK(q.mode.applied() == 2u && q.mode.stepUps() == 0u);
    q.run(8.0, 10.5, 4.35);
    CHECK(q.mode.applied() == 3u && q.mode.stepUps() == 1u);
}

// Package 20 (stream "s15-time"): the config PushSmoothHook uses since Package 20 holds a step down for a minute before any
// step up (his 00:57 episode of 3 Dec: 3X -> 2X -> 3X -> 2X within 40 s, each change a 46-91 ms gap); Package 19's default
// (10 s) stays the struct's default and the rollback's.
TEST(smooth_mode_package20_holds_a_step_down_for_a_minute){
    using namespace smooth_tests;
    PushSmoothConfig c;
    c.upLockout100ns = PushSmoothConfig::kPackage20UpLockout100ns;
    CHECK(PushSmoothConfig{}.upLockout100ns == 100000000 && c.upLockout100ns == 600000000);
    PushSmoothnessMode mode(c);
    PushSmoothInput in;
    in.targetFps = 180; in.contentFps = 60; in.refreshHz = 180; in.ceiling = 6; in.offered = vfgMask();
    PushSmoothCostModel costs = perFrame(6.5);
    in.baseMs = 4.0; in.costs = &costs; in.now100ns = 1000000000;
    mode.update(in);
    for (int i = 0; i < 8; ++i) { in.now100ns += 2500000; mode.update(in); }
    CHECK(mode.applied() == 2u);
    // Headroom returns at once: no step up for a minute after the step down, then one.
    costs = perFrame(2.0);
    const std::int64_t downAt = in.now100ns;
    unsigned seen = 2;
    while (in.now100ns - downAt < 585000000) { in.now100ns += 2500000; seen = mode.update(in).multiplier; CHECK(seen == 2u); }
    for (int i = 0; i < 80 && seen == 2u; ++i) { in.now100ns += 2500000; seen = mode.update(in).multiplier; }
    CHECK(seen == 3u && mode.stepUps() == 1u);
}
