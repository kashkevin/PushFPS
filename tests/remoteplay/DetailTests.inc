// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Detail restore (include/veyra/pipeline/PushDetail.h, Package 19 stream "motion") on synthetic scenes: a textured plane
// panned between two real frames that carry their OWN grain each (as his game's frames do), a generated frame that is the
// right picture but soft (as NVIDIA's is in motion), a second layer moving its own way, a still HUD mark, horizontal
// stripes (one direction only). SIMULATED scenes: they test the rules, not NVIDIA's generator and not his game.
#include "veyra/pipeline/PushDetail.h"
#include "veyra/engine/PushFgHealth.h"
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
// One generated frame through the whole chain; the pair (layers, field, gate) is made once and may be passed in.
struct Restored {
    Frame out;
    std::vector<PushDetailShift> shifts;
    std::vector<PushDetailPixelTrace> trace;
};
inline Restored restoreWith(const PushDetailPair& pair, const Frame& a, const Frame& b, const Frame& g, std::uint32_t index, std::uint32_t multiplier,
                            const PushDetailParams& p, const std::uint8_t* mask = nullptr) {
    const auto geo = pushDetailGeometry(g.width, g.height);
    Restored r;
    r.shifts = pushDetailShifts(a.image(), b.image(), g.image(), pair.field, geo, index, multiplier, p);
    r.out = g;
    pushDetailFrame(pair.a, pair.b, pair.gate, g.image(), r.shifts, geo, index, multiplier, p, r.out.words.data(), mask, &r.trace);
    return r;
}
inline Frame restore(const Frame& a, const Frame& b, const Frame& g, std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p,
                     const std::uint8_t* mask = nullptr) {
    const auto pair = pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(g.width, g.height), p, mask);
    return restoreWith(pair, a, b, g, index, multiplier, p, mask).out;
}
// The largest luma change (10-bit codes) inside [x0, x1) x [y0, y1) against the generated frame.
inline std::int32_t lumaChangeIn(const Frame& out, const Frame& g, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    std::int32_t worst = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x)
            worst = std::max(worst, std::abs(pushDetailLuma(out.words[std::size_t(y) * out.width + x], true) - pushDetailLuma(g.words[std::size_t(y) * g.width + x], true)));
    return worst;
}
// The number of pixels inside [x0, x1) x [y0, y1) whose word differs from the generated frame's.
inline std::uint32_t changedIn(const Frame& out, const Frame& g, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    std::uint32_t n = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) n += out.words[std::size_t(y) * out.width + x] != g.words[std::size_t(y) * g.width + x] ? 1u : 0u;
    return n;
}
// A grain-free frame painted from a function of the pixel's position (10-bit codes).
template <class F>
inline Frame paint(std::uint32_t w, std::uint32_t h, F&& value) {
    Frame f; f.width = w; f.height = h; f.words.resize(std::size_t(w) * h);
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) f.words[std::size_t(y) * w + x] = word10(value(double(x), double(y)));
    return f;
}
// Placement against the true picture (review 1 S3): the fine band (luma minus its 5 x 5 mean) of the result and of NVIDIA's
// frame compared with the truth's (mean squared error per pixel), and the correlation of what the restore changed with
// what the truth has that NVIDIA's frame lacks (1: the detail landed where it belongs; about 0: somewhere else).
struct Fine { double out = 0, generated = 0, correlation = 0; };
inline Fine fineAgainst(const Frame& out, const Frame& g, const Frame& truth, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1,
                        const std::vector<std::uint8_t>* only = nullptr) {
    const std::int32_t w = std::int32_t(out.width), h = std::int32_t(out.height);
    const auto fine = [&](const Frame& f, std::int32_t x, std::int32_t y) {
        double mean = 0;
        for (std::int32_t j = -2; j <= 2; ++j)
            for (std::int32_t i = -2; i <= 2; ++i)
                mean += pushDetailLuma(f.words[std::size_t(std::clamp(y + j, 0, h - 1)) * w + std::size_t(std::clamp(x + i, 0, w - 1))], true);
        return double(pushDetailLuma(f.words[std::size_t(y) * w + std::size_t(x)], true)) - mean / 25.0;
    };
    Fine r; double changed = 0, missing = 0, both = 0; std::uint32_t n = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) {
            if (only && !(*only)[std::size_t(y) * out.width + x]) continue;
            const double fo = fine(out, std::int32_t(x), std::int32_t(y)), fg = fine(g, std::int32_t(x), std::int32_t(y)), ft = fine(truth, std::int32_t(x), std::int32_t(y));
            r.out += (fo - ft) * (fo - ft); r.generated += (fg - ft) * (fg - ft);
            changed += (fo - fg) * (fo - fg); missing += (ft - fg) * (ft - fg); both += (fo - fg) * (ft - fg); ++n;
        }
    if (n) { r.out /= n; r.generated /= n; }
    r.correlation = changed > 0 && missing > 0 ? both / std::sqrt(changed * missing) : 0.0;
    return r;
}
// The share of pixels inside [x0, x1) x [y0, y1) given more than half weight (both sources together).
inline double restoredShare(const Restored& r, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    std::uint32_t on = 0, n = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) { const auto& t = r.trace[std::size_t(y) * r.out.width + x]; on += t.a + t.b > 128 ? 1u : 0u; ++n; }
    return n ? double(on) / n : 0.0;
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
    const PushDetailParams p;
    CHECK(pushDetailGateRamp(8 * 16, p) == 255 && pushDetailGateRamp(24 * 16, p) == 0 && pushDetailGateRamp(16 * 16, p) == 127);
    CHECK(pushDetailVeto(8 * 16, p) == 256 && pushDetailVeto(24 * 16, p) == 0 && pushDetailVeto(16 * 16, p) == 128);
    // The layer's words: signed 16-bit high-pass values and the 14-bit LP luma decode as they were written.
    const std::uint32_t w0 = (std::uint32_t(-1234) & 0xFFFFu) | (std::uint32_t(16368) << 16), w1 = (std::uint32_t(-16368) & 0xFFFFu) | (5000u << 16);
    CHECK(pushDetailLayerHp(w0, w1, 0) == -1234 && pushDetailLayerHp(w0, w1, 1) == 16368 && pushDetailLayerHp(w0, w1, 2) == -16368);
    CHECK(pushDetailLayerLuma(w1) == 5000 && pushDetailLayerValid(w1) && !pushDetailLayerValid(w1 | kPushDetailLayerInvalid));
    // A flat picture's low-pass is exactly 16 x its value (the weights sum to 2^(2r) at both steps): no detail.
    for (std::int32_t r = 2; r <= 6; ++r) {
        const auto flat = [](std::int32_t, std::int32_t) { return 500u | (700u << 10) | (900u << 20) | (3u << 30); };
        const auto lp = pushDetailLowPass16(flat, 0, 0, r, true);
        CHECK(lp[0] == 8000 && lp[1] == 11200 && lp[2] == 14400);
    }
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

