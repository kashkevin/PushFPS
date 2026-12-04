// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Package 20 stream "gpu", round 2 (the owner, 3-4 Dec 2026: Turn assist and Detail restore together "make gameplay less
// stable"; his P19b log with both on at quality Medium: fg1 P50 8.72 / P99 9.04 ms against 3.67 without, the batch P99
// 16.1 / max 18.2 ms against 8.3, deadline drops in fast turns, the multiplier down to 2X at times). The two opt-in
// features around NVIDIA VFG run on a pair only while the pairs keep their deadlines with a margin. A pair either feature
// sits out is generated exactly as with that feature switched off (EnhanceGraph: no pass of it is recorded).
//
// Per pair, at its capture (choose):
//   * TIGHT, a feature steps aside (Detail restore first: it costs the most; then Turn assist) when, since the last step,
//     a generated frame of a pair that ran a feature was ready less than tightMs before its deadline (the engine's
//     observation of readiness against the presentation deadline), or a pair that ran a feature took longer from its
//     first to its last generated frame than the frames' spacing allows (the measured GPU tail: tailMs > (frames - 1) x
//     output interval - tailTightMs: the second frame would miss its slot), or the admission's slack for this pair (its
//     model without the 10 ms grace) is below slackTightMs (a pair that arrived late: the GPU catches up without them).
//     Margins of pairs chosen before the last step say nothing about it and only re-arm the hold.
//   * HOLD: a feature that stepped aside stays aside at least holdPairs pairs, and longer while pairs stay tight. A step
//     aside within holdPairs pairs of a comeback doubles the hold (up to 16 x: a feature that keeps failing comes back
//     ever more rarely instead of flickering); a feature that stayed back 4 x holdPairs pairs starts from 1 x again.
//     Round 3 (review 1 D1, D2): the doubling is kept until the next comeback (a step that follows a step no longer
//     resets it), and within holdPairs pairs of a step aside a negative slack only re-arms the hold: the admission's
//     model is a 95th percentile over the last 1-2 s, so it still carries the cost of the feature that just stepped
//     aside, and stepping a second feature aside for it (Turn assist for Detail restore's cost) was wrong.
//     Review 1 D6: which features are aside is a set, not a count: switching one off never sends the other aside, and a
//     feature switched on (or made ready) while another is aside joins it and comes back by the same rules.
//   * LATE ARRIVAL (round 3, from his Package 19b admission samples: 5 % of pairs had a negative slack, almost all because
//     the pair arrived with little or no time left, not because of the features' cost; independent from pair to pair):
//     a negative slack that stays negative without the cost of the features that run (slack + their costs < 0) is not
//     the features' doing. That pair runs without Detail restore (the GPU catches up by its cost; Turn assist, cheap,
//     stays), nothing steps aside, no hold is re-armed (counted: lateArrivals).
//   * BACK: then one feature at a time comes back (the last one that stepped aside first) when resumeWindow pairs in a row
//     were not tight and the pairs measured without it leave room for its own measured cost: their tail's 95th
//     percentile + its tail cost + resumeMarginMs within the frames' spacing, and their batch's 95th percentile + its cost
//     + resumeMarginMs within the pair's output time (frames x output interval). Each step re-arms the hold, so the look
//     changes at most once per hold.
// Costs: the 95th percentile of the feature's own GPU time over its last 64 pairs (EnhanceGraph: Detail restore =
// detailFirst + detail2, its tail part = detail2; Turn assist = the VfgCapture stage), defaultCostMs until 8 are measured.
// Unknown inputs (NaN / negative) neither make a pair tight nor block a feature's return.
// Portable, header-only, no allocation after construction. Tests: tests/remoteplay/FeatureBudgetTests.inc.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace veyra::pipeline {

enum class PushFeature : unsigned { Detail = 0, Turn = 1 };
inline constexpr unsigned kPushFeatureCount = 2;
inline constexpr unsigned pushFeatureBit(PushFeature f) { return 1u << static_cast<unsigned>(f); }

