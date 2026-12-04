// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19, stream "s14-present": the hold on a composed fixed refresh (engine/PushComposedHold.h, B1) and the capture
// card's deadline-margin cap (LivePairLatency.h LiveDeadlineMargin, B2) with its counterfactual counter in [cadence].
#include "veyra/engine/PushComposedHold.h"
#include "veyra/engine/LivePairLatency.h"
#include "veyra/engine/PushOnScreenCadence.h"
#include "veyra/engine/SlipstreamSettings.h"
#include <cmath>
#include <string>

namespace composed_hold_tests {
using veyra::engine::PushComposedHold;
using veyra::engine::PushComposedHoldReading;
using veyra::engine::PushComposedHoldWindow;
inline constexpr double kPanel = 1e7 / 179.952;   // 100 ns
// His composed seconds of Package 18: 179.952 Hz, 3X of 29.96 FPS.
inline PushComposedHoldReading composed() {
    PushComposedHoldReading r;
    r.switchOn = true; r.vsync = true;
    r.period100ns = kPanel; r.nominalPeriod100ns = kPanel; r.outputInterval100ns = 1e7 / 29.96 / 3;
    return r;
}
// A [cadence] window; his composed state of Package 18: readout about 34.1 ms, Present-to-screen P50 11.5 ms.
inline PushComposedHoldWindow window(double evenMin, double evenMax, std::uint64_t waits = 0, double toScreen = 11.5, double readout = 34.1,
                                     std::uint64_t drops = 0, int k = 2) {
    PushComposedHoldWindow w;
    w.composedFixed = true; w.k = k; w.evenPctMin = evenMin; w.evenPctMax = evenMax; w.coveredPct = 90; w.waits = waits; w.drops = drops;
    w.toScreenP50Ms = toScreen; w.readoutMs = readout;
    return w;
}
// Ten seconds of Presents at 90 FPS with this k, foreground and cover flag, then the window's end.
inline bool tenSeconds(PushComposedHold& h, double& nowMs, int k, int foreground, const PushComposedHoldWindow& w, unsigned* lastSync = nullptr,
                       int covers = 1) {
    for (int i = 0; i < 900; ++i) {
        const unsigned sync = h.present(k, foreground, covers, nowMs);
        if (lastSync) *lastSync = sync;
        nowMs += 1000.0 / 90.0;
    }
    return h.window(w, nowMs);
}
// Enter, then kPairs baseline / trial pairs with these windows.
inline PushComposedHold through(const PushComposedHoldWindow& base, const PushComposedHoldWindow& trial, double& now) {
    PushComposedHold h;
    tenSeconds(h, now, base.k, 0, base);   // Off -> Baseline
    for (unsigned p = 0; p < PushComposedHold::kPairs && h.state() == PushComposedHold::State::Baseline; ++p) {
        tenSeconds(h, now, base.k, 0, base);    // baseline measured -> Trial
        tenSeconds(h, now, trial.k, 0, trial);  // trial judged -> Baseline again, Hold or Backoff
    }
    return h;
}
inline PushComposedHold through(const PushComposedHoldWindow& base, const PushComposedHoldWindow& trial) {
    double now = 1000.0;
    return through(base, trial, now);
}
}  // namespace composed_hold_tests

TEST(composed_hold_is_off_by_default_and_on_only_with_its_test_line) {
    // Re-check 1 N1 (3 Dec): off unless VEYRA_TEST_RP_COMPOSED_HOLD=1 (environment or slipstream.ini), never under the rollback.
    using veyra::engine::pushComposedHoldEnabled;
    CHECK(!pushComposedHoldEnabled(false, false) && pushComposedHoldEnabled(true, false) && !pushComposedHoldEnabled(true, true) &&
          !pushComposedHoldEnabled(false, true));
    CHECK(std::string(veyra::engine::kPushComposedHoldTestLine) == "VEYRA_TEST_RP_COMPOSED_HOLD");
    CHECK(veyra::engine::slipstreamFileMayApply("VEYRA_TEST_RP_COMPOSED_HOLD") && veyra::engine::slipstreamPresenceSwitch("VEYRA_TEST_RP_COMPOSED_HOLD"));
}