// Named cases (Package 19, the owner's list), as synthetic replicas: slow / moderate / fast camera rotation. Both
// generated frames of a 3X pair get the real frames' detail back, and they get it in the same regions: the pair's gate is
// read where each frame's moved point lands, so a region restored in one frame is restored in the other.
TEST(detail_named_cases_camera_rotation_slow_moderate_fast) {
    using namespace detail_tests;
    const std::uint32_t w = 448, h = 128;
    for (const auto& [pan, tilt] : {std::pair{4.0, 0.0}, std::pair{40.0, 6.0}, std::pair{102.0, 12.0}}) {
        Scene sa; sa.grainSeed = 1;
        Scene sb = sa; sb.dx = pan; sb.dy = tilt; sb.grainSeed = 2;
        const auto a = render(w, h, sa), b = render(w, h, sb);
        Scene s1 = sa; s1.dx = pan / 3; s1.dy = tilt / 3; s1.grain = 0;
        Scene s2 = sa; s2.dx = 2 * pan / 3; s2.dy = 2 * tilt / 3; s2.grain = 0;
        const auto g1 = soften(render(w, h, s1)), g2 = soften(render(w, h, s2));
        const PushDetailParams p;
        const auto pair = pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p);
        const auto r1 = restoreWith(pair, a, b, g1, 1, 3, p), r2 = restoreWith(pair, a, b, g2, 2, 3, p);
        // The interior both real frames see: the moved point inside A and B, and away from the last tile column, whose
        // counterpart in B is partly outside the picture (its vector is not found there).
        const std::uint32_t x0 = std::uint32_t(pan / 3) + 24, x1 = w - std::uint32_t(pan) - 64, y0 = std::uint32_t(tilt) + 16, y1 = h - 16;
        const double eA = fineEnergy(a, x0, y0, x1, y1), eB = fineEnergy(b, x0, y0, x1, y1);
        const double e1 = fineEnergy(r1.out, x0, y0, x1, y1), e2 = fineEnergy(r2.out, x0, y0, x1, y1), eg = fineEnergy(g1, x0, y0, x1, y1);
        CHECK(eg < 0.3 * eA);
        CHECK(e1 > 0.8 * eA && e1 < 1.1 * eA);
        CHECK(e2 > 0.8 * eB && e2 < 1.1 * eB);
        // Temporal consistency on the weights actually applied (review 1 S3: gate x each frame's own check x share, not the
        // shared gate alone): a pixel of frame 1 and the pixel of frame 2 that shows the same point of the scene (one third
        // of the pan further) get about the same weight. SIMULATED here: mean difference 1.2-3.9 of 256, 0.6-0.7 % of the
        // points differ by more than 64, 0.02-0.18 % are restored in one frame only.
        std::uint32_t both = 0, one = 0, apart = 0, n = 0;
        double difference = 0;
        const std::int32_t dx = std::int32_t(std::lround(pan / 3)), dy = std::int32_t(std::lround(tilt / 3));
        for (std::uint32_t y = y0; y + std::uint32_t(dy) < y1; ++y)
            for (std::uint32_t x = x0; x + std::uint32_t(dx) < x1; ++x) {
                const auto& t1 = r1.trace[std::size_t(y) * w + x];
                const auto& t2 = r2.trace[std::size_t(y + std::uint32_t(dy)) * w + x + std::uint32_t(dx)];
                const std::int32_t w1 = t1.a + t1.b, w2 = t2.a + t2.b;
                both += w1 > 128 && w2 > 128 ? 1u : 0u;
                one += (w1 > 128) != (w2 > 128) ? 1u : 0u;
                apart += std::abs(w1 - w2) > 64 ? 1u : 0u;
                difference += std::abs(w1 - w2);
                ++n;
            }
        CHECK(both > 0 && one * 100 <= both);   // at most 1 % of the restored points in one frame only
        CHECK(difference / n <= 8.0 && apart * 50 <= n);   // mean difference <= 8 of 256, at most 2 % differ by more than 64
    }
}

