// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19, stream "s14-present" T8: the end of a flash is not a scene cut (core/SceneFlash.h). Synthetic 64 x 36 luma
// samples only (a textured scene panned like a slow turn, brightness flashes, flat white-outs and black frames, unrelated
// pictures); the owner's two bursts are rebuilt from the frame numbers of his log, never from his pictures.
#include "veyra/core/SceneFlash.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace scene_flash_tests {
using namespace veyra::core;
inline constexpr unsigned kW = 64, kH = 36;
// kind 0: the scene; kind 1: an unrelated scene. pan in sample points (one point = 60 px of a 3840 px picture).
inline double texture(double x, double y, unsigned kind) {
    if (kind == 0)
        return 120 + 50 * std::sin(x * 0.21 + 0.7 * std::sin(y * 0.13)) + 35 * std::sin(y * 0.29 + x * 0.05) + 20 * std::sin(x * 0.67 + y * 0.41);
    return 120 + 55 * std::sin(x * 0.43 + 2.1) * std::cos(y * 0.37 + 0.4) + 40 * std::sin((x + y) * 0.19 + 1.3);
}
inline std::vector<std::uint8_t> picture(double pan, unsigned kind = 0, double gain = 1, double offset = 0) {
    std::vector<std::uint8_t> v(kW * kH);
    for (unsigned y = 0; y < kH; ++y)
        for (unsigned x = 0; x < kW; ++x) {
            const double t = std::floor(texture(double(x) + pan, double(y), kind) * gain + offset + 0.5);
            v[y * kW + x] = static_cast<std::uint8_t>(std::clamp(t, 0.0, 255.0));
        }
    return v;
}
inline std::vector<std::uint8_t> flat(std::uint8_t level) { return std::vector<std::uint8_t>(kW * kH, level); }
inline constexpr double kSlow = 0.25;                 // 15 px a picture at 4K: a slow turn
inline std::vector<std::uint8_t> scene(int i) { return picture(i * kSlow); }
inline std::vector<std::uint8_t> flash(int i) { return picture(i * kSlow, 0, 1.6, 60); }      // a bright flash (clips)
inline std::vector<std::uint8_t> darker(int i) { return picture(i * kSlow, 0, 0.25, 0); }    // the flash's dark frame
inline std::vector<std::uint8_t> unrelated(int i) { return picture(i * kSlow, 1, 0.6, 140); }
// The analyser's existing test on each pair, then the rule; C = a cut, E = the end of a flash, . = neither.
struct Run {
    explicit Run(bool rule) : on(rule) {}
    SceneFlashTracker tracker;
    std::vector<std::uint8_t> last;
    bool on = true;
    unsigned cuts = 0, ends = 0;
    std::string marks;
    SceneFlashVerdict feed(const std::vector<std::uint8_t>& p, bool consecutive = true) {
        bool cutLike = false;
        if (!last.empty()) {
            SceneLuma a, b;
            a.set(last);
            b.set(p);
            cutLike = sceneCutLike(sceneSad(a, b), sceneHistogramDistance(a, b), tracker.thresholds());
        }
        const auto v = tracker.observe(p, cutLike, consecutive, on);
        if (v.cutLike && !v.flashEnd) ++cuts;
        if (v.flashEnd) ++ends;
        marks += v.flashEnd ? 'E' : v.cutLike ? 'C' : '.';
        last = p;
        return v;
    }
    void feed(const std::vector<std::vector<std::uint8_t>>& pictures) { for (const auto& p : pictures) (void)feed(p); }
};
}  // namespace scene_flash_tests

TEST(scene_flash_measures_keep_the_structure_under_brightness_and_lose_it_between_unrelated_pictures) {
    using namespace scene_flash_tests;
    SceneLuma a, b, c, d, w;
    a.set(scene(0));
    b.set(picture(0, 0, 0.6, -20));   // the same picture darker (no clipping)
    c.set(unrelated(0));
    d.set(scene(1));
    w.set(flat(250));
    CHECK(sceneRankSad(a, a) == 0.0 && sceneSad(a, a) == 0.0 && sceneHistogramDistance(a, a) == 0.0);
    CHECK(sceneRankSad(a, b) < 0.01);                       // order of the values kept: a brightness change
    CHECK(sceneHistogramDistance(a, b) > 0.5);              // although the histograms barely overlap
    CHECK(sceneRankSad(a, c) > 0.25 && sceneRankSad(a, c) < 0.42);   // unrelated: about 1/3
    CHECK(sceneRankSad(a, d) < 0.10);                       // a slow turn keeps it
    CHECK(sceneSpread(w) == 0.0 && sceneSpread(a) > 0.1);
    CHECK(sceneRankSad(a, c) == sceneRankSad(c, a));
}