TEST(composed_hold_applies_only_on_a_composed_path_at_the_panels_own_fixed_refresh) {
    using namespace composed_hold_tests;
    using veyra::engine::pushComposedHoldRefreshes;
    CHECK(pushComposedHoldRefreshes(composed()) == 2);   // 90 FPS on 179.952 Hz: two refreshes per frame
    auto r = composed();
    r.outputInterval100ns = 1e7 / 29.96 / 2;   // 2X: 60 FPS, three refreshes
    CHECK(pushComposedHoldRefreshes(r) == 3);
    r.outputInterval100ns = 1e7 / 120.0;       // 120 FPS on 180 Hz: 1.5 refreshes, no even hold exists
    CHECK(pushComposedHoldRefreshes(r) == 0);
    r = composed();
    r.period100ns = 1e7 / 89.9;   // his focused seconds: the refresh follows the frames (VRR), period ~11 ms
    CHECK(pushComposedHoldRefreshes(r) == 0);
    r = composed(); r.period100ns = kPanel * 1.03;   // not the panel's own rate
    CHECK(pushComposedHoldRefreshes(r) == 0);
    for (const auto off : {&PushComposedHoldReading::clockStill, &PushComposedHoldReading::directFlip, &PushComposedHoldReading::driverVrr}) {
        r = composed(); r.*off = true;
        CHECK(pushComposedHoldRefreshes(r) == 0);
    }
    r = composed(); r.switchOn = false;   // VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD = 1
    CHECK(pushComposedHoldRefreshes(r) == 0);
    r = composed(); r.vsync = false;      // Automatic Present(0, 0) or tearing: nothing to hold
    CHECK(pushComposedHoldRefreshes(r) == 0);
    r = composed(); r.nominalPeriod100ns = 0;   // the panel's rate unknown
    CHECK(pushComposedHoldRefreshes(r) == 0);
}

TEST(composed_hold_needs_a_whole_window_two_measured_pairs_and_keeps_only_a_measured_gain) {
    using namespace composed_hold_tests;
    PushComposedHold h;
    double now = 1000.0;
    unsigned sync = 0;
    // Presents alone never start it: only a whole composed window does, and the next window is the baseline (sync 1).
    for (int i = 0; i < 2000; ++i) CHECK(h.present(2, 0, 1, now += 11.1) == 1u);
    CHECK(h.state() == PushComposedHold::State::Off);
    CHECK(tenSeconds(h, now, 2, 0, window(38.8, 61.1), &sync) && h.state() == PushComposedHold::State::Baseline && sync == 1u);
    // The baseline window (his Package 18 composed median 38.8..61.1): the trial starts, with sync interval 2 and the lock.
    CHECK(tenSeconds(h, now, 2, 0, window(38.8, 61.1), &sync) && h.state() == PushComposedHold::State::Trial && sync == 1u);
    CHECK(h.applying() && h.lock() && h.syncInterval() == 2u && h.present(2, 0, 1, now) == 2u);
    // First trial: 90..96 % even, the lock moves 2.8 ms from the readout to the way after the Present: measured again.
    CHECK(tenSeconds(h, now, 2, 0, window(90.0, 96.0, 1, 14.3, 31.3), &sync) && h.state() == PushComposedHold::State::Baseline && sync == 2u);
    CHECK(h.present(2, 0, 1, now) == 1u && h.kept() == 0u);   // no hold until every pair passed
    CHECK(tenSeconds(h, now, 2, 0, window(39.0, 61.0)) && h.state() == PushComposedHold::State::Trial);
    CHECK(tenSeconds(h, now, 2, 0, window(91.0, 95.0, 0, 14.2, 31.4)) && h.state() == PushComposedHold::State::Hold);
    CHECK(h.kept() == 1u && h.trials() == 2u && h.baseline().evenMid > 49.9 && h.baseline().evenMid < 50.1);
    // Holding windows that stay good change nothing.
    CHECK(!tenSeconds(h, now, 2, 0, window(91.0, 95.0, 2, 14.0, 31.5)) && h.state() == PushComposedHold::State::Hold);
    // A holding window that falls back near the baseline: off for a minute (the first backoff).
    CHECK(tenSeconds(h, now, 2, 0, window(45.0, 60.0, 2, 14.0, 31.5)) && h.state() == PushComposedHold::State::Backoff);
    CHECK(std::string(h.reason()) == "even-share-not-better" && h.backoffs() == 1u && h.present(2, 0, 1, now) == 1u);
    CHECK(std::abs(h.backoffUntilMs() - now - PushComposedHold::kBackoffFirstMs) < 1e-6);
    for (int w = 0; w < 5; ++w) tenSeconds(h, now, 2, 0, window(40.0, 60.0));
    CHECK(h.state() == PushComposedHold::State::Backoff);   // 50 s: still waiting
    tenSeconds(h, now, 2, 0, window(40.0, 60.0));
    CHECK(h.state() == PushComposedHold::State::Baseline && std::string(h.reason()) == "backoff-over");   // measured again
}