// An object moving against the pan: the tile's shift fetches the wrong picture there, so the check against G (and the
// pair's gate at the object's own place) must close; NVIDIA's frame stays as it is on the object.
TEST(detail_named_cases_object_moving_against_the_pan_gets_no_wrong_detail) {
    using namespace detail_tests;
    const std::uint32_t w = 256, h = 128;
    const auto withObject = [&](Frame f, double ox) {   // a bright 32 x 32 textured block at x = ox, y = 48 (its own texture)
        for (std::uint32_t y = 48; y < 80; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const double u = double(x) - ox;
                if (u < 0 || u >= 32) continue;
                f.words[std::size_t(y) * w + x] = word10(700.0 + 200.0 * lattice(u, double(y), 6, 9) + double(hash2(std::int32_t(x), std::int32_t(y), 41) % 9));
            }
        return f;
    };
    Scene sa; sa.grainSeed = 1;
    Scene sb = sa; sb.dx = 30; sb.grainSeed = 2;
    const auto a = withObject(render(w, h, sa), 140), b = withObject(render(w, h, sb), 116);   // background +30, object -24
    Scene st = sa; st.dx = 10; st.grain = 0;
    const auto g = soften(withObject(render(w, h, st), 132));   // the true picture at 1/3: object at 140 - 8
    const auto out = restore(a, b, g, 1, 3, PushDetailParams{});
    CHECK(changedIn(out, g, 132 + 3, 48 + 3, 132 + 29, 80 - 3) == 0);   // nothing moved onto the object
    // The background around it is restored (away from the object and its uncovered sides).
    const double eA = fineEnergy(a, 48, 8, 110, 40), eOut = fineEnergy(out, 48, 8, 110, 40);
    CHECK(eOut > 0.8 * eA);
}

