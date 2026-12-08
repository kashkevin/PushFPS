// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 20 (stream "s15-time", round 3): riding through a loss of display capacity (a focus change).
//
// His Package 19 log (MEASURED, 4 focus losses): each one was followed 1.1-1.3 s later by one engine stall of 45-70 ms
// ([engine-stall] controlAndScheduleMs) while the panel left variable refresh and DWM started composing: Windows retired no
// frame, so the display queue had no capacity. Under explicit Vsync the real frame then waits for capacity without a limit
// (EngineController.cpp, "The real frame waits"), the pair behind it waits in the scheduler (capacity 2) and the reader stops.
// When Windows retires frames again, the waiting real frame (45-70 ms old) and then the next one go out on consecutive
// refreshes: a freeze, then a catch-up burst of stale pictures.
//
// What this changes: a real frame that has waited longer than limitMs() for display capacity while the pair queued behind it
// is ready (its GPU work complete) is dropped and counted. That pair takes its place, the reader goes on (the scheduler has room
// again) and when Windows retires frames again the newest picture goes out. Its generated frames, past their deadlines by then,
// go by the existing rules. Nothing is moved: no frame gets a later deadline and the schedule's line is not touched.
//
// limitMs: 1.5 refresh periods x the sync interval, at least 20 ms (179.952 Hz: 20 ms; 64 Hz: 23.4 ms; 60 Hz: 25 ms). While the
// display keeps up, capacity comes back within one refresh x the sync interval (always under the limit) and the pair behind is
// ready about one content interval after this one, so nothing changes in steady play.
// Rollback: VEYRA_TEST_RP_LEGACY_RIDE_THROUGH = 1 (or PACKAGE19 = 1): the real frame waits as in Package 19 (the case is still
// counted, as keptWaiting). Pure and portable; tests: tests/remoteplay/RideThroughTests.inc.
#include <algorithm>
#include <cstdint>

namespace veyra::engine {

class PushRideThrough {
public:
    static constexpr double kMinWaitMs = 20.0, kRefreshes = 1.5;
    // Drops less than 250 ms apart belong to one capacity loss (an episode).
    static constexpr std::int64_t kEpisodeGap100ns = 2500000;

    // How long a ready real frame may wait for display capacity before a ready pair behind it takes its place. refreshHz: the
    // monitor's known refresh (0 or outside 10-1000 Hz: unknown, the 20 ms floor); syncInterval: refreshes per Present (0 or 1:
    // one; at most 4 counted).
    static double limitMs(double refreshHz, unsigned syncInterval) {
        const double period = refreshHz >= 10.0 && refreshHz <= 1000.0 ? 1000.0 / refreshHz : 0.0;
        return std::max(kMinWaitMs, kRefreshes * period * double(std::clamp(syncInterval, 1u, 4u)));
    }
    // Is the waiting real frame given up? Only past the limit, only for a ready pair behind it, only when not restored.
    static bool givesWay(double waitedMs, double limit, bool newerReady, bool enabled) {
        return enabled && newerReady && waitedMs > limit;
    }

    // A real frame was dropped after waiting waitedMs for capacity (now: host 100 ns).
    void dropped(std::int64_t now100ns, double waitedMs) {
        if (lastDrop100ns_ == 0 || now100ns - lastDrop100ns_ > kEpisodeGap100ns) ++episodes_;
        lastDrop100ns_ = now100ns;
        ++drops_;
        waitSumMs_ += waitedMs;
        maxWaitMs_ = std::max(maxWaitMs_, waitedMs);
        awaitingResume_ = true;
    }
    // Restored to Package 19: a real frame met the same case and kept waiting (counted once per frame, for the comparison).
    void keptWaiting() { ++kept_; }
    // A real frame went out, ageMs after its capture arrived: the first one after drops is the picture Windows showed when it
    // resumed.
    void realPresented(double ageMs) {
        if (!awaitingResume_) return;
        awaitingResume_ = false;
        ++resumed_;
        resumeAgeSumMs_ += ageMs;
        lastResumeAgeMs_ = ageMs;
    }

    std::uint64_t drops() const { return drops_; }
    std::uint64_t episodes() const { return episodes_; }
    std::uint64_t kept() const { return kept_; }
    std::uint64_t resumed() const { return resumed_; }
    double meanWaitMs() const { return drops_ ? waitSumMs_ / double(drops_) : -1.0; }
    double maxWaitMs() const { return drops_ ? maxWaitMs_ : -1.0; }
    double meanResumeAgeMs() const { return resumed_ ? resumeAgeSumMs_ / double(resumed_) : -1.0; }
    double lastResumeAgeMs() const { return resumed_ ? lastResumeAgeMs_ : -1.0; }
    // Totals that change the evidence line (drops or kept cases).
    std::uint64_t events() const { return drops_ + kept_; }

private:
    std::uint64_t drops_ = 0, episodes_ = 0, kept_ = 0, resumed_ = 0;
    std::int64_t lastDrop100ns_ = 0;
    double waitSumMs_ = 0, maxWaitMs_ = 0, resumeAgeSumMs_ = 0, lastResumeAgeMs_ = 0;
    bool awaitingResume_ = false;
};

}  // namespace veyra::engine
