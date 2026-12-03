// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Turn assist (include/veyra/pipeline/PushTurnAssist.h): the dominant-shift estimate on synthetic scenes (a pan, a
// rotation's perspective stretch, a still HUD over a pan, a zoom, a roll, a cut, a flat picture), the thresholds with
// their hysteresis, and that aligning + putting back reproduces a translated scene exactly at 2X, 3X and 4X.
// SIMULATED scenes: they test the rules, not NVIDIA's generator and not a real game.
#include "veyra/pipeline/PushTurnAssist.h"
#include <cmath>
#include <cstdint>
#include <vector>

namespace turn_assist_tests {
using namespace veyra::pipeline;

inline std::uint32_t hash2(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    std::uint32_t h = std::uint32_t(x) * 0x9E3779B1u ^ (std::uint32_t(y) * 0x85EBCA77u + seed * 0xC2B2AE3Du);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}
// Smooth value noise on a lattice of `cell` px, 0..1.
inline double lattice(double x, double y, int cell, std::uint32_t seed) {
    const double fx = std::floor(x / cell), fy = std::floor(y / cell);
    const double tx = x / cell - fx, ty = y / cell - fy;
    const auto at = [&](int dx, int dy) { return double(hash2(std::int32_t(fx) + dx, std::int32_t(fy) + dy, seed) & 0xFFFF) / 65535.0; };
    const double top = at(0, 0) + (at(1, 0) - at(0, 0)) * tx, bottom = at(0, 1) + (at(1, 1) - at(0, 1)) * tx;
    return top + (bottom - top) * ty;
}
// A textured scene on an endless plane: large shapes, medium detail, fine detail. 8-bit luma.
inline int scene(double x, double y, std::uint32_t seed = 1) {
    const double v = 0.50 * lattice(x, y, 96, seed) + 0.30 * lattice(x, y, 24, seed + 7) + 0.20 * lattice(x, y, 5, seed + 13);
    return int(std::floor(30.0 + 190.0 * v + 0.5));
}
struct Camera {
    double shiftX = 0, shiftY = 0;   // the picture's content moves by this (px): B(x + shift) = A(x)
    double fovDegrees = 0;           // > 0: shiftX is the centre's shift of a rotation with this horizontal field of view
    double zoom = 1.0, rollRadians = 0.0;
    std::uint32_t seed = 1;
    bool hud = false;                // a still panel, a still bar and a still figure drawn over the picture
    // A second layer (parallax, or an object moving its own way): rows from layerFrom (share of the height) down move
    // by layerShiftX instead of shiftX.
    double layerFrom = 2.0, layerShiftX = 0;
    double besideFrom = 2.0;         // < 1: columns from this share of the width rightwards are that second layer instead
    double cockpit = 0;              // > 0: a still textured frame covers this share of the width on each side
};
inline int picture(const Camera& c, std::uint32_t width, std::uint32_t height, std::uint32_t x, std::uint32_t y) {
    if (c.hud) {
        if (x >= width * 3 / 100 && x < width * 18 / 100 && y >= height * 70 / 100 && y < height * 95 / 100) return ((x / 16 + y / 16) & 1) ? 210 : 40;
        if (x >= width * 30 / 100 && x < width * 70 / 100 && y >= height * 3 / 100 && y < height * 7 / 100) return 235;
        if (x >= width * 46 / 100 && x < width * 54 / 100 && y >= height * 50 / 100 && y < height * 90 / 100) return 60 + int((x / 12) & 1) * 60;
    }
    if (c.cockpit > 0 && (double(x) < c.cockpit * width || double(x) >= (1.0 - c.cockpit) * width)) return scene(double(x), double(y), 77);
    const bool layer = double(y) >= c.layerFrom * height || double(x) >= c.besideFrom * width;
    double px = double(x) - width / 2.0, py = double(y) - height / 2.0;
    if (c.rollRadians != 0.0) {
        const double cs = std::cos(c.rollRadians), sn = std::sin(c.rollRadians);
        const double rx = cs * px - sn * py, ry = sn * px + cs * py;
        px = rx; py = ry;
    }
    px /= c.zoom; py /= c.zoom;
    if (c.fovDegrees > 0) {
        const double f = (width / 2.0) / std::tan(c.fovDegrees * 3.14159265358979 / 360.0);
        px = f * (std::atan(px / f) - c.shiftX / f);      // the panorama column this pixel looks at
    } else px -= layer ? c.layerShiftX : c.shiftX;
    py -= c.shiftY;
    return scene(px + 20000.0, py + 20000.0, c.seed);
}
inline PushTurnProjection project(const Camera& c, const PushTurnGeometry& g) {
    PushTurnProjection out;
    pushTurnProject(g, [&](std::uint32_t x, std::uint32_t y) { return picture(c, g.width, g.height, x, y); }, out);
    return out;
}
inline PushTurnResult decide(const PushTurnProjection& a, const PushTurnProjection& b, const PushTurnGeometry& g, bool engaged = false) {
    bool e = engaged;
    return pushTurnDecide(a, b, g, true, e);
}
inline PushTurnResult decide(const Camera& a, const Camera& b, const PushTurnGeometry& g, bool engaged = false) {
    return decide(project(a, g), project(b, g), g, engaged);
}
}  // namespace turn_assist_tests

