// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 19 (stream "s14-present", B4; out/research/S14_PRESENT.md A2): a capture-card gap and the catch-up after it
// as ONE event of the presentation clock, from the first late callback until the arrivals are steady again.
//
// His Package 18 session (MEASURED): 25 gap events (23 at minutes 00/15/30/45). In each, one or two callbacks come 100-160 ms
// late (the picture freezes 133-303 ms); the stall second has 24-26 callbacks, the next one or two seconds 32-34 (the card
// delivers delayed frames faster than real time), and the device timestamps step one interval across every gap. Package
// 18 then (a) snapped the presentation line 3-24 times per event (264 snaps in the session: every catch-up callback is
// earlier than the line the late one set), and (b) taught the phase learner the event's slow pairs (the callback's copy
// 3.4x slower, the engine's wake 3.9 ms late), so the delay rose by up to 17 ms and needed 1-4.6 s to come back.
// Package 16's stall clock (PushStallClock.h, opt-in) covers the gap, a burst closer than half an interval and one grace
// pair; the catch-up at 29-31 ms per callback is neither, so it would not have helped.
//
// The event: it starts at a callback more than kGapIntervals intervals after the previous one (counted per callback of the
// card: a pair the engine skipped because it was busy is not a gap) and lasts until the arrival offset (callback - device
// time) has settled: the median of the newest kSteadyPairs / 2 pairs' offsets lies within kSteadyDriftMsPerPair per pair
// of the median of the kSteadyPairs / 2 before them (review 1 S1, 3 Dec: medians, so his callbacks' own 0-3.75 ms jitter
// can neither hold an event open nor end one; before, two single readings 8 pairs apart had to agree within 4 ms). Then
// the line starts again from the last pair's offset (ONE move: LiveArrivalSmoother::reseat). Meanwhile:
//  - each pair is anchored on its own callback (minus the smoother's lead, as on the line): its frames keep their even
//    spacing inside the pair; the pairs themselves follow the card, so the catch-up plays slightly fast for a second
//    instead of jumping;
//  - its pairs teach neither the phase learners nor the deadline margin (as the stall clock's), nor the smoother;
//  - at most kMaxEvent100ns (5 s), then the line starts again anyway.
// One [capture-gap] line per event names it: when (minute of the hour), how long the picture froze, how many late and
// fast callbacks, how far the device-time line moved, and whether the engine was back on the line within one pair after.
// Rollback: VEYRA_TEST_RP_LEGACY_STALL_CLOCK = 1 (or PACKAGE18 = 1): Package 18 (VEYRA_EXP_RP_STALL_CLOCK = 1 still selects
// Package 16's stall clock). Pure and portable; tests: tests/remoteplay/CaptureEventTests.inc.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace veyra::engine {

