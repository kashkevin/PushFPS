// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Detail restore (include/veyra/pipeline/PushDetail.h, Package 19 stream "motion") on synthetic scenes: a textured plane
// panned between two real frames that carry their OWN grain each (as his game's frames do), a generated frame that is the
// right picture but soft (as NVIDIA's is in motion), a second layer moving its own way, a still HUD mark, horizontal
// stripes (one direction only). SIMULATED scenes: they test the rules, not NVIDIA's generator and not his game.
#include "veyra/pipeline/PushDetail.h"
#include <cmath>
#include <cstdint>
#include <vector>

namespace detail_tests {
using namespace veyra::pipeline;

inline std::uint32_t hash2(std::int32_t x, std::int32_t y, std::uint32_t seed) {
    std::uint32_t h = std::uint32_t(x) * 0x9E3779B1u ^ (std::uint32_t(y) * 0x85EBCA77u + seed * 0xC2B2AE3Du);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}
inline double lattice(double x, double y, int cell, std::uint32_t seed) {
    const double fx = std::floor(x / cell), fy = std::floor(y / cell);
    const double tx = x / cell - fx, ty = y / cell - fy;
    const auto at = [&](int dx, int dy) { return double(hash2(std::int32_t(fx) + dx, std::int32_t(fy) + dy, seed) & 0xFFFF) / 65535.0; };
    const double top = at(0, 0) + (at(1, 0) - at(0, 0)) * tx, bottom = at(0, 1) + (at(1, 1) - at(0, 1)) * tx;
    return top + (bottom - top) * ty;
}
// The scene in 10-bit codes at a point of the plane: shapes of 48 px, texture of 6 px.
inline double scene(double x, double y, std::uint32_t seed = 1) {
    return 200.0 + 500.0 * lattice(x, y, 48, seed) + 160.0 * lattice(x, y, 6, seed + 3);
}
struct Frame {
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint32_t> words;
    PushDetailImage image(bool tenBit = true) const { return {words.data(), width, height, width, tenBit}; }
};
inline std::uint32_t word10(double v) {
    const std::uint32_t c = std::uint32_t(std::clamp(v, 0.0, 1023.0) + 0.5);
    return c | (c << 10) | (c << 20) | (3u << 30);
}
// A real frame: the plane moved by (dx, dy) (content at plane x is at x + dx), with this frame's own grain (+-grain codes).
// layerFrom: rows from there down are a second layer moved by (layerDx, 0) instead. markAt: a still white square of
// markSize px at that place (a HUD mark, the same in every frame).
struct Scene {
    double dx = 0, dy = 0;
    std::uint32_t grainSeed = 11, grain = 24;
    std::uint32_t layerFrom = 1u << 30;
    double layerDx = 0;
    std::int32_t markX = -1, markY = -1, markSize = 0;
    bool stripes = false;   // horizontal stripes only: every row the same along x
};
inline Frame render(std::uint32_t w, std::uint32_t h, const Scene& s) {
    Frame f; f.width = w; f.height = h; f.words.resize(std::size_t(w) * h);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const double mx = (y >= s.layerFrom ? s.layerDx : s.dx);
            double v = s.stripes ? 300.0 + 300.0 * lattice(0.0, double(y) - s.dy, 12, 5) : scene(double(x) - mx, double(y) - s.dy);
            if (s.grain) v += double(std::int32_t(hash2(std::int32_t(x), std::int32_t(y), s.grainSeed) % (2 * s.grain + 1)) - std::int32_t(s.grain));
            if (s.markSize > 0 && std::int32_t(x) >= s.markX && std::int32_t(x) < s.markX + s.markSize && std::int32_t(y) >= s.markY &&
                std::int32_t(y) < s.markY + s.markSize)
                v = 1000.0;
            f.words[std::size_t(y) * w + x] = word10(v);
        }
    return f;
}
// NVIDIA-like generated frame: the right picture (no grain), softened by a 3 x 3 binomial twice.
inline Frame soften(const Frame& in) {
    Frame out = in;
    for (int pass = 0; pass < 2; ++pass) {
        const Frame src = out;
        for (std::uint32_t y = 0; y < in.height; ++y)
            for (std::uint32_t x = 0; x < in.width; ++x) {
                std::int32_t sum = 0;
                for (std::int32_t j = -1; j <= 1; ++j)
                    for (std::int32_t i = -1; i <= 1; ++i) {
                        const std::int32_t qx = std::clamp(std::int32_t(x) + i, 0, std::int32_t(in.width) - 1);
                        const std::int32_t qy = std::clamp(std::int32_t(y) + j, 0, std::int32_t(in.height) - 1);
                        const std::int32_t k = (i == 0 ? 2 : 1) * (j == 0 ? 2 : 1);
                        sum += k * std::int32_t(src.words[std::size_t(qy) * in.width + std::size_t(qx)] & 1023u);
                    }
                out.words[std::size_t(y) * in.width + x] = word10((sum + 8) / 16);
            }
    }
    return out;
}
// Energy of the finest detail (picture minus its 3 x 3 mean) over a region, luma codes squared.
inline double fineEnergy(const Frame& f, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    double sum = 0; std::uint32_t n = 0;
    for (std::uint32_t y = std::max(y0, 1u); y < std::min(y1, f.height - 1); ++y)
        for (std::uint32_t x = std::max(x0, 1u); x < std::min(x1, f.width - 1); ++x) {
            double mean = 0;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i) mean += double(pushDetailLuma(f.words[std::size_t(int(y) + j) * f.width + std::size_t(int(x) + i)], true));
            const double d = double(pushDetailLuma(f.words[std::size_t(y) * f.width + x], true)) - mean / 9.0;
            sum += d * d; ++n;
        }
    return n ? sum / n : 0.0;
}
inline Frame restore(const Frame& a, const Frame& b, const Frame& g, std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p,
                     const std::uint8_t* mask = nullptr) {
    const auto geo = pushDetailGeometry(g.width, g.height);
    const auto shifts = pushDetailShifts(a.image(), b.image(), g.image(), geo, index, multiplier, p);
    Frame out = g;
    pushDetailFrame(a.image(), b.image(), g.image(), shifts, geo, index, multiplier, p, out.words.data(), mask);
    return out;
}
}  // namespace detail_tests

