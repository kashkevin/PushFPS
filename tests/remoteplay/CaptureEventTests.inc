// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19, stream "s14-present" B4: a capture gap and its catch-up as one event (engine/PushCaptureEvent.h), and the
// smoother's one-move restart after it (LivePresentationTiming.h LiveArrivalSmoother::reseat).
#include "veyra/engine/PushCaptureEvent.h"
#include "veyra/engine/LivePresentationTiming.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace capture_event_tests {
using veyra::engine::PushCaptureEvent;
inline constexpr std::int64_t T = 333383;   // 29.995 Hz in 100 ns (his card)
// His callbacks around the line: uniform 0..3.75 ms late (Package 18 callbackMinusAnchor), deterministic.
struct Card {
    std::uint64_t number = 1000, seed = 12345;
    std::int64_t pts = 0, line = 1000000000, last = 0;
    std::int64_t jitter() { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return std::int64_t((seed >> 33) % 37500); }
    // One callback on time (its device time one interval on).
    std::int64_t normal() { pts += T; line += T; ++number; return last = line + jitter(); }
};
// One on-time callback fed to the event (the callback is taken first: argument order is unspecified).
inline bool step(Card& card, PushCaptureEvent& e) {
    const std::int64_t c = card.normal();
    return e.pair(c, card.number, card.pts, T);
}
}  // namespace capture_event_tests

TEST(capture_event_his_gap_and_catch_up_is_one_event_until_the_arrivals_are_steady) {
    using namespace capture_event_tests;
    Card card;
    PushCaptureEvent e;
    for (int i = 0; i < 300; ++i) CHECK(!step(card, e));
    CHECK(e.events() == 0u);
    // His double gap (03:45:05): two callbacks 145 and 141 ms apart, device time one interval each; then the card delivers
    // the delayed frames every 29 ms until it is back on its line (no frame lost in this variant).
    std::int64_t at = card.last;
    card.pts += T; ++card.number; at += 1453000;
    CHECK(e.pair(at, card.number, card.pts, T) && e.inEvent());
    card.pts += T; ++card.number; at += 1408000;
    CHECK(e.pair(at, card.number, card.pts, T));
    card.line += 2 * T;   // the two late frames' own places on the line
    unsigned catchUp = 0;
    for (;;) {
        card.pts += T; ++card.number; card.line += T;
        const std::int64_t next = std::max(at + 290000, card.line + 20000);
        const bool fast = next == at + 290000;
        at = next;
        const bool in = e.pair(at, card.number, card.pts, T);
        if (!fast) break;
        ++catchUp;
        CHECK(in);   // the whole catch-up belongs to the event
    }
    CHECK(catchUp > 40u && catchUp < 70u);
    // Steady again: the event ends within kSteadyPairs + 1 pairs.
    card.last = at;
    unsigned more = 0;
    while (e.inEvent() && more < 30) { step(card, e); ++more; }
    CHECK(!e.inEvent() && more <= PushCaptureEvent::kSteadyPairs + 1);
    const auto& s = e.last();
    CHECK(e.events() == 1u && s.gaps == 2u && !s.timeout);
    CHECK(s.freezeMs > 280 && s.freezeMs < 290 && s.maxGapMs > 145 && s.maxGapMs < 146);
    CHECK(s.fastCallbacks + 2 >= catchUp && s.fastCallbacks <= catchUp + PushCaptureEvent::kSteadyPairs + 1);
    CHECK(s.offsetMoveMs > -5 && s.offsetMoveMs < 5);   // back on the line it had
    CHECK(s.pairs >= 2u + catchUp && s.pairs <= 3u + catchUp + more);
}

TEST(capture_event_frames_lost_for_good_move_the_line_once) {
    using namespace capture_event_tests;
    Card card;
    PushCaptureEvent e;
    for (int i = 0; i < 100; ++i) step(card, e);
    // One gap of 140 ms whose frames never come: the device time steps one interval, the callbacks go on from there.
    card.line += 1400000 - T;
    CHECK(step(card, e));
    unsigned pairs = 1;
    while (e.inEvent() && pairs < 40) { step(card, e); ++pairs; }
    CHECK(!e.inEvent() && pairs <= PushCaptureEvent::kSteadyPairs + 2);
    CHECK(e.last().gaps == 1u && e.last().offsetMoveMs > 101 && e.last().offsetMoveMs < 112);
}