TEST(scene_flash_one_and_two_frame_flashes_white_outs_and_black_frames_are_one_cut_not_two) {
    using namespace scene_flash_tests;
    struct Case { const char* name; std::vector<std::vector<std::uint8_t>> pictures; unsigned length; };
    const std::vector<Case> cases = {
        {"one-frame flash", {scene(0), scene(1), scene(2), flash(3), scene(4), scene(5), scene(6)}, 1},
        {"two-frame flash", {scene(0), scene(1), scene(2), flash(3), picture(4 * kSlow, 0, 2.0, 0), scene(5), scene(6)}, 2},
        {"white-out", {scene(0), scene(1), scene(2), flat(250), scene(4), scene(5)}, 1},
        {"black frame", {scene(0), scene(1), scene(2), flat(16), scene(4), scene(5)}, 1},
    };
    for (const auto& c : cases) {
        Run on(true), off(false);
        on.feed(c.pictures);
        off.feed(c.pictures);
        CHECK(off.cuts == 2 && off.ends == 0);   // Package 18: into the flash and out of it
        CHECK(on.cuts == 1 && on.ends == 1);     // the change into it stays a cut (no look ahead), its end does not
        CHECK(on.marks.find('E') == on.marks.find('C') + c.length);
        CHECK(on.tracker.flashEnds() == 1);
    }
    // The verdict names the flash and its return.
    Run run(true);
    run.feed({scene(0), scene(1), scene(2), flash(3)});
    const auto v = run.feed(scene(4));
    CHECK(v.flashEnd && v.length == 1 && v.returnSad >= 0 && v.returnSad < 0.1 && v.flashRankSad >= 0 && v.flashRankSad <= 0.10);
}

TEST(scene_flash_real_cuts_unrelated_inserts_fast_turns_and_gaps_stay_cuts) {
    using namespace scene_flash_tests;
    // A real cut that stays: one cut, rule on or off.
    for (const bool rule : {true, false}) {
        Run run(rule);
        run.feed({scene(0), scene(1), scene(2), unrelated(3), unrelated(4), unrelated(5), unrelated(6)});
        CHECK(run.cuts == 1 && run.ends == 0);
    }
    // One frame of an unrelated picture and back: its pictures do not share a structure, so generated frames between
    // them would be a morph: two cuts, as in Package 18.
    {
        Run run(true);
        run.feed({scene(0), scene(1), scene(2), unrelated(3), scene(4), scene(5)});
        CHECK(run.cuts == 2 && run.ends == 0);
    }
    // A flash during a fast turn (90 px a picture at 4K): the flash picture's points moved too far to show the same
    // structure: two cuts (the rule only acts where it is sure).
    {
        const auto fast = [](int i, double gain = 1, double offset = 0) { return picture(i * 1.5, 0, gain, offset); };
        Run run(true);
        run.feed({fast(0), fast(1), fast(2), fast(3, 1.6, 60), fast(4), fast(5)});
        CHECK(run.cuts == 2 && run.ends == 0);
    }
    // A picture skipped between the flash and the return (not consecutive): a cut.
    {
        Run run(true);
        run.feed({scene(0), scene(1), scene(2), flash(3)});
        (void)run.feed(scene(5), false);
        CHECK(run.cuts == 2 && run.ends == 0);
    }
    // After a reset the ring is empty: the first return cannot be judged.
    {
        Run run(true);
        run.feed({scene(0), scene(1), scene(2), flash(3)});
        run.tracker.reset();
        run.last.clear();
        (void)run.feed(scene(4));
        CHECK(run.ends == 0);
    }
}

