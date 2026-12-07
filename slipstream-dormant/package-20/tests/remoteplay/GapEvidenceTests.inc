// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19, stream "s14-present" B4 evidence: which part failed at a capture gap (engine/PushGapEvidence.h). Synthetic
// pictures and audio arrivals only.
#include "veyra/engine/PushGapEvidence.h"
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gap_evidence_tests {
using namespace veyra::engine;
// A textured scene seen through a camera that moved `pan` points to the left (the content moves right by pan).
inline std::vector<std::uint8_t> thumb(double pan, double level = 1.0) {
    std::vector<std::uint8_t> v(kPushThumbBytes);
    for (int y = 0; y < kPushThumbH; ++y)
        for (int x = 0; x < kPushThumbW; ++x) {
            const double fx = double(x) - pan, fy = double(y);
            const double t = 120 + 50 * std::sin(0.37 * fx + 0.6 * std::sin(0.11 * fy)) + 35 * std::sin(0.23 * fy + 0.05 * fx) + 25 * std::sin(0.91 * fx + 0.53 * fy);
            v[std::size_t(y * kPushThumbW + x)] = static_cast<std::uint8_t>(std::clamp(std::floor(t * level + 0.5), 0.0, 255.0));
        }
    return v;
}
// Audio blocks every `step` ms from `from` to `to`, skipping (silenceFrom, silenceTo).
inline std::vector<std::pair<double, bool>> audioBlocks(double from, double to, double step, double silenceFrom = 0, double silenceTo = 0) {
    std::vector<std::pair<double, bool>> a;
    for (double t = from; t <= to; t += step)
        if (!(t > silenceFrom && t < silenceTo)) a.emplace_back(t, false);
    return a;
}
}  // namespace gap_evidence_tests

TEST(gap_evidence_audio_says_whether_the_cards_audio_stopped_with_the_picture) {
    using namespace gap_evidence_tests;
    // His gap: the late callback at 1145 ms, 145 ms after the one before.
    const double from = 1000, to = 1145, now = 4200;
    const auto steady = pushAudioDuring(audioBlocks(0, 4000, 10), from, to, now);
    CHECK(steady.covered && steady.blocks >= 13 && steady.maxGapMs <= 10.5 && std::abs(steady.normalMs - 10) < 0.5);
    CHECK(pushAudioVerdict(steady, 145) == PushAudioVerdict::VideoOnly);
    const auto both = pushAudioDuring(audioBlocks(0, 4000, 10, 995, 1150), from, to, now);
    CHECK(both.maxGapMs >= 150 && pushAudioVerdict(both, 145) == PushAudioVerdict::AlsoStalled);
    // The audio still silent when the sampler looks (it reads 3 s later): the open silence counts.
    const auto silent = pushAudioDuring(audioBlocks(0, 990, 10), from, to, now);
    CHECK(silent.maxGapMs > 3000 && pushAudioVerdict(silent, 145) == PushAudioVerdict::AlsoStalled);
    // A short audio hiccup of 50 ms inside a 145 ms video gap: neither.
    const auto partial = pushAudioDuring(audioBlocks(0, 4000, 10, 1040, 1090), from, to, now);
    CHECK(pushAudioVerdict(partial, 145) == PushAudioVerdict::Unclear);
    // No audio, or audio that starts after the gap: none. Blocks of 100 ms cannot tell a 145 ms gap: unclear.
    CHECK(pushAudioVerdict(pushAudioDuring({}, from, to, now), 145) == PushAudioVerdict::NoAudio);
    CHECK(pushAudioVerdict(pushAudioDuring(audioBlocks(1100, 4000, 10), from, to, now), 145) == PushAudioVerdict::NoAudio);
    CHECK(pushAudioVerdict(pushAudioDuring(audioBlocks(0, 4000, 100), from, to, now), 145) == PushAudioVerdict::Unclear);
    // Discontinuity flags near the gap are counted.
    auto flagged = audioBlocks(0, 4000, 10);
    for (auto& a : flagged)
        if (a.first >= 1150 && a.first < 1160) a.second = true;
    CHECK(pushAudioDuring(flagged, from, to, now).discontinuities == 1);
    // The ring: a writer, a snapshot oldest first.
    PushAudioArrivalRing ring;
    for (int i = 1; i <= 1500; ++i) ring.push(10.0 * i, i == 1400);
    const auto snap = ring.snapshot();
    CHECK(snap.size() == PushAudioArrivalRing::kSize - 1 && snap.front().first < snap.back().first && std::abs(snap.back().first - 15000) < 1e-6);
    CHECK(std::count_if(snap.begin(), snap.end(), [](const auto& a) { return a.second; }) == 1);
}

