// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 20, stream "s15-time", round 3: riding through a loss of display capacity (engine/PushRideThrough.h). The rule, its
// limit, its evidence, and a model of the engine's present step around a loss of capacity (the scheduler's two pairs, the
// one-sample mailbox, a display queue that gets capacity back at each vblank) with Package 19's rule and with this one.
#include "veyra/engine/PushRideThrough.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

TEST(ride_through_limit_follows_the_refresh_and_the_sync_interval) {
    using veyra::engine::PushRideThrough;
    auto near = [](double a, double b) { return std::abs(a - b) < 1e-6; };
    CHECK(near(PushRideThrough::limitMs(179.952, 1), 20.0));           // 1.5 x 5.557 ms is under the floor
    CHECK(near(PushRideThrough::limitMs(179.952, 2), 20.0));           // the composed hold's 2 refreshes: 16.7 ms
    CHECK(near(PushRideThrough::limitMs(64.0, 1), 1.5 * 1000.0 / 64.0));
    CHECK(near(PushRideThrough::limitMs(60.0, 1), 25.0));
    CHECK(near(PushRideThrough::limitMs(60.0, 2), 50.0));
    CHECK(near(PushRideThrough::limitMs(0.0, 1), 20.0) && near(PushRideThrough::limitMs(5000.0, 1), 20.0));
    CHECK(near(PushRideThrough::limitMs(std::nan(""), 1), 20.0) && near(PushRideThrough::limitMs(-60.0, 3), 20.0));
    CHECK(near(PushRideThrough::limitMs(60.0, 0), 25.0) && near(PushRideThrough::limitMs(60.0, 9), 100.0));   // 0 -> 1, at most 4
    // Steady play never reaches it: one capacity cycle (refresh x sync interval) is always under the limit.
    for (double hz = 10.0; hz <= 500.0; hz += 0.5)
        for (unsigned k = 1; k <= 4; ++k) CHECK(PushRideThrough::limitMs(hz, k) > 1000.0 / hz * double(k));
}

TEST(ride_through_gives_way_only_to_a_ready_pair_past_the_limit) {
    using veyra::engine::PushRideThrough;
    CHECK(PushRideThrough::givesWay(20.5, 20.0, true, true));
    CHECK(!PushRideThrough::givesWay(20.0, 20.0, true, true));     // past the limit, not at it
    CHECK(!PushRideThrough::givesWay(19.0, 20.0, true, true));
    CHECK(!PushRideThrough::givesWay(500.0, 20.0, false, true));   // nothing ready behind it: it waits however long
    CHECK(!PushRideThrough::givesWay(500.0, 20.0, true, false));   // restored to Package 19
}

TEST(ride_through_counts_episodes_and_the_picture_shown_after_them) {
    using veyra::engine::PushRideThrough;
    PushRideThrough r;
    r.realPresented(30.0);   // nothing dropped yet: no resume
    CHECK(r.resumed() == 0 && r.lastResumeAgeMs() < 0 && r.meanWaitMs() < 0 && r.events() == 0);
    r.dropped(1000000, 21.0);
    r.dropped(1000000 + 330000, 26.0);   // 33 ms later: the same loss
    CHECK(r.drops() == 2 && r.episodes() == 1 && std::abs(r.meanWaitMs() - 23.5) < 1e-9 && std::abs(r.maxWaitMs() - 26.0) < 1e-9);
    r.realPresented(41.0);
    r.realPresented(40.0);   // only the first real frame after the drops is the resumed picture
    CHECK(r.resumed() == 1 && std::abs(r.lastResumeAgeMs() - 41.0) < 1e-9);
    r.dropped(1000000 + 50000000, 22.0);   // 5 s later: another loss
    r.realPresented(45.0);
    CHECK(r.episodes() == 2 && r.resumed() == 2 && std::abs(r.meanResumeAgeMs() - 43.0) < 1e-9);
    r.keptWaiting();
    CHECK(r.kept() == 1 && r.events() == 4);
}