TEST(turn_assist_geometry_and_shares) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    CHECK(g.valid() && g.cell == 8 && g.taps == 4 && g.step == 4);
    CHECK(g.bins[0] == 480 && g.bins[1] == 270 && g.range[0] == 72 && g.range[1] == 40);
    CHECK(g.onShift == 48 && g.offShift == 36);
    CHECK(2 * g.range[0] + 1 <= kPushTurnMaxShifts);
    const auto small = pushTurnGeometry(384, 216);
    CHECK(small.valid() && small.cell == 1 && small.taps == 1 && small.step == 1 && small.bins[0] == 384 && small.bins[1] == 216);
    CHECK(small.onShift == 12 && small.offShift == 12);
    const auto qhd = pushTurnGeometry(2560, 1440);
    CHECK(qhd.valid() && qhd.cell == 6 && qhd.bins[0] == 426 && qhd.bins[1] == 240);
    CHECK(!pushTurnGeometry(0, 0).valid() && !pushTurnGeometry(24, 16).valid());
    // d is a multiple of 12: every share is whole at 2X, 3X and 4X, and the shares add up to d.
    CHECK(pushTurnQuantise(5.9f) == 0 && pushTurnQuantise(6.0f) == 12 && pushTurnQuantise(-17.9f) == -12 && pushTurnQuantise(-18.0f) == -24);
    CHECK(pushTurnQuantise(197.4f) == 192 && pushTurnQuantise(198.1f) == 204);
    CHECK(pushTurnShare(24, 1, 3) == 8 && pushTurnShare(24, 2, 3) == 16 && pushTurnShare(-24, 2, 3) == -16);
    CHECK(pushTurnShare(36, 1, 2) == 18 && pushTurnShare(36, 3, 4) == 27 && pushTurnShare(-36, 1, 4) == -9);
    CHECK(pushTurnShare(12, 0, 3) == 0 && pushTurnShare(12, 3, 3) == 12 && pushTurnShare(12, 1, 0) == 0);
    CHECK(pushTurnShare(7, 1, 2) == 4 && pushTurnShare(-7, 1, 2) == -4);   // rounded half away from zero for any d
}

TEST(turn_assist_finds_a_pan_and_its_direction) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    for (const int shift : {48, -240, 504}) {
        Camera b; b.shiftX = shift;
        const auto r = decide(pa, project(b, g), g);
        CHECK(r.assisted && r.reason == PushTurnReason::Assisted);
        CHECK(r.dx == shift && r.dy == 0);
        CHECK(r.axis[0].found && r.axis[0].agree >= 7 && r.axis[0].quality > 0.8f);
    }
    // Both axes, and a shift that is not a multiple of the quantum: the nearest multiple (the rest stays in the pair).
    Camera b; b.shiftX = 197; b.shiftY = -62;
    const auto r = decide(pa, project(b, g), g);
    CHECK(r.assisted && r.dx == 192 && r.dy == -60);
    // Beyond the search range (15 % of the width = 576 px): no vote, the pair is left alone.
    Camera far; far.shiftX = 700;
    const auto none = decide(pa, project(far, g), g);
    CHECK(!none.assisted && none.reason == PushTurnReason::NoCommonShift && none.dx == 0 && none.dy == 0);
}