TEST(scene_flash_his_bursts_the_consecutive_cuts_shrink_the_longer_states_stay) {
    using namespace scene_flash_tests;
    // 07:33:21 (his extended session): cut-like changes on three consecutive pictures, then two more eight pictures later.
    // Rebuilt as a bright and a dark flash picture returning to the scene, then a one-picture flash (the measures of his
    // pictures are not in the log: this is what the rule does IF they were flashes).
    std::vector<std::vector<std::uint8_t>> burst = {scene(0), scene(1), scene(2), flash(3), darker(4), scene(5)};
    for (int j = 0; j < 7; ++j) burst.push_back(scene(6 + j));
    burst.push_back(flash(13));
    burst.push_back(scene(14));
    burst.push_back(scene(15));
    Run on(true), off(false);
    on.feed(burst);
    off.feed(burst);
    CHECK(off.cuts == 5 && off.marks == "...CCC.......CC.");
    CHECK(on.cuts == 3 && on.ends == 2 && on.marks == "...CCE.......CE.");
    // 07:20-07:21: 25 cuts in 81 s, alternating about every second. His frame numbers show states of 30 pictures and of
    // 9-14 pictures between the cuts: not flashes of one or two frames. The rule leaves every one a cut (as Package 18).
    std::vector<std::vector<std::uint8_t>> states;
    int i = 0;
    for (int cycle = 0; cycle < 6; ++cycle) {
        for (int k = 0; k < 12; ++k) states.push_back(scene(i++));
        for (int k = 0; k < 30; ++k) states.push_back(picture(i++ * kSlow, 0, 1.5, 70));
    }
    Run longOn(true), longOff(false);
    longOn.feed(states);
    longOff.feed(states);
    CHECK(longOff.cuts == 11 && longOn.cuts == 11 && longOn.ends == 0);
    // A strobe on every other picture: the first change is a cut, every later one returns to the picture two before.
    std::vector<std::vector<std::uint8_t>> strobe;
    for (int j = 0; j < 12; ++j) strobe.push_back(j % 2 ? flash(j) : scene(j));
    Run strobeOn(true), strobeOff(false);
    strobeOn.feed(strobe);
    strobeOff.feed(strobe);
    CHECK(strobeOff.cuts == 11);
    CHECK(strobeOn.cuts == 1 && strobeOn.ends == 10);
}

TEST(scene_flash_rule_off_keeps_package18_and_still_measures_the_evidence) {
    using namespace scene_flash_tests;
    Run run(false);
    run.feed({scene(0), scene(1), scene(2)});
    const auto v = run.feed(flash(3));
    CHECK(v.cutLike && !v.flashEnd);
    CHECK(v.rankSad >= 0 && v.rankSad <= 0.10);   // the evidence: the same structure, another brightness
    CHECK(v.spreadBefore > 0.1 && v.spreadAfter > 0.1);
    const auto back = run.feed(scene(4));
    CHECK(back.cutLike && !back.flashEnd && run.tracker.flashEnds() == 0);
    const auto none = run.feed(scene(5));
    CHECK(!none.cutLike && none.rankSad < 0);      // measured only for cut-like changes
}

// Review 1 S5 (pinned as documented, 3 Dec): a cut through one flat white frame to another shot that the existing cut test
// cannot tell from the old one (here sad 0.19, histogram 0.23; the review's case 0.168 / 0.273) is taken as the end of a
// flash. What is generated is a one-pair fade from the flat frame (history was reset at the cut into it), never a morph
// between the two shots.
TEST(scene_flash_pinned_a_cut_through_a_white_frame_to_a_similar_shot_ends_as_a_flash) {
    using namespace scene_flash_tests;
    const auto other = picture(2 * kSlow, 1);
    SceneLuma a, b;
    a.set(scene(2));
    b.set(other);
    SceneFlashTracker probe;
    CHECK(!sceneCutLike(sceneSad(a, b), sceneHistogramDistance(a, b), probe.thresholds()));   // the cut test cannot tell them apart
    Run run(true);
    run.feed({scene(0), scene(1), scene(2), flat(250)});
    const auto v = run.feed(other);
    CHECK(v.flashEnd && run.marks == "...CE");
    Run off(false);
    off.feed({scene(0), scene(1), scene(2), flat(250), other});
    CHECK(off.marks == "...CC");   // Package 18: two cuts
}
