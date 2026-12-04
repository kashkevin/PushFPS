// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 19 (stream "s14-present", B1; out/research/S14_PRESENT.md A4): the hold on a composed fixed refresh.
//
// When PushFPS is fullscreen but not in front (or anything else makes Windows compose the picture), the panel runs at its
// fixed 179.952 Hz and every frame should stay exactly k = refresh / fps refreshes (2 at 90 FPS). His Package 18 session
// (32 min of it composed): 24 % of frames held 1 refresh, 54 % held 2, 21 % held 3. By the Present's phase after the vblank
// the even share was 34-67 %: about a third of the landings vary at EVERY phase, so moving the Present to a fixed phase
// (Package 17's opt-in lock, engine/PushPhaseLock.h) alone can reach ~65 %, not 90 %.
//
// The hold, only in that state:
//   1. SyncInterval k: each Present asks Windows to keep the frame k vblanks ("1 through 4 - Synchronize presentation after
//      the nth vertical blank", IDXGISwapChain::Present). Whether the composition keeps a windowed flip-model frame for k
//      vblanks on his Windows is NOT documented: it is measured (3).
//   2. The phase lock: a paced, GPU-ready frame is presented at the latest point at or before its deadline that lies
//      kOffsetMs after a vblank (never later than its deadline), so consecutive frames are exactly k refreshes apart and
//      land in the same, early part of the refresh (his most consistent bins were just after / just before the vblank).
//   3. It proves itself on his PC, every time: a 10 s window without the hold (baseline), then a 10 s window with it
//      (trial), from the [cadence] measures of the same windows, twice (kPairs). It is kept only when EVERY trial beats its
//      baseline: the even share (the middle of evenPctMin..evenPctMax) at least kGainPoints higher, the frames waiting for
//      display capacity at most kWaitSlack and those dropped for it at most kDropSlack above the baseline, and the way from
//      the capture callback to the screen (the delay readout plus the Present-to-screen median) at most kTotalSlackMs =
//      0.5 ms longer (T4). A window without that whole-way measure decides nothing. Otherwise, and whenever a trial or a
//      kept hold ends for any reason but a change of the foreground window, it backs off for 1, 2, 4, 8, then 15 minutes.
//      While kept, every window is checked the same way against the baselines' mean (kKeepPoints).
// Never under variable refresh or independent flip: the state needs a whole 10 s window of a composed path whose refresh
// clock runs at the panel's own rate (within 2 %) with k >= 2 and, on 90 % of its Presents, evidence that Windows composes
// (PushFPS not in front, or its window not covering its monitor); every Present re-checks it from the last frame-statistics
// reading; kExitReadings Presents that do not qualify, a change of k, or any change of the foreground window end the hold
// at once (when he clicks PushFPS back to the front the driver goes to independent flip + VRR, where a sync interval
// above 1 must not be used).
// Cost: O(1) per Present, one comparison per 10 s window; no wait, no allocation.
// What it can cost (MEASURED in the next log, [cadence] hold* fields and [present-hold] lines, which give both windows'
// readout, Present-to-screen and their sum): the lock presents a frame earlier inside its refresh, so the delay readout
// (callback -> Present returned) gets SMALLER and the Present-to-screen part larger by the same amount; that is not a gain
// and must not be read as one. A frame that is ready early can wait behind the previous one's k refreshes. Only the sum
// says what the hold added; the trial refuses more than kTotalSlackMs (Package 18 in that state: readout about 34.1 ms,
// Present-to-screen P50 11.5 / P95 16.9 ms).
// OFF BY DEFAULT since re-check 1 (N1, 3 Dec): the keep rule judges whole 10 s windows of the capture-to-screen way, and
// his unfocused Package 18 windows differ by a median 1.47 ms on their own (SD 1.29 ms), so a free hold and a +1 ms hold
// would be decided alike. It runs only with the test line VEYRA_TEST_RP_COMPOSED_HOLD=1 (environment or slipstream.ini)
// until a per-frame delay measure that the scene does not move (deadline to the vblank that showed the frame) decides it.
// Rollback: VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD = 1 (or VEYRA_TEST_RP_LEGACY_PACKAGE18 = 1) keeps it off even with the line:
// Package 18 (sync interval 1, every frame at its deadline). Pure and portable; tests: tests/remoteplay/ComposedHoldTests.inc.
#include <cmath>
#include <cstdint>