TEST(turn_assist_thresholds_and_hysteresis) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    const auto s = decide(pa, pa, g);
    CHECK(!s.assisted && s.reason == PushTurnReason::StillPicture && s.dx == 0 && s.dy == 0);
    Camera slow; slow.shiftX = 24;
    const auto ps = project(slow, g);
    const auto sl = decide(pa, ps, g);
    CHECK(!sl.assisted && sl.reason == PushTurnReason::SmallShift && sl.dx == 0 && !decide(pa, ps, g, true).assisted);
    Camera edge; edge.shiftX = 36;                         // between the two thresholds
    const auto pe = project(edge, g);
    CHECK(!decide(pa, pe, g, false).assisted);             // does not start
    const auto kept = decide(pa, pe, g, true);             // but continues
    CHECK(kept.assisted && kept.dx == 36);
    Camera on; on.shiftX = 48;
    const auto pb = project(on, g);
    CHECK(decide(pa, pb, g, false).assisted);
    // The engaged flag follows the decision; no previous frame clears it.
    bool engaged = false;
    CHECK(pushTurnDecide(pa, pb, g, true, engaged).assisted && engaged);
    const auto reset = pushTurnDecide(pa, pb, g, false, engaged);
    CHECK(!reset.assisted && reset.reason == PushTurnReason::NoPrevious && !engaged);
}

TEST(turn_assist_rotation_is_assisted_with_the_common_part) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    // A rotation: the centre moves 192 px, the edges 1.5x (70 degrees) or 2x (90 degrees) as far. One shift cannot
    // fit all of it; the vote lands near the centre's shift, never beyond the edge's.
    for (const double fov : {70.0, 90.0}) {
        Camera a, b; a.fovDegrees = b.fovDegrees = fov; b.shiftX = 192;
        const auto r = decide(a, b, g);
        CHECK(r.assisted && r.dy == 0);
        CHECK(r.dx >= 192 && r.dx <= 264 && r.dx % kPushTurnQuantum == 0);
        CHECK(r.axis[0].agree >= 5);
    }
}

TEST(turn_assist_a_still_hud_does_not_stop_it) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a, b; a.hud = b.hud = true; b.shiftX = 192;
    const auto pa = project(a, g), pb = project(b, g);
    const auto r = decide(pa, pb, g);
    CHECK(r.assisted && r.dx == 192 && r.dy == 0);
    // Without the still-bin rule the bands under the panel and the figure would vote for 0.
    PushTurnParams loose; loose.stillTolerance = 0;
    bool engaged = false;
    const auto raw = pushTurnDecide(pa, pb, g, true, engaged, loose);
    CHECK(raw.axis[0].agree <= r.axis[0].agree);
}

TEST(turn_assist_declines_zoom_roll_cut_and_flat) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    Camera zoom; zoom.zoom = 1.06;
    CHECK(!decide(pa, project(zoom, g), g).assisted);
    Camera roll; roll.rollRadians = 0.05;
    CHECK(!decide(pa, project(roll, g), g).assisted);
    Camera cut; cut.seed = 99;
    const auto c = decide(pa, project(cut, g), g);
    CHECK(!c.assisted && c.reason == PushTurnReason::NoCommonShift);
    // A flat picture with a little grain: no texture, no vote.
    PushTurnProjection fa, fb;
    pushTurnProject(g, [](std::uint32_t x, std::uint32_t y) { return 80 + int(hash2(int(x), int(y), 3) % 3); }, fa);
    pushTurnProject(g, [](std::uint32_t x, std::uint32_t y) { return 80 + int(hash2(int(x), int(y), 4) % 3); }, fb);
    bool engaged = true;
    const auto f = pushTurnDecide(fa, fb, g, true, engaged);
    CHECK(!f.assisted && !engaged);
    // A pan with a zoom on top (driving through a bend; the shift runs from 154 to 230 px across the width): either the
    // common part is taken out, or the pair is left alone; never a shift from somewhere else.
    Camera both; both.shiftX = 192; both.zoom = 1.02;
    const auto b = decide(pa, project(both, g), g);
    CHECK(b.assisted ? std::abs(b.dx - 192) <= 24 : (b.dx == 0 && b.dy == 0));
    Camera slight; slight.shiftX = 192; slight.zoom = 1.005;   // half a percent: one clear shift
    const auto sl = decide(pa, project(slight, g), g);
    CHECK(sl.assisted && std::abs(sl.dx - 192) <= 12);
}