TEST(composed_hold_trial_refuses_no_gain_waits_drops_and_more_than_half_a_millisecond) {
    using namespace composed_hold_tests;
    const auto base = window(40.0, 60.0);   // 50 % mid, no waits or drops, 45.6 ms from the capture callback to the screen
    // Windows ignored the sync interval and the lock gave its ~65 % (his best phase bins): +15 points is kept ...
    CHECK(through(base, window(55.0, 75.0)).state() == PushComposedHold::State::Hold);
    // ... +8 points is not (less than kGainPoints).
    auto h = through(base, window(48.0, 68.0));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "even-share-not-better");
    // Even, but frames waited for display capacity: 3 more per window are allowed, 4 are not.
    CHECK(through(base, window(95.0, 99.0, 3)).state() == PushComposedHold::State::Hold);
    h = through(base, window(95.0, 99.0, 4));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "capacity-waits");
    // Drops are counted apart: 2 more are allowed, 5 are not (each one is a visible hitch).
    CHECK(through(base, window(95.0, 99.0, 0, 11.5, 34.1, 2)).state() == PushComposedHold::State::Hold);
    h = through(base, window(95.0, 99.0, 0, 11.5, 34.1, 5));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "capacity-drops");
    // T4: the whole way from the capture callback to the screen may grow by 0.5 ms, not 0.6.
    CHECK(through(base, window(95.0, 99.0, 0, 11.9, 34.1)).state() == PushComposedHold::State::Hold);
    h = through(base, window(95.0, 99.0, 0, 12.1, 34.1));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "capture-to-screen-longer");
    // One good trial does not keep it: the second pair at +0.6 ms backs off.
    PushComposedHold two;
    double now = 1000.0;
    tenSeconds(two, now, 2, 0, base);
    tenSeconds(two, now, 2, 0, base);
    tenSeconds(two, now, 2, 0, window(95.0, 99.0, 0, 11.6, 34.1));   // first pair: +0.1 ms
    tenSeconds(two, now, 2, 0, base);
    tenSeconds(two, now, 2, 0, window(95.0, 99.0, 0, 12.1, 34.1));   // second pair: +0.6 ms
    CHECK(two.state() == PushComposedHold::State::Backoff && two.kept() == 0u);
}
TEST(composed_hold_judges_the_whole_way_from_capture_to_screen) {
    using namespace composed_hold_tests;
    const auto base = window(48.0, 52.0, 0, 11.5, 34.1);   // 45.6 ms
    // The lock moves 3 ms from the readout to the way after the Present: nothing added, kept.
    auto h = through(base, window(93.0, 97.0, 0, 14.5, 31.1));
    CHECK(h.state() == PushComposedHold::State::Hold);
    CHECK(std::abs(h.baseline().totalMs() - 45.6) < 1e-9 && std::abs(h.trial().totalMs() - 45.6) < 1e-9);
    // The readout alone dropping is no gain: 5 ms less readout with 6.7 ms more after the Present (1.7 ms more in all) is
    // refused, although the readout looks 5 ms better.
    h = through(base, window(93.0, 97.0, 0, 18.2, 29.1));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "capture-to-screen-longer");
    // No readout in the trial window (not a live source): nothing can be judged: not measurable, backoff.
    h = through(base, window(93.0, 97.0, 0, 14.5, -1));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "trial-not-measurable");
    // No readout in the baseline: it is measured again (nothing was applied).
    PushComposedHold b;
    double now = 1000.0;
    for (int w = 0; w < 4; ++w) tenSeconds(b, now, 2, 0, window(48.0, 52.0, 0, 11.5, -1));
    CHECK(b.state() == PushComposedHold::State::Baseline && b.trials() == 0u && !b.applying());
    CHECK(PushComposedHold::Measure{}.totalMs() < 0);
}