class PushCaptureEvent {
public:
    static constexpr std::int64_t kGapIntervals = 3;
    static constexpr unsigned kSteadyPairs = 8;
    static constexpr double kSteadyDriftMsPerPair = 0.5;
    static constexpr std::int64_t kMaxEvent100ns = 50000000;   // 5 s
    struct Summary {
        std::int64_t start100ns = 0, end100ns = 0;   // the first late callback, the pair the line started again at
        unsigned gaps = 0, pairs = 0, fastCallbacks = 0;
        double freezeMs = 0, maxGapMs = 0, offsetMoveMs = 0;   // gaps' total, the longest, the device-time line's move
        bool timeout = false;
    };
    // Once per capture pair (not for a re-read picture): the callback time of its real frame, the card's callback count up to
    // it (0 unknown: every pair one callback), its device time and the content interval (100 ns). Returns true while the
    // pair belongs to an event.
    bool pair(std::int64_t callback100ns, std::uint64_t frameNumber, std::int64_t pts100ns, std::int64_t interval100ns) {
        ended_ = false;
        if (callback100ns <= 0 || interval100ns <= 0) return in_;
        const std::int64_t delta = lastCallback_ > 0 ? callback100ns - lastCallback_ : 0;
        const std::uint64_t callbacks = lastNumber_ > 0 && frameNumber > lastNumber_ ? frameNumber - lastNumber_ : 1;
        const std::int64_t perCallback = delta > 0 ? delta / static_cast<std::int64_t>(callbacks) : 0;
        const std::int64_t offset = callback100ns - pts100ns;
        const bool haveOffset = pts100ns != 0;
        lastCallback_ = callback100ns;
        lastNumber_ = frameNumber;
        if (perCallback > kGapIntervals * interval100ns) {
            if (!in_) {
                in_ = true;
                now_ = Summary{};
                now_.start100ns = callback100ns;
                offsetBefore_ = lastOffset_;
                haveBefore_ = haveLastOffset_;
            }
            ++now_.gaps;
            now_.freezeMs += double(delta) / 10000.0;
            if (double(delta) / 10000.0 > now_.maxGapMs) now_.maxGapMs = double(delta) / 10000.0;
            steady_ = 0;
        } else if (in_ && perCallback > 0 && perCallback * 10 < interval100ns * 9) {
            ++now_.fastCallbacks;   // under 0.9 interval: the card delivering faster than the frame rate (the catch-up)
        }
        lastOffset_ = offset;
        haveLastOffset_ = haveOffset;
        if (!in_) return false;
        ++now_.pairs;
        // The steady test (review 1 S1): the median of the newest half of the last kSteadyPairs offsets against the median of
        // the older half, per pair between the halves' middles.
        offsets_[ring_ % offsets_.size()] = offset;
        ++ring_;
        if (haveOffset) ++steady_; else steady_ = 0;
        bool steady = false;
        if (steady_ >= kSteadyPairs) {
            constexpr unsigned half = kSteadyPairs / 2;
            std::array<std::int64_t, half> older{}, newer{};
            for (unsigned i = 0; i < half; ++i) {
                newer[i] = offsets_[(ring_ - 1 - i) % offsets_.size()];
                older[i] = offsets_[(ring_ - 1 - half - i) % offsets_.size()];
            }
            const auto median = [](std::array<std::int64_t, half>& v) {
                std::sort(v.begin(), v.end());
                return (double(v[(half - 1) / 2]) + double(v[half / 2])) / 2.0;
            };
            steady = std::abs(median(newer) - median(older)) / 10000.0 / double(half) <= kSteadyDriftMsPerPair;
        }
        const bool timeout = callback100ns - now_.start100ns > kMaxEvent100ns;
        if (!steady && !timeout) return true;
        now_.end100ns = callback100ns;
        now_.timeout = timeout && !steady;
        now_.offsetMoveMs = haveBefore_ && haveOffset ? double(offset - offsetBefore_) / 10000.0 : 0.0;
        last_ = now_;
        ++events_;
        in_ = false;
        ended_ = true;
        steady_ = 0;
        return false;   // this pair is back on the line (the caller starts the line again from it)
    }
    bool inEvent() const { return in_; }
    bool ended() const { return ended_; }   // the last pair() ended an event: last() is its summary
    const Summary& last() const { return last_; }
    std::uint64_t events() const { return events_; }
    void reset() {   // a new source or revision: forget the callbacks (an event in progress is dropped, not counted)
        in_ = ended_ = false;
        lastCallback_ = 0;
        lastNumber_ = 0;
        haveLastOffset_ = false;
        steady_ = 0;
    }

private:
    bool in_ = false, ended_ = false, haveLastOffset_ = false, haveBefore_ = false;
    std::int64_t lastCallback_ = 0, lastOffset_ = 0, offsetBefore_ = 0;
    std::uint64_t lastNumber_ = 0, events_ = 0, ring_ = 0;
    unsigned steady_ = 0;
    std::array<std::int64_t, kSteadyPairs + 1> offsets_{};
    Summary now_{}, last_{};
};

// The minute of the hour (0-59) of a UTC time given in 100 ns since the epoch (for "minute=45" in the line), -1 unknown.
inline int pushCaptureEventMinute(std::int64_t utc100ns) {
    if (utc100ns <= 0) return -1;
    return int((utc100ns / 600000000) % 60);
}

}  // namespace veyra::engine