TEST(turn_assist_case_revealed_scenery_entered_strip_is_the_true_picture) {
    using namespace turn_assist_tests;
    // A scene translated by d between A and B. The aligned input B' equals A wherever B has the pixel and is A elsewhere;
    // a generator that returns the (now still) picture gives G' = A; putting it back by the frame's share and filling the
    // entered strip from B must give exactly the scene translated by t d: every pixel, 2X, 3X and 4X, both signs.
    const int w = 96, h = 54;
    const auto at = [](int x, int y) { return scene(double(x) + 500.0, double(y) + 500.0, 5); };
    for (const auto& d : {std::pair<int, int>{24, 0}, {-36, 12}, {12, -24}, {0, 0}}) {
        const auto a = [&](int x, int y) { return at(x, y); };
        const auto b = [&](int x, int y) { return at(x - d.first, y - d.second); };   // B(x + d) = A(x)
        std::vector<int> aligned(size_t(w * h));
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const auto s = pushTurnAlignSource(x, y, d.first, d.second, w, h);
                aligned[size_t(y * w + x)] = s.other ? a(s.x, s.y) : b(s.x, s.y);
                CHECK(aligned[size_t(y * w + x)] == a(x, y));   // the pair the generator sees stands still
            }
        for (const unsigned multiplier : {2u, 3u, 4u})
            for (unsigned index = 1; index < multiplier; ++index) {
                const int sx = pushTurnShare(d.first, index, multiplier), sy = pushTurnShare(d.second, index, multiplier);
                CHECK(sx * int(multiplier) == d.first * int(index) && sy * int(multiplier) == d.second * int(index));
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const auto s = pushTurnResolveSource(x, y, d.first, d.second, index, multiplier, w, h);
                        CHECK(s.x >= 0 && s.y >= 0 && s.x < w && s.y < h);
                        const int got = s.other ? b(s.x, s.y) : aligned[size_t(s.y * w + s.x)];
                        // The corner of a diagonal move whose picture is in neither real frame: a real pixel of B, taken
                        // unshifted on the axis that has no shifted place (not the true picture; nothing has it).
                        const int bx = x + d.first - sx, by = y + d.second - sy;
                        if (s.other && (bx < 0 || by < 0 || bx >= w || by >= h)) {
                            CHECK(s.x == (bx < 0 || bx >= w ? x : bx) && s.y == (by < 0 || by >= h ? y : by));
                            continue;
                        }
                        CHECK(got == at(x - sx, y - sy));
                    }
            }
    }
}

TEST(turn_assist_window_numbers) {
    using namespace turn_assist_tests;
    PushTurnWindow w;
    const auto header = [](int dx, int dy, bool assisted, PushTurnReason reason, float q, std::uint32_t agree) {
        std::array<std::uint32_t, kPushTurnHeaderUsed> h{};
        h[kPushTurnDx] = std::uint32_t(dx); h[kPushTurnDy] = std::uint32_t(dy); h[kPushTurnAssisted] = assisted ? 1u : 0u;
        h[kPushTurnReason] = std::uint32_t(reason); h[kPushTurnAgreeX] = agree;
        std::copy_n(reinterpret_cast<const unsigned char*>(&q), sizeof(float), reinterpret_cast<unsigned char*>(&h[kPushTurnQualityX]));
        return h;
    };
    w.add(header(192, 0, true, PushTurnReason::Assisted, 0.5f, 8).data());
    w.add(header(-240, 12, true, PushTurnReason::Assisted, 0.7f, 6).data());
    w.add(header(48, -96, true, PushTurnReason::Assisted, 0.6f, 7).data());
    w.add(header(0, 0, false, PushTurnReason::SmallShift, 0.0f, 0).data());
    w.add(header(0, 0, false, PushTurnReason::NoCommonShift, 0.0f, 0).data());
    CHECK(w.pairs == 5 && w.assisted == 3 && w.declined[size_t(PushTurnReason::SmallShift)] == 1 && w.declined[size_t(PushTurnReason::NoCommonShift)] == 1);
    CHECK(w.medianSize() == 192 && w.maxSize() == 240 && w.agreeSum == 21);
    CHECK(std::fabs(w.qualitySum - 1.8) < 1e-5);
    CHECK(std::string(pushTurnReasonName(PushTurnReason::SmallShift)) == "small-shift");
    w.clear();
    CHECK(w.pairs == 0 && w.medianSize() == 0 && w.maxSize() == 0);
}