// Vegetation (review 1 S3): the same leaves in A, B and the generated frames, warped non-rigidly by `amp` px (a smooth
// field of 23-41 px wavelength, different at each time) while the camera pans 30 px; the true picture at t is known, so
// the fine band of the result is compared with the truth's (placement), not only its energy. KNOWN GAP (SIMULATED, not
// fixed in Package 19): 1-2 px of non-rigid motion opens the gate on 30-80 % of the region (the pair's gate and the check
// compare low-pass luma, which a pixel or two of warp hardly changes) and the moved detail does not line up with the true
// detail (correlation about 0), so the fine-band error there is up to about 1.9 x NVIDIA's own; at 4 px the gate closes
// almost everywhere. The bounds below pin that behaviour so it cannot get worse unnoticed; the hint says it. Rigid leaves
// (amp 0) land exactly. Distant scenery (a layer with 1 px of parallax against the rest) is restored like the rest.
TEST(detail_named_cases_vegetation_warped_known_gap_and_distant_scenery) {
    using namespace detail_tests;
    const PushDetailParams p;
    {
        const std::uint32_t w = 256, h = 128;
        for (const double amp : {0.0, 1.0, 2.0, 4.0}) {
            const auto leaves = [&](double t) {
                return [=](double x, double y) {
                    const double wx = amp * std::sin(2 * 3.14159265358979 * x / 37 + 1.7 * t) * std::cos(2 * 3.14159265358979 * y / 29 + 0.9 * t);
                    const double wy = amp * std::cos(2 * 3.14159265358979 * x / 31 + 1.1 * t) * std::sin(2 * 3.14159265358979 * y / 23 + 2.3 * t);
                    return scene(x - 30 * t - wx, y - wy, 21);
                };
            };
            const auto a = paint(w, h, leaves(0)), b = paint(w, h, leaves(1));
            const auto pair = pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p);
            for (std::uint32_t index = 1; index <= 2; ++index) {
                const auto truth = paint(w, h, leaves(index / 3.0)), g = soften(truth);
                const auto r = restoreWith(pair, a, b, g, index, 3, p);
                const auto f = fineAgainst(r.out, g, truth, 40, 8, w - 40, h - 8);
                const double share = restoredShare(r, 40, 8, w - 40, h - 8);
                if (amp == 0.0) CHECK(share > 0.95 && f.correlation > 0.9 && f.out < 0.2 * f.generated);   // rigid: in place
                if (amp == 1.0 || amp == 2.0) CHECK(f.correlation < 0.3 && f.out < 2.2 * f.generated);       // the gap, bounded
                if (amp == 4.0) CHECK(share < 0.1 && f.out < 1.3 * f.generated);                             // closed almost everywhere
            }
        }
    }
    const std::uint32_t w = 256, h = 192;
    Scene sa; sa.grainSeed = 1; sa.layerFrom = 128; sa.layerDx = 0;   // the lowest third: the distant layer
    Scene sb = sa; sb.dx = 30; sb.layerDx = 29; sb.grainSeed = 2;
    const auto a = render(w, h, sa), b = render(w, h, sb);
    Scene st = sa; st.dx = 10; st.layerDx = 29.0 / 3.0; st.grain = 0;
    const auto g = soften(render(w, h, st));
    const auto out = restore(a, b, g, 1, 3, p);
    const double eA = fineEnergy(a, 48, 136, w - 16, h - 16), e1 = fineEnergy(out, 48, 136, w - 16, h - 16);
    CHECK(e1 > 0.8 * eA);
}

// Newly revealed picture: the strip that entered with B has no source in A (frame 1) and no gate (the pair's gate lives
// in A's space): it keeps NVIDIA's frame in both generated frames.
TEST(detail_named_cases_newly_revealed_strip) {
    using namespace detail_tests;
    const std::uint32_t w = 256, h = 96;
    Scene sa; sa.grainSeed = 1;
    Scene sb = sa; sb.dx = 30; sb.grainSeed = 2;
    const auto a = render(w, h, sa), b = render(w, h, sb);
    Scene s1 = sa; s1.dx = 10; s1.grain = 0;
    Scene s2 = sa; s2.dx = 20; s2.grain = 0;
    const auto g1 = soften(render(w, h, s1)), g2 = soften(render(w, h, s2));
    const PushDetailParams p;
    const auto pair = pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p);
    const auto r1 = restoreWith(pair, a, b, g1, 1, 3, p), r2 = restoreWith(pair, a, b, g2, 2, 3, p);
    CHECK(changedIn(r1.out, g1, 0, 0, 10, h) == 0 && changedIn(r2.out, g2, 0, 0, 20, h) == 0);
    CHECK(fineEnergy(r1.out, 48, 16, w - 16, h - 16) > 0.8 * fineEnergy(a, 48, 16, w - 16, h - 16));
    // Inside the picture (review 1 S3): a textured block moving against the pan (background +30, block -24) uncovers
    // background that the source frame did not show: for frame 1 (from A) x 164-182 (covered in A), for frame 2 (from B)
    // x 106-124 (covered in B). The block's texture must not be moved into it: those pixels keep NVIDIA's frame.
    const auto withObject = [&](Frame f, double ox) {
        for (std::uint32_t y = 48; y < 80; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const double u = double(x) - ox;
                if (u >= 0 && u < 32) f.words[std::size_t(y) * w + x] = word10(700.0 + 200.0 * lattice(u, double(y), 6, 9));
            }
        return f;
    };
    const std::uint32_t h2 = 128;
    Scene oa = sa, ob = sb;
    const auto a2 = withObject(render(w, h2, oa), 140), b2 = withObject(render(w, h2, ob), 116);
    Scene o1 = oa; o1.dx = 10; o1.grain = 0;
    Scene o2 = oa; o2.dx = 20; o2.grain = 0;
    const auto g21 = soften(withObject(render(w, h2, o1), 132)), g22 = soften(withObject(render(w, h2, o2), 124));
    const auto pair2 = pushDetailPreparePair(a2.image(), b2.image(), pushDetailGeometry(w, h2), p);
    const auto q1 = restoreWith(pair2, a2, b2, g21, 1, 3, p), q2 = restoreWith(pair2, a2, b2, g22, 2, 3, p);
    CHECK(changedIn(q1.out, g21, 164, 48, 182, 80) == 0 && changedIn(q2.out, g22, 106, 48, 124, 80) == 0);
}