TEST(composed_hold_ends_at_once_on_a_change_of_path_or_focus_and_backs_off_unless_he_changed_focus) {
    using namespace composed_hold_tests;
    const auto holding = [] { return through(window(40.0, 60.0), window(92.0, 96.0)); };
    auto h = holding();
    CHECK(h.state() == PushComposedHold::State::Hold);
    // He clicks PushFPS back to the front: the very next Present is back to sync interval 1 (the driver will flip
    // independently with VRR, where an interval above 1 must never be used); his action is no failure: no backoff.
    CHECK(h.present(2, 1, 1, 1e6) == 1u && h.state() == PushComposedHold::State::Off && std::string(h.reason()) == "foreground-changed");
    CHECK(h.backoffs() == 0u);
    // Three Presents whose reading does not qualify (the refresh started to follow the frames): off at the third, with a
    // backoff (review 1 M2: the hold may have caused it).
    h = holding();
    CHECK(h.present(0, 0, 1, 1e6) == 2u && h.present(0, 0, 1, 1e6) == 2u);
    CHECK(h.present(0, 0, 1, 1e6) == 1u && h.state() == PushComposedHold::State::Backoff && h.backoffs() == 1u);
    // ... but single readings in between keep it (one odd reading is noise).
    h = holding();
    for (int i = 0; i < 50; ++i) CHECK(h.present(i % 3 == 0 ? 0 : 2, 0, 1, 1e6) == 2u);
    // A whole window that is not composed at the panel's rate: off, with a backoff.
    h = holding();
    auto vrr = window(99.0, 99.9);
    vrr.composedFixed = false;
    CHECK(h.window(vrr, 2e6) && h.state() == PushComposedHold::State::Backoff && h.present(2, 0, 1, 2e6) == 1u);
    // Three Presents that do not qualify during a TRIAL: backoff too (review 1 M2 check).
    PushComposedHold t;
    double now = 1000.0;
    tenSeconds(t, now, 2, 0, window(40.0, 60.0));
    tenSeconds(t, now, 2, 0, window(40.0, 60.0));
    CHECK(t.state() == PushComposedHold::State::Trial);
    for (int i = 0; i < 3; ++i) t.present(0, 0, 1, now);
    CHECK(t.state() == PushComposedHold::State::Backoff && !t.applying());
    for (int w = 0; w < 5; ++w) tenSeconds(t, now, 2, 0, window(40.0, 60.0));
    CHECK(t.state() == PushComposedHold::State::Backoff);   // not before kBackoffFirstMs
}

TEST(composed_hold_leaves_at_once_when_the_refreshes_per_frame_change_and_tries_again_later) {
    using namespace composed_hold_tests;
    // 2X on 180 Hz: k = 3, kept.
    double now = 1000.0;
    auto h = through(window(40.0, 60.0, 0, 11.5, 34.1, 0, 3), window(92.0, 96.0, 0, 11.5, 34.1, 0, 3), now);
    CHECK(h.state() == PushComposedHold::State::Hold && h.syncInterval() == 3u);
    // Smoothness Mode (or the adaptive multiplier) goes to 3X: k = 2. The very next Present no longer asks for 3 vblanks.
    CHECK(h.present(2, 0, 1, now) == 1u && h.state() == PushComposedHold::State::Backoff);
    CHECK(std::string(h.reason()) == "refreshes-per-frame-changed");
    // Back to 2X: still backing off, sync interval 1 ...
    for (int i = 0; i < 100; ++i) CHECK(h.present(3, 0, 1, now += 11.1) == 1u);
    // ... and tried again from a new baseline at the new k after the backoff.
    for (int w = 0; w < 7 && h.state() == PushComposedHold::State::Backoff; ++w) tenSeconds(h, now, 3, 0, window(40.0, 60.0, 0, 11.5, 34.1, 0, 3));
    CHECK(h.state() == PushComposedHold::State::Baseline);
    CHECK(tenSeconds(h, now, 3, 0, window(40.0, 60.0, 0, 11.5, 34.1, 0, 3)) && h.state() == PushComposedHold::State::Trial && h.syncInterval() == 3u);
    // A change of k during a baseline (nothing applied): off, no backoff.
    PushComposedHold b;
    now = 1000.0;
    tenSeconds(b, now, 2, 0, window(40.0, 60.0));
    CHECK(b.state() == PushComposedHold::State::Baseline && b.present(3, 0, 1, now) == 1u && b.state() == PushComposedHold::State::Off);
    CHECK(b.backoffs() == 0u);
}