// The [settings-effect] row (requested / applied / executing) and its numbers; settings_effect_tests::his is his
// configuration (SettingsEffectTests.inc, included before this file).
TEST(turn_assist_settings_effect_row) {
    namespace T = settings_effect_tests; using namespace veyra::engine;
    auto f = T::his();
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::Off && !T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    CHECK(T::has(pushSettingsEffectLine(f, "window"), "turnAssist=off/idle:off"));
    f.turnAssistState = 1;   // switched on, its passes exist, nothing measured yet: never "running"
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::Unknown && !T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    f.turnAssistPairs = 300;   // pairs estimated but no frame written by its pass (every pair skipped): not executing
    CHECK(!T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    f.turnAssistFrames = 600; f.turnAssisted = 0;   // review 1 S7: every pair declined (calm picture): never "running"
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::Unknown && !T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    f.turnAssisted = 120; f.vfgGpuCuts = 2;
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::Running && T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    const auto line = pushSettingsEffectLine(f, "window");
    CHECK(T::has(line, "turnAssist=on/run:running") && T::has(line, " turnAssistState=1 turnAssistPairs=300 turnAssistFrames=600 turnAssisted=120"));
    CHECK(T::has(line, " vfgGpuCuts=2"));
    f.turnAssistState = 2;   // could not be created on this PC
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::Unavailable && !T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    f.turnAssistState = 4;   // Package 19 T7: off for the session after refused put-backs (frame generation runs on)
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::Unavailable && !T::runs(pushSettingsEffect(f), PushEffectSetting::TurnAssist));
    f.turnAssistState = 3;   // another generator
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::OtherMethod);
    f.turnAssistState = 1; f.playing = false;
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::TurnAssist) == PushEffectWhy::NotPlaying);
    // A window that has just restarted shows the last completed window's counts (pushEffectForDisplay).
    auto young = T::his(); young.turnAssistState = 1; young.realPresented = 3;
    auto done = T::his(); done.turnAssistState = 1; done.turnAssistPairs = 300; done.turnAssistFrames = 600; done.turnAssisted = 40; done.vfgGpuCuts = 1;
    const auto shown = pushEffectForDisplay(young, done);
    CHECK(shown.turnAssistPairs == 300 && shown.turnAssistFrames == 600 && shown.turnAssisted == 40 && shown.vfgGpuCuts == 1);
}

// Addendum 1, the owner's five cases. SIMULATED scenes; what NVIDIA's generator does with the pairs is not tested here.

// 1. Parallax: a second layer moving by another amount. A small layer is outvoted and keeps a residual of its own
//    (smaller than its motion when it moves the same way); a layer large enough for two bands to agree on it makes the
//    estimate two-peaked: the pair is NOT assisted (one shift would be wrong for one of the layers).
TEST(turn_assist_case_parallax_small_layer_is_outvoted_large_layer_falls_back) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    Camera thin; thin.shiftX = 192; thin.layerFrom = 0.90; thin.layerShiftX = 312;       // the lowest tenth: inside one band
    const auto t = decide(pa, project(thin, g), g);
    CHECK(t.assisted && t.dx == 192 && !t.axis[0].rival && t.axis[0].agree >= 6);
    Camera ground; ground.shiftX = 192; ground.layerFrom = 0.62; ground.layerShiftX = 312;   // the lower three bands move 1.6x
    const auto r = decide(pa, project(ground, g), g, true);
    CHECK(!r.assisted && r.reason == PushTurnReason::TwoMotions && r.dx == 0 && r.dy == 0 && r.axis[0].rival);
    // A second layer BESIDE the first (the right 45 % of every band: a near wall the camera turns past): every band is
    // two-peaked: not assisted. A narrow one (the right 12 %) leaves one clear peak: assisted with the picture's shift.
    Camera wall; wall.shiftX = 192; wall.besideFrom = 0.55; wall.layerShiftX = 312;
    const auto w = decide(pa, project(wall, g), g);
    CHECK(!w.assisted && w.reason == PushTurnReason::TwoMotions && w.axis[0].twoPeaked);
    Camera post; post.shiftX = 192; post.besideFrom = 0.88; post.layerShiftX = 312;
    const auto n = decide(pa, project(post, g), g);
    CHECK(n.assisted && n.dx == 192 && !n.axis[0].rival && !n.axis[0].twoPeaked);
    // Half and half: no majority at all, no shift taken out.
    Camera half; half.shiftX = 192; half.layerFrom = 0.50; half.layerShiftX = 312;
    const auto h = decide(pa, project(half, g), g);
    CHECK(!h.assisted && !h.axis[0].found && h.dx == 0 && h.dy == 0);
}