TEST(capture_event_never_from_jitter_engine_skips_or_rebuilds_and_bounded_in_time) {
    using namespace capture_event_tests;
    Card card;
    PushCaptureEvent e;
    // Ten minutes of his normal callbacks: no event.
    for (int i = 0; i < 18000; ++i) CHECK(!step(card, e));
    // The engine busy for 0.9 s (a rebuild): 27 callbacks between two processed pairs, each on time: no event.
    for (int i = 0; i < 26; ++i) card.normal();
    CHECK(!step(card, e) && e.events() == 0u);
    // No callback time (a re-read picture) or no interval: nothing changes.
    CHECK(!e.pair(0, card.number, card.pts, T) && !e.pair(card.last, card.number, card.pts, 0));
    // A card that never settles after a gap: the event ends after 5 s anyway (timeout).
    card.line += 2000000;
    CHECK(step(card, e));
    std::int64_t at = card.last;
    unsigned pairs = 0;
    while (e.inEvent() && pairs < 400) { card.pts += T; ++card.number; at += T + 25000; e.pair(at, card.number, card.pts, T); ++pairs; }
    CHECK(!e.inEvent() && e.last().timeout && pairs >= 135 && pairs <= 145);
    // reset() forgets an event in progress (a new source or revision) without counting it.
    card.line = at + 2000000;
    card.last = at;
    CHECK(step(card, e));
    const auto events = e.events();
    e.reset();
    CHECK(!e.inEvent() && !step(card, e) && e.events() == events);
    CHECK(veyra::engine::pushCaptureEventMinute(std::int64_t(45) * 600000000 + 50000000) == 45 && veyra::engine::pushCaptureEventMinute(0) == -1);
}

TEST(capture_event_smoother_reseat_is_one_move_and_keeps_the_clock_difference) {
    using namespace capture_event_tests;
    veyra::engine::LiveArrivalSmoother s;
    Card card;
    for (int i = 0; i < 400; ++i) { const auto c = card.normal(); s.anchor(card.pts, c, T); }
    const auto snaps = s.snaps();
    const double drift = s.driftPpm(T);
    // The line moved by 200 ms (frames lost at the card): reseat once, then the callbacks are on the new line.
    card.line += 2000000;
    const auto c = card.normal();
    s.reseat(card.pts, c);
    CHECK(s.snaps() == snaps + 1);
    for (int i = 0; i < 300; ++i) {
        const auto cb = card.normal();
        const auto anchor = s.anchor(card.pts, cb, T);
        CHECK(cb - anchor > -50000 && cb - anchor < 60000);   // within -5 .. +6 ms of the callback: no second snap
    }
    CHECK(s.snaps() == snaps + 1 && s.driftPpm(T) == s.driftPpm(T) && std::abs(s.driftPpm(T) - drift) < 2000);
    veyra::engine::LiveArrivalSmoother fresh;
    fresh.reseat(0, 1000);   // no line yet: nothing
    CHECK(fresh.snaps() == 0u && !fresh.hasLine());
}

// Review 1 S1 (3 Dec): the end of an event is judged on medians, so callbacks that jitter by +-4 ms between consecutive
// pairs neither hold it open until the 5 s limit nor end it during a catch-up interleaved with on-time callbacks.
TEST(capture_event_ends_on_medians_with_four_millisecond_jitter_and_not_inside_an_interleaved_catch_up) {
    using namespace capture_event_tests;
    std::uint64_t seed = 99;
    const auto jitter = [&] {   // -4 .. +4 ms, alternating sides often (his [capture-callback] spread between neighbours)
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        return std::int64_t((seed >> 33) % 80001) - 40000;
    };
    for (int run = 0; run < 20; ++run) {
        PushCaptureEvent e;
        std::int64_t line = 1000000000, pts = 0;
        std::uint64_t number = 100;
        for (int i = 0; i < 50; ++i) { line += T; pts += T; e.pair(line + jitter(), ++number, pts, T); }
        // A 145 ms gap, then on time with the jitter.
        line += 4 * T; pts += T;
        CHECK(e.pair(line, ++number, pts, T));
        int pairs = 0;
        while (e.inEvent() && pairs < 200) { line += T; pts += T; e.pair(line + jitter(), ++number, pts, T); ++pairs; }
        CHECK(!e.inEvent() && !e.last().timeout && pairs <= 40);
    }
    // A catch-up interleaved with on-time callbacks: every second callback 29 ms after the one before (the card delivering
    // a delayed frame), the others on time; the offset falls 4.3 ms every two pairs: no end until it stops falling.
    PushCaptureEvent e;
    std::int64_t at = 1000000000, pts = 0;
    std::uint64_t number = 100;
    for (int i = 0; i < 50; ++i) { at += T; pts += T; e.pair(at, ++number, pts, T); }
    at += 4 * T; pts += T;
    CHECK(e.pair(at, ++number, pts, T));
    for (int i = 0; i < 24; ++i) {
        at += i % 2 == 0 ? 290000 : T;
        pts += T;
        CHECK(e.pair(at, ++number, pts, T));   // still in the event all through the catch-up
    }
    int after = 0;
    while (e.inEvent() && after < 100) { at += T; pts += T; e.pair(at, ++number, pts, T); ++after; }
    CHECK(!e.inEvent() && !e.last().timeout && after <= 12 && e.last().fastCallbacks >= 12u);
}
