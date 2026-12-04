// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "lagfix" (the owner's capture-card scope): the content cadence of a 30 FPS game seen through a 60 Hz capture
// card (veyra/engine/ContentDedup.h, setLegacyCadence). Made-up picture sequences; nothing here is a measurement.
#include "veyra/engine/ContentDedup.h"
#include "veyra/engine/PushWidePair.h"
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

namespace dedup_cadence_tests {
using Pictures = std::function<std::uint64_t(int)>;
// Content times of the kept samples: n samples, transport period tr (100 ns).
inline std::vector<std::int64_t> content(bool legacy, int n, std::int64_t tr, const Pictures& picture) {
    veyra::engine::ContentDedup d;
    d.setLegacyCadence(legacy);
    std::vector<std::int64_t> out;
    for (int i = 0; i < n; ++i) {
        const std::uint64_t p = picture(i);
        const auto decision = d.observe(&p, std::int64_t(i) * tr + 1000000, tr, i == 0);
        if (decision.keep) out.push_back(decision.contentPts);
    }
    return out;
}
// Steps where a content interval differs from the one before by more than 1 ms: what frame generation turns into
// uneven pair spans.
inline int unevenSteps(const std::vector<std::int64_t>& c) {
    int n = 0;
    for (std::size_t k = 2; k < c.size(); ++k)
        if (std::llabs((c[k] - c[k - 1]) - (c[k - 1] - c[k - 2])) > 10000) ++n;
    return n;
}
// A game frame every gameMs, sampled every trMs: the newest frame at each sample.
inline Pictures game(double gameMs, double trMs) {
    return [=](int i) { return std::uint64_t(std::floor(double(i) * trMs / gameMs + 1e-9)) + 1; };
}
constexpr double kT60 = 16.6833;
constexpr std::int64_t kTr60 = 166833;
}  // namespace dedup_cadence_tests

TEST(dedup_cadence_steady_rates_are_unchanged) {
    using namespace dedup_cadence_tests;
    // Every steady rate: the repairs never fire, the content times are the same to the 100 ns.
    for (const double g : {33.3667, 25.0, 22.22, 41.67, 50.0, 16.6833, 33.3}) CHECK(content(true, 1200, kTr60, game(g, kT60)) == content(false, 1200, kTr60, game(g, kT60)));
    CHECK(content(true, 1200, 83417, game(33.3667, 8.3417)) == content(false, 1200, 83417, game(33.3667, 8.3417)));   // 30 in 120 Hz
    // A 2,2,2,1,3 paced 30 FPS game and a game frame dropped every 2 s.
    const Pictures paced = [](int i) { static const int pattern[] = {2, 2, 2, 1, 3}; int k = 0, c = 0; while (c + pattern[k % 5] <= i) c += pattern[k++ % 5]; return std::uint64_t(k + 1); };
    CHECK(content(true, 1200, kTr60, paced) == content(false, 1200, kTr60, paced));
    const Pictures dropped = [](int i) { const int f = i / 2; return std::uint64_t(f - f / 60 + 1); };
    CHECK(content(true, 1200, kTr60, dropped) == content(false, 1200, kTr60, dropped));
}

TEST(dedup_cadence_a_falling_rate_relearns_in_three_pictures) {
    using namespace dedup_cadence_tests;
    // A 60 FPS menu, then the 30 FPS game: the old cadence placed every second picture one sample early for ~1.5 s.
    const Pictures menuThenGame = [](int i) { return std::uint64_t(i < 300 ? i + 1 : 300 + (i - 300) / 2 + 1); };
    CHECK(unevenSteps(content(true, 1200, kTr60, menuThenGame)) > 20);    // the defect (legacy)
    CHECK(unevenSteps(content(false, 1200, kTr60, menuThenGame)) <= 2);   // one switch: two steps
    const Pictures thirtyThenTwenty = [](int i) { return i < 300 ? std::uint64_t(i / 2 + 1) : std::uint64_t(150 + int(std::floor(double(i - 300) * kT60 / 50.0)) + 1); };
    CHECK(unevenSteps(content(true, 1200, kTr60, thirtyThenTwenty)) > 20);
    CHECK(unevenSteps(content(false, 1200, kTr60, thirtyThenTwenty)) <= 2);
}