// 2. Independently moving objects. One that moves its own way over two or more bands is the two-motions case above
//    (here: a layer moving AGAINST the camera). One that stands still on the screen while the camera turns (cockpit,
//    weapon, large HUD) would have to travel d in the aligned pair: above 12 % of the columns the pair is not assisted.
TEST(turn_assist_case_moving_objects_against_the_camera_and_still_content_fall_back) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    Camera against; against.shiftX = 192; against.layerFrom = 0.70; against.layerShiftX = -96;
    const auto o = decide(pa, project(against, g), g);
    CHECK(!o.assisted && o.reason == PushTurnReason::TwoMotions);
    Camera ca, cb; ca.cockpit = cb.cockpit = 0.10; cb.shiftX = 192;     // still structure on 20 % of the columns
    const auto c = decide(project(ca, g), project(cb, g), g);
    CHECK(!c.assisted && c.reason == PushTurnReason::StillContent && c.axis[0].stillPermille > 120 && c.axis[0].found);
    Camera sa, sb; sa.cockpit = sb.cockpit = 0.03; sb.shiftX = 192;     // 6 %: below the limit, assisted
    const auto s = decide(project(sa, g), project(sb, g), g);
    CHECK(s.assisted && s.dx == 192 && s.axis[0].stillPermille > 30 && s.axis[0].stillPermille <= 120);
    // A moving textured picture has next to no bins that look still by chance.
    Camera pan; pan.shiftX = 192;
    const auto plain = decide(pa, project(pan, g), g);
    CHECK(plain.assisted && plain.axis[0].stillPermille < 20);
}

// 3 + 4. Newly revealed scenery and image boundaries: the strip that entered the screen is real picture of B at its
//    shifted place, every pixel of it distinct picture (no pixel of B is used twice along the strip: nothing is
//    stretched or repeated), and the strip of the aligned input B has no picture for is A's own. The one exception is
//    the corner of a diagonal move whose picture is in neither real frame: a patch of B taken unshifted on one axis
//    (real two-dimensional picture, not a smeared edge), at most |share x| x |d y - share y| + |share y| x |d x - share x| pixels.
TEST(turn_assist_case_image_boundaries_real_picture_never_stretched_or_repeated) {
    using namespace turn_assist_tests;
    const int w = 120, h = 68;
    for (const auto& d : {std::pair<int, int>{36, 0}, {-24, 0}, {0, 24}, {24, -12}})
        for (const unsigned multiplier : {2u, 3u, 4u})
            for (unsigned index = 1; index < multiplier; ++index) {
                std::vector<int> used(size_t(w * h), 0);
                int strip = 0, corner = 0;
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const auto s = pushTurnResolveSource(x, y, d.first, d.second, index, multiplier, w, h);
                        CHECK(s.x >= 0 && s.y >= 0 && s.x < w && s.y < h);
                        if (!s.other) continue;
                        ++strip;
                        const int bx = x + d.first - pushTurnShare(d.first, index, multiplier), by = y + d.second - pushTurnShare(d.second, index, multiplier);
                        if (bx < 0 || by < 0 || bx >= w || by >= h) { ++corner; continue; }
                        CHECK(++used[size_t(s.y * w + s.x)] == 1);   // each real pixel at most once: no repeat, no stretch
                    }
                const int sx = std::abs(pushTurnShare(d.first, index, multiplier)), sy = std::abs(pushTurnShare(d.second, index, multiplier));
                CHECK(strip == sx * h + sy * w - sx * sy);            // exactly the entered area, nothing more
                const int cornerMost = sx * std::abs(d.second - pushTurnShare(d.second, index, multiplier)) +
                                       sy * std::abs(d.first - pushTurnShare(d.first, index, multiplier));
                CHECK(corner <= cornerMost && (corner == 0 || (d.first != 0 && d.second != 0)));
            }
    // The aligned input: B where B has the pixel, A's own pixel in the strip (never a repeated edge of B).
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto s = pushTurnAlignSource(x, y, 36, -12, w, h);
            CHECK(s.other ? (s.x == x && s.y == y && (x + 36 >= w || y - 12 < 0)) : (s.x == x + 36 && s.y == y - 12));
        }
}