TEST(detail_rules_weights_rounding_and_kernels) {
    using namespace veyra::pipeline;
    CHECK(pushDetailWeightB(1, 3) == 0 && pushDetailWeightB(2, 3) == 256 && pushDetailWeightB(1, 2) == 128);
    CHECK(pushDetailWeightB(1, 4) == 0 && pushDetailWeightB(2, 4) == 128 && pushDetailWeightB(3, 4) == 256);
    CHECK(pushDetailRoundDiv(40, 3) == 13 && pushDetailRoundDiv(-40, 3) == -13 && pushDetailRoundDiv(45, 2) == 23 && pushDetailRoundDiv(-45, 2) == -22);
    CHECK(pushDetailFloorDiv(-1, 4) == -1 && pushDetailFloorDiv(7, 4) == 1);
    for (std::int32_t r = 2; r <= 6; ++r) {
        std::int32_t sum = 0;
        for (std::int32_t i = 0; i <= 2 * r; ++i) sum += pushDetailBinomial(r, i);
        CHECK(sum == (1 << (2 * r)) && pushDetailBinomial(r, 0) == 1 && pushDetailBinomial(r, r) == pushDetailBinomial(r, r));
    }
    CHECK(pushDetailBinomial(5, 5) == 252 && pushDetailBinomial(2, 1) == 4);
    CHECK(pushDetailGate(8 * 256, PushDetailParams{}) == 256 && pushDetailGate(24 * 256, PushDetailParams{}) == 0 && pushDetailGate(16 * 256, PushDetailParams{}) == 128);
    // 8-bit words are widened exactly (255 -> 1023) and a picture without detail to move comes back word for word.
    CHECK(pushDetailRgb(0x00FF8001u, false)[0] == 4 && pushDetailRgb(0x00FF8001u, false)[1] == 514 && pushDetailRgb(0x00FF8001u, false)[2] == 1023);
    const auto g = pushDetailGeometry(3840, 2160);
    CHECK(g.w4 == 960 && g.h4 == 540 && g.w16 == 240 && g.h16 == 135 && g.gx == 60 && g.gy == 34 && g.valid());
    CHECK(!pushDetailGeometry(63, 2160).valid());
}