namespace veyra::engine {

// The test line that turns the hold on (re-check 1 N1), and the rule: on only with the line and without the rollback.
inline constexpr const char* kPushComposedHoldTestLine = "VEYRA_TEST_RP_COMPOSED_HOLD";
constexpr bool pushComposedHoldEnabled(bool testLine, bool legacy) { return testLine && !legacy; }

// What one Present can tell (from the last frame-statistics reading and the presenter's own facts).
struct PushComposedHoldReading {
    bool switchOn = false;            // the hold is allowed (not rolled back)
    bool vsync = false;               // the chain presents with a sync interval (not Automatic, not tearing)
    double period100ns = 0;           // the refresh period from the last two statistics readings (0 unknown)
    double nominalPeriod100ns = 0;    // 1e7 / the panel's refresh rate from the display query (0 unknown)
    double outputInterval100ns = 0;   // the content interval / the multiplier (the Present spacing wanted)
    bool clockStill = false;          // the last reading's refresh count stood still (variable refresh / independent flip)
    bool directFlip = false;          // the driver reports independent flip
    bool driverVrr = false;           // the driver reports variable refresh active
};

// k (2..4) when this Present is on a composed path at the panel's fixed refresh with a whole number of refreshes per
// frame, else 0.
inline int pushComposedHoldRefreshes(const PushComposedHoldReading& r) {
    if (!r.switchOn || !r.vsync || r.clockStill || r.directFlip || r.driverVrr) return 0;
    if (!(r.period100ns > 0) || !(r.nominalPeriod100ns > 0) || !(r.outputInterval100ns > 0)) return 0;
    if (std::abs(r.period100ns - r.nominalPeriod100ns) > 0.02 * r.nominalPeriod100ns) return 0;   // not the panel's own rate
    const double ratio = r.outputInterval100ns / r.period100ns, k = std::round(ratio);
    if (k < 2 || k > 4 || std::abs(ratio - k) > 0.03 * k) return 0;
    return int(k);
}

// One [cadence] window, as the hold judges it.
struct PushComposedHoldWindow {
    bool composedFixed = false;       // path composed, refresh clock running at the panel's rate, k >= 2
    int k = 0;
    double evenPctMin = -1, evenPctMax = -1, coveredPct = -1;
    std::uint64_t waits = 0;          // frames that waited for display capacity
    std::uint64_t drops = 0;          // frames dropped for display capacity
    double toScreenP50Ms = -1;        // Present -> vblank median of the window (-1 unknown)
    double readoutMs = -1;            // the delay readout (capture callback -> real frame's Present returned), the window's mean
    // Package 20 (stream "s15-time", the per-frame measure the Package 19 review asked for): the mean of each dated frame's
    // first vblank minus its deadline ([cadence] frameDelayMeanMs; PushOnScreenCadence::vblankMinusDeadlineMs). It holds only
    // what comes after the schedule (Windows' queue and composition, the sync interval, the Present phase), so a hold that adds
    // a refresh shows up here whatever the scene does to the capture or the GPU. Signed; kNoFrameDelay when not measured.
    double frameDelayMs = -1.0e9;
};
inline constexpr double kPushNoFrameDelay = -1.0e9;

// Review 1 (S14_PRESENT_REVIEW1, M1-M3, S3), 3 Dec 2026:
//   - entry needs evidence of composition on (nearly) every Present of a whole window: PushFPS not in front, or its window
//     not covering its monitor (a focused fullscreen window at a fixed refresh may flip independently, where a sync interval
//     above 1 must never be used); the foreground flag is read on every Present while the hold is not off;
//   - a change of k while the hold applies (the multiplier or the frame interval changed: Smoothness Mode, the adaptive
//     multiplier) ends it at once;
//   - a trial or hold that ends for any reason but a change of the foreground window (a window it could not measure, a
//     change of k, Presents that stop qualifying, a worse window) backs off for 1, 2, 4, 8 and then 15 minutes, growing for
//     the whole session: it cannot switch on and off every few seconds;
//   - kept only after kPairs baseline / trial pairs, EVERY pair passing: even share +kGainPoints, capacity waits at most
//     kWaitSlack and drops at most kDropSlack above the baseline, and the whole way from the capture callback to the screen
//     (readout + Present-to-screen median) at most kTotalSlackMs = 0.5 ms longer (T4); a window without that whole-way
//     measure judges nothing and counts as not measurable. One noisy window cannot keep it.
class PushComposedHold {
public:
    enum class State : std::uint8_t { Off, Baseline, Trial, Hold, Backoff };
    static constexpr double kGainPoints = 10.0, kKeepPoints = 5.0, kOffsetMs = 0.3;
    // The way from the capture callback to the screen (readout + Present-to-screen) may not grow by more than this (T4). The
    // lock moves time from the readout to the Present-to-screen part; only their sum says what the hold added.
    static constexpr double kTotalSlackMs = 0.5;
    static constexpr std::uint64_t kWaitSlack = 3, kDropSlack = 2;   // per 10 s window (900 frames at 90 FPS)
    static constexpr unsigned kExitReadings = 3;
    static constexpr unsigned kPairs = 2;                 // baseline / trial pairs, all passing, before a hold is kept
    static constexpr unsigned kHoldUnmeasured = 3;        // windows in a row a kept hold may go unmeasured
    static constexpr double kMinCoveredPct = 50.0;        // a window whose holds cover less than this judges nothing
    static constexpr double kMinEvidenceShare = 0.9;      // Presents of a window with evidence of composition
    static constexpr double kBackoffFirstMs = 60000.0, kBackoffMaxMs = 900000.0;   // 1, 2, 4, 8, 15, 15 ... minutes