TEST(detail_gate_closes_on_a_second_layer_and_never_moves_hud_detail) {
    using namespace detail_tests;
    const std::uint32_t w = 192, h = 96;
    // The lower half moves 30 px, the upper half 0 px; NVIDIA's frame has the lower half at 10 px (right) and the upper
    // half still (right). A tile spans both layers only at the seam; the gates must keep the wrong layer's detail out:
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
    // the mark's pixels in the HUD mask nothing of it is moved into the frame, and the masked pixels are unchanged; its
    // halo in the real frames' blur (the pixels within the blur's radius of it) is no source either.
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
    // Where the mark and its halo would land if moved by 10 px (x 74-126): no white and no edge of it came along.
    std::int32_t brightest = 0;
    for (std::uint32_t y = 14; y < 66; ++y)
        for (std::uint32_t x = 110; x < 126; ++x)
            brightest = std::max(brightest, pushDetailLuma(out2.words[std::size_t(y) * w + x], true) - pushDetailLuma(g2.words[std::size_t(y) * w + x], true));
    CHECK(brightest < 120);
    const auto pairHud = pushDetailPreparePair(a2.image(), b2.image(), pushDetailGeometry(w, h), PushDetailParams{}, mask.data());
    for (std::uint32_t y = 14; y < 66; ++y)
        for (std::uint32_t x = 64; x < 116; ++x) CHECK(!pushDetailLayerValid(pairHud.a.w1(std::int32_t(x), std::int32_t(y))));
    // The centre box alone does the same for the crosshair region (no mask).
    PushDetailParams box; box.protectHalf = 20;
    const auto out3 = restore(a2, b2, g2, 1, 3, box);
    for (std::uint32_t y = h / 2 - 20; y < h / 2 + 20; ++y)
        for (std::uint32_t x = w / 2 - 20; x < w / 2 + 20; ++x) CHECK(out3.words[std::size_t(y) * w + x] == g2.words[std::size_t(y) * w + x]);
}

// A turn faster than the search reaches (review 1 S3: his 05-type turns, about 216 px a real frame; the coarse search
// reaches +-192 px plus 12 + 2 px of refinement): no vector is found, the gate closes and nothing visible changes (at most
// a few pixels by a grain's worth). SIMULATED: 95-257 of 98,304 pixels change, by at most 18 codes; at most 0.02 % of the
// interior gets more than half weight. Such turns get
// nothing from Detail restore unless Turn assist takes the common motion out first.
TEST(detail_named_cases_turn_beyond_the_search_changes_nothing_visible) {
    using namespace detail_tests;
    const std::uint32_t w = 768, h = 128;
    const PushDetailParams p;
    for (const double pan : {216.0, 240.0}) {
        Scene sa; sa.grainSeed = 1;
        Scene sb = sa; sb.dx = pan; sb.grainSeed = 2;
        const auto a = render(w, h, sa), b = render(w, h, sb);
        const auto pair = pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p);
        for (std::uint32_t index = 1; index <= 2; ++index) {
            Scene st = sa; st.dx = pan * index / 3; st.grain = 0;
            const auto g = soften(render(w, h, st));
            const auto r = restoreWith(pair, a, b, g, index, 3, p);
            CHECK(restoredShare(r, std::uint32_t(pan / 3) + 24, 16, w - std::uint32_t(pan) - 64, h - 16) <= 0.001);
            CHECK(changedIn(r.out, g, 0, 0, w, h) * 200 <= w * h && lumaChangeIn(r.out, g, 0, 0, w, h) <= 24);
        }
    }
}

// WHERE the detail lands (review 1 S3: energy alone cannot see a transfer 1-3 px off). Grain-free real frames so the
// truth's fine band is the whole target: what the restore changed correlates with what the true picture at t has and
// NVIDIA's frame lacks (SIMULATED 0.87-0.98), while the same measure against the truth moved by 1 px is low (0.03-0.19),
// and the fine-band error against the truth falls to under 0.4 of NVIDIA's own.
TEST(detail_restored_detail_lands_where_the_true_picture_has_it) {
    using namespace detail_tests;
    const std::uint32_t w = 448, h = 128;
    const PushDetailParams p;
    for (const auto& [pan, tilt] : {std::pair{12.0, 0.0}, std::pair{40.0, 6.0}, std::pair{102.0, 12.0}}) {
        Scene sa; sa.grainSeed = 1; sa.grain = 0;
        Scene sb = sa; sb.dx = pan; sb.dy = tilt;
        const auto a = render(w, h, sa), b = render(w, h, sb);
        Scene st = sa; st.dx = pan / 3; st.dy = tilt / 3;
        const auto truth = render(w, h, st), g = soften(truth);
        Scene off = st; off.dx += 1;
        const auto truthOff = render(w, h, off);
        const auto r = restoreWith(pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p), a, b, g, 1, 3, p);
        const std::uint32_t x0 = std::uint32_t(pan / 3) + 24, x1 = w - std::uint32_t(pan) - 64, y0 = std::uint32_t(tilt) + 16, y1 = h - 16;
        const auto f = fineAgainst(r.out, g, truth, x0, y0, x1, y1), shifted = fineAgainst(r.out, g, truthOff, x0, y0, x1, y1);
        CHECK(f.correlation > 0.8 && shifted.correlation < 0.3);
        CHECK(f.out < 0.4 * f.generated);
    }
}