namespace ride_through_tests {
// The engine's present step in a model (EngineController.cpp, the live scheduler): one capture sample every content interval
// into a one-sample mailbox, read when the scheduler holds fewer than two pairs; the GPU makes a pair in gpuMs; each pair is
// M - 1 generated frames and the real frame at deadline = arrival + delayMs - (M - 1 - i) x T / M; a generated frame past its
// deadline by more than 1 ms is dropped, one that waits for capacity longer than 2 ms too; the display queue (max latency 1)
// gets its capacity back at the first vblank after a Present, and inside the loss none is reported (as
// VEYRA_TEST_RP_CAPACITY_LOSS does).
struct Shown { double atMs, deadlineMs, arrivalMs; bool real; };
struct Pair { double arrivalMs, readyMs; unsigned next = 0; std::optional<double> capacityStart; };
inline std::vector<Shown> run(bool rideThrough, double hz, unsigned m, double lossStartMs, double lossMs, double gpuMs = 12.0) {
    using veyra::engine::PushRideThrough;
    const double t = 1000.0 / 30.0, period = 1000.0 / hz, delayMs = t + 6.0, step = 0.02;
    const double limit = PushRideThrough::limitMs(hz, 1);
    std::vector<Shown> shown;
    std::deque<Pair> queue;
    std::optional<double> mailbox;
    double gpuFree = 0, nextArrival = 0.7, nextVblank = period;
    bool capacity = true;
    for (long i = 0; i < 110000; ++i) {
        const double now = double(i) * step;
        const bool lost = now >= lossStartMs && now < lossStartMs + lossMs;
        if (now >= nextArrival) { mailbox = nextArrival; nextArrival += t; }
        if (now >= nextVblank) { nextVblank += period; capacity = true; }
        if (mailbox && queue.size() < 2) {
            gpuFree = std::max(gpuFree, now) + gpuMs;
            queue.push_back({*mailbox, gpuFree, 0u, std::nullopt});
            mailbox.reset();
        }
        if (queue.empty()) continue;
        Pair& p = queue.front();
        if (now < p.readyMs) continue;
        const bool real = p.next == m - 1;
        const double deadline = p.arrivalMs + delayMs - double(m - 1 - p.next) * t / double(m);
        if (!real && now > deadline + 1.0) { ++p.next; p.capacityStart.reset(); }
        else if (now >= deadline) {
            if (capacity && !lost) {
                shown.push_back({now, deadline, p.arrivalMs, real});
                capacity = false;
                ++p.next; p.capacityStart.reset();
            } else {
                if (!p.capacityStart) p.capacityStart = now;
                const double waited = now - *p.capacityStart;
                const bool newerReady = queue.size() > 1 && now >= queue[1].readyMs;
                if (!real && waited > 2.0) { ++p.next; p.capacityStart.reset(); }
                else if (real && PushRideThrough::givesWay(waited, limit, newerReady, rideThrough)) { ++p.next; p.capacityStart.reset(); }
            }
        }
        if (p.next >= m) queue.pop_front();
    }
    return shown;
}
// Real frames after the loss: how many of the first four went out later than one refresh after their deadlines (a stale
// picture shown because the display had no room for it: more than one in a row is a catch-up burst), the age (arrival ->
// shown) of the first and of the third, and the steady age before the loss.
struct After { unsigned lateReals = 0; double firstAgeMs = 0, thirdAgeMs = 0, steadyAgeMs = 0; };
inline After after(const std::vector<Shown>& shown, double lossEndMs, double hz) {
    After a;
    std::vector<double> before;
    unsigned index = 0;
    for (const auto& s : shown) {
        if (!s.real) continue;
        if (s.atMs > 500 && s.atMs < lossEndMs - 200) before.push_back(s.atMs - s.arrivalMs);
        if (s.atMs < lossEndMs) continue;
        if (index == 0) a.firstAgeMs = s.atMs - s.arrivalMs;
        if (index == 2) a.thirdAgeMs = s.atMs - s.arrivalMs;
        if (index < 4 && s.atMs - s.deadlineMs > 1000.0 / hz + 0.5) ++a.lateReals;
        ++index;
    }
    std::sort(before.begin(), before.end());
    if (!before.empty()) a.steadyAgeMs = before[before.size() / 2];
    return a;
}
}  // namespace ride_through_tests

TEST(ride_through_shows_the_newest_picture_after_a_loss_of_capacity_without_a_catch_up_burst) {
    using namespace ride_through_tests;
    // His settings (179.952 Hz, 3X, 30 FPS) and the WARP runner's (64 Hz, 2X); losses of 50, 60 and 70 ms at 10 phases each.
    unsigned bursts19 = 0, cases = 0;
    for (const auto& [hz, m] : {std::pair<double, unsigned>{179.952, 3u}, {64.0, 2u}}) {
        for (double loss : {50.0, 60.0, 70.0}) {
            for (double phase = 0.0; phase < 33.0; phase += 3.3) {
                const double start = 1500.0 + phase, end = start + loss;
                const After was = after(run(false, hz, m, start, loss), end, hz);
                const After now = after(run(true, hz, m, start, loss), end, hz);
                ++cases;
                if (was.lateReals >= 2) ++bursts19;
                // Now: at most the one real frame Windows resumes with is late, it is no older than Package 19's, and from the
                // third one on the delay is the steady one again (within 1 ms).
                CHECK(now.lateReals <= 1);
                CHECK(now.firstAgeMs <= was.firstAgeMs + 1e-9);
                CHECK(std::abs(now.thirdAgeMs - now.steadyAgeMs) <= 1.0);
            }
        }
    }
    // Package 19: in most of these losses two or more stale real frames went out on consecutive refreshes.
    CHECK(2 * bursts19 >= cases);
}

TEST(ride_through_changes_nothing_while_the_display_keeps_up) {
    using namespace ride_through_tests;
    for (const auto& [hz, m] : {std::pair<double, unsigned>{179.952, 3u}, {64.0, 2u}, {60.0, 2u}, {144.0, 4u}}) {
        const auto a = run(false, hz, m, 1e9, 0), b = run(true, hz, m, 1e9, 0);
        bool same = a.size() == b.size() && a.size() > 50;
        for (std::size_t i = 0; same && i < a.size(); ++i) same = a[i].atMs == b[i].atMs && a[i].real == b[i].real;
        CHECK(same);
    }
}