struct PushFeatureBudgetRules {
    double tightMs = 1.0;            // a generated frame ready less than this before its deadline (or after it): tight
    double tailTightMs = 1.0;        // the measured tail within this of the frames' spacing: tight
    double slackTightMs = 0.0;       // the admission's slack (no grace) below this: tight
    std::uint32_t holdPairs = 60;    // a feature stays aside at least this many pairs (2 s at 30 FPS content)
    std::uint32_t resumeWindow = 30; // pairs in a row without tightness before one may come back
    double resumeMarginMs = 2.0;     // room needed beyond the feature's own cost
    std::array<double, kPushFeatureCount> defaultCostMs = {6.0, 1.0};      // until measured (his P19 / P19b logs)
    std::array<double, kPushFeatureCount> defaultTailCostMs = {3.0, 0.5};
};

class PushFeatureBudget {
public:
    struct Choice {
        bool detail = false, turn = false;
        unsigned ranBits() const { return (detail ? pushFeatureBit(PushFeature::Detail) : 0u) | (turn ? pushFeatureBit(PushFeature::Turn) : 0u); }
    };
    struct Counters {
        std::array<std::uint64_t, kPushFeatureCount> ran{}, aside{};   // pairs the feature was wanted and ran / sat out
        std::uint64_t steppedAside = 0, cameBack = 0, tightMargins = 0, tightTails = 0, tightSlacks = 0, lateArrivals = 0;
    };

    explicit PushFeatureBudget(PushFeatureBudgetRules r = {}) : r_(r) {}

    // One pair at its capture: what may run. slackMs: the admission's slack for this pair (NaN: unknown);
    // frames / outputIntervalMs: the pair's generated frames and their spacing (0: unknown). Returns the choice and
    // remembers it under the pair's serial (the next serial; serial() after the call).
    Choice choose(bool wantDetail, bool wantTurn, double slackMs, unsigned frames, double outputIntervalMs) {
        frames_ = frames;
        if (std::isfinite(outputIntervalMs) && outputIntervalMs > 0) interval_ = outputIntervalMs;
        const unsigned wanted = (wantDetail ? pushFeatureBit(PushFeature::Detail) : 0u) | (wantTurn ? pushFeatureBit(PushFeature::Turn) : 0u);
        ++serial_;
        if (!wanted) { asideBits_ = 0; wantedBits_ = 0; hold_ = 0; tails_ = {}; batches_ = {}; return {}; }
        // A feature newly wanted while another wanted one is aside joins it (D6).
        const unsigned added = wanted & ~wantedBits_;
        if (added && (asideBits_ & wanted & ~added)) asideBits_ |= added;
        wantedBits_ = wanted;
        // Round 3: a late arrival (the slack stays negative without what the running features cost) only skips Detail
        // restore on this pair.
        const unsigned running = wanted & ~asideBits_;
        const double runningCost = ((running & pushFeatureBit(PushFeature::Detail)) ? cost(PushFeature::Detail) : 0.0) +
                                   ((running & pushFeatureBit(PushFeature::Turn)) ? cost(PushFeature::Turn) : 0.0);
        bool lateArrival = false;
        if (std::isfinite(slackMs) && slackMs < r_.slackTightMs && slackMs + runningCost < r_.slackTightMs) {
            lateArrival = true;
            ++c_.lateArrivals;
            if (hold_) --hold_;
        }
        else if (std::isfinite(slackMs) && slackMs < r_.slackTightMs) {
            ++c_.tightSlacks;
            // D2: within holdPairs pairs of a step aside the model still carries the cost of what stepped aside.
            if (!asideSerial_ || serial_ - asideSerial_ > r_.holdPairs) tight();
            else hold_ = std::max(hold_, r_.holdPairs * holdScale_);
        }
        else if (hold_) --hold_;
        else if ((asideBits_ & wanted) && quietPairs_ >= r_.resumeWindow) {
            // The feature that comes back: the last one that stepped aside (they step aside Detail first, so Turn first).
            const PushFeature back = (asideBits_ & wanted & pushFeatureBit(PushFeature::Turn)) ? PushFeature::Turn : PushFeature::Detail;
            if (roomFor(back, slackMs)) {
                asideBits_ &= ~pushFeatureBit(back); hold_ = r_.holdPairs; stepSerial_ = serial_; quietPairs_ = 0; tails_ = {}; batches_ = {};
                backSerial_ = serial_;
                ++c_.cameBack;
            }
        }
        ++quietPairs_;
        Choice ch;
        ch.detail = wantDetail && !lateArrival && !(asideBits_ & pushFeatureBit(PushFeature::Detail));
        ch.turn = wantTurn && !(asideBits_ & pushFeatureBit(PushFeature::Turn));
        if (wantDetail) ++(ch.detail ? c_.ran : c_.aside)[static_cast<unsigned>(PushFeature::Detail)];
        if (wantTurn) ++(ch.turn ? c_.ran : c_.aside)[static_cast<unsigned>(PushFeature::Turn)];
        // Remember what this pair ran (a small ring by serial). A late arrival's frames are late whatever ran: its margins,
        // tail and times judge nothing.
        ran_[serial_ % kRing] = {serial_, lateArrival ? 0u : ch.ranBits()};
        return ch;
    }