// 5. Rapid changes of camera direction: each pair's shift is its own. A reversal from +240 to -240 px between two
//    pairs gives exactly +240 and then -240 whatever the pair before was; the only thing kept between pairs is which of
//    the two thresholds applies (never a direction, never a size), and a pair without a common shift clears that too.
TEST(turn_assist_case_direction_changes_each_pair_on_its_own) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    Camera right; right.shiftX = 240;
    Camera left; left.shiftX = -240;
    Camera up; up.shiftY = -120;
    const auto pr = project(right, g), pl = project(left, g), pu = project(up, g);
    bool engaged = false;
    const auto first = pushTurnDecide(pa, pr, g, true, engaged);
    CHECK(first.assisted && first.dx == 240 && engaged);
    const auto second = pushTurnDecide(pa, pl, g, true, engaged);          // the camera now turns the other way
    CHECK(second.assisted && second.dx == -240 && second.dy == 0);
    const auto third = pushTurnDecide(pa, pu, g, true, engaged);           // and now tilts
    CHECK(third.assisted && third.dx == 0 && third.dy == -120);
    // The same pairs with no history give the same shifts: nothing but the threshold depends on the pair before.
    for (const bool before : {false, true}) {
        bool e = before;
        const auto again = pushTurnDecide(pa, pl, g, true, e);
        CHECK(again.assisted && again.dx == second.dx && again.dy == second.dy);
    }
    // A reversal THROUGH the pair (A turned one way, B the other, relative to a common picture): the pair's own shift.
    bool e = true;
    const auto through = pushTurnDecide(pr, pl, g, true, e);
    CHECK(through.assisted && through.dx == -480 && through.dy == 0);
    // A cut in between clears the engaged state; the next slow pair is then judged by the higher threshold again.
    Camera cut; cut.seed = 99;
    CHECK(!pushTurnDecide(pa, project(cut, g), g, true, e).assisted && !e);
    Camera slow; slow.shiftX = 36;
    CHECK(!pushTurnDecide(pa, project(slow, g), g, true, e).assisted);
}