TEST(composed_hold_backs_off_longer_each_time_and_never_flaps_on_unmeasurable_trials) {
    using namespace composed_hold_tests;
    // Review 1 M2: 60 windows (10 minutes) in which every trial window covers only 30 % of its frames (the hold itself may
    // make it so). Package 19 before the review: 30 trials, the hold applied in 29 windows. Now: 1, 2, 4, 8 minutes apart.
    PushComposedHold h;
    double now = 1000.0;
    unsigned applied = 0;
    for (int w = 0; w < 60; ++w) {
        auto win = window(40.0, 60.0);
        if (h.state() == PushComposedHold::State::Trial) win.coveredPct = 30;
        if (h.applying()) ++applied;
        tenSeconds(h, now, 2, 0, win);
    }
    CHECK(h.trials() <= 4u && h.trials() >= 3u && applied == h.trials() && h.backoffs() == h.trials() && h.kept() == 0u);
    // The waits grow to 15 minutes and stay there.
    PushComposedHold g;
    now = 0.0;
    double last = 0;
    for (int i = 0; i < 8; ++i) {
        for (int w = 0; w < 200 && g.state() != PushComposedHold::State::Trial; ++w) tenSeconds(g, now, 2, 0, window(40.0, 60.0));
        CHECK(g.state() == PushComposedHold::State::Trial);
        auto bad = window(40.0, 60.0);
        bad.coveredPct = 10;
        tenSeconds(g, now, 2, 0, bad);
        last = g.backoffUntilMs() - now;
        const double want = i == 0 ? 60000.0 : i == 1 ? 120000.0 : i == 2 ? 240000.0 : i == 3 ? 480000.0 : 900000.0;
        CHECK(std::abs(last - want) < 1e-6);
    }
    CHECK(std::abs(last - PushComposedHold::kBackoffMaxMs) < 1e-6);
}

TEST(composed_hold_enters_only_with_evidence_that_windows_composes) {
    using namespace composed_hold_tests;
    // Review 1 S3: focused and covering the monitor at a fixed refresh may be independent flip: k = 2 alone never enters.
    PushComposedHold h;
    double now = 1000.0;
    for (int w = 0; w < 6; ++w) tenSeconds(h, now, 2, 1, window(40.0, 60.0), nullptr, 1);
    CHECK(h.state() == PushComposedHold::State::Off && h.trials() == 0u);
    // His windowed minute (focused, not covering the monitor): composed, it may enter.
    PushComposedHold windowed;
    now = 1000.0;
    tenSeconds(windowed, now, 2, 1, window(40.0, 60.0), nullptr, 0);
    CHECK(windowed.state() == PushComposedHold::State::Baseline);
    // Unknown flags (-1): no evidence, no entry.
    PushComposedHold unknown;
    now = 1000.0;
    tenSeconds(unknown, now, 2, -1, window(40.0, 60.0), nullptr, -1);
    CHECK(unknown.state() == PushComposedHold::State::Off);
}

