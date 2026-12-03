// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// include/veyra/engine/PushStageCost.h (stream "s13-lat"): the parts of baseTail, of the enhancement and of a generated
// frame from GPU timestamps. The totals are the owner's of 30 Nov 2026 (baseTail 2.19 ms without the enhancement, 9.9 ms
// with one layer; fg1 3.67 ms); how they divide into parts is MADE UP here: his next log measures it.
#include "veyra/engine/PushStageCost.h"
#include <cmath>
#include <string>

namespace stage_cost_tests {
using namespace veyra::engine;
constexpr std::uint64_t kHz = 10000000;   // 0.1 us ticks
// Lays stages one after another on the GPU clock: add(ms) returns the stage and advances; skip(ms) leaves a gap.
struct Clock {
    std::uint64_t at = 5000000;
    PushStageTick add(double ms) {
        PushStageTick t;
        t.begin = at;
        at += static_cast<std::uint64_t>(std::llround(ms * double(kHz) / 1000.0));
        t.end = at;
        t.measured = true;
        return t;
    }
    void skip(double ms) { at += static_cast<std::uint64_t>(std::llround(ms * double(kHz) / 1000.0)); }
};
inline bool near(double a, double b, double eps = 1e-3) { return std::abs(a - b) < eps; }
inline bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }
// His configuration without the enhancement: SMAA at the source size, the 1:1 copy (unless `copy` is false), RTX Video
// HDR, the final write; then VFG.
inline PushStageFrame plain(bool copy, double otherMs = 0.19) {
    Clock c;
    PushStageFrame f;
    f.frequency = kHz;
    const std::uint64_t tailBegin = c.at;
    f.aa[0] = c.add(0.75);
    if (copy) f.copy = c.add(0.35);
    c.skip(otherMs);
    f.trueHdr = c.add(0.60);
    f.finalWrite = c.add(0.30);
    f.baseTail.begin = tailBegin; f.baseTail.end = c.at; f.baseTail.measured = true;
    const std::uint64_t fg1Begin = c.at;
    c.skip(0.094);                 // the copy into VFG's input and the cut test
    f.fgRun1 = c.add(3.40);        // hand-over + the generator
    c.skip(0.176);                 // the copy back
    f.fg1.begin = fg1Begin; f.fg1.end = c.at; f.fg1.measured = true;
    const std::uint64_t fg2Begin = c.at;
    f.fgRun2 = c.add(4.60);
    c.skip(0.23);
    f.fg2.begin = fg2Begin; f.fg2.end = c.at; f.fg2.measured = true;
    return f;
}
// With `layers` enhancement layers at 1920x1080 (SMAA then runs after the enhancement).
inline PushStageFrame enhanced(unsigned layers, double gapMs = 0.30) {
    Clock c;
    PushStageFrame f;
    f.frequency = kHz;
    const std::uint64_t tailBegin = c.at;
    f.motion = c.add(0.45);
    for (unsigned i = 0; i < layers; ++i) {
        f.reduce[i] = c.add(0.25);
        c.skip(gapMs);                       // the list split: the GPU waits for the evaluate's list
        f.layer[i] = c.add(7.20);
        if (i + 1 < layers) c.skip(1.10);    // this layer's composite for the next layer
    }
    f.apply = c.add(1.20);
    f.aa[0] = c.add(0.75);
    f.trueHdr = c.add(0.60);
    f.finalWrite = c.add(0.30);
    f.baseTail.begin = tailBegin; f.baseTail.end = c.at; f.baseTail.measured = true;
    return f;
}
}  // namespace stage_cost_tests