TEST(detail_pyramid_and_coarse_field_find_a_pan) {
    using namespace detail_tests;
    const std::uint32_t w = 384, h = 192;
    Scene sa; sa.grainSeed = 1;
    Scene sb = sa; sb.dx = 40; sb.dy = -12; sb.grainSeed = 2;
    const auto a = render(w, h, sa), b = render(w, h, sb);
    const auto geo = pushDetailGeometry(w, h);
    const auto pa = pushDetailPyramid(a.image(), geo), pb = pushDetailPyramid(b.image(), geo);
    CHECK(pa.y4.size() == std::size_t(geo.w4) * geo.h4 && pa.y16.size() == std::size_t(geo.w16) * geo.h16);
    // The 4 x 4 mean of the first block equals the mean of its 16 lumas.
    std::int32_t sum = 0;
    for (std::int32_t j = 0; j < 4; ++j)
        for (std::int32_t i = 0; i < 4; ++i) sum += pushDetailLuma(a.words[std::size_t(j) * w + std::size_t(i)], true);
    CHECK(pa.y4[0] == std::uint32_t((sum + 8) >> 4));
    const auto common = pushDetailCommonMotion(pa, pb, geo);
    CHECK(common.valid && common.x * 16 >= 32 && common.x * 16 <= 48);
    const auto field = pushDetailSmooth(pushDetailCoarse(pa, pb, geo), geo);
    std::uint32_t close = 0, valid = 0;
    for (const auto& v : field) {
        if (!v.valid) continue;
        ++valid;
        close += std::abs(v.vx - 40) <= 2 && std::abs(v.vy + 12) <= 2 ? 1u : 0u;
    }
    CHECK(valid >= field.size() - 2 && close * 10 >= valid * 9);
}

TEST(detail_one_direction_structure_follows_the_common_motion) {
    using namespace detail_tests;
    // Horizontal stripes match anywhere along x: without the common-motion charge a tile picks any x. The picture's other
    // half is textured (moving 24 px right): the stripes' tiles must take that common x, not a far one.
    const std::uint32_t w = 384, h = 192;
    Scene sa; sa.grainSeed = 1; sa.grain = 6;
    Scene sb = sa; sb.dx = 24; sb.grainSeed = 2;
    auto a = render(w, h, sa), b = render(w, h, sb);
    Scene stripes = sa; stripes.stripes = true;
    const auto sta = render(w, h, stripes);
    stripes.grainSeed = 2;
    const auto stb = render(w, h, stripes);
    for (std::uint32_t y = h / 2; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            a.words[std::size_t(y) * w + x] = sta.words[std::size_t(y) * w + x];
            b.words[std::size_t(y) * w + x] = stb.words[std::size_t(y) * w + x];
        }
    const auto geo = pushDetailGeometry(w, h);
    const auto pa = pushDetailPyramid(a.image(), geo), pb = pushDetailPyramid(b.image(), geo);
    const auto field = pushDetailCoarse(pa, pb, geo);
    for (std::uint32_t ty = geo.gy / 2 + 1; ty < geo.gy; ++ty)
        for (std::uint32_t tx = 0; tx < geo.gx; ++tx) {
            const auto& v = field[std::size_t(ty) * geo.gx + tx];
            CHECK(v.valid && std::abs(v.vx - 24) <= 16 && std::abs(v.vy) <= 2);
        }
}