TEST(dedup_cadence_restarts_cleanly_after_a_still_picture) {
    using namespace dedup_cadence_tests;
    // 30 FPS, 3 s of a still picture (held on the cadence), 30 FPS again: the fit restarted from the held sample and
    // drifted content times earlier; now the intervals after the restart are exactly the game's.
    const Pictures pause = [](int i) { return std::uint64_t(i < 200 ? i / 2 + 1 : i < 380 ? 100 : 100 + (i - 380) / 2 + 1); };
    const auto legacy = content(true, 1200, kTr60, pause), now = content(false, 1200, kTr60, pause);
    CHECK(unevenSteps(now) < unevenSteps(legacy));
    for (std::size_t k = now.size() - 200; k < now.size(); ++k) CHECK(std::llabs((now[k] - now[k - 1]) - 333667) <= 2);
}

// Package 20 (stream "s15-time"): a 30 FPS game on a 30 Hz card (his setting) that repeats pictures when it hitches. The
// presentation anchor follows (content time - sample time) of every kept picture (LiveArrivalSmoother::contentAnchor), so a
// change of that offset moves the schedule; Package 19 dated the picture after a repeat a whole sample early and kept the clock
// there (+-33 ms on the line, pairs admitted with deadlines already past). Made-up picture sequences.
namespace dedup_repeat_tests {
struct Steps { int kept = 0, steps = 0, early = 0; double worstEarlyMs = 0; };
// repeatAt(i): the sample i shows the previous picture again.
inline Steps run(bool legacy, int n, const std::function<bool(int)>& repeatAt) {
    veyra::engine::ContentDedup d;
    d.setLegacyRepeat(legacy);
    const std::int64_t tr = 333333;   // a 30.00 Hz card
    std::uint64_t picture = 1;
    Steps r;
    bool haveOffset = false;
    std::int64_t lastOffset = 0;
    for (int i = 0; i < n; ++i) {
        if (i > 0 && !repeatAt(i)) ++picture;
        const std::int64_t pts = std::int64_t(i) * tr + 1000000;
        const auto decision = d.observe(&picture, pts, tr, i == 0);
        if (!decision.keep) continue;
        ++r.kept;
        const std::int64_t offset = decision.contentPts - pts;
        if (offset < -10000) { ++r.early; r.worstEarlyMs = std::max(r.worstEarlyMs, double(-offset) / 1e4); }
        if (haveOffset && std::llabs(offset - lastOffset) > 50000) ++r.steps;   // the anchor moved by more than 5 ms
        lastOffset = offset;
        haveOffset = true;
    }
    return r;
}
}  // namespace dedup_repeat_tests

TEST(dedup_repeat_a_game_hitch_keeps_the_content_clock_on_its_samples) {
    using dedup_repeat_tests::run;
    // One repeat every 30, 10, 4 and 2 samples (1, 3, 7.5 and 15 per second): Package 19 moves the clock a whole sample early
    // and keeps it there; now no picture is dated early and the anchor does not move.
    for (const int every : {30, 10, 4, 2}) {
        const auto old = run(true, 300, [every](int i) { return i % every == 0; });
        const auto now = run(false, 300, [every](int i) { return i % every == 0; });
        std::printf("SIMULATED repeat every %d samples: Package 19 early %d of %d (worst %.1f ms), steps %d; now early %d (worst %.1f ms), steps %d\n",
                    every, old.early, old.kept, old.worstEarlyMs, old.steps, now.early, now.worstEarlyMs, now.steps);
        CHECK(old.early > old.kept / 2 && old.worstEarlyMs > 20.0);
        CHECK(now.kept == old.kept);           // the same pictures kept: only their times change
        CHECK(now.early <= 3 && now.steps <= old.steps);
    }
    // His 02:00:23-29 shape: 30 FPS, then 3 s at 15 FPS (every other sample repeats), then 30 FPS again, with single hitches
    // before and after. Every kept picture is still kept; the anchor moves at most a few times (the 15 FPS phase is relearnt
    // once each way) instead of at every hitch.
    const auto shape = [](int i) { return (i >= 300 && i < 390 && i % 2 == 0) || (i < 300 && i % 37 == 0) || (i >= 390 && i % 23 == 0); };
    const auto old = run(true, 600, shape), now = run(false, 600, shape);
    std::printf("SIMULATED 30 -> 15 -> 30 FPS with hitches: Package 19 early %d of %d, steps %d; now early %d, steps %d\n", old.early, old.kept,
                old.steps, now.early, now.steps);
    CHECK(now.kept == old.kept);
    CHECK(now.steps * 2 < old.steps || now.steps <= 4);
    CHECK(now.early < old.early / 2);
}