TEST(stage_cost_parts_of_the_base_tail_and_of_a_generated_frame) {
    using namespace stage_cost_tests;
    const PushStageParts p = pushStageParts(plain(true));
    CHECK(near(p.baseTail, 2.19) && near(p.aa, 0.75) && near(p.copy, 0.35) && near(p.trueHdr, 0.60) && near(p.finalWrite, 0.30));
    CHECK(near(p.other, 0.19));
    CHECK(p.layers == 0 && p.enhance < 0 && p.total < 0 && p.reduce < 0 && p.motion < 0 && p.clean < 0 && p.sr < 0);
    // fg1 3.67 ms = in 0.094 + run 3.40 + out 0.176; fg2 = run 4.60 + out 0.23.
    CHECK(near(p.fgIn1, 0.094) && near(p.fgRun1, 3.40) && near(p.fgOut1, 0.176));
    CHECK(near(p.fgRun2, 4.60) && near(p.fgOut2, 0.23));
    // Without the copy the tail is that much shorter and nothing else moves.
    const PushStageParts q = pushStageParts(plain(false));
    CHECK(near(q.baseTail, 1.84) && q.copy < 0 && near(q.other, 0.19) && near(q.aa, 0.75));
    // Unread or backwards timestamps are "not there", never a number.
    PushStageFrame broken = plain(true);
    broken.trueHdr.measured = false;
    broken.fgRun1.measured = false;
    broken.fg2.end = broken.fgRun2.end - 1;
    const PushStageParts b = pushStageParts(broken);
    CHECK(b.trueHdr < 0 && near(b.other, 0.19 + 0.60) && b.fgRun1 < 0 && b.fgIn1 < 0 && b.fgOut1 < 0 && b.fgRun2 < 0 && b.fgOut2 < 0);
    PushStageFrame none;
    CHECK(pushStageParts(none).baseTail < 0);
    PushStageTick back; back.begin = 10; back.end = 5; back.measured = true;
    CHECK(pushStageMs(back, kHz) < 0 && pushStageMs(back, 0) < 0);
    PushStageTick a, later; a.begin = 0; a.end = 100; a.measured = true; later.begin = 90; later.end = 200; later.measured = true;
    CHECK(pushStageGapMs(a, later, kHz) == 0.0);   // overlapping stages: no gap
}

TEST(stage_cost_enhancement_is_separated_from_the_base_tail) {
    using namespace stage_cost_tests;
    const PushStageParts one = pushStageParts(enhanced(1));
    CHECK(one.layers == 1);
    CHECK(near(one.motion, 0.45) && near(one.reduce, 0.25) && near(one.listGap, 0.30) && near(one.layer[0], 7.20) && one.layer[1] < 0);
    CHECK(near(one.apply, 1.20) && near(one.rest, 0.0));
    CHECK(near(one.enhance, 0.25 + 0.30 + 7.20 + 1.20));     // the envelope: first reduction .. end of apply
    CHECK(near(one.total, 0.45 + 8.95));                     // + its motion
    CHECK(near(one.baseTail, 0.45 + 8.95 + 0.75 + 0.60 + 0.30) && near(one.other, 0.0));
    // Two layers: the first layer's composite for the second is "rest"; both gaps add up.
    const PushStageParts two = pushStageParts(enhanced(2));
    CHECK(two.layers == 2 && near(two.reduce, 0.50) && near(two.listGap, 0.60) && near(two.layer[0], 7.20) && near(two.layer[1], 7.20));
    CHECK(near(two.rest, 1.10) && near(two.enhance, 0.50 + 0.60 + 14.40 + 1.10 + 1.20) && near(two.total, two.enhance + 0.45));
    // No gap when the lists follow each other at once.
    CHECK(near(pushStageParts(enhanced(1, 0.0)).listGap, 0.0));
    // A layer whose reduction was not timed (a borrowed input has none): still counted, the envelope from what is known.
    PushStageFrame borrowed = enhanced(1);
    borrowed.reduce[0].measured = false;
    const PushStageParts bp = pushStageParts(borrowed);
    CHECK(bp.layers == 1 && bp.reduce < 0 && bp.listGap < 0 && near(bp.enhance, 7.20 + 1.20) && near(bp.total, 7.20 + 1.20 + 0.45));
}