// Seams at the 64-px tile borders (review 1 S3): the shifts are whole pixels per tile, so where the motion changes with
// y (a ground plane: dx = t (20 + k y)) the moved detail is placed less well next to a border. SIMULATED: in the rows
// within 2 px of a border the fine-band error is about twice that of the tiles' middle rows (k = 0.05: 3.8 against 1.9)
// and the error jumps across a border row about 1.2-2.2 x as much as across other rows, but it stays at or under NVIDIA's
// own frame's there (the gate closes where the shift is too far off). Pinned below; the seam itself is not fixed.
TEST(detail_tile_seams_on_a_ground_plane_stay_within_the_generated_frames_error) {
    using namespace detail_tests;
    const std::uint32_t w = 256, h = 256;
    const PushDetailParams p;
    for (const double k : {0.05, 0.10, 0.15}) {
        const auto ground = [&](double t) { return [=](double x, double y) { return scene(x - t * (20 + k * y), y, 1); }; };
        const auto a = paint(w, h, ground(0)), b = paint(w, h, ground(1));
        const auto truth = paint(w, h, ground(1.0 / 3)), g = soften(truth);
        const auto r = restoreWith(pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p), a, b, g, 1, 3, p);
        std::vector<std::uint8_t> border(std::size_t(w) * h, 0), middle(std::size_t(w) * h, 0);
        for (std::uint32_t y = 8; y < h - 8; ++y)
            for (std::uint32_t x = 24; x < w - 72; ++x) {
                const std::uint32_t m = y % 64;
                border[std::size_t(y) * w + x] = m < 2 || m >= 62 ? 1 : 0;
                middle[std::size_t(y) * w + x] = m >= 16 && m < 48 ? 1 : 0;
            }
        const auto fb = fineAgainst(r.out, g, truth, 24, 8, w - 72, h - 8, &border), fm = fineAgainst(r.out, g, truth, 24, 8, w - 72, h - 8, &middle);
        CHECK(fb.out <= fb.generated && fm.out < 0.8 * fm.generated);
        double across = 0, elsewhere = 0; std::uint32_t na = 0, ne = 0;
        for (std::uint32_t y = 9; y < h - 8; ++y)
            for (std::uint32_t x = 24; x < w - 72; ++x) {
                const auto error = [&](std::uint32_t yy) {
                    const std::size_t i = std::size_t(yy) * w + x;
                    return double(pushDetailLuma(r.out.words[i], true)) - double(pushDetailLuma(truth.words[i], true));
                };
                const double jump = std::abs(error(y) - error(y - 1));
                if (y % 64 == 0) { across += jump; ++na; } else { elsewhere += jump; ++ne; }
            }
        CHECK(across / na <= 2.5 * (elsewhere / ne));
    }
}