TEST(detail_restores_the_nearer_frames_detail_and_keeps_the_coarse_picture) {
    using namespace detail_tests;
    const std::uint32_t w = 192, h = 96;
    Scene sa; sa.grainSeed = 1;
    Scene sb = sa; sb.dx = 30; sb.grainSeed = 2;
    Scene st = sa; st.dx = 10; st.grain = 0;   // the true picture at t = 1/3, no grain of its own
    const auto a = render(w, h, sa), b = render(w, h, sb), g = soften(render(w, h, st));
    PushDetailParams p;
    const auto out = restore(a, b, g, 1, 3, p);
    // Inside (away from the strip that entered and the borders): the finest detail is back to the real frames' level
    // (from A, the nearer frame at 1/3), never above it, and the coarse picture is NVIDIA's.
    const double eA = fineEnergy(a, 48, 16, w - 16, h - 16), eG = fineEnergy(g, 48, 16, w - 16, h - 16), eOut = fineEnergy(out, 48, 16, w - 16, h - 16);
    CHECK(eG < 0.3 * eA);
    CHECK(eOut > 0.8 * eA && eOut < 1.1 * eA);
    double coarse = 0; std::uint32_t n = 0;
    for (std::uint32_t y = 16; y < h - 16; y += 3)
        for (std::uint32_t x = 48; x < w - 16; x += 3) {
            double mo = 0, mg = 0;
            for (int j = -3; j <= 3; ++j)
                for (int i = -3; i <= 3; ++i) {
                    mo += pushDetailLuma(out.words[std::size_t(int(y) + j) * w + std::size_t(int(x) + i)], true);
                    mg += pushDetailLuma(g.words[std::size_t(int(y) + j) * w + std::size_t(int(x) + i)], true);
                }
            coarse += std::abs(mo - mg) / 49.0; ++n;
        }
    CHECK(coarse / n < 4.0);
    // At 2/3 the detail comes from B.
    Scene s2 = sa; s2.dx = 20; s2.grain = 0;
    const auto g2 = soften(render(w, h, s2));
    const auto out2 = restore(a, b, g2, 2, 3, p);
    const double eB = fineEnergy(b, 16, 16, w - 48, h - 16), eOut2 = fineEnergy(out2, 16, 16, w - 48, h - 16);
    CHECK(eOut2 > 0.8 * eB && eOut2 < 1.1 * eB);
}

TEST(detail_gate_closes_on_a_second_layer_and_never_moves_hud_detail) {
    using namespace detail_tests;
    const std::uint32_t w = 192, h = 96;
    // The lower half moves 30 px, the upper half 0 px; NVIDIA's frame has the lower half at 10 px (right) and the upper
    // half still (right). A tile spans both layers only at the seam; the gate must keep the wrong layer's detail out:
    // no pixel of the output may move further from NVIDIA's coarse picture than a real frame's grain.
    Scene sa; sa.grainSeed = 1; sa.layerFrom = h / 2; sa.layerDx = 0;
    Scene sb = sa; sb.grainSeed = 2; sb.layerDx = 30;
    Scene st = sa; st.grain = 0; st.layerDx = 10;
    const auto a = render(w, h, sa), b = render(w, h, sb), g = soften(render(w, h, st));
    const auto out = restore(a, b, g, 1, 3, PushDetailParams{});
    std::int32_t worst = 0;
    for (std::uint32_t i = 0; i < out.words.size(); ++i)
        worst = std::max(worst, std::abs(pushDetailLuma(out.words[i], true) - pushDetailLuma(g.words[i], true)));
    CHECK(worst <= 120);   // the grain of a real frame (+-24 per channel) plus the texture's own finest detail, never a moved shape
    // A still HUD mark (40 x 40 white square) in A and B, missing from NVIDIA's frame where the moved content is: with
    // the mark's pixels in the HUD mask nothing of it is moved into the frame, and the masked pixels are unchanged.
    Scene ha; ha.grainSeed = 1; ha.markX = 70; ha.markY = 20; ha.markSize = 40;
    Scene hb = ha; hb.dx = 30; hb.grainSeed = 2;
    Scene hg = ha; hg.dx = 10; hg.grain = 0; hg.markSize = 0;
    const auto a2 = render(w, h, ha), b2 = render(w, h, hb), g2 = soften(render(w, h, hg));
    std::vector<std::uint8_t> mask(std::size_t(w) * h, 0);
    for (std::uint32_t y = 20; y < 60; ++y)
        for (std::uint32_t x = 70; x < 110; ++x) mask[std::size_t(y) * w + x] = 1;
    const auto out2 = restore(a2, b2, g2, 1, 3, PushDetailParams{}, mask.data());
    for (std::uint32_t y = 20; y < 60; ++y)
        for (std::uint32_t x = 70; x < 110; ++x) CHECK(out2.words[std::size_t(y) * w + x] == g2.words[std::size_t(y) * w + x]);
    // Where the mark would land if moved by 10 px (x 80-120): no white came along.
    std::int32_t brightest = 0;
    for (std::uint32_t y = 20; y < 60; ++y)
        for (std::uint32_t x = 110; x < 120; ++x)
            brightest = std::max(brightest, pushDetailLuma(out2.words[std::size_t(y) * w + x], true) - pushDetailLuma(g2.words[std::size_t(y) * w + x], true));
    CHECK(brightest < 120);
    // The centre box alone does the same for the crosshair region (no mask).
    PushDetailParams box; box.protectHalf = 20;
    const auto out3 = restore(a2, b2, g2, 1, 3, box);
    for (std::uint32_t y = h / 2 - 20; y < h / 2 + 20; ++y)
        for (std::uint32_t x = w / 2 - 20; x < w / 2 + 20; ++x) CHECK(out3.words[std::size_t(y) * w + x] == g2.words[std::size_t(y) * w + x]);
}