    // Round 3 (review 1 D8): the pair with serial `pairSerial` ran neither feature after all (EnhanceGraph: a pair Lower delay
    // runs predicted): its margins and times are not theirs.
    void notRun(std::uint64_t pairSerial) {
        auto& r = ran_[pairSerial % kRing];
        if (r.serial != pairSerial) return;
        for (unsigned f = 0; f < kPushFeatureCount; ++f)
            if ((r.bits & (1u << f)) && c_.ran[f]) --c_.ran[f];
        r.bits = 0;
    }
    // The tightest margin among the generated frames of the pair with serial `pairSerial` (deadline - ready, ms).
    void noteMargin(std::uint64_t pairSerial, double marginMs) {
        if (!std::isfinite(marginMs)) return;
        const unsigned ran = ranOf(pairSerial);
        if (ran && marginMs < r_.tightMs) {
            ++c_.tightMargins;
            if (pairSerial > stepSerial_) tight(); else hold_ = std::max(hold_, r_.holdPairs * holdScale_);
        }
    }
    // A completed pair's measured GPU times (ms; negative unknown): tail = first generated frame ready -> last one ready,
    // batch = the whole group; costs of the features it ran (cost[f] < 0: not measured).
    void notePair(std::uint64_t pairSerial, double tailMs, double batchMs, std::array<double, kPushFeatureCount> costMs,
                  std::array<double, kPushFeatureCount> tailCostMs) {
        const unsigned ran = ranOf(pairSerial);
        for (unsigned f = 0; f < kPushFeatureCount; ++f) {
            if (!(ran & (1u << f))) continue;
            if (costMs[f] >= 0) push(cost_[f], costMs[f]);
            if (tailCostMs[f] >= 0) push(tailCost_[f], tailCostMs[f]);
        }
        const double spacing = frames_ >= 2 && interval_ > 0 ? double(frames_ - 1) * interval_ : -1.0;
        if (ran && spacing > 0 && tailMs >= 0 && tailMs > spacing - r_.tailTightMs) {
            ++c_.tightTails;
            if (pairSerial > stepSerial_) tight(); else hold_ = std::max(hold_, r_.holdPairs * holdScale_);
            return;
        }
        // Room measured by pairs chosen after the last step (they ran without the feature that would come back).
        if (pairSerial > stepSerial_) {
            if (tailMs >= 0) push(tails_, tailMs);
            if (batchMs >= 0) push(batches_, batchMs);
        }
    }