TEST(composed_hold_judges_only_whole_windows_of_one_state) {
    using namespace composed_hold_tests;
    PushComposedHold h;
    double now = 1000.0;
    tenSeconds(h, now, 2, 0, window(40.0, 60.0));   // Off -> Baseline
    // The baseline window is interrupted (readings that leave, then a new whole window): not used as the baseline.
    for (int i = 0; i < 3; ++i) h.present(0, 0, 1, now);
    CHECK(h.state() == PushComposedHold::State::Off && h.backoffs() == 0u);
    CHECK(tenSeconds(h, now, 2, 0, window(40.0, 60.0)) && h.state() == PushComposedHold::State::Baseline);
    // A baseline window that covers too few frames measures again.
    auto thin = window(10.0, 90.0);
    thin.coveredPct = 30;
    CHECK(!tenSeconds(h, now, 2, 0, thin) && h.state() == PushComposedHold::State::Baseline);
    CHECK(tenSeconds(h, now, 2, 0, window(40.0, 60.0)) && h.state() == PushComposedHold::State::Trial);
    // A leave while in backoff keeps the backoff's time (no new trial before it is over).
    PushComposedHold b;
    now = 1000.0;
    tenSeconds(b, now, 2, 0, window(40.0, 60.0));
    tenSeconds(b, now, 2, 0, window(40.0, 60.0));
    tenSeconds(b, now, 2, 0, window(41.0, 61.0));   // no gain
    CHECK(b.state() == PushComposedHold::State::Backoff);
    for (int i = 0; i < 5; ++i) b.present(0, 0, 1, now);
    CHECK(b.state() == PushComposedHold::State::Backoff && b.present(2, 0, 1, now) == 1u);
    CHECK(b.present(2, 1, 1, now) == 1u && b.state() == PushComposedHold::State::Backoff);   // a focus change keeps it too
}

TEST(deadline_margin_cap_package19_and_the_counter_of_the_old_cap) {
    using veyra::engine::LiveDeadlineMargin;
    // Review 1 M4: Package 18's 1 ms is the default for every source; 1.5 ms only for a capture card with the test line
    // VEYRA_TEST_RP_DEADLINE_MARGIN_15, and never under the rollback part.
    CHECK(LiveDeadlineMargin::capFor(true, false, false) == LiveDeadlineMargin::kMax100ns);
    CHECK(LiveDeadlineMargin::capFor(false, false, false) == LiveDeadlineMargin::kMax100ns);
    CHECK(LiveDeadlineMargin::capFor(false, true, false) == LiveDeadlineMargin::kMax100ns);   // a stream or a screen: never
    CHECK(LiveDeadlineMargin::capFor(true, true, false) == LiveDeadlineMargin::kMaxPackage19_100ns);
    CHECK(LiveDeadlineMargin::capFor(true, true, true) == LiveDeadlineMargin::kMax100ns);
    CHECK(veyra::engine::slipstreamFileMayApply("VEYRA_TEST_RP_DEADLINE_MARGIN_15") &&
          veyra::engine::slipstreamPresenceSwitch("VEYRA_TEST_RP_DEADLINE_MARGIN_15"));
    // His first generated frames: 9.3 % about 1.5 ms later than the slack the margin leaves, the rest on time.
    const auto settle = [](LiveDeadlineMargin& m) {
        int64_t now = 100000000;
        for (int i = 0; i < 2000; ++i) {
            now += 111111;
            const int64_t extra = m.extra(), deadline = now + 50000;
            const int64_t ready = i % 11 == 0 ? deadline - extra + 15000 : deadline - extra - 20000;
            m.observe(now, deadline, ready, extra);
        }
        return m.extra();
    };
    LiveDeadlineMargin p18;
    CHECK(settle(p18) == LiveDeadlineMargin::kMax100ns);   // Package 18: pinned at 1 ms
    LiveDeadlineMargin p19;
    p19.setCap(LiveDeadlineMargin::kMaxPackage19_100ns);
    CHECK(settle(p19) == LiveDeadlineMargin::kMaxPackage19_100ns);   // the card's new cap, reached only because frames are late
    p19.reset();
    CHECK(p19.cap() == LiveDeadlineMargin::kMaxPackage19_100ns && p19.extra() == LiveDeadlineMargin::kStart100ns);   // reset keeps the cap
    // Frames on time never raise it: it stays near the guard whatever the cap.
    LiveDeadlineMargin calm;
    calm.setCap(LiveDeadlineMargin::kMaxPackage19_100ns);
    int64_t now = 100000000;
    for (int i = 0; i < 2000; ++i) { now += 111111; const int64_t extra = calm.extra(), deadline = now + 50000; calm.observe(now, deadline, deadline - extra - 20000, extra); }
    CHECK(calm.extra() < 2000);
    // setCap clamps and pulls the margin down with it.
    LiveDeadlineMargin c;
    c.setCap(40000);
    CHECK(c.cap() == 20000);
    c.setCap(1000);
    CHECK(c.extra() == 1000);
    // [cadence] lateOver1msAtOtherCap. With the 1.5 ms test line (margin 0.5 ms above Package 18's cap), a frame 0.6 ms
    // late now would have been 1.1 ms late at 1 ms; 0.4 ms would have been 0.9 (not counted); the later of Present and
    // readiness counts. With the default 1 ms and the margin at its cap (shift -0.5): 1.6 ms late counts, 1.4 does not.
    veyra::engine::PushOnScreenCadence cad;
    cad.presented(1, true, 1000.0, 999.0, 1000.0 / 179.952);
    cad.lateAtOldCap(0.6, -1, 0.5);
    cad.lateAtOldCap(0.4, -1, 0.5);
    cad.lateAtOldCap(0.1, 0.7, 0.5);
    cad.lateAtOldCap(-3.0, -2.0, 0.0);
    cad.lateAtOldCap(1.2, -1, 0.0);
    cad.lateAtOldCap(1.6, -1, -0.5);
    cad.lateAtOldCap(1.4, -1, -0.5);
    const auto s = cad.take(11000.0);
    CHECK(s.lateAtCap1 == 4u);
    veyra::engine::PushCadenceContext ctx;
    ctx.hold = "trial"; ctx.holdSync = 2; ctx.holdTrials = 1;
    const auto line = veyra::engine::formatPushCadence(s, ctx);
    CHECK(line.find(" hold=trial holdSync=2 holdTrials=1 holdKept=0 holdBackoffs=0 lateOver1msAtOtherCap=4 otherCapMs=1.5 ") != std::string::npos);
}