TEST(stage_cost_lines_once_per_ten_seconds) {
    using namespace stage_cost_tests;
    PushStageCost cost;
    std::int64_t now = 1000000000;
    CHECK(cost.second(now).base.empty());                      // the window begins
    for (int s = 0; s < 9; ++s) {
        for (int i = 0; i < 30; ++i) cost.add(plain(true));
        now += 10000000;
        CHECK(cost.second(now).base.empty());
    }
    for (int i = 0; i < 30; ++i) cost.add(plain(true));
    PushStageFrame untimed;                                    // a frame without a base list sample is not a frame
    cost.add(untimed);
    now += 10000000;
    auto lines = cost.second(now);
    CHECK(has(lines.base, "windowS=10.0 frames=300 baseTailP50Ms=2.190 baseTailP95Ms=2.190"));
    CHECK(has(lines.base, " cleanP50Ms=-1 cleanP95Ms=-1 motionP50Ms=-1") && has(lines.base, " aaP50Ms=0.750") && has(lines.base, " copyP50Ms=0.350"));
    CHECK(has(lines.base, " enhanceP50Ms=-1") && has(lines.base, " trueHdrP50Ms=0.600") && has(lines.base, " finalWriteP50Ms=0.300") && has(lines.base, " otherP50Ms=0.190"));
    CHECK(has(lines.base, " fgIn1P50Ms=0.094") && has(lines.base, " fgRun1P50Ms=3.400") && has(lines.base, " fgOut1P50Ms=0.176") && has(lines.base, " fgRun2P50Ms=4.600"));
    CHECK(lines.enhance.empty());                              // no layer ran: no [enhance-cost] line
    CHECK(has(lines.base, "at most the hand-over + the generator's own run") && has(lines.base, "this text once per run"));
    CHECK(cost.frames() == 0);                                 // a new window
    // The enhancement on: both lines; P95 follows a slow tenth of the frames.
    for (int i = 0; i < 300; ++i) cost.add(i % 10 == 0 ? enhanced(1, 1.30) : enhanced(1));
    CHECK(cost.second(now + 50000000).base.empty());
    lines = cost.second(now + 100000000);
    CHECK(has(lines.base, " enhanceP50Ms=8.950") && has(lines.base, " copyP50Ms=-1") && has(lines.base, " motionP50Ms=0.450"));
    CHECK(has(lines.enhance, "windowS=10.0 frames=300 layers=1 motionP50Ms=0.450 motionP95Ms=0.450 reduceP50Ms=0.250"));
    CHECK(has(lines.enhance, " listGapP50Ms=0.300 listGapP95Ms=1.300") && has(lines.enhance, " layer1P50Ms=7.200") && has(lines.enhance, " layer2P50Ms=-1"));
    CHECK(!has(lines.enhance, "layer3"));
    CHECK(has(lines.enhance, " applyP50Ms=1.200") && has(lines.enhance, " totalP50Ms=9.400 totalP95Ms=10.400 totalMaxMs=10.400"));
    CHECK(has(lines.enhance, " beforeFirstGeneratedP50Ms=9.400 beforeFirstGeneratedP95Ms=10.400"));
    CHECK(has(lines.enhance, " shareOfBaseTailPct=85.1") && has(lines.enhance, " baseTailP50Ms=11.050") && has(lines.enhance, " trueHdrP50Ms=0.600") && has(lines.enhance, " aaP50Ms=0.750"));
    CHECK(has(lines.enhance, "not NVIDIA's game-integrated DLSS") && has(lines.enhance, "at most the card's idle time"));
    // The long explanations are printed once per run (review 1 S8); later lines point to the first.
    CHECK(has(lines.base, "(fields: see the first [base-cost] line of this run)") && !has(lines.base, "software timing"));
    // Three layers name the third.
    for (int i = 0; i < 30; ++i) cost.add(enhanced(3));
    CHECK(has(cost.format(1.0).enhance, " layers=3") && has(cost.format(1.0).enhance, " layer3P50Ms=7.200"));
    CHECK(has(cost.format(1.0).enhance, "(fields: see the first [enhance-cost] line of this run)"));
    // A new session or settings revision clears the window: no line mixes two configurations.
    cost.clear();
    CHECK(cost.format(1.0).base.empty() && cost.frames() == 0 && cost.enhanceFrames() == 0);
    cost.add(plain(false));
    CHECK(cost.second(now + 200000000).base.empty());          // the window starts again with the first second after a clear
}