TEST(dedup_repeat_lower_content_rates_than_the_card_are_unchanged) {
    // 30 FPS and 40 FPS behind a 60 Hz card: the repeats are the cadence, not hitches; content times as in Package 19.
    using namespace dedup_cadence_tests;
    for (const double gameMs : {33.3667, 25.025}) {
        const auto picture = game(gameMs, kT60);
        veyra::engine::ContentDedup a, b;
        a.setLegacyRepeat(true);
        for (int i = 0; i < 240; ++i) {
            const std::uint64_t p = picture(i);
            const auto x = a.observe(&p, std::int64_t(i) * kTr60 + 1000000, kTr60, i == 0);
            const auto y = b.observe(&p, std::int64_t(i) * kTr60 + 1000000, kTr60, i == 0);
            CHECK(x.keep == y.keep);
            if (x.keep) CHECK(x.contentPts == y.contentPts);
        }
        CHECK(b.stats().skippedByGame == 0);
    }
}

// Package 20 (stream "s15-time", round 3, engine/PushWidePair.h): the pair across a frame the game skipped.
TEST(dedup_repeat_names_the_regular_period_for_the_picture_after_a_game_skip) {
    veyra::engine::ContentDedup d;
    const std::int64_t tr = 333333;   // a 30.00 Hz card
    std::uint64_t picture = 1;
    int named = 0, wide = 0;
    for (int i = 0; i < 120; ++i) {
        const bool repeat = i > 0 && i % 5 == 0;
        if (i > 0 && !repeat) ++picture;
        const auto decision = d.observe(&picture, std::int64_t(i) * tr + 1000000, tr, i == 0);
        if (!decision.keep) continue;
        if (decision.regularInterval) {
            ++named;
            CHECK(decision.regularInterval == tr);
            CHECK(decision.interval >= 2 * tr - 1000);   // the pair spans the skipped sample
            if (veyra::engine::PushWidePair::wide(decision.contentPts - decision.interval, decision.contentPts, decision.regularInterval)) ++wide;
        } else {
            CHECK(i % 5 != 1 || i < 10);   // a regular picture names nothing (the ones after a repeat do, after the start)
        }
    }
    CHECK(named >= 20 && wide == named);
    // Restored (Package 19's dating): nothing named.
    veyra::engine::ContentDedup old;
    old.setLegacyRepeat(true);
    picture = 1;
    for (int i = 0; i < 60; ++i) {
        if (i > 0 && i % 5 != 0) ++picture;
        CHECK(old.observe(&picture, std::int64_t(i) * tr + 1000000, tr, i == 0).regularInterval == 0);
    }
}

TEST(wide_pair_goes_out_on_a_one_period_pairs_slots) {
    using veyra::engine::PushWidePair;
    // pipeline::FrameBatch::interpolate (the graph's content times of a pair's generated frames), here without the graph headers.
    const auto interpolate = [](std::int64_t a0, std::int64_t b0, std::int64_t j, std::int64_t n) {
        const std::int64_t span = b0 - a0;
        return a0 + (span / n) * j + ((span % n) * j + n / 2) / n;
    };
    const std::int64_t t = 333333, a = 5000000, b = a + 2 * t;   // the game skipped one frame: two periods
    CHECK(PushWidePair::wide(a, b, t) && PushWidePair::wide(a, a + 3 * t / 2, t));
    CHECK(!PushWidePair::wide(a, a + t, t) && !PushWidePair::wide(a, b, 0) && !PushWidePair::wide(b, a, t));
    for (const std::int64_t m : {2, 3, 4}) {
        std::int64_t previous = a;
        for (std::int64_t j = 1; j < m; ++j) {
            const auto pts = interpolate(a, b, j, m);
            const auto slot = PushWidePair::retimed(pts, a, b, t);
            // A normal pair's slot j (B - (M - j) T / M), within 1 (100 ns rounding), in order, before B.
            CHECK(std::llabs(slot - interpolate(b - t, b, j, m)) <= 1);
            CHECK(slot > previous && slot < b);
            previous = slot;
        }
    }
    // Not wide, or not between A and B: unchanged.
    CHECK(PushWidePair::retimed(a + t / 3, a, a + t, t) == a + t / 3);
    CHECK(PushWidePair::retimed(b, a, b, t) == b && PushWidePair::retimed(a, a, b, t) == a);
}