// Package 20 (stream "s15-time"): the per-frame delay ([cadence] frameDelayMeanMs) judges the trial when both windows have it;
// the whole-way readout, which the scene moves by more than 0.5 ms between windows, then decides nothing.
TEST(composed_hold_judges_the_per_frame_delay_when_both_windows_have_it) {
    using namespace composed_hold_tests;
    const auto with = [](PushComposedHoldWindow w, double frameDelayMs) { w.frameDelayMs = frameDelayMs; return w; };
    const auto base = with(window(48.0, 52.0, 0, 11.5, 34.1), 8.0);
    // +0.3 ms per frame, the scene 3 ms heavier on the readout: kept (the scene is not the hold's).
    auto h = through(base, with(window(93.0, 97.0, 0, 11.5, 37.1), 8.3));
    CHECK(h.state() == PushComposedHold::State::Hold);
    CHECK(std::abs(h.baseline().frameDelayMs - 8.0) < 1e-9 && std::abs(h.trial().frameDelayMs - 8.3) < 1e-9);
    // +1.0 ms per frame (a refresh added to some frames) with the same whole way: refused.
    h = through(base, with(window(93.0, 97.0, 0, 11.5, 34.1), 9.0));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "frame-delay-longer");
    // Negative delays are measures too (frames shown before their deadline).
    h = through(with(window(48.0, 52.0), -1.0), with(window(93.0, 97.0), -0.8));
    CHECK(h.state() == PushComposedHold::State::Hold);
    // Only the trial has the per-frame delay and no whole way: the two windows cannot be compared: backoff.
    h = through(window(48.0, 52.0, 0, 11.5, 34.1), with(window(93.0, 97.0, 0, 11.5, -1), 8.3));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "not-comparable");
    // Neither measure in the trial: not measurable, as in Package 19.
    h = through(base, window(93.0, 97.0, 0, -1, -1));
    CHECK(h.state() == PushComposedHold::State::Backoff && std::string(h.reason()) == "trial-not-measurable");
    // A baseline with only the per-frame delay is measured (Package 19 measured it again for ever).
    h = through(with(window(48.0, 52.0, 0, -1, -1), 8.0), with(window(93.0, 97.0, 0, -1, -1), 8.2));
    CHECK(h.state() == PushComposedHold::State::Hold);
    CHECK(!PushComposedHold::Measure{}.hasFrameDelay() && !PushComposedHold::Measure{}.measured());
}