TEST(gap_evidence_shift_of_the_picture_is_measured_to_a_fraction_of_a_point) {
    using namespace gap_evidence_tests;
    for (const double v : {0.0, 0.6, 1.5, -2.25, 4.0, 7.5}) {
        const auto a = thumb(0), b = thumb(v);
        const auto s = pushThumbShift(a.data(), b.data());
        CHECK(s.valid && std::abs(s.dx - v) < 0.25 && std::abs(s.dy) < 0.25);
    }
    // A flat picture has no texture: not valid.
    const std::vector<std::uint8_t> flat(kPushThumbBytes, 80);
    CHECK(!pushThumbShift(flat.data(), flat.data()).valid);
    // A brightness change alone is not motion: the minimum stays at 0 (the cost grows, the shift does not).
    const auto a = thumb(0), dim = thumb(0, 0.9);
    const auto s = pushThumbShift(a.data(), dim.data());
    CHECK(std::abs(s.dx) < 0.3 && std::abs(s.dy) < 0.3);
}

TEST(gap_evidence_continuity_tells_late_from_lost_and_says_when_it_cannot) {
    using namespace gap_evidence_tests;
    const auto shifts = [](double step, int pictures) {
        std::vector<PushThumbShift> out;
        for (int i = 0; i < pictures; ++i) {
            const auto a = thumb(step * i), b = thumb(step * (i + 1));
            out.push_back(pushThumbShift(a.data(), b.data()));
        }
        return out;
    };
    const double px = 3840.0 / 64;
    // 1.5 points (90 px at 4K) per callback; 4 pictures missing: the step across is 5 x as long.
    {
        const auto a = thumb(0), b = thumb(7.5);
        const auto c = pushGapContinuity(shifts(1.5, 6), pushThumbShift(a.data(), b.data()), shifts(1.5, 3), px);
        CHECK(std::string(c.verdict) == "lost" && c.lostEstimate == 4 && std::abs(c.ratio - 5) < 0.3 && std::string(c.confidence) == "high");
        CHECK(std::abs(c.stepPx - 90) < 10 && std::abs(c.acrossPx - 450) < 20);
    }
    // The next picture, only late: about 1 x.
    {
        const auto a = thumb(0), b = thumb(1.5);
        const auto c = pushGapContinuity(shifts(1.5, 6), pushThumbShift(a.data(), b.data()), shifts(1.5, 3), px);
        CHECK(std::string(c.verdict) == "late" && c.lostEstimate == 0 && std::string(c.confidence) == "high");
    }
    // A still picture (or a slow one: 0.1 point a callback) cannot tell.
    for (const double slow : {0.0, 0.1}) {
        const auto a = thumb(0), b = thumb(slow);
        const auto c = pushGapContinuity(shifts(slow, 6), pushThumbShift(a.data(), b.data()), shifts(slow, 3), px);
        CHECK(std::string(c.verdict) == "unknown" && std::string(c.confidence) == "none" && c.lostEstimate == -1);
    }
    // Too few steps: unknown.
    {
        const auto a = thumb(0), b = thumb(3.0);
        CHECK(std::string(pushGapContinuity({}, pushThumbShift(a.data(), b.data()), shifts(1.5, 1), px).verdict) == "unknown");
    }
}

