// PushFPS 4.5.1: the learned phase of a capture card's frame generation pairs (LivePairLatency) is kept
// through a gap in readings instead of going back to the whole legacy delay. Pure; also builds with g++.
#include "veyra/engine/LivePairLatency.h"
#include "veyra/engine/FgRecoveryBudget.h"
#include "SlipstreamHitchCases.h"
#include <algorithm>
#include <cmath>
#include <optional>
#include <cstdio>
#include <cstdlib>

using veyra::engine::LivePairLatency;
using veyra::engine::FgRecoveryBudget;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

int main() {
    const int64_t ms = 10000, second = 10000000;
    const int64_t interval = 333333, legacy = interval + 40000, allowance = interval / 2;
    // Nothing read: the legacy delay, as always.
    {
        LivePairLatency p;
        CHECK(p.select(1, legacy, interval, 2, allowance) == legacy);
    }
    // Learn a phase of about 8 ms from 30 readings a second, then a two-second pause with none.
    LivePairLatency p;
    int64_t now = second, chosen = 0;
    for (int i = 0; i < 300; ++i) {
        now += interval;
        p.observe(now, 8 * ms);
        chosen = p.select(now, legacy, interval, 2, allowance);
    }
    CHECK(chosen == 8 * ms + LivePairLatency::kMargin100ns);
    now += 2 * second;
    const auto afterPause = p.select(now, legacy, interval, 2, allowance);
    CHECK(afterPause == chosen);            // was: the legacy delay (about 37 ms) again
    // A first reading after the pause that needs more raises it at once.
    p.observe(now, 15 * ms);
    CHECK(p.select(now + 1, legacy, interval, 2, allowance) == 15 * ms + LivePairLatency::kMargin100ns);
    // Never past the limit.
    p.observe(now + 2, 90 * ms);
    CHECK(p.select(now + 3, legacy, interval, 2, allowance) == legacy + allowance);
    // Generation off (multiplier 1) answers the legacy delay and forgets the phase.
    CHECK(p.select(now + 4, legacy, interval, 1, allowance) == legacy);
    {
        LivePairLatency q;
        q.observe(1, 8 * ms);
        CHECK(q.select(2, legacy, interval, 1, allowance) == legacy);
        CHECK(q.select(3, legacy, interval, 2, allowance) == legacy);   // starts again from the legacy delay
    }
    // reset() starts from the legacy delay again.
    p.reset();
    CHECK(p.select(now + 5, legacy, interval, 2, allowance) == legacy);
    // With 8 readings or more the rule is unchanged: down by at most a step a pair, up at once.
    {
        LivePairLatency q;
        int64_t t = second, last = 0;
        for (int i = 0; i < 8; ++i) { t += interval; q.observe(t, 5 * ms); }
        last = q.select(t, legacy, interval, 2, allowance);
        CHECK(last == legacy - 5000 || last == legacy);   // first step from the legacy delay
        const auto next = q.select(t, legacy, interval, 2, allowance);
        CHECK(next == last - 5000);
    }
    // Admission floor (4.5.1): a kept phase that is too small is raised to what the pair needs, never past the limit.
    {
        LivePairLatency f;
        int64_t t = second;
        for (int i = 0; i < 300; ++i) { t += interval; f.observe(t, 6 * ms); f.select(t, legacy, interval, 2, allowance); }
        const auto kept = f.select(t + 2 * second, legacy, interval, 2, allowance);
        CHECK(kept == 6 * ms + LivePairLatency::kMargin100ns);
        CHECK(f.enforceAdmissionFloor(12 * ms, legacy + allowance) == 12 * ms);       // raised at once
        CHECK(f.enforceAdmissionFloor(5 * ms, legacy + allowance) == 12 * ms);        // never lowered by it
        CHECK(f.enforceAdmissionFloor(10 * second, legacy + allowance) == legacy + allowance);  // capped
    }
    // requiredDeadlineLead decides exactly as the old canAdmit formula did, for every lead around the edge.
    {
        FgRecoveryBudget b;
        for (int i = 0; i < 40; ++i) b.complete(7.5, true, false, second + i * interval, 4.25);
        const int64_t now = second + 41 * interval;
        int disagreements = 0, admitted = 0;
        for (double elapsed : {0.0, 1.3, 6.0, 30.0}) for (double present : {0.0, 0.7, 2.2})
            for (int64_t lead = -200000; lead <= 200000; lead += 137) {
                const int64_t deadline = now + lead;
                const auto cost = b.predicted(now);
                const double progress = std::clamp(elapsed, 0.0, b.baseCost(now).value_or(0));
                const bool old = double(deadline - now) / 10000 + 10 >= std::max(0.0, cost.value_or(0) - progress) + std::max(0.0, present);
                const bool now45 = deadline - now >= b.requiredDeadlineLead(now, elapsed, present);
                if (old != now45) ++disagreements;
                if (now45) ++admitted;
                CHECK(b.canAdmit(now, deadline, elapsed, present) == now45);
            }
        CHECK(disagreements == 0);
        CHECK(admitted > 0);
    }
    // A pair whose real frames stand further apart than the content interval (a game that held a picture
    // one refresh longer) needs more phase for itself alone: spacingExcess is that part.
    {
        const int64_t a = 0, b = 500000;                       // 50 ms apart, the interval is 33.3 ms
        const int64_t mid = (a + b) / 2;                       // the generated frame at 2X: 25 ms before B
        CHECK(LivePairLatency::spacingExcess(a, b, mid, interval) == 250000 - 250000 * interval / 500000);
        CHECK(std::abs(LivePairLatency::spacingExcess(a, b, mid, interval) - 83333) <= 1);   // 8.3 ms
        CHECK(LivePairLatency::spacingExcess(a, a + interval, a + interval / 2, interval) == 0);   // normal pair
        CHECK(LivePairLatency::spacingExcess(a, a + interval + interval / 10, a + interval / 2, interval) == 0);
        CHECK(LivePairLatency::spacingExcess(a, b, b, interval) == 0);
        CHECK(LivePairLatency::spacingExcess(a, b, a, interval) == 0);
        CHECK(LivePairLatency::spacingExcess(a, b, mid, 0) == 0);
        CHECK(LivePairLatency::spacingExcess(a, a + 5 * interval / 2, a + interval, interval) == 0);   // a stall, not a hitch
        CHECK(LivePairLatency::spacingExcess(a, a + 2 * interval, a + interval, interval) > 0);        // a whole frame missed
        // 3X: the frame nearer A needs the larger share.
        const int64_t g1 = a + (b - a) / 3, g2 = a + 2 * (b - a) / 3;
        CHECK(LivePairLatency::spacingExcess(a, b, g1, interval) > LivePairLatency::spacingExcess(a, b, g2, interval));
        // Minus that part, the hitch pair reads what a normal pair reads.
        const int64_t ready = 9 * ms;   // the pair's own processing
        const int64_t normalNeed = ready + interval / 2;
        const int64_t hitchNeed = ready + (b - mid) - LivePairLatency::spacingExcess(a, b, mid, interval);
        CHECK(std::abs(hitchNeed - normalNeed) <= 1);
    }
    // A capture pair's own interval is its spacing: the steady interval keeps 33 ms through a hitch pair
    // (50) and the short pair after an early one (17), and takes a new rate only after it holds.
    {
        veyra::engine::LiveSteadyInterval s;
        CHECK(s.observe(0) == 0);
        CHECK(s.observe(interval) == interval);
        for (int i = 0; i < 20; ++i) CHECK(s.observe(interval + (i % 3) * 200) == interval);   // jitter
        CHECK(s.observe(500000) == interval);   // hitch pair
        CHECK(s.observe(166667) == interval);   // short pair
        CHECK(s.observe(interval) == interval);
        CHECK(s.observe(500000) == interval);
        CHECK(s.observe(500000) == interval);   // two in a row are still not a new rate
        int64_t last = 0;
        for (unsigned i = 0; i < veyra::engine::LiveSteadyInterval::kAdopt; ++i) last = s.observe(166667);
        CHECK(last == 166667);                  // the game went to 60 fps
        s.reset();
        CHECK(s.steady() == 0);
    }
    // The case it is for: 30 readings a second, two of them hitch pairs. Read whole, they lift the phase for
    // the rest of that second; read without their own spacing, the phase stays where it was.
    {
        const int64_t normal = 20 * ms, hitchExtra = 83333;
        auto run = [&](bool leaveOut) {
            LivePairLatency q;
            int64_t t = second, raisedPairs = 0;
            for (int i = 0; i < 300; ++i) {
                t += interval;
                const bool hitch = i == 150 || i == 160;
                q.observe(t, normal + (hitch && !leaveOut ? hitchExtra : 0));
                const auto chosen = q.select(t, legacy, interval, 2, allowance);
                if (i > 150 && chosen > normal + LivePairLatency::kMargin100ns + 10000) ++raisedPairs;
            }
            return raisedPairs;
        };
        CHECK(run(false) >= 20);   // the old reading: about a second of pairs held higher
        CHECK(run(true) == 0);
    }
    // Slipstream: a held picture on a capture that samples once a picture (SlipstreamHitchCases.h).
    slipstream_hitch_cases::cases(failures);
    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::printf("pair phase tests passed\n");
    return 0;
}