// Fall back to the normal path for any weak estimate (the owner, 30 Nov 2026). A weak estimate (a zoom, a roll, a cut,
// a flat picture: no common shift), a two-peaked one (a second layer below or beside the first) and a still one (still
// content, a still picture, a shift under the threshold) are all NOT assisted and carry a ZERO shift, whatever the pair
// before was; and a zero shift is the unassisted path itself: the generator's second input reads B at the same pixel
// everywhere and the frame reads the generator's output at the same pixel everywhere, at 2X, 3X and 4X. (On the GPU
// such a pair does not run the two passes at all: the plain copies of today run instead, see the WARP case
// `turn-assist`, checks "fallback ...: the frame is identical to the unassisted path's".)
TEST(turn_assist_fallback_weak_two_peaked_or_still_estimate_is_the_unassisted_path) {
    using namespace turn_assist_tests;
    const auto g = pushTurnGeometry(3840, 2160);
    Camera a;
    const auto pa = project(a, g);
    Camera zoom; zoom.zoom = 1.06;
    Camera roll; roll.rollRadians = 0.05;
    Camera cut; cut.seed = 99;
    Camera ground; ground.shiftX = 192; ground.layerFrom = 0.62; ground.layerShiftX = 312;   // two-peaked: a layer below
    Camera wall; wall.shiftX = 192; wall.besideFrom = 0.55; wall.layerShiftX = 312;          // two-peaked: a layer beside
    Camera slow; slow.shiftX = 24;                                                           // under the threshold
    Camera ca, cb; ca.cockpit = cb.cockpit = 0.10; cb.shiftX = 192;                          // still content
    struct Case { PushTurnProjection a, b; bool weak, twoPeaked, still; };
    std::vector<Case> cases;
    cases.push_back({pa, project(zoom, g), true, false, false});
    cases.push_back({pa, project(roll, g), true, false, false});
    cases.push_back({pa, project(cut, g), true, false, false});
    cases.push_back({pa, project(ground, g), false, true, false});
    cases.push_back({pa, project(wall, g), false, true, false});
    cases.push_back({pa, project(slow, g), false, false, true});
    cases.push_back({pa, pa, false, false, true});
    cases.push_back({project(ca, g), project(cb, g), false, false, true});
    for (const auto& c : cases)
        for (const bool before : {false, true}) {
            bool engaged = before;
            const auto r = pushTurnDecide(c.a, c.b, g, true, engaged);
            CHECK(!r.assisted && r.dx == 0 && r.dy == 0 && !engaged && r.reason != PushTurnReason::Assisted);
            if (c.weak) CHECK(r.reason == PushTurnReason::NoCommonShift);
            if (c.twoPeaked) CHECK(r.reason == PushTurnReason::TwoMotions);
            if (c.still) CHECK(r.reason == PushTurnReason::SmallShift || r.reason == PushTurnReason::StillPicture || r.reason == PushTurnReason::StillContent);
            // The zero shift of a fallen-back pair is the identity in both directions: the unassisted path.
            const int w = 64, h = 36;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const auto in = pushTurnAlignSource(x, y, r.dx, r.dy, w, h);
                    CHECK(!in.other && in.x == x && in.y == y);
                    for (const unsigned multiplier : {2u, 3u, 4u})
                        for (unsigned index = 1; index < multiplier; ++index) {
                            const auto out = pushTurnResolveSource(x, y, r.dx, r.dy, index, multiplier, w, h);
                            CHECK(!out.other && out.x == x && out.y == y);
                        }
                }
        }
    // No previous frame at all (the first pair, or after pairs that were not offered): the same.
    bool engaged = true;
    const auto none = pushTurnDecide(pa, pa, g, false, engaged);
    CHECK(!none.assisted && none.dx == 0 && none.dy == 0 && !engaged && none.reason == PushTurnReason::NoPrevious);
}

// Package 19 T7: a refused put-back never turns frame generation off. The policy counts refusals of both kinds and asks
// for Turn assist to be off for the session at the third; the test-only switch alternates the two kinds.
TEST(turn_assist_refusal_policy_turns_only_turn_assist_off) {
    using namespace veyra::pipeline;
    PushTurnRefusals r;
    CHECK(r.total() == 0);
    CHECK(!r.add(false));   // refused before the generator ran: that pair is generated as without Turn assist
    CHECK(!r.add(true));    // refused after it ran: that frame shows B
    CHECK(r.beforeRun == 1 && r.afterRun == 1 && r.total() == 2);
    CHECK(r.add(false));    // the third: off for the session
    CHECK(r.add(true));     // and it stays so
    CHECK(kPushTurnRefusalsToStop == 3);
    // Review 1 S4: the graph counts in ONE counter for the process, so a rebuilt graph does not count from zero again.
    CHECK(&pushTurnRefusalsInProcess() == &pushTurnRefusalsInProcess() && pushTurnRefusalsInProcess().total() == 0);
    // VEYRA_TEST_TURN_FORCE_REFUSE=2: offered pairs 2, 4, 6, 8 ... refused, alternately before and after the run.
    CHECK(pushTurnForcedRefusal(1, 2) == 0 && pushTurnForcedRefusal(2, 2) == 1 && pushTurnForcedRefusal(3, 2) == 0);
    CHECK(pushTurnForcedRefusal(4, 2) == 2 && pushTurnForcedRefusal(6, 2) == 1 && pushTurnForcedRefusal(8, 2) == 2);
    CHECK(pushTurnForcedRefusal(5, 0) == 0 && pushTurnForcedRefusal(0, 3) == 0 && pushTurnForcedRefusal(3, 1) == 1);
    // The session switch is one process-wide flag (this test leaves it as it found it).
    const bool before = pushTurnAssistSessionOff().load();
    CHECK(&pushTurnAssistSessionOff() == &pushTurnAssistSessionOff());
    pushTurnAssistSessionOff().store(before);
}