// A still HUD element that is NOT in the plan (review 1 S2 a: a new element before Live HUD Lock learns it, the pair
// that starts a turn, or Live HUD Lock off), outside the centre box: a vertical bar of 1-3 px, solid or outlined, in A, B
// and the generated frame at the same place, the picture panned 12-102 px. Bright bars (white, solid or black-outlined,
// the reviewer's designs): nothing of them is moved (the column a moved copy would land on, x + t v from A or
// x - (1 - t) v from B, changes by at most 3 codes on average; scenery columns change by up to about 5) and G's own bar
// keeps at least 0.95 of its fine contrast. KNOWN GAP (SIMULATED, not fixed in Package 19): a LOW-CONTRAST OUTLINED bar
// (core and outline around the scenery's mean, so its low-pass hardly differs from the scenery's) is not seen by the
// pair's gate nor by the check, which compare low-pass luma: a faint displaced copy appears where it would land (column
// mean up to about 53 codes, 1-px core 700 / outline 300 at a 60-px pan, frame 2/3) and G's own bar loses up to about
// 30 % of its fine contrast, until the HUD plan covers it. The bounds below pin that; the hint says it.
TEST(detail_unplanned_still_hud_bar_known_gap_for_low_contrast_outlines) {
    using namespace detail_tests;
    struct Design { std::int32_t width; double core, ring; bool lowContrast; };
    const Design designs[] = {{2, 1000, -1, false}, {2, 1000, 30, false}, {1, 1000, -1, false}, {2, 650, 420, true}, {1, 700, 300, true}, {3, 600, 350, true}};
    const std::uint32_t w = 448, h = 128;
    const std::int32_t x0 = 300;
    const PushDetailParams p;
    for (const double pan : {12.0, 30.0, 60.0, 102.0})
        for (const auto& d : designs) {
            const auto bar = [&](Frame f) {
                for (std::uint32_t y = 20; y < 108; ++y)
                    for (std::int32_t x = x0 - 1; x < x0 + d.width + 1; ++x) {
                        const bool core = x >= x0 && x < x0 + d.width;
                        if (core) f.words[std::size_t(y) * w + std::size_t(x)] = word10(d.core);
                        else if (d.ring >= 0) f.words[std::size_t(y) * w + std::size_t(x)] = word10(d.ring);
                    }
                return f;
            };
            Scene sa; sa.grainSeed = 1;
            Scene sb = sa; sb.dx = pan; sb.grainSeed = 2;
            const auto a = bar(render(w, h, sa)), b = bar(render(w, h, sb));
            const auto pair = pushDetailPreparePair(a.image(), b.image(), pushDetailGeometry(w, h), p);
            for (std::uint32_t index = 1; index <= 2; ++index) {
                Scene st = sa; st.dx = pan * index / 3; st.grain = 0;
                const auto g = bar(soften(render(w, h, st)));   // NVIDIA keeps the still bar where it is
                const auto r = restoreWith(pair, a, b, g, index, 3, p);
                const auto lumaAt = [&](const Frame& f, std::uint32_t y, std::int32_t x) { return double(pushDetailLuma(f.words[std::size_t(y) * w + std::size_t(x)], true)); };
                // where a moved copy would land
                const std::int32_t land = index == 1 ? x0 + std::int32_t(std::lround(pan / 3)) : x0 - std::int32_t(std::lround(pan / 3));
                for (std::int32_t x = land - 1; x < land + d.width + 1; ++x) {
                    double change = 0;
                    for (std::uint32_t y = 24; y < 104; ++y) change += lumaAt(r.out, y, x) - lumaAt(g, y, x);
                    CHECK(std::abs(change / 80) <= (d.lowContrast ? 64.0 : 3.0));
                }
                // G's own bar: its fine contrast (each column against its 9-px row mean), result against G
                double eg = 0, eo = 0;
                for (std::uint32_t y = 24; y < 104; ++y)
                    for (std::int32_t x = x0 - 1; x < x0 + d.width + 1; ++x) {
                        const auto fine = [&](const Frame& f) { double m = 0; for (std::int32_t i = -4; i <= 4; ++i) m += lumaAt(f, y, x + i); return std::abs(lumaAt(f, y, x) - m / 9); };
                        eg += fine(g); eo += fine(r.out);
                    }
                CHECK(eo >= (d.lowContrast ? 0.65 : 0.95) * eg);
            }
        }
}

// Review 1 S2 (c): A's layer was made with the plan of A's own pair, so a HUD pixel first planned in this pair is not
// excluded from it. The transfer checks A's moved point against this pair's plan: nothing is taken from A there.
TEST(detail_a_pixel_planned_in_this_pair_is_not_taken_from_a) {
    using namespace detail_tests;
    const std::uint32_t w = 256, h = 128;
    const PushDetailParams p;
    // The plan marks pixels over moving scenery (as Live HUD Lock's weight does around a semi-transparent element), so the
    // pair's gate is open there and only the plan keeps A's pixels out.
    Scene sa; sa.grainSeed = 1;
    Scene sb = sa; sb.dx = 30; sb.grainSeed = 2;
    Scene st = sa; st.dx = 10; st.grain = 0;
    const auto a = render(w, h, sa), b = render(w, h, sb), g = soften(render(w, h, st));
    std::vector<std::uint8_t> plan(std::size_t(w) * h, 0);
    for (std::uint32_t y = 40; y < 64; ++y)
        for (std::uint32_t x = 100; x < 124; ++x) plan[std::size_t(y) * w + x] = 1;
    const auto geo = pushDetailGeometry(w, h);
    PushDetailPair pair;
    pair.a = pushDetailLayer(a.image(), p, nullptr);       // made with the previous pair's plan (none)
    pair.b = pushDetailLayer(b.image(), p, plan.data());   // made with this pair's
    pair.field = pushDetailRefineField(pushDetailSmooth(pushDetailCoarse(pushDetailPyramid(a.image(), geo), pushDetailPyramid(b.image(), geo), geo, p), geo),
                                       pair.a, pair.b, geo, p);
    pair.gate = pushDetailPairGate(pair.a, pair.b, pair.field, geo, p);
    const auto without = restoreWith(pair, a, b, g, 1, 3, p), with = restoreWith(pair, a, b, g, 1, 3, p, plan.data());
    std::uint32_t sources = 0, takenWithout = 0, takenWith = 0;
    for (std::uint32_t y = 0; y < h; ++y)
        for (std::uint32_t x = 0; x < w; ++x) {
            const auto& sh = with.shifts[std::size_t(y / kPushDetailTile) * geo.gx + x / kPushDetailTile];
            const std::int32_t sx = std::int32_t(x) - sh.ax, sy = std::int32_t(y) - sh.ay;
            if (plan[std::size_t(y) * w + x] || sx < 0 || sy < 0 || sx >= std::int32_t(w) || sy >= std::int32_t(h) || !plan[std::size_t(sy) * w + std::size_t(sx)]) continue;
            ++sources;
            takenWithout += without.trace[std::size_t(y) * w + x].a > 0 ? 1u : 0u;
            takenWith += with.trace[std::size_t(y) * w + x].a > 0 ? 1u : 0u;
        }
    CHECK(sources > 0 && takenWithout > 0);   // without the check these pixels took detail from A's planned pixels
    CHECK(takenWith == 0);
}

