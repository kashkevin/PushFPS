#pragma once
// Slipstream: a game that holds a picture, seen through a capture that samples it once a picture
// (SlipstreamHitch.h). Pure; also builds with g++. Included by PushPairPhaseTests.cpp.
//
// The timeline below mirrors the arithmetic of EngineController.cpp for a capture card's frame generation
// pair with duplicate removal on (content anchor, learned phase, admission floor, per-frame deadlines, the
// 10 ms grace of a generated frame) with the real ContentDedup, LivePairLatency, LiveSteadyInterval and
// PresentationScheduler. It is a model of the engine, not the engine: it says the rule holds on paper.
// Its first use is to show that the model gives what the owner's logs gave with the official rule
// (8 December 2026: phase 17 -> 48 ms and two generated frames past their time at every hold).
#include "veyra/engine/ContentDedup.h"
#include "veyra/engine/LivePairLatency.h"
#include "veyra/engine/PresentationScheduler.h"
#include "veyra/engine/SlipstreamHitch.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace slipstream_hitch_cases {
using namespace veyra::engine;

struct Shown { int64_t time; int64_t content; bool generated; };
struct Result {
    std::vector<Shown> shown;
    std::vector<int64_t> phase;        // the learned phase of every pair, 100 ns
    std::vector<int64_t> delay;        // the delay each pair was given
    int expired = 0;
    uint64_t hitches = 0, raised = 0;
    int64_t reserveAtEnd = 0;
};

inline int64_t between(int64_t a, int64_t b, unsigned j, unsigned n) { return a + (b - a) * int64_t(j) / int64_t(n); }

// samples: one capture sample per entry, the number of the picture it shows (a repeat = the same number).
inline Result run(const std::vector<int>& samples, bool slipstream, unsigned multiplier = 3) {
    const int64_t T = 333333;                  // the capture's slot: 30 frames a second
    const int64_t ready = 100000;              // a pair's frames are ready 10 ms after its callback
    const int64_t lead = 77000;                // what admission expects the pair to still take
    const int64_t allowance = 40000;           // the processing allowance
    const int64_t grace = 100000;              // how late a generated frame is still shown
    ContentDedup dedup;
    dedup.setSampleTimesWhenNotOversampled(slipstream);
    LivePairLatency pairLatency;
    LiveSteadyInterval steady;
    SlipstreamHitchReserve reserve;
    PresentationScheduler timeline;
    Result r;
    int64_t lastContent = 0, lastShown = 0;
    bool have = false;
    for (size_t i = 0; i < samples.size(); ++i) {
        const int64_t pts = int64_t(i + 1) * T, callback = 10000000 + pts;
        const uint64_t picture = uint64_t(samples[i]) + 1;
        const auto d = dedup.observe(&picture, pts, T, i == 0, 0);
        if (!d.keep) continue;
        const int64_t content = d.contentPts;
        if (!have) { have = true; lastContent = content; lastShown = callback + ready; r.shown.push_back({lastShown, content, false}); continue; }
        const int64_t a = lastContent, b = content;
        const int64_t span = b - a, liveInterval = span >= 10000 && span <= 1000000 ? span : T;
        const int64_t phaseInterval = steady.observe(liveInterval);
        const int64_t legacy = liveInterval + allowance, phaseAllowance = T / 2, limit = legacy + phaseAllowance;
        const int64_t step = std::min<int64_t>(5000, phaseInterval / multiplier / 8);
        const int64_t carried = slipstream ? reserve.advance(callback, step) : 0;
        int64_t pairDelay = pairLatency.select(callback, legacy, liveInterval, multiplier, phaseAllowance) + carried;
        // Admission (the floor, and what the pair is given for its own spacing).
        const int64_t lastGenerated = between(a, b, multiplier - 1, multiplier), firstGenerated = between(a, b, 1, multiplier);
        const int64_t needed = lead + b - lastGenerated;
        const int64_t excessLast = LivePairLatency::spacingExcess(a, b, lastGenerated, phaseInterval);
        const int64_t floor = pairLatency.enforceAdmissionFloor(needed - excessLast, limit);
        if (slipstream) {
            const int64_t own = LivePairLatency::spacingExcess(a, b, firstGenerated, phaseInterval);
            pairDelay = std::min(floor, limit) + reserve.hitch(callback, own, phaseInterval);
        } else pairDelay = std::min(floor + excessLast, limit);
        r.phase.push_back(floor);
        r.delay.push_back(pairDelay);
        // The presentation anchor of deduplicated capture: the content time on the capture clock, half a slot in.
        const int64_t anchor = callback - 5000 + (content - pts) + T / 2;
        timeline.resetPair(1, b, anchor, pairDelay);
        const int64_t late = grace + std::max<int64_t>(0, callback - anchor);
        int64_t required = 0;
        for (unsigned j = 1; j <= multiplier; ++j) {
            const bool generated = j < multiplier;
            const int64_t framePts = generated ? between(a, b, j, multiplier) : b;
            const int64_t due = timeline.deadline(framePts);
            const int64_t decision = std::max({due, callback + ready, lastShown});
            required = std::max(required, callback + ready - anchor + b - framePts - LivePairLatency::spacingExcess(a, b, framePts, phaseInterval));
            if (generated && decision > due + late) { ++r.expired; continue; }
            r.shown.push_back({decision, framePts, generated});
            lastShown = decision;
        }
        pairLatency.observe(callback + ready, required);
        lastContent = content;
    }
    r.hitches = reserve.hitches(); r.raised = reserve.raised(); r.reserveAtEnd = reserve.value();
    return r;
}