TEST(gap_evidence_rings_and_one_gap_end_to_end_with_the_summary) {
    using namespace gap_evidence_tests;
    const auto ringOwner = std::make_unique<PushThumbRing>();   // 1.2 MB: not on the stack (1 MB by default on Windows)
    PushThumbRing& ring = *ringOwner;
    // 30 Hz callbacks, 1.5 points per callback; the callback after #40 comes 145 ms late and 3 pictures are missing.
    double t = 1000;
    std::uint64_t number = 0;
    double pan = 0;
    for (int i = 0; i < 60; ++i) {
        const bool lateOne = i == 41;
        if (lateOne) { t += 145.0 - 33.3; pan += 3 * 1.5; }
        t += 33.3;
        pan += 1.5;
        ++number;
        const auto pic = thumb(pan);
        ring.push(t, number, lateOne ? (1u | (0x40u << 8)) : 0u, lateOne ? 4000u : 1000u, pic.data(), kPushThumbW, 1);
    }
    const double lateAt = 1000 + 42 * 33.3 + 145.0 - 33.3;
    const auto list = ring.between(lateAt - 400, lateAt + 400);
    CHECK(list.size() >= 20);
    // Audio from the same card that kept coming: video-only.
    const auto g = pushAnalyseGap(7, 1764660900000 /* 07:35:00 UTC */, lateAt, 42, 145.0, ring, audioBlocks(0, 5000, 10), 5000, 60.0);
    CHECK(g.thumbs >= 20 && g.sampleDiscontinuity == 1 && g.sampleFlags == 0x40u && std::abs(g.threadRatio - 4.0) < 1e-9);
    CHECK(g.audioVerdict == PushAudioVerdict::VideoOnly);
    CHECK(std::string(g.continuity.verdict) == "lost" && g.continuity.lostEstimate == 3 && std::string(g.continuity.confidence) == "high");
    const auto text = pushFormatGapCause(g);
    CHECK(text.find("stall=7 at=07:35:00 minute=35 gapMs=145.0 ") == 0);
    CHECK(text.find("audio=video-only") != std::string::npos && text.find("continuity=lost lostEstimate=3") != std::string::npos);
    CHECK(text.find("audioSource=unknown ") != std::string::npos && std::string(pushGapAudioSourceName(1)) == "card" &&
          std::string(pushGapAudioSourceName(3)) == "loopback" && std::string(pushGapAudioSourceName(-1)) == "unknown");
    // Not found in the ring (an old number): no thumbnails analysed, the audio still judged.
    const auto missing = pushAnalyseGap(8, 1764660900000, lateAt, 999, 145.0, ring, audioBlocks(0, 5000, 10), 5000, 60.0);
    CHECK(std::string(missing.continuity.verdict) == "unknown" && missing.sampleDiscontinuity == -1);
    // The summary: by minute, audio and continuity counts.
    PushGapSummary sum;
    sum.add(g);
    auto quarter = g;
    quarter.wallMs = 1764658800000 + 15 * 60000;   // 07:15:00 UTC (1764658800000 = 07:00:00)
    quarter.audioVerdict = PushAudioVerdict::AlsoStalled;
    quarter.continuity.verdict = "late";
    quarter.devnodes = 1;
    sum.add(quarter);
    CHECK(sum.line().find("driverDroppedOverConnect=-1 ") != std::string::npos);   // the driver offers no count (or it was not read)
    sum.setDriverDropped(5);   // the capture source's count over the connect (read at start and close on its own thread)
    const auto line = sum.line();
    CHECK(line.find("driverDroppedOverConnect=5 ") != std::string::npos);
    CHECK(sum.gaps() == 2 && line.find("gaps=2 byMinute=15:1,") == 0);
    CHECK(line.find("audioAlsoStalled=1 videoOnly=1") != std::string::npos && line.find("lost=1 late=1") != std::string::npos &&
          line.find("devnodeCoincident=1") != std::string::npos);
    CHECK(pushGapMinute(1764658800000) == 0 && pushGapMinute(1764660900000) == 35 && pushGapMinute(-1) == -1);
}