// Review 1 S1: the "[settings] Applied ... changed=[...]" line of a rebuild still names the rebuild's own field when a
// live change (Detail restore) comes before the line is written (it waits for the first frame processed after it).
TEST(settings_applied_line_keeps_a_rebuilds_change_across_a_live_change) {
    using namespace veyra::engine;
    struct S { int turnAssist = 0, detailRestore = 0; };
    PushAppliedBase<S> base;
    CHECK(!base.applied(S{}).base);                        // the first line says "first"
    base.live(S{0, 1});                                    // a live change with nothing pending: the next line starts from it
    base.transaction(true);                                // Turn assist on: a rebuild, its line waits
    base.live(S{1, 0});                                    // Detail restore switched off live before that line
    const auto due = base.applied(S{1, 0});
    CHECK(due.base && due.base->turnAssist == 0 && due.rebuilt);   // compared with the settings before the rebuild: names turnAssist
    base.live(S{1, 1});
    const auto next = base.applied(S{1, 1});
    CHECK(next.base && next.base->detailRestore == 1 && !next.rebuilt);   // after the line, a live change moves the base again
}

// Review 1 S6: the passes' video memory (made only when it fits 85 % of the budget with what is in use).
TEST(detail_memory_and_the_video_memory_rule) {
    using namespace veyra::pipeline;
    CHECK(pushDetailMemoryBytes(3840, 2160, 15360, false) == 211897472ull && pushDetailMemoryBytes(3840, 2160, 15360, true) == 297044672ull);
    const std::uint64_t mib = 1ull << 20;
    CHECK(pushDetailFitsVideoMemory(11175 * mib, 4098 * mib, 297044672ull));       // his session's budget and use
    CHECK(!pushDetailFitsVideoMemory(1000 * mib, 700 * mib, 200 * mib));          // 90 % with it
    CHECK(pushDetailFitsVideoMemory(1000 * mib, 650 * mib, 200 * mib));           // 85 % with it
    CHECK(!pushDetailFitsVideoMemory(0, 0, 1));                                   // no budget reported: not made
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
    // GPU samples of the whole span in front of the first generated frame (pair + frame 1) and the second frame's stage.
    f.detailSamples = 290; f.detailFirstGpuMs = 0.912; f.detailSecondGpuMs = 0.604;
    CHECK(T::why(pushSettingsEffect(f), PushEffectSetting::DetailRestore) == PushEffectWhy::Running && T::runs(pushSettingsEffect(f), PushEffectSetting::DetailRestore));
    const auto line = pushSettingsEffectLine(f, "window");
    CHECK(T::has(line, "detailRestore=on/run:running") && T::has(line, " detailRestoreState=1 detailPairs=300 detailFrames=600 detailSamples=290") &&
          T::has(line, " detailFirstGpuP95Ms=0.912 detailSecondGpuP95Ms=0.604"));
    CHECK(!T::has(line, "detailGpuP95Ms"));   // no field that could be read as the whole cost
    // [fg-health] names the span (GpuStage::DetailFirst = 51) beside the parts.
    {
        bool pair = false, first = false;
        for (const auto& s : kPushHealthStages) { pair = pair || (s.index == 48 && std::string(s.name) == "detailPair"); first = first || (s.index == 51 && std::string(s.name) == "detailFirst"); }
        CHECK(pair && first);
    }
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