    // Before every Present: k from pushComposedHoldRefreshes (0 = this Present does not qualify), the foreground flag and
    // whether PushFPS's window covers its monitor as the presenter knows them now (-1 unknown). Returns the sync interval to
    // use (1 = Package 18).
    unsigned present(int k, int foreground, int covers, double nowMs) {
        const bool composition = foreground == 0 || covers == 0;   // Windows composes: not in front, or not covering
        const int qk = composition ? k : 0;
        ++windowPresents_;
        if (qk > 0) ++windowQualified_;
        if (state_ != State::Off && foreground != foreground_) {
            leave("foreground-changed", nowMs);   // his own action: never a backoff
        } else if (qk > 0 && state_ != State::Off && state_ != State::Backoff && qk != k_) {
            if (applying()) backoff("refreshes-per-frame-changed", nowMs);   // review 1 M1: never a stale sync interval
            else leave("refreshes-per-frame-changed", nowMs);
        } else if (qk > 0) {
            bad_ = 0;
        } else if (++bad_ >= kExitReadings) {
            if (applying()) backoff("not-composed-fixed", nowMs);   // review 1 M2
            else leave("not-composed-fixed", nowMs);
        }
        if (state_ == State::Off && qk > 0) { foreground_ = foreground; k_ = qk; }   // entered only by a window (window())
        return applying() ? unsigned(k_) : 1u;
    }
    // At the end of every [cadence] window (10 s). Returns true when the state changed (the caller logs the decision).
    bool window(const PushComposedHoldWindow& w, double nowMs) {
        const State before = state_;
        const bool pure = pure_;   // no state change since the last window's end
        const bool evidence = windowPresents_ > 0 && double(windowQualified_) >= kMinEvidenceShare * double(windowPresents_);
        windowPresents_ = windowQualified_ = 0;
        const bool composedFixed = w.composedFixed && evidence;
        const bool valid = composedFixed && w.evenPctMin >= 0 && w.evenPctMax >= w.evenPctMin && w.coveredPct >= kMinCoveredPct;
        const Measure m{valid ? (w.evenPctMin + w.evenPctMax) / 2 : -1, w.waits, w.drops, w.toScreenP50Ms, w.readoutMs, w.frameDelayMs};
        if (!composedFixed) {
            if (applying()) backoff("window-not-composed-fixed", nowMs);
            else if (state_ != State::Off) leave("window-not-composed-fixed", nowMs);
            pure_ = true;
            return state_ != before;
        }
        switch (state_) {
        case State::Off:   // a whole window of the state: the next one is the baseline
            set(State::Baseline, "composed-fixed-refresh", nowMs);
            k_ = w.k;
            pairs_ = 0;
            break;
        case State::Baseline:
            if (!pure || !valid || !m.measured()) break;   // measure again (nothing was applied)
            if (w.k != k_) { k_ = w.k; break; }               // the rate moved: measure again at the new k
            base_[pairs_] = m;
            set(State::Trial, pairs_ == 0 ? "baseline-measured" : "baseline-measured-again", nowMs);
            ++trials_;
            break;
        case State::Trial:
            if (!pure || !valid || !m.measured()) { backoff("trial-not-measurable", nowMs); break; }   // review 1 M2
            trial_ = m;
            if (const char* why = worse(m, base_[pairs_], kGainPoints)) { backoff(why, nowMs); break; }
            if (++pairs_ < kPairs) { set(State::Baseline, "trial-better-measure-again", nowMs); break; }
            set(State::Hold, "trials-better", nowMs);
            holdUnmeasured_ = 0;
            ++kept_;
            break;
        case State::Hold:
            if (!valid || !m.measured()) {
                if (++holdUnmeasured_ >= kHoldUnmeasured) backoff("hold-not-measurable", nowMs);
                break;
            }
            holdUnmeasured_ = 0;
            last_ = m;
            if (const char* why = worse(m, baseline(), kKeepPoints)) backoff(why, nowMs);
            break;
        case State::Backoff:
            if (nowMs >= backoffUntil_) {
                set(State::Baseline, "backoff-over", nowMs);
                k_ = w.k;
                pairs_ = 0;
            }
            break;
        }
        pure_ = true;   // the next window starts now, wholly in the state just decided
        return state_ != before;
    }
    State state() const { return state_; }
    bool applying() const { return state_ == State::Trial || state_ == State::Hold; }
    bool lock() const { return applying(); }
    unsigned syncInterval() const { return applying() ? unsigned(k_) : 1u; }
    const char* reason() const { return reason_; }
    std::uint64_t trials() const { return trials_; }
    std::uint64_t kept() const { return kept_; }
    std::uint64_t backoffs() const { return backoffs_; }
    double backoffUntilMs() const { return backoffUntil_; }
    struct Measure {
        double evenMid = -1; std::uint64_t waits = 0, drops = 0; double toScreenP50Ms = -1; double readoutMs = -1;
        double frameDelayMs = kPushNoFrameDelay;   // Package 20: per-frame vblank - deadline, the window's mean (signed)
        // Capture callback -> screen: the readout plus the Present-to-screen median (-1 when either is unknown).
        double totalMs() const { return toScreenP50Ms >= 0 && readoutMs >= 0 ? readoutMs + toScreenP50Ms : -1; }
        bool hasFrameDelay() const { return frameDelayMs > kPushNoFrameDelay / 2; }
        // A window judges something when it has the per-frame delay or (Package 19's measure) the whole way.
        bool measured() const { return hasFrameDelay() || totalMs() >= 0; }
    };
    // The baseline a kept hold is checked against: the mean of the kPairs baselines (or the last one measured).
    Measure baseline() const {
        const unsigned n = pairs_ >= kPairs ? kPairs : pairs_ + 1u;
        Measure b;
        b.evenMid = 0; b.toScreenP50Ms = 0; b.readoutMs = 0;
        std::uint64_t waits = 0, drops = 0;
        bool delays = true;
        double delay = 0;
        for (unsigned i = 0; i < n; ++i) {
            b.evenMid += base_[i].evenMid / n; b.toScreenP50Ms += base_[i].toScreenP50Ms / n; b.readoutMs += base_[i].readoutMs / n;
            waits += base_[i].waits; drops += base_[i].drops;
            delays = delays && base_[i].hasFrameDelay();
            delay += base_[i].frameDelayMs / n;
        }
        b.waits = waits / n; b.drops = drops / n;
        b.frameDelayMs = delays ? delay : kPushNoFrameDelay;
        return b;
    }
    const Measure& trial() const { return trial_; }
    const Measure& last() const { return last_; }
    static const char* name(State s) {
        switch (s) {
        case State::Off: return "off";
        case State::Baseline: return "baseline";
        case State::Trial: return "trial";
        case State::Hold: return "hold";
        case State::Backoff: return "backoff";
        }
        return "?";
    }

private:
    // Why a measured window is not good enough against a baseline (nullptr: it is). Both have the whole-way measure.
    static const char* worse(const Measure& m, const Measure& base, double points) {
        if (m.evenMid < base.evenMid + points) return "even-share-not-better";
        if (m.waits > base.waits + kWaitSlack) return "capacity-waits";
        if (m.drops > base.drops + kDropSlack) return "capacity-drops";
        // Package 20: with the per-frame delay on both sides it decides alone (the scene moves the whole-way readout by a median
        // 1.47 ms between his unfocused windows, the reviewer's numbers, more than the 0.5 ms this rule allows); without it on
        // both, Package 19's whole-way rule as before, and a window with neither judges nothing (measured()).
        if (m.hasFrameDelay() && base.hasFrameDelay()) {
            if (m.frameDelayMs > base.frameDelayMs + kTotalSlackMs) return "frame-delay-longer";
            return nullptr;
        }
        if (m.totalMs() < 0 || base.totalMs() < 0) return "not-comparable";
        if (m.totalMs() > base.totalMs() + kTotalSlackMs) return "capture-to-screen-longer";
        return nullptr;
    }
    void set(State s, const char* why, double) {
        if (s != state_) pure_ = false;   // the window in progress mixes two states
        state_ = s;
        reason_ = why;
    }
    void backoff(const char* why, double nowMs) {
        double wait = kBackoffFirstMs;
        for (unsigned i = 0; i < backoffStep_ && wait < kBackoffMaxMs; ++i) wait *= 2;
        if (wait > kBackoffMaxMs) wait = kBackoffMaxMs;
        ++backoffStep_;
        ++backoffs_;
        bad_ = 0;
        backoffUntil_ = nowMs + wait;
        set(State::Backoff, why, nowMs);
    }
    // Leaves the state at once (Off): a Backoff is kept (it still waits), everything else starts over.
    void leave(const char* why, double nowMs) {
        bad_ = 0;
        if (state_ == State::Off) return;
        if (state_ == State::Backoff && nowMs < backoffUntil_) { reason_ = why; return; }
        set(State::Off, why, nowMs);
    }
    State state_ = State::Off;
    const char* reason_ = "start";
    int k_ = 0, foreground_ = -1;
    unsigned bad_ = 0, pairs_ = 0, backoffStep_ = 0, holdUnmeasured_ = 0;
    std::uint64_t windowPresents_ = 0, windowQualified_ = 0;
    bool pure_ = true;
    double backoffUntil_ = 0;
    Measure base_[kPairs]{}, trial_{}, last_{};
    std::uint64_t trials_ = 0, kept_ = 0, backoffs_ = 0;
};

}  // namespace veyra::engine