    std::uint64_t serial() const { return serial_; }
    // Features aside among those wanted by the last pair (0..2), and which (pushFeatureBit).
    unsigned aside() const { const unsigned b = asideBits_ & wantedBits_; return (b & 1u) + ((b >> 1) & 1u); }
    unsigned asideBits() const { return asideBits_; }
    unsigned hold() const { return hold_; }
    unsigned holdScale() const { return holdScale_; }
    const Counters& counters() const { return c_; }
    double cost(PushFeature f) const { return estimate(cost_[static_cast<unsigned>(f)], r_.defaultCostMs[static_cast<unsigned>(f)]); }
    double tailCost(PushFeature f) const { return estimate(tailCost_[static_cast<unsigned>(f)], r_.defaultTailCostMs[static_cast<unsigned>(f)]); }
    const PushFeatureBudgetRules& rules() const { return r_; }

private:
    static constexpr unsigned kRing = 16, kSamples = 64, kMinSamples = 8;
    static constexpr double kNone = -1.0;
    struct Samples { std::array<double, kSamples> v{}; unsigned n = 0, next = 0; };
    struct Ran { std::uint64_t serial = 0; unsigned bits = 0; };

    static void push(Samples& s, double ms) { s.v[s.next] = ms; s.next = (s.next + 1) % kSamples; s.n = std::min(s.n + 1, kSamples); }
    static double estimate(const Samples& s, double fallback) {
        if (s.n < kMinSamples) return fallback;
        std::array<double, kSamples> c = s.v;
        const unsigned index = (s.n * 95 + 99) / 100 - 1;
        std::nth_element(c.begin(), c.begin() + index, c.begin() + s.n);
        return c[index];
    }
    unsigned ranOf(std::uint64_t pairSerial) const {
        const auto& r = ran_[pairSerial % kRing];
        return r.serial == pairSerial ? r.bits : 0u;
    }
    // A tight pair: the next wanted feature that still runs steps aside (Detail restore first, then Turn assist). With
    // every wanted feature aside already, the hold is only re-armed.
    void tight() {
        const unsigned running = wantedBits_ & ~asideBits_;
        if (!running) { hold_ = std::max(hold_, r_.holdPairs * holdScale_); quietPairs_ = 0; return; }
        asideBits_ |= (running & pushFeatureBit(PushFeature::Detail)) ? pushFeatureBit(PushFeature::Detail) : pushFeatureBit(PushFeature::Turn);
        ++c_.steppedAside;
        // Back-off: failing soon after a comeback doubles the hold; a long good run after a comeback resets it. A step that
        // follows a step (no comeback between) keeps it (D1).
        if (backSerial_ && serial_ - backSerial_ <= r_.holdPairs) holdScale_ = std::min(holdScale_ * 2u, 16u);
        else if (backSerial_ && serial_ - backSerial_ >= 4ull * r_.holdPairs) holdScale_ = 1;
        backSerial_ = 0;
        hold_ = r_.holdPairs * holdScale_; stepSerial_ = serial_; asideSerial_ = serial_; quietPairs_ = 0; tails_ = {}; batches_ = {};
    }
    bool roomFor(PushFeature f, double slackMs) const {
        const double need = r_.resumeMarginMs;
        if (std::isfinite(slackMs) && slackMs < cost(f) + need) return false;
        const double spacing = frames_ >= 2 && interval_ > 0 ? double(frames_ - 1) * interval_ : -1.0;
        const double tail = estimate(tails_, kNone), batch = estimate(batches_, kNone);
        if (spacing > 0 && tail >= 0 && tail + tailCost(f) + need > spacing) return false;
        const double window = frames_ >= 1 && interval_ > 0 ? double(frames_) * interval_ : -1.0;
        if (window > 0 && batch >= 0 && batch + cost(f) + need > window) return false;
        return true;
    }

    PushFeatureBudgetRules r_;
    Counters c_{};
    std::array<Ran, kRing> ran_{};
    std::array<Samples, kPushFeatureCount> cost_{}, tailCost_{};
    Samples tails_{}, batches_{};   // pairs chosen since the last step
    std::uint64_t serial_ = 0, stepSerial_ = 0, backSerial_ = 0, asideSerial_ = 0;
    unsigned asideBits_ = 0, wantedBits_ = 0, hold_ = 0, quietPairs_ = 0, frames_ = 0, holdScale_ = 1;
    double interval_ = 0;
};

}  // namespace veyra::pipeline