// Package 20 (stream "s15-time", round 3): why the hold is not on by default on a composed path. SIMULATED on the desktop model
// of OnScreenCadenceTests.inc (fitted to his Package 16 phase bins: a compositor cut-off 0.3-3.0 ms before each vblank, a whole
// refresh late on 12 % of them; not Windows) with what the hold changes: sync interval 2 (a frame is never shown before two
// vblanks after the previous one) and the lock 0.3 ms after a vblank; max frame latency 1 (a Present waits until the compositor
// took the previous frame; a generated frame that would wait more than 2 ms is dropped). The holds become even, but a frame shown
// late keeps every later frame late (sync interval 2 leaves no room to catch up a refresh), so frames are shown about half a
// refresh later on average: the +0.5 ms rule refuses every trial, and as a default the hold would only flip on for a trial
// after each backoff. The lock alone (sync interval 1) evens part of the holds and shows frames earlier.
namespace composed_model {
struct Result { double evenPct = 0, delayMs = 0; };
inline Result run(double contentHz, std::int64_t syncInterval, bool lock, double seconds) {
    onscreen_tests::Desktop desk;
    onscreen_tests::Lcg jitter{77};
    const double interval = 1000.0 / contentHz / 3.0;
    std::int64_t previous = -1000;
    double retire = -1e9, delaySum = 0;
    std::vector<std::int64_t> shown;
    const auto frames = std::size_t(seconds * 1000.0 / interval);
    for (std::size_t i = 0; i < frames; ++i) {
        const double deadline = 5.0 + double(i) * interval;
        const bool generated = i % 3 != 2;
        double due = deadline;
        if (lock) {
            const auto last = std::int64_t(std::floor((deadline - desk.startMs) / desk.periodMs));
            due = desk.vblank(last) + 0.3;
            if (due > deadline) due = desk.vblank(last - 1) + 0.3;
        }
        const double u = jitter.next();
        double call = due + (u < 0.03 ? 1.0 + 1.5 * jitter.next() : 0.05 * jitter.next());
        if (generated && retire - call > 2.0) continue;   // dropped for display capacity
        call = std::max(call, retire);
        std::int64_t j = std::int64_t(std::floor((call - desk.startMs) / desk.periodMs)) + 1;
        for (;; ++j) {
            desk.ensure(j + 2);
            if (desk.vblank(j) - call >= desk.lead[std::size_t(j)]) break;
        }
        const std::int64_t at = std::max(j + 1 + std::int64_t(desk.late[std::size_t(j)]), previous + syncInterval);
        previous = at;
        retire = desk.vblank(at - 1);
        shown.push_back(at);
        delaySum += desk.vblank(at) - deadline;
    }
    Result r;
    std::size_t even = 0;
    for (std::size_t i = 1; i < shown.size(); ++i)
        if (shown[i] - shown[i - 1] == 2) ++even;
    r.evenPct = 100.0 * double(even) / double(shown.size() - 1);
    r.delayMs = delaySum / double(shown.size());
    return r;
}
}  // namespace composed_model

TEST(composed_hold_model_evens_the_holds_but_shows_every_frame_later) {
    using veyra::engine::PushComposedHold;
    for (double hz : {29.97, 30.0}) {
        const auto today = composed_model::run(hz, 1, false, 120.0), hold = composed_model::run(hz, 2, true, 120.0),
                   lock = composed_model::run(hz, 1, true, 120.0);
        std::printf("SIMULATED composed %.2f x3 on 179.952 Hz: even %.1f / %.1f / %.1f %%, frame delay %.2f / %.2f / %.2f ms (today / hold / lock alone)\n",
                    hz, today.evenPct, hold.evenPct, lock.evenPct, today.delayMs, hold.delayMs, lock.delayMs);
        CHECK(hold.evenPct > today.evenPct + 20.0);                                    // the holds are even ...
        CHECK(hold.delayMs > today.delayMs + 4.0 * PushComposedHold::kTotalSlackMs);   // ... every frame shown about half a refresh later
        CHECK(lock.evenPct > today.evenPct + 5.0 && lock.delayMs < today.delayMs);     // the lock alone: part of it, frames earlier
    }
}