inline int64_t longestGap(const Result& r, int64_t from, int64_t to) {
    int64_t longest = 0;
    for (size_t i = 1; i < r.shown.size(); ++i)
        if (r.shown[i].time >= from && r.shown[i].time < to) longest = std::max(longest, r.shown[i].time - r.shown[i - 1].time);
    return longest;
}
inline int gapsOver(const Result& r, int64_t from, int64_t to, int64_t over) {
    int count = 0;
    for (size_t i = 1; i < r.shown.size(); ++i)
        if (r.shown[i].time >= from && r.shown[i].time < to && r.shown[i].time - r.shown[i - 1].time > over) ++count;
    return count;
}

inline void cases(int& failures) {
#define SLIP_CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)
    const int64_t ms = 10000, T = 333333, output = T / 3;
    // What does not oversample: a 30 Hz transport on automatic, and any transport whose slot is no shorter
    // than the chosen content period. A 60 Hz transport on automatic is as it always was.
    SLIP_CHECK(slipstreamNotOversampled(333333, 0));
    SLIP_CHECK(slipstreamNotOversampled(400000, 0));
    SLIP_CHECK(!slipstreamNotOversampled(166667, 0));
    SLIP_CHECK(!slipstreamNotOversampled(172414, 0));
    SLIP_CHECK(slipstreamNotOversampled(166667, 166667));     // a 60 fps game on a 60 Hz transport, said so
    SLIP_CHECK(!slipstreamNotOversampled(166667, 333333));    // a 30 fps game on a 60 Hz transport
    SLIP_CHECK(slipstreamNotOversampled(333333, 333333));
    SLIP_CHECK(!slipstreamNotOversampled(0, 0));
    // ContentDedup, switched on: the picture after a hold keeps its sample time; without the switch it gets
    // the cadence's time, a slot earlier (the official rule, unchanged).
    for (int on = 0; on < 2; ++on) {
        ContentDedup dedup; dedup.setSampleTimesWhenNotOversampled(on == 1);
        int64_t afterHold = 0, next = 0; uint64_t id = 1;
        for (int i = 0; i < 80; ++i) {
            const int64_t pts = int64_t(i + 1) * T;
            if (i != 60) ++id;                                  // sample 60 repeats the picture of 59
            const auto d = dedup.observe(&id, pts, T, i == 0, 0);
            if (i == 60) SLIP_CHECK(!d.keep);
            if (i == 61) afterHold = pts - d.contentPts;
            if (i == 62) next = pts - d.contentPts;
        }
        if (on) { SLIP_CHECK(afterHold == 0); SLIP_CHECK(next == 0); }
        else { SLIP_CHECK(afterHold > T - 2 * ms && afterHold <= T); SLIP_CHECK(next > T / 2); }
    }
    // A 40 fps game in a 60 Hz transport is oversampled: the switch changes nothing there.
    {
        std::vector<int64_t> times[2];
        for (int on = 0; on < 2; ++on) {
            ContentDedup dedup; dedup.setSampleTimesWhenNotOversampled(on == 1);
            for (int i = 0; i < 240; ++i) {
                const int64_t pts = int64_t(i + 1) * 166667;
                const uint64_t id = uint64_t(i * 2 / 3) + 1;
                const auto d = dedup.observe(&id, pts, 166667, i == 0, 0);
                if (d.keep) times[on].push_back(d.contentPts);
            }
        }
        SLIP_CHECK(times[0] == times[1] && times[0].size() > 100);
    }
    // The pair across a whole slot's hold, with timestamps as the engine has them (666667 against 2 x 333333).
    SLIP_CHECK(LivePairLatency::spacingExcess(0, 666667, 222222, 333333) > 0);
    SLIP_CHECK(LivePairLatency::spacingExcess(0, 666667 + 333333 / 8 + 1000, 222222, 333333) == 0);
    SLIP_CHECK(std::abs(LivePairLatency::spacingExcess(0, 666667, 222222, 333333) - 222222) <= 2);   // 3X: 22.2 ms
    // The reserve: raised at once, kept ten seconds after the last hold, then given back a step a pair.
    {
        SlipstreamHitchReserve res;
        SLIP_CHECK(res.advance(0, 5000) == 0);
        SLIP_CHECK(res.hitch(1000, 0, 333333) == 0 && res.hitches() == 0);                  // a normal pair
        SLIP_CHECK(res.hitch(1000, 222222, 333333) == 222222 && res.raised() == 1);
        SLIP_CHECK(res.hitch(2000, 111111, 333333) == 222222 && res.raised() == 1 && res.hitches() == 2);   // never lowered by a smaller one
        SLIP_CHECK(res.advance(2000 + SlipstreamHitchReserve::kHold100ns - 1, 5000) == 222222);
        SLIP_CHECK(res.advance(2000 + SlipstreamHitchReserve::kHold100ns, 5000) == 217222);
        int pairs = 1; while (res.value() > 0) { res.advance(2000 + SlipstreamHitchReserve::kHold100ns, 5000); ++pairs; }
        SLIP_CHECK(pairs == 45);                                                           // 1.5 s at 30 pairs a second
        SLIP_CHECK(res.hitch(5, 900000, 333333) == 333333);                                // never past the limit
        res.reset(); SLIP_CHECK(res.value() == 0);
    }
    // A minute of play at 30, 3X: a hold at 20 s, one 8 s later, then two more a second and half a second apart.
    std::vector<int> samples; int picture = 0;
    const std::vector<int> holds = {600, 840, 870, 885};
    for (int i = 0; i < 1800; ++i) { if (std::find(holds.begin(), holds.end(), i) == holds.end()) ++picture; samples.push_back(picture); }
    const auto at = [&](int sample) { return 10000000 + int64_t(sample + 1) * T; };
    const auto official = run(samples, false), fixed = run(samples, true);
    // The official rule gives what the logs gave: at every hold generated frames past their time, and a
    // phase that climbs by most of a slot.
    SLIP_CHECK(official.expired >= 4);                             // two at each of the two holds that stand alone
    {
        int64_t before = 0, peak = 0;
        for (size_t i = 500; i < 640; ++i) { if (i < 590) before = std::max(before, official.phase[i]); else peak = std::max(peak, official.phase[i]); }
        SLIP_CHECK(before > 12 * ms && before < 22 * ms);          // the logs: 16 to 18 ms
        SLIP_CHECK(peak - before > 25 * ms);                       // the logs: about 31 ms more
        SLIP_CHECK(gapsOver(official, at(600), at(606), 2 * output) >= 3);   // three long holds in a row
    }
    // With the fix nothing expires, the learned phase stays where it was, and every hold after the first
    // is shown at twice the usual spacing with no wait.
    SLIP_CHECK(fixed.expired == 0);
    SLIP_CHECK(fixed.hitches == holds.size() && fixed.raised == 1);
    {
        int64_t low = INT64_MAX, high = 0;
        for (size_t i = 100; i < fixed.phase.size(); ++i) { low = std::min(low, fixed.phase[i]); high = std::max(high, fixed.phase[i]); }
        SLIP_CHECK(high - low <= 1 * ms);
    }
    // The first hold: one wait for the late picture (it cannot be shown before it exists), nothing else long.
    SLIP_CHECK(gapsOver(fixed, at(600), at(606), 2 * output + ms) == 1);
    SLIP_CHECK(longestGap(fixed, at(600), at(606)) < 2 * T - 2 * output + 2 * ms);
    // The later holds, with the reserve standing: no gap beyond twice the output interval.
    SLIP_CHECK(longestGap(fixed, at(835), at(900)) <= 2 * output + ms / 2);
    SLIP_CHECK(longestGap(official, at(835), at(900)) > 3 * output);
    // Every frame is shown in the order of its content and none twice.
    for (size_t i = 1; i < fixed.shown.size(); ++i) SLIP_CHECK(fixed.shown[i].content > fixed.shown[i - 1].content && fixed.shown[i].time >= fixed.shown[i - 1].time);
    // The reserve is delay only while holds happen: 22 ms after the first, gone again 12 s after the last one.
    SLIP_CHECK(std::abs(fixed.delay[640] - fixed.delay[500] - 222222) <= 2 * ms);
    SLIP_CHECK(fixed.reserveAtEnd == 0);
    SLIP_CHECK(std::abs(fixed.delay.back() - fixed.delay[500]) <= ms);
    // Play without a hold is frame for frame what the official rule shows.
    {
        std::vector<int> smooth; for (int i = 0; i < 600; ++i) smooth.push_back(i);
        const auto p = run(smooth, false), q = run(smooth, true);
        bool same = p.shown.size() == q.shown.size() && p.expired == 0 && q.expired == 0;
        for (size_t i = 0; same && i < p.shown.size(); ++i) same = p.shown[i].time == q.shown[i].time && p.shown[i].content == q.shown[i].content;
        SLIP_CHECK(same);
    }
    // 2X: the reserve is half a source frame, and nothing expires either.
    {
        const auto two = run(samples, true, 2);
        SLIP_CHECK(two.expired == 0 && two.raised == 1);
        SLIP_CHECK(std::abs(two.delay[640] - two.delay[500] - 166667) <= 2 * ms);
    }
#undef SLIP_CHECK
}
}