// The [settings-effect] row of Detail restore (requested / applied / executing) and its numbers; settings_effect_tests::his
// is his configuration (SettingsEffectTests.inc, included before this file).
TEST(detail_restore_settings_effect_row) {
    namespace T = settings_effect_tests; using namespace veyra::engine;
    auto f = T::his();
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::Off && !T::runs(pushSettingsEffect(f), PushEffectSetting::DetailRestore));
    CHECK(T::has(pushSettingsEffectLine(f, "window"), "detailRestore=off/idle:off"));
    f.detailRestoreState = 1;   // switched on, its passes exist, nothing measured yet: never "running"
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::Unknown && !T::runs(pushSettingsEffect(f), PushEffectSetting::DetailRestore));
    f.detailPairs = 300; f.detailFrames = 600;   // dispatches recorded, but no GPU sample of its stage in the window
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::Unknown && !T::runs(pushSettingsEffect(f), PushEffectSetting::DetailRestore));
    f.detailSamples = 290; f.detailGpuMs = 0.312;
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::Running && T::runs(pushSettingsEffect(f), PushEffectSetting::DetailRestore));
    const auto line = pushSettingsEffectLine(f, "window");
    CHECK(T::has(line, "detailRestore=on/run:running") && T::has(line, " detailRestoreState=1 detailPairs=300 detailFrames=600 detailSamples=290") &&
          T::has(line, " detailGpuP95Ms=0.312"));
    CHECK(T::has(line, "turnAssist=off/idle:off"));   // the rows before it keep their place
    f.detailRestoreState = 2;   // could not be created on this PC
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::Unavailable && !T::runs(pushSettingsEffect(f), PushEffectSetting::DetailRestore));
    f.detailRestoreState = 3;   // another generator
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::OtherMethod);
    f.detailRestoreState = 1; f.playing = false;
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::NotPlaying);
    // A window that has just restarted shows the last completed window's counts (pushEffectForDisplay).
    auto young = T::his(); young.detailRestoreState = 1; young.realPresented = 3;
    auto done = T::his(); done.detailRestoreState = 1; done.detailPairs = 300; done.detailFrames = 600; done.detailSamples = 280;
    const auto shown = pushEffectForDisplay(young, done);
    CHECK(shown.detailPairs == 300 && shown.detailFrames == 600 && shown.detailSamples == 280);
    // (Off by default: tests/integration/PushGpuTests.cpp checks a fresh EnhancementSettings; its header is not part of
    // the portable core tests.)
}
