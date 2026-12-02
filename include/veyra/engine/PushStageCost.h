// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Stream "s13-lat" (the owner, 30 Nov 2026: "Identify the exact DLSS 5 feature, runtime and processing path responsible for
// its reported latency. Measure its individual contribution rather than confusing it with NVIDIA VFG or total application
// delay"). Package 17 printed one number for everything between the colour conversion and frame generation's input
// (gpu_baseTail) and one for a whole generated frame (gpu_fg1). Two lines per 10 s now name the parts, from GPU
// timestamp queries the graph takes in its own command lists (pipeline/EnhanceGraph.cpp, diagnostics/GpuTimer.h):
//
//   [base-cost]     baseTail and its parts per real frame: clean, motion, sr, aa, copy (the 1:1 copy into the work
//                   texture), enhance (the whole "AI picture enhancement" envelope), trueHdr (RTX Video HDR: its 8-bit
//                   encode and evaluate), finalWrite (the output encode into the real frame), other (what no part
//                   names); and the generated frames: fgIn1 (the copy into the generator's input, the cut test, the real
//                   frame's compose), fgRun1 / fgRun2 (the end of our list -> the start of the list that copies the
//                   generated frame back: an UPPER BOUND of the hand-over plus the generator's own run, because whatever
//                   else the card did in that gap, a present blit for example, is inside it: review 1 S7), fgOut1 /
//                   fgOut2 (the copy back and the composes on the generated frame).
//   [enhance-cost]  only while the enhancement runs: motion (the optical flow it needs and its adaptations), reduce (to
//                   the processing size + the 8-bit encode, all layers), listGap (time on the GPU's clock between the
//                   list that ends with a layer's encode and the list that starts with its evaluate: the runtime needs a
//                   fresh list, and the engine thread records it meanwhile; an UPPER BOUND of the card's idle time there,
//                   a present blit can run in it), layer1..4 (each layer's evaluate + 8-bit decode), apply (the
//                   change composed onto the full-size picture, the stabiliser included), rest (between those: a
//                   layer's composite for the next layer), total = motion + (first reduction .. end of apply), and
//                   beforeFirstGenerated: how much of the total the first generated frame waits for. All of it: frame
//                   generation interpolates between two ENHANCED real frames, so its input copy follows the last stage.
//
// Cost: two timestamp queries per new stage and real frame in lists that are recorded anyway (nine stages: 18 EndQuery
// calls and up to nine 16-byte resolves per real frame), a fixed ring per value, one sort per value and 10 s. Engine owner
// thread only. Nothing waits for it: the queries are read back after the frame's fence completed (GpuTimer::collect).
// One window per process: the engine clears it when a session starts and when the settings revision changes, so a line
// never mixes two configurations (review 1 S8); the long explanation is printed with the first line of each kind only.
// VEYRA_TEST_RP_LEGACY_STAGE_COST = 1 (or PACKAGE17 = 1) takes the queries and both lines out.
// Software timing on the GPU's clock, not photons; WARP runs prove the bookkeeping, never a time.
// Portable, header-only. Tests: tests/remoteplay/StageCostTests.inc.
#include "veyra/engine/PushFgHealth.h"
#include <array>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

namespace veyra::engine {

// One stage's timestamps of one real frame (ticks of the queue's clock; measured = both were read back).
struct PushStageTick {
    std::uint64_t begin = 0, end = 0;
    bool measured = false;
};
inline constexpr unsigned kPushStageLayers = 4;
struct PushStageFrame {
    std::uint64_t frequency = 0;   // ticks per second
    PushStageTick baseTail, clean, motion, sr, copy, apply, trueHdr, finalWrite, fg1, fg2, fgRun1, fgRun2;
    std::array<PushStageTick, 2> aa{};
    std::array<PushStageTick, kPushStageLayers> reduce{}, layer{};
};

// A stage's time in ms, -1 when it did not run or was not read.
inline double pushStageMs(const PushStageTick& t, std::uint64_t frequency) {
    if (!t.measured || !frequency || t.end < t.begin) return -1.0;
    return double(t.end - t.begin) * 1000.0 / double(frequency);
}
// From the end of `a` to the start of `b` (a gap between two stages), -1 when either is unknown, 0 when they overlap.
inline double pushStageGapMs(const PushStageTick& a, const PushStageTick& b, std::uint64_t frequency) {
    if (!a.measured || !b.measured || !frequency) return -1.0;
    return b.begin > a.end ? double(b.begin - a.end) * 1000.0 / double(frequency) : 0.0;
}

// The parts of one real frame (ms; -1 = not there).
struct PushStageParts {
    double baseTail = -1, clean = -1, motion = -1, sr = -1, aa = -1, copy = -1, enhance = -1, trueHdr = -1, finalWrite = -1, other = -1;
    double fgIn1 = -1, fgRun1 = -1, fgOut1 = -1, fgRun2 = -1, fgOut2 = -1;
    unsigned layers = 0;   // enhancement layers that ran in this frame
    double reduce = -1, listGap = -1, apply = -1, rest = -1, total = -1;
    std::array<double, kPushStageLayers> layer{-1, -1, -1, -1};
};
inline PushStageParts pushStageParts(const PushStageFrame& f) {
    PushStageParts p;
    const auto ms = [&](const PushStageTick& t) { return pushStageMs(t, f.frequency); };
    const auto known = [](double v) { return v >= 0 ? v : 0.0; };
    p.baseTail = ms(f.baseTail);
    p.clean = ms(f.clean);
    p.motion = ms(f.motion);
    p.sr = ms(f.sr);
    p.copy = ms(f.copy);
    p.trueHdr = ms(f.trueHdr);
    p.finalWrite = ms(f.finalWrite);
    for (const auto& a : f.aa)
        if (a.measured) p.aa = known(p.aa) + known(ms(a));
    // The enhancement: its layers, the lists' gap, the envelope from the first reduction to the end of the apply.
    double reduce = 0, gap = 0, layers = 0;
    const PushStageTick* first = nullptr;
    for (unsigned i = 0; i < kPushStageLayers; ++i) {
        if (!f.layer[i].measured) continue;
        ++p.layers;
        p.layer[i] = ms(f.layer[i]);
        layers += known(p.layer[i]);
        if (f.reduce[i].measured) {
            if (!first) first = &f.reduce[i];
            reduce += known(ms(f.reduce[i]));
            gap += known(pushStageGapMs(f.reduce[i], f.layer[i], f.frequency));
        }
    }
    if (p.layers) {
        p.reduce = first ? reduce : -1.0;
        p.listGap = first ? gap : -1.0;
        p.apply = ms(f.apply);
        double envelope = -1;
        if (first && f.apply.measured && f.frequency && f.apply.end >= first->begin)
            envelope = double(f.apply.end - first->begin) * 1000.0 / double(f.frequency);
        else envelope = known(p.reduce) + known(p.listGap) + layers + known(p.apply);   // a part was not timed: what is known
        p.rest = std::max(0.0, envelope - known(p.reduce) - known(p.listGap) - layers - known(p.apply));
        p.enhance = envelope;
        p.total = envelope + known(p.motion);
    }
    if (p.baseTail >= 0) {
        // With a layer the motion is the enhancement's; it is still its own row in [base-cost].
        const double named = known(p.clean) + known(p.motion) + known(p.sr) + known(p.aa) + known(p.copy) + known(p.enhance) + known(p.trueHdr) + known(p.finalWrite);
        p.other = std::max(0.0, p.baseTail - named);
    }
    // The generated frames. Fg1 starts before the copy into the generator's input; FgRun starts at the end of our list.
    if (f.fg1.measured && f.fgRun1.measured && f.frequency && f.fgRun1.begin >= f.fg1.begin && f.fg1.end >= f.fgRun1.end) {
        p.fgIn1 = double(f.fgRun1.begin - f.fg1.begin) * 1000.0 / double(f.frequency);
        p.fgRun1 = ms(f.fgRun1);
        p.fgOut1 = double(f.fg1.end - f.fgRun1.end) * 1000.0 / double(f.frequency);
    }
    if (f.fg2.measured && f.fgRun2.measured && f.frequency && f.fg2.end >= f.fgRun2.end) {
        p.fgRun2 = ms(f.fgRun2);
        p.fgOut2 = double(f.fg2.end - f.fgRun2.end) * 1000.0 / double(f.frequency);
    }
    return p;
}

class PushStageCost {
public:
    static constexpr std::int64_t kWindow100ns = 100000000;   // 10 s
    struct Lines {
        std::string base, enhance;   // empty: nothing to print (no frame, or no layer ran)
    };
    // One real frame whose base list was timed (frames without a baseTail sample are not counted).
    void add(const PushStageFrame& frame) {
        const PushStageParts p = pushStageParts(frame);
        if (p.baseTail < 0) return;
        ++frames_;
        base_[kBaseTail].add(p.baseTail);
        base_[kClean].add(p.clean);
        base_[kMotion].add(p.motion);
        base_[kSr].add(p.sr);
        base_[kAa].add(p.aa);
        base_[kCopy].add(p.copy);
        base_[kEnhance].add(p.enhance);
        base_[kTrueHdr].add(p.trueHdr);
        base_[kFinalWrite].add(p.finalWrite);
        base_[kOther].add(p.other);
        base_[kFgIn1].add(p.fgIn1);
        base_[kFgRun1].add(p.fgRun1);
        base_[kFgOut1].add(p.fgOut1);
        base_[kFgRun2].add(p.fgRun2);
        base_[kFgOut2].add(p.fgOut2);
        if (!p.layers) return;
        ++enhanceFrames_;
        layersMax_ = std::max(layersMax_, p.layers);
        enh_[kEMotion].add(p.motion);
        enh_[kEReduce].add(p.reduce);
        enh_[kEGap].add(p.listGap);
        for (unsigned i = 0; i < kPushStageLayers; ++i) enh_[kELayer + i].add(p.layer[i]);
        enh_[kEApply].add(p.apply);
        enh_[kERest].add(p.rest);
        enh_[kETotal].add(p.total);
        enh_[kEBaseTail].add(p.baseTail);
        enh_[kETrueHdr].add(p.trueHdr);
        enh_[kEAa].add(p.aa);
    }
    // Once a second; the lines when 10 s have passed since the window began.
    Lines second(std::int64_t now100ns) {
        if (!windowStart100ns_) { windowStart100ns_ = now100ns; return {}; }
        if (now100ns - windowStart100ns_ < kWindow100ns) return {};
        Lines lines = format(double(now100ns - windowStart100ns_) / 1e7);
        clear();
        windowStart100ns_ = now100ns;
        return lines;
    }
    void clear() {
        for (auto& r : base_) r.clear();
        for (auto& r : enh_) r.clear();
        frames_ = enhanceFrames_ = 0;
        layersMax_ = 0;
        windowStart100ns_ = 0;
    }
    std::uint64_t frames() const { return frames_; }
    std::uint64_t enhanceFrames() const { return enhanceFrames_; }
    Lines format(double seconds) {
        Lines out;
        if (!frames_) return out;
        static constexpr std::array<const char*, kBaseCount> names{"baseTail", "clean", "motion", "sr", "aa", "copy", "enhance", "trueHdr", "finalWrite", "other",
                                                                   "fgIn1", "fgRun1", "fgOut1", "fgRun2", "fgOut2"};
        std::string t = std::format("windowS={:.1f} frames={}", seconds, frames_);
        for (std::size_t i = 0; i < kBaseCount; ++i) {
            const auto s = base_[i].summary(scratch_);
            t += std::format(" {}P50Ms={} {}P95Ms={}", names[i], num(s.p50), names[i], num(s.p95));
        }
        if (!baseExplained_)
            t += " (GPU timestamps per real frame, ms, -1 = did not run: baseTail = everything between the colour conversion and frame generation's "
                 "input, and its parts: clean, motion (optical flow and its adaptations), sr, aa (anti-aliasing), copy (the 1:1 copy into the work texture), "
                 "enhance (AI picture enhancement, see [enhance-cost]), trueHdr (RTX Video HDR: 8-bit encode + evaluate), finalWrite (output encode into "
                 "the real frame), other (not named); fgIn = the copy into the generator's input, the cut test and the real frame's compose; fgRun = the "
                 "end of our list -> the start of the list that copies the generated frame back: at most the hand-over + the generator's own run (a "
                 "present blit the card ran meanwhile is inside it); fgOut = that copy and the composes on the generated frame; software timing, not "
                 "photons; this text once per run)";
        else t += " (fields: see the first [base-cost] line of this run)";
        baseExplained_ = true;
        out.base = std::move(t);
        if (!enhanceFrames_) return out;
        std::string e = std::format("windowS={:.1f} frames={} layers={}", seconds, enhanceFrames_, layersMax_);
        const auto field = [&](const char* name, std::size_t index, bool withMax = false) {
            const auto s = enh_[index].summary(scratch_);
            e += std::format(" {}P50Ms={} {}P95Ms={}", name, num(s.p50), name, num(s.p95));
            if (withMax) e += std::format(" {}MaxMs={}", name, num(s.max));
        };
        field("motion", kEMotion);
        field("reduce", kEReduce);
        field("listGap", kEGap);
        static constexpr std::array<const char*, kPushStageLayers> layerNames{"layer1", "layer2", "layer3", "layer4"};
        for (unsigned i = 0; i < kPushStageLayers; ++i)
            if (i < 2 || i < layersMax_) field(layerNames[i], kELayer + i);
        field("apply", kEApply);
        field("rest", kERest);
        field("total", kETotal, true);
        // Every stage of the enhancement precedes the copy into the generator's input: the first generated frame waits for all of it.
        field("beforeFirstGenerated", kETotal);
        const auto total = enh_[kETotal].summary(scratch_);
        const auto tail = enh_[kEBaseTail].summary(scratch_);
        e += std::format(" shareOfBaseTailPct={}", total.p50 >= 0 && tail.p50 > 0 ? num(100.0 * total.p50 / tail.p50, 1) : std::string("-1"));
        field("baseTail", kEBaseTail);
        field("trueHdr", kETrueHdr);
        field("aa", kEAa);
        if (!enhanceExplained_)
            e += " (AI picture enhancement: NVIDIA's neural runtime through NGX feature 18 on the decoded picture, per real frame, GPU timestamps in ms: "
                 "motion = the optical flow it needs and its adaptations; reduce = reduction to the processing size + 8-bit encode; listGap = time between "
                 "the list that ends with the encode and the list that starts with the evaluate: at most the card's idle time there (a present blit can "
                 "run in it); layerN = that layer's evaluate + 8-bit decode; apply = the change composed onto the full-size picture; rest = between "
                 "those; total = motion + first reduction .. end of apply; beforeFirstGenerated = total, because frame generation reads the enhanced "
                 "frame; trueHdr and aa run with the enhancement off as well and are NOT in the total; not NVIDIA's game-integrated DLSS; software "
                 "timing, not photons; this text once per run)";
        else e += " (fields: see the first [enhance-cost] line of this run)";
        enhanceExplained_ = true;
        out.enhance = std::move(e);
        return out;
    }

private:
    enum : std::size_t { kBaseTail, kClean, kMotion, kSr, kAa, kCopy, kEnhance, kTrueHdr, kFinalWrite, kOther, kFgIn1, kFgRun1, kFgOut1, kFgRun2, kFgOut2, kBaseCount };
    enum : std::size_t { kEMotion, kEReduce, kEGap, kELayer, kEApply = kELayer + kPushStageLayers, kERest, kETotal, kEBaseTail, kETrueHdr, kEAa, kEnhCount };
    static std::string num(double v, int digits = 3) {
        if (v < 0) return "-1";
        return std::format("{:.{}f}", v, digits);
    }
    std::array<PushSampleRing<512>, kBaseCount> base_{};
    std::array<PushSampleRing<512>, kEnhCount> enh_{};
    std::vector<double> scratch_ = std::vector<double>(512);
    std::uint64_t frames_ = 0, enhanceFrames_ = 0;
    unsigned layersMax_ = 0;
    std::int64_t windowStart100ns_ = 0;
    bool baseExplained_ = false, enhanceExplained_ = false;   // kept across clear(): once per run
};

// The process's one window (engine owner thread only).
inline PushStageCost& pushStageCost() {
    static PushStageCost cost;
    return cost;
}

}  // namespace veyra::engine
