// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s14-xhair": the aim refill's rules and CPU reference (pipeline/PushHudAim.h) on synthetic replicas only: a 12 px
// white disc with a 2 px dark ring, and a three-bar reticle with black outlines, over value-noise textures that move like
// a camera turn; HUD Guard's partial clean is modelled (the ring rebuilt from the core: a white star). Nothing here comes
// from a real game picture.
#include "veyra/pipeline/PushHudAim.h"
#include "veyra/engine/SlipstreamSettings.h"
#include <cmath>
#include <cstdint>
#include <vector>

namespace hud_aim_test {
using Words = std::vector<std::uint32_t>;
using Plane = std::vector<std::uint8_t>;
inline std::uint32_t hash2(int x, int y, std::uint32_t seed) {
    std::uint32_t h = std::uint32_t(x) * 0x8da6b343u ^ std::uint32_t(y) * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    return h;
}
inline int floorDiv(int v, int d) { return v >= 0 ? v / d : -((-v + d - 1) / d); }
inline float noise(int x, int y, int cell, std::uint32_t seed) {
    const int cx = floorDiv(x, cell), cy = floorDiv(y, cell);
    const float fx = float(x - cx * cell) / float(cell), fy = float(y - cy * cell) / float(cell);
    const auto v = [&](int i, int j) { return float(hash2(cx + i, cy + j, seed) & 1023u) / 1023.0f; };
    const float top = v(0, 0) + fx * (v(1, 0) - v(0, 0)), bottom = v(0, 1) + fx * (v(1, 1) - v(0, 1));
    return top + fy * (bottom - top);
}
enum class Mark { None, Dot, Reticle };
struct Scene {
    std::uint32_t w = 512, h = 384;
    bool ten = true, flat = false;
    std::uint32_t seed = 7;
    std::uint32_t code(int x, int y) const {
        if (flat) return 300u;
        const float v = 0.45f * noise(x, y, 37, seed) + 0.35f * noise(x, y, 11, seed + 1u) + 0.2f * float(hash2(x, y, seed + 2u) & 255u) / 255.0f;
        return 80u + std::uint32_t(v * 620.0f);
    }
    std::uint32_t word(std::uint32_t r, std::uint32_t g, std::uint32_t b) const {
        if (ten) return std::min(r, 1023u) | (std::min(g, 1023u) << 10) | (std::min(b, 1023u) << 20) | (3u << 30);
        const auto e = [](std::uint32_t c) { return (std::min(c, 1023u) * 255u + 511u) / 1023u; };
        return e(r) | (e(g) << 8) | (e(b) << 16) | (255u << 24);
    }
    std::uint32_t grey(std::uint32_t c) const { return word(c, c, c); }
    // What the mark puts at pixel (x, y): 0 nothing, 1 white, 2 dark (ring, outline), 3 half dark (anti-aliased edge).
    int markAt(Mark m, std::uint32_t x, std::uint32_t y) const {
        const float dx = float(x) + 0.5f - float(w / 2), dy = float(y) + 0.5f - float(h / 2);
        if (m == Mark::Dot) {
            const float r = std::sqrt(dx * dx + dy * dy);
            return r <= 6.0f ? 1 : r <= 8.0f ? 2 : r <= 9.0f ? 3 : 0;
        }
        if (m == Mark::Reticle) {   // two horizontal bars and one vertical below the centre, 2 px black outlines
            const auto bar = [&](float x0, float x1, float y0, float y1) {
                if (dx >= x0 && dx <= x1 && dy >= y0 && dy <= y1) return 1;
                if (dx >= x0 - 2 && dx <= x1 + 2 && dy >= y0 - 2 && dy <= y1 + 2) return 2;
                return 0;
            };
            return std::max({bar(-30.0f, -6.0f, -2.0f, 2.0f), bar(6.0f, 30.0f, -2.0f, 2.0f), bar(-2.0f, 2.0f, 8.0f, 30.0f)});
        }
        return 0;
    }
    // The picture with the scenery moved by (ox, oy): scenery point (X, Y) is shown at (X - ox, Y - oy).
    Words frame(int ox, int oy, Mark m, std::uint32_t white = 542) const {
        Words f(std::size_t(w) * h);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const std::uint32_t c = code(int(x) + ox, int(y) + oy);
                std::uint32_t v = word(c, c + 12u, c > 20u ? c - 20u : 0u);
                const int k = markAt(m, x, y);
                if (k == 1) v = grey(white);
                else if (k == 2) v = grey(40);
                else if (k == 3) v = word((c + 40u) / 2u, (c + 52u) / 2u, (c + 20u) / 2u);
                f[std::size_t(y) * w + x] = v;
            }
        return f;
    }
    // HUD Guard's pre-clean as the owner's crops show it fail: the thin dark parts rebuilt, each from its nearest
    // non-dark pixels along the row (the white core spreads into the ring: a white star); the core, the anti-aliased edge
    // and anything else kept.
    Words guardClean(const Words& b, Mark m) const {
        Words out = b;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                if (markAt(m, x, y) != 2) continue;
                std::uint32_t k = 1;
                while (k < 6 && (markAt(m, x - k, y) == 2 || markAt(m, x + k, y) == 2)) ++k;
                const auto cl = veyra::pipeline::pushHudGuardUnpack(b[std::size_t(y) * w + (x - k)], ten), cr = veyra::pipeline::pushHudGuardUnpack(b[std::size_t(y) * w + (x + k)], ten);
                out[std::size_t(y) * w + x] = veyra::pipeline::pushHudGuardPack({0.5f * (cl.r + cr.r), 0.5f * (cl.g + cr.g), 0.5f * (cl.b + cr.b), cl.a}, ten);
            }
        return out;
    }
    // What HUD Guard composes (protected): the mark's own pixels.
    Plane composed(Mark m) const {
        Plane p(std::size_t(w) * h, 0);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) p[std::size_t(y) * w + x] = std::uint8_t(markAt(m, x, y) == 1 || markAt(m, x, y) == 2 ? 1 : 0);
        return p;
    }
    // ... with the soft-edge rule on: its zone too (the mark's pixels grown by 2 px; bit 0 composed, bit 1 the zone, as
    // PushHudAimReference::region reads HUD Guard's plan).
    Plane composedZone(Mark m) const {
        Plane p = composed(m);
        for (std::uint32_t y = 2; y + 2 < h; ++y)
            for (std::uint32_t x = 2; x + 2 < w; ++x) {
                bool zone = false;
                for (int j = -2; j <= 2 && !zone; ++j)
                    for (int i = -2; i <= 2 && !zone; ++i) zone = markAt(m, std::uint32_t(int(x) + i), std::uint32_t(int(y) + j)) != 0;
                if (zone) p[std::size_t(y) * w + x] = 3;
            }
        return p;
    }
};
// The share of the mark's pixels (anti-aliased edge included) whose luma is still closer to the mark's than to the true
// scenery's (the edge: more than 30 codes off the scenery).
inline double markLeft(const Scene& s, const Words& f, const Words& truth, Mark m, bool edges = true) {
    double left = 0, n = 0;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x) {
            const int k = s.markAt(m, x, y);
            if (k == 0 || (k == 3 && !edges)) continue;
            const double mv = k == 1 ? 542.0 : k == 2 ? 40.0 : -1.0;
            const std::size_t i = std::size_t(y) * s.w + x;
            const double v = veyra::pipeline::pushHudAimLumaCode(f[i], s.ten), t = veyra::pipeline::pushHudAimLumaCode(truth[i], s.ten);
            n += 1;
            if (mv >= 0 ? std::abs(v - mv) < std::abs(v - t) : std::abs(v - t) > 30.0) left += 1;
        }
    return n > 0 ? left / n : 0.0;
}
// A stand-in generator that moves whatever its inputs hold along d (an ideal motion-compensated blend).
inline Words standIn(const Scene& s, const Words& a, const Words& b, int dx, int dy, float t) {
    using namespace veyra::pipeline;
    Words out(a.size());
    const int ax = pushHudAimShift(t, dx), ay = pushHudAimShift(t, dy), bx = dx - ax, by = dy - ay, w = int(s.w), h = int(s.h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const int sax = std::clamp(x - ax, 0, w - 1), say = std::clamp(y - ay, 0, h - 1), sbx = std::clamp(x + bx, 0, w - 1), sby = std::clamp(y + by, 0, h - 1);
            const auto ca = pushHudGuardUnpack(a[std::size_t(say) * s.w + std::size_t(sax)], s.ten), cb = pushHudGuardUnpack(b[std::size_t(sby) * s.w + std::size_t(sbx)], s.ten);
            out[std::size_t(y) * s.w + std::size_t(x)] = pushHudGuardPack({ca.r + t * (cb.r - ca.r), ca.g + t * (cb.g - ca.g), ca.b + t * (cb.b - ca.b), ca.a}, s.ten);
        }
    return out;
}
// Pixels at the moved places of the mark (A's at +t d, B's at -(1 - t) d; outside the mark's own place) that differ from
// the true moved scenery by more than 40 luma codes: a copy or a smudge.
inline std::uint32_t movedMarks(const Scene& s, const Words& g, const Words& truth, int dx, int dy, float t, Mark m) {
    using namespace veyra::pipeline;
    const int ax = pushHudAimShift(t, dx), ay = pushHudAimShift(t, dy), bx = dx - ax, by = dy - ay;
    std::uint32_t n = 0;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x) {
            if (s.markAt(m, x, y) != 0) continue;
            bool nearMark = false;
            for (const auto& o : {std::array<int, 2>{ax, ay}, std::array<int, 2>{-bx, -by}}) {
                const int qx = int(x) - o[0], qy = int(y) - o[1];
                if (qx >= 0 && qy >= 0 && qx < int(s.w) && qy < int(s.h) && s.markAt(m, std::uint32_t(qx), std::uint32_t(qy)) != 0) nearMark = true;
            }
            if (!nearMark) continue;
            const std::size_t i = std::size_t(y) * s.w + x;
            const int v = int(pushHudAimLumaCode(g[i], s.ten)), tv = int(pushHudAimLumaCode(truth[i], s.ten));
            n += std::abs(v - tv) > 40 ? 1u : 0u;
        }
    return n;
}
// A lighting change across the turn: the scenery `perX` codes (10-bit) brighter per px to the right of the centre and
// `perY` per px below it; the mark's own pixels (white, dark) unchanged.
inline Words withRamp(const Scene& s, const Words& f, Mark m, float perX, float perY, int constant = 0) {
    using namespace veyra::pipeline;
    Words out = f;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x) {
            const int k = s.markAt(m, x, y);
            if (k == 1 || k == 2) continue;
            const float add = (float(constant) + perX * (float(x) - float(s.w / 2)) + perY * (float(y) - float(s.h / 2))) / 1023.0f;
            auto c = pushHudGuardUnpack(f[std::size_t(y) * s.w + x], s.ten);
            c.r = std::clamp(c.r + add, 0.0f, 1.0f); c.g = std::clamp(c.g + add, 0.0f, 1.0f); c.b = std::clamp(c.b + add, 0.0f, 1.0f);
            out[std::size_t(y) * s.w + x] = pushHudGuardPack(c, s.ten);
        }
    return out;
}
// The largest channel difference in the format's own codes over the mark's pixels (anti-aliased edge included).
inline int markError(const Scene& s, const Words& f, const Words& truth, Mark m) {
    int worst = 0;
    const float scale = s.ten ? 1023.0f : 255.0f;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x) {
            if (s.markAt(m, x, y) == 0) continue;
            const std::size_t i = std::size_t(y) * s.w + x;
            const auto a = veyra::pipeline::pushHudGuardUnpack(f[i], s.ten), b = veyra::pipeline::pushHudGuardUnpack(truth[i], s.ten);
            worst = std::max(worst, int(std::lround(std::max({std::fabs(a.r - b.r), std::fabs(a.g - b.g), std::fabs(a.b - b.b)}) * scale)));
        }
    return worst;
}
}  // namespace hud_aim_test

TEST(hud_aim_rules) {
    using namespace veyra::pipeline;
    using hud_aim_test::Plane;
    CHECK(pushHudAimLumaCode(1023u | (1023u << 10) | (1023u << 20), true) == 1023u);
    CHECK(pushHudAimLumaCode(0u, true) == 0u && pushHudAimLumaCode(255u | (255u << 8) | (255u << 16), false) == 1023u);
    CHECK(pushHudAimLumaCode(542u | (542u << 10) | (542u << 20), true) == 542u);
    // Alpha is not a colour; agreement is per channel (8-bit words: a quarter of the codes).
    CHECK(!pushHudAimDiffers(5u | (3u << 30), 5u, true) && pushHudAimDiffers(5u, 6u, true) && !pushHudAimDiffers(5u | (9u << 24), 5u, false));
    CHECK(pushHudAimAgree(100u | (200u << 10), 124u | (176u << 10), true, 24) && !pushHudAimAgree(100u, 125u, true, 24));
    CHECK(pushHudAimAgree(100u, 106u, false, 24) && !pushHudAimAgree(100u, 107u, false, 24));
    // Enclosed: a composed pixel with seed pixels within closeReach on all four sides; not one with a side open.
    const PushHudAimParams p;
    const std::uint32_t n = kPushHudAimWindow;
    Plane ring(kPushHudAimPixels, 0), comp(kPushHudAimPixels, 1), none(kPushHudAimPixels, 0);
    for (std::uint32_t y = 0; y < n; ++y)
        for (std::uint32_t x = 0; x < n; ++x) {
            const int dx = int(x) - 64, dy = int(y) - 64, r2 = dx * dx + dy * dy;
            ring[y * n + x] = std::uint8_t(r2 >= 36 && r2 <= 64 ? 1 : 0);
        }
    const auto enclosed = pushHudAimEnclosed(ring, comp, p);
    CHECK(enclosed[64 * n + 64] && !enclosed[64 * n + 20] && !enclosed[64 * n + 100]);
    Plane open = ring;
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < n; ++x) open[y * n + x] = 0;   // the upper half of the ring gone
    CHECK(!pushHudAimEnclosed(open, comp, p)[64 * n + 64]);
    CHECK(!pushHudAimEnclosed(ring, none, p)[64 * n + 64]);   // only what HUD Guard composes
    // Region bits: the hole holds the seed and grows by the margin only near the aim point; the ring lies outside it.
    Plane two(kPushHudAimPixels, 0);
    two[64 * n + 64] = 1; two[2 * n + 2] = 1;
    const auto bits = pushHudAimRegionBits(two, none, p);
    CHECK((bits[64 * n + 64] & kPushHudAimHole) && (bits[64 * n + 66] & kPushHudAimHole) && (bits[64 * n + 64] & kPushHudAimSeed));
    CHECK((bits[2 * n + 2] & kPushHudAimHole) && !(bits[2 * n + 3] & kPushHudAimHole));   // no margin far from the aim point
    CHECK((bits[64 * n + 69] & kPushHudAimRing) && !(bits[64 * n + 69] & kPushHudAimHole));
    // Trust: texture needed; beyond 2 px the motion must explain the annulus clearly better than no motion.
    CHECK(!pushHudAimTrusted(3, 10, 100, true, 40, 0, p) && pushHudAimTrusted(4, 90, 100, true, 2, 0, p));
    CHECK(pushHudAimTrusted(9, 80, 100, true, 40, 0, p) && !pushHudAimTrusted(9, 81, 100, true, 40, 0, p) && !pushHudAimTrusted(9, 1, 100, false, 40, 0, p));
    // The search's order and the rounding of t d.
    PushHudAimCost x{true, 10, 900, 4, 0}, y{true, 10, 900, 0, 2}, z{false, 0, 0, 0, 0};
    CHECK(pushHudAimBetter(x, y).dy == 2 && pushHudAimBetter(y, x).dy == 2 && pushHudAimBetter(z, x).dx == 4 && pushHudAimBetter(x, z).dx == 4);
    CHECK(pushHudAimShift(1.0f / 3.0f, -65) == -22 && pushHudAimShift(2.0f / 3.0f, -65) == -43 && pushHudAimShift(0.5f, -3) == -2);
}

TEST(hud_aim_refill_removes_the_white_star_and_the_moved_copies) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        const int dx = -48, dy = 6;   // a turn: d = (-48, 6) from A to B
        const Words a = s.frame(300, 0, Mark::Dot), b = s.frame(300 - dx, -dy, Mark::Dot);
        const Words aClean = s.guardClean(a, Mark::Dot), bClean = s.guardClean(b, Mark::Dot);
        const Words aTruth = s.frame(300, 0, Mark::None), bTruth = s.frame(300 - dx, -dy, Mark::None);
        PushHudAimReference ref(s.w, s.h, s.ten);
        // HUD Guard alone leaves most of the mark (the core and the star) in the generator's input.
        CHECK(markLeft(s, bClean, bTruth, Mark::Dot) > 0.4);
        const auto comp = s.composed(Mark::Dot);
        const auto seedB = ref.seed(b, bClean);
        const auto m = ref.estimate(a, b, PushHudAimReference::any(pushHudAimRegionBits(seedB, Plane(kPushHudAimPixels, 0), ref.params())));
        CHECK(m.found && m.confident && m.dx == dx && m.dy == dy);
        // A's input was refilled the same way in its own pair (the motion before was the same).
        PushHudAimReference::Motion back = m;
        back.dx = -dx; back.dy = -dy;
        const Plane clear(kPushHudAimPixels, 0);
        const auto regionA = ref.region(ref.seed(a, aClean), comp, b, a, clear, back);
        const auto regionB = ref.region(seedB, comp, a, b, regionA, m);
        Words aIn = aClean, bIn = bClean;
        ref.fill(aIn, b, a, regionA, regionB, back);
        const auto fb = ref.fill(bIn, a, b, regionB, regionA, m, &aIn);   // from A's input as the generator holds it
        CHECK(fb.written > 200 && fb.moved == fb.written);
        CHECK(markLeft(s, bIn, bTruth, Mark::Dot) < 0.02 && markLeft(s, aIn, aTruth, Mark::Dot) < 0.02);
        // The stand-in generator moves what its inputs hold: with HUD Guard alone a copy of the star at both moved places,
        // with the refill none; the restore puts the still mark's own pixels back (A and B agree there).
        for (unsigned k = 1; k <= 2; ++k) {
            const float t = float(k) / 3.0f;
            const Words truth = standIn(s, aTruth, bTruth, dx, dy, t);
            CHECK(movedMarks(s, standIn(s, aClean, bClean, dx, dy, t), truth, dx, dy, t, Mark::Dot) > 40);
            Words g = standIn(s, aIn, bIn, dx, dy, t);
            CHECK(movedMarks(s, g, truth, dx, dy, t, Mark::Dot) == 0);
            CHECK(ref.restore(g, a, b, regionA, regionB, t) > 150);
            std::uint32_t wrong = 0;
            for (std::uint32_t y = 0; y < s.h; ++y)
                for (std::uint32_t x = 0; x < s.w; ++x)
                    if (s.markAt(Mark::Dot, x, y) == 1 || s.markAt(Mark::Dot, x, y) == 2) wrong += g[std::size_t(y) * s.w + x] != a[std::size_t(y) * s.w + x] ? 1u : 0u;
            CHECK(wrong == 0);
        }
    }
}

// The owner's crops (group 08 of the newest set): the brightness drifted across the region between A and B, and one
// offset for the whole region left a faint outline that the generator moved. The fill's brightness is matched by a plane.
TEST(hud_aim_refill_follows_a_brightness_ramp) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        const int dx = -48, dy = 6;
        // Half a code per px to the right, a quarter per px upwards (10-bit): about 30 codes across the motion search's
        // annulus. (A ramp twice as steep makes the search lock onto another place: the search matches luma, not structure.)
        const Words a = s.frame(300, 0, Mark::Dot), b = withRamp(s, s.frame(300 - dx, -dy, Mark::Dot), Mark::Dot, 0.5f, -0.25f);
        const Words aTruth = s.frame(300, 0, Mark::None), bTruth = withRamp(s, s.frame(300 - dx, -dy, Mark::None), Mark::None, 0.5f, -0.25f);
        const Words aClean = s.guardClean(a, Mark::Dot), bClean = s.guardClean(b, Mark::Dot);
        PushHudAimReference ref(s.w, s.h, s.ten);
        const auto comp = s.composed(Mark::Dot);
        const Plane clear(kPushHudAimPixels, 0);
        const auto seedB = ref.seed(b, bClean);
        const auto m = ref.estimate(a, b, PushHudAimReference::any(pushHudAimRegionBits(seedB, clear, ref.params())));
        CHECK(m.found && m.confident && m.dx == dx && m.dy == dy);
        PushHudAimReference::Motion back = m;
        back.dx = -dx; back.dy = -dy;
        const auto regionA = ref.region(ref.seed(a, aClean), comp, b, a, clear, back);
        const auto regionB = ref.region(seedB, comp, a, b, regionA, m);
        Words aIn = aClean, bIn = bClean;
        ref.fill(aIn, b, a, regionA, regionB, back);
        const auto fb = ref.fill(bIn, a, b, regionB, regionA, m, &aIn);
        CHECK(fb.moved > 200 && fb.moved == fb.written);
        // One offset for the whole region would be up to about 8 codes (10-bit) off at its edge; the plane is within rounding.
        CHECK(markError(s, aIn, aTruth, Mark::Dot) <= 2);
        CHECK(markError(s, bIn, bTruth, Mark::Dot) <= 2);
    }
}

// RTX Video HDR runs before the generator and gives the mark a scene-dependent level (the owner's crops: the white core
// 51 codes lower in B than in A in one group, 30 higher in another). The refill takes the core out of both inputs, so the
// restore must bring it back at the level of the frames being shown, not only where A and B agree within 24 codes. The
// 64 codes act only where HUD Guard's plan holds the mark's soft-edge zone or core in both frames (review 1 S2): without
// the zone (the soft-edge rule off) the core does not agree within 24 codes, and the pair's core test (review 1 S3)
// leaves B's input as HUD Guard made it and restores nothing, so the mark is not lost to the refill.
TEST(hud_aim_restore_brings_back_a_mark_whose_level_changed) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        const int dx = -48, dy = 6;
        const Words a = s.frame(300, 0, Mark::Dot, 542), b = s.frame(300 - dx, -dy, Mark::Dot, 491);
        const Words aClean = s.guardClean(a, Mark::Dot), bClean = s.guardClean(b, Mark::Dot);
        const Plane clear(kPushHudAimPixels, 0);
        for (const bool zone : {true, false}) {   // the soft-edge rule on (its zone in the plan) and off
            const auto comp = zone ? s.composedZone(Mark::Dot) : s.composed(Mark::Dot);
            PushHudAimReference ref(s.w, s.h, s.ten);
            const auto seedB = ref.seed(b, bClean);
            const auto m = ref.estimate(a, b, PushHudAimReference::any(pushHudAimRegionBits(seedB, clear, ref.params())));
            CHECK(m.confident && m.dx == dx && m.dy == dy);
            PushHudAimReference::Motion back = m;
            back.dx = -dx; back.dy = -dy;
            const auto regionA = ref.region(ref.seed(a, aClean), comp, b, a, clear, back);
            auto regionB = ref.region(seedB, comp, a, b, regionA, m);
            const auto agreement = ref.coreAgreement(a, b, regionA, regionB);
            CHECK(agreement.n > 150 && agreement.lost() == !zone);
            CHECK(ref.dropIfCoreLost(regionB, a, b, regionA) == !zone);
            Words aIn = aClean, bIn = bClean;
            ref.fill(aIn, b, a, regionA, regionB, back);
            ref.fill(bIn, a, b, regionB, regionA, m, &aIn);
            if (!zone) CHECK(bIn == bClean);   // as HUD Guard made it
            const float t = 1.0f / 3.0f;
            Words g = standIn(s, aIn, bIn, dx, dy, t);
            const auto restored = ref.restore(g, a, b, regionA, regionB, t);
            std::uint32_t core = 0, back1 = 0;
            for (std::uint32_t y = 0; y < s.h; ++y)
                for (std::uint32_t x = 0; x < s.w; ++x) {
                    if (s.markAt(Mark::Dot, x, y) != 1) continue;
                    const std::size_t i = std::size_t(y) * s.w + x;
                    ++core;
                    const int v = int(pushHudAimLumaCode(g[i], s.ten));
                    back1 += std::abs(v - 525) <= 4 ? 1u : 0u;   // 542 + (491 - 542) / 3
                }
            if (zone) CHECK(core > 100 && back1 == core);
            else CHECK(back1 == 0 && restored == 0);
        }
    }
}

// Review 1 S2: the 64-code tolerance acts only where both regions hold the plan's zone, never on every pixel HUD Guard
// rebuilt (kPushHudAimCore alone): a patch of both regions whose pixels differ by 40 codes between A and B is restored
// with the zone and left alone without it.
TEST(hud_aim_restore_tolerance_only_on_the_zone) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        s.flat = true;
        const Words a = s.frame(0, 0, Mark::None);
        Words b = a;
        for (auto& v : b) v = s.grey(340);   // flat 300 -> 340 (8-bit: 75 -> 85, still beyond 24 / 4)
        PushHudAimReference ref(s.w, s.h, s.ten);
        for (const bool zone : {false, true}) {
            Plane region(kPushHudAimPixels, 0);
            for (std::uint32_t y = 50; y < 70; ++y)
                for (std::uint32_t x = 50; x < 70; ++x)
                    region[y * kPushHudAimWindow + x] = std::uint8_t(kPushHudAimHole | kPushHudAimCore | kPushHudAimSeed | (zone ? kPushHudAimZone : 0u));
            Words g = a;
            CHECK(ref.restore(g, a, b, region, region, 0.5f) == (zone ? 400u : 0u));
            CHECK(ref.coreAgreement(a, b, region, region).lost() == !zone);
        }
    }
}

// Review 1 S2 / S3 in a picture without a crosshair: HUD Guard rebuilt a square of moving scenery near the centre in every
// frame (a false positive, protected, no zone). The pair's core test refuses the refill in every pair that can judge it
// (A's core known), the restore changes no pixel in any pair, and B's input stays as HUD Guard made it in those pairs.
TEST(hud_aim_crosshair_free_scene_is_left_alone) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        PushHudAimReference ref(s.w, s.h, s.ten);
        const Plane clear(kPushHudAimPixels, 0);
        Plane comp(std::size_t(s.w) * s.h, 0);
        const auto square = [&](std::uint32_t x, std::uint32_t y) { return x >= s.w / 2 + 14 && x < s.w / 2 + 26 && y >= s.h / 2 - 6 && y < s.h / 2 + 6; };
        for (std::uint32_t y = 0; y < s.h; ++y)
            for (std::uint32_t x = 0; x < s.w; ++x) comp[std::size_t(y) * s.w + x] = std::uint8_t(square(x, y) ? 1 : 0);
        Words prev, aIn;
        Plane regionA = clear;
        std::uint32_t judged = 0, lost = 0, restoredTotal = 0, changedWhenLost = 0;
        for (int k = 0; k < 6; ++k) {
            const Words b = s.frame(-14 * k, -2 * k, Mark::None);
            Words bClean = b;
            for (std::uint32_t y = 0; y < s.h; ++y)
                for (std::uint32_t x = 0; x < s.w; ++x)
                    if (square(x, y)) bClean[std::size_t(y) * s.w + x] = s.grey(400);   // rebuilt flat
            const auto seedB = ref.seed(b, bClean);
            const bool first = k == 0;
            auto m = first ? PushHudAimReference::Motion{} : ref.estimate(prev, b, true);
            auto regionB = ref.regionChecked(seedB, comp, first ? b : prev, b, first ? clear : regionA, m, first ? nullptr : &aIn);
            CHECK(PushHudAimReference::any(regionB));
            const bool dropped = !first && ref.dropIfCoreLost(regionB, prev, b, regionA);
            const auto agreement = first ? PushHudAimReference::CoreAgreement{} : ref.coreAgreement(prev, b, regionA, regionB);
            judged += agreement.n >= agreement.min ? 1u : 0u;
            lost += dropped ? 1u : 0u;
            Words bIn = bClean;
            ref.fill(bIn, first ? b : prev, b, regionB, first ? regionB : regionA, m, first ? nullptr : &aIn);
            if (dropped) changedWhenLost += bIn == bClean ? 0u : 1u;
            if (!first) {
                Words g = standIn(s, prev, b, m.dx, m.dy, 0.5f);
                restoredTotal += ref.restore(g, prev, b, regionA, regionB, 0.5f);
            }
            regionA = regionB; prev = b; aIn = bIn;
        }
        CHECK(lost == 5 && changedWhenLost == 0 && restoredTotal == 0);
        CHECK(judged == 5);
    }
}

// Review 1 S3: a level drift beyond the zone's 64 codes (82 codes on the white core) that lasts: every pair is refused, B's
// input stays as HUD Guard and the soft-edge rule made it pair after pair (the slot keeps its core and zone, so the next
// pair judges its own core), and nothing is restored.
TEST(hud_aim_a_drift_beyond_the_zone_leaves_the_inputs_to_hud_guard) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        PushHudAimReference ref(s.w, s.h, s.ten);
        const Plane clear(kPushHudAimPixels, 0);
        const auto comp = s.composedZone(Mark::Dot);
        Words prev, aIn;
        Plane regionA = clear;
        std::uint32_t lost = 0, untouched = 0, restoredTotal = 0;
        for (int k = 0; k < 5; ++k) {
            const std::uint32_t white = (k & 1) ? 460u : 542u;
            const Words b = s.frame(300 - 12 * k, -2 * k, Mark::Dot, white);
            const Words bClean = s.guardClean(b, Mark::Dot);
            const auto seedB = ref.seed(b, bClean);
            const bool first = k == 0;
            auto m = first ? PushHudAimReference::Motion{} : ref.estimate(prev, b, true);
            auto regionB = ref.regionChecked(seedB, comp, first ? b : prev, b, first ? clear : regionA, m, first ? nullptr : &aIn);
            const bool dropped = !first && ref.dropIfCoreLost(regionB, prev, b, regionA);
            lost += dropped ? 1u : 0u;
            Words bIn = bClean;
            ref.fill(bIn, first ? b : prev, b, regionB, first ? regionB : regionA, m, first ? nullptr : &aIn);
            if (!first) {
                untouched += bIn == bClean ? 1u : 0u;
                Words g = standIn(s, aIn, bIn, m.dx, m.dy, 0.5f);
                restoredTotal += ref.restore(g, prev, b, regionA, regionB, 0.5f);
            }
            regionA = regionB; prev = b; aIn = bIn;
        }
        CHECK(lost == 4 && untouched == 4 && restoredTotal == 0);
    }
}

// The local check of d around the region (the owner's crops: a wrong d matched 3 % of its ring and filled the region
// with a block of other scenery, and the pixels that did not match the wrong move had grown the region).
TEST(hud_aim_local_check_refuses_a_wrong_motion) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {true, false}) {
        Scene s;
        s.ten = ten;
        const int dx = -48, dy = 6;
        const Words a = s.frame(300, 0, Mark::Dot), b = s.frame(300 - dx, -dy, Mark::Dot);
        const Words bClean = s.guardClean(b, Mark::Dot);
        const auto comp = s.composed(Mark::Dot);
        const Plane clear(kPushHudAimPixels, 0);
        PushHudAimReference ref(s.w, s.h, s.ten);
        const auto seedB = ref.seed(b, bClean);
        auto m = ref.estimate(a, b, true);
        CHECK(m.confident && m.dx == dx && m.dy == dy);
        const auto holes = [](const Plane& r) { std::uint32_t n = 0; for (const auto v : r) n += (v & kPushHudAimHole) ? 1u : 0u; return n; };
        // The true d passes: the region and the trust stay.
        auto right = m;
        const auto regionRight = ref.regionChecked(seedB, comp, a, b, clear, right);
        CHECK(right.confident && !right.checkFailed && regionRight == ref.region(seedB, comp, a, b, clear, m));
        // A wrong d that the search had trusted: refused, the region built without it, and the fill does not move.
        PushHudAimReference::Motion wrong = m;
        wrong.dx = 30; wrong.dy = -20;
        const auto unchecked = ref.region(seedB, comp, a, b, clear, wrong);
        const auto regionWrong = ref.regionChecked(seedB, comp, a, b, clear, wrong);
        CHECK(!wrong.confident && wrong.checkFailed);
        CHECK(regionWrong == ref.region(seedB, comp, a, b, clear, PushHudAimReference::Motion{}));
        CHECK(holes(unchecked) > holes(regionWrong) + 100);
        Words bIn = bClean;
        const auto f = ref.fill(bIn, a, b, regionWrong, regionWrong, wrong);
        CHECK(f.written > 200 && f.moved == 0);
    }
}

TEST(hud_aim_refill_takes_a_reticles_black_outline_and_leaves_scenery_alone) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    Scene s;
    const int dx = 10, dy = 11;
    const Words a = s.frame(0, 0, Mark::Reticle), b = s.frame(-dx, -dy, Mark::Reticle);
    const Words bTruth = s.frame(-dx, -dy, Mark::None);
    PushHudAimReference ref(s.w, s.h, s.ten);
    // HUD Guard rebuilt only the white bars (thin), from the outline: dark smudges; the outlines are left.
    Words bClean = b;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x)
            if (s.markAt(Mark::Reticle, x, y) == 1) bClean[std::size_t(y) * s.w + x] = s.grey(60);
    CHECK(markLeft(s, bClean, bTruth, Mark::Reticle) > 0.4);
    Words aClean = a;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x)
            if (s.markAt(Mark::Reticle, x, y) == 1) aClean[std::size_t(y) * s.w + x] = s.grey(60);
    const auto seedB = ref.seed(b, bClean);
    const auto m = ref.estimate(a, b, true);
    CHECK(m.confident && m.dx == dx && m.dy == dy);
    const Plane clear(kPushHudAimPixels, 0);
    // A's input as its own pair refilled it (the motion before was the same), then B's from it.
    PushHudAimReference::Motion back = m;
    back.dx = -dx; back.dy = -dy;
    const auto regionA = ref.region(ref.seed(a, aClean), s.composed(Mark::Reticle), b, a, clear, back);
    Words aIn = aClean;
    ref.fill(aIn, b, a, regionA, regionA, back);
    const auto regionB = ref.region(seedB, s.composed(Mark::Reticle), a, b, regionA, m);
    Words bIn = bClean;
    ref.fill(bIn, a, b, regionB, regionA, m, &aIn);
    CHECK(markLeft(s, bIn, bTruth, Mark::Reticle) < 0.02);
    // Away from the reticle nothing changed; inside the region mostly the true scenery (where A's input held a smooth fill
    // of its own region, that fill moved: the true scenery comes back as the turn goes on).
    std::uint32_t changedFar = 0, off = 0, inRegion = 0;
    for (std::uint32_t y = 0; y < s.h; ++y)
        for (std::uint32_t x = 0; x < s.w; ++x) {
            const std::size_t i = std::size_t(y) * s.w + x;
            const int wx = int(x) - ref.windowX(), wy = int(y) - ref.windowY();
            const bool inWin = wx >= 0 && wy >= 0 && wx < int(kPushHudAimWindow) && wy < int(kPushHudAimWindow);
            const bool hole = inWin && (regionB[std::size_t(wy) * kPushHudAimWindow + std::size_t(wx)] & kPushHudAimHole);
            if (!hole) { changedFar += bIn[i] != bClean[i] ? 1u : 0u; continue; }
            ++inRegion;
            off += std::abs(int(pushHudAimLumaCode(bIn[i], s.ten)) - int(pushHudAimLumaCode(bTruth[i], s.ten))) > 60 ? 1u : 0u;
        }
    CHECK(changedFar == 0 && inRegion > 300 && off * 4 < inRegion);
}

TEST(hud_aim_motion_search_and_trust) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    Scene s;
    s.w = 832; s.h = 832;
    PushHudAimReference ref(s.w, s.h, s.ten);
    const int cases[][2] = {{30, 0}, {-65, 0}, {-162, 11}, {120, -40}, {0, -120}, {217, -43}, {-300, 0}, {300, 6}};
    for (const auto& d : cases) {
        const auto m = ref.estimate(s.frame(1000, 1000, Mark::Dot), s.frame(1000 - d[0], 1000 - d[1], Mark::Dot), true);
        CHECK(m.found && m.confident && m.dx == d[0] && m.dy == d[1]);
    }
    // The whole picture's level changes between A and B (RTX Video HDR, an exposure change; the owner's crops: up to
    // about 50 codes): the zero-mean costs find and trust the same d (plain absolute differences found another place
    // whose brightness matched, and trusted it).
    for (const int level : {45, -50}) {
        const Words a = s.frame(1000, 1000, Mark::Dot), b0 = s.frame(1000 + 48, 1000 - 6, Mark::Dot);
        Words b = b0;
        for (auto& v : b) {
            auto c = pushHudGuardUnpack(v, s.ten);
            const float add = float(level) / 1023.0f;
            c.r = std::clamp(c.r + add, 0.0f, 1.0f); c.g = std::clamp(c.g + add, 0.0f, 1.0f); c.b = std::clamp(c.b + add, 0.0f, 1.0f);
            v = pushHudGuardPack(c, s.ten);
        }
        const auto m = ref.estimate(a, b, true);
        CHECK(m.found && m.confident && m.dx == -48 && m.dy == 6);
    }
    CHECK(pushHudAimMeanCode(7, 2) == 4 && pushHudAimMeanCode(-7, 2) == -4 && pushHudAimMeanCode(5, 3) == 2 && pushHudAimMeanCode(-5, 3) == -2 && pushHudAimMeanCode(9, 0) == 0);
    // Nothing without a seed, nothing on a reset pair (a cut: the graph passes it), a flat surround is not trusted.
    CHECK(!ref.estimate(s.frame(0, 0, Mark::Dot), s.frame(40, 0, Mark::Dot), false).found);
    CHECK(!ref.estimate(s.frame(0, 0, Mark::Dot), s.frame(40, 0, Mark::Dot), true, true).found);
    Scene flat = s;
    flat.flat = true;
    CHECK(!ref.estimate(flat.frame(0, 0, Mark::Dot), flat.frame(40, 0, Mark::Dot), true).confident);
}

// Review 1 S5: d is trusted only when the coarse minimum is unique. A surround that repeats every 40 px (a fence, tiles,
// stripes) matches as well one period away: the search still finds a d, but it is not trusted (so neither the moved fill
// nor the evidence file's shift uses it). The noise scenes of the other tests are unique.
TEST(hud_aim_trust_needs_a_unique_minimum) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    CHECK(!pushHudAimUnique(0, true, 0) && pushHudAimUnique(0, true, 1) && pushHudAimUnique(10, true, 12) && !pushHudAimUnique(10, true, 11));
    CHECK(pushHudAimUnique(7, false, 0));
    Scene s;
    s.w = 832; s.h = 832;
    PushHudAimReference ref(s.w, s.h, s.ten);
    // Periodic in both directions: a 40 px tile of texture (the scene's own noise, folded into one tile).
    const auto tiled = [&](int ox, int oy) {
        Words f(std::size_t(s.w) * s.h);
        for (std::uint32_t y = 0; y < s.h; ++y)
            for (std::uint32_t x = 0; x < s.w; ++x) {
                const int tx = ((int(x) + ox) % 40 + 40) % 40, ty = ((int(y) + oy) % 40 + 40) % 40;
                const std::uint32_t c = s.code(tx, ty);
                f[std::size_t(y) * s.w + x] = s.markAt(Mark::Dot, x, y) == 1 ? s.grey(542) : s.word(c, c + 12u, c - 20u);
            }
        return f;
    };
    for (const auto& d : {std::array<int, 2>{-12, 0}, std::array<int, 2>{30, -8}}) {
        const auto m = ref.estimate(tiled(1000, 1000), tiled(1000 - d[0], 1000 - d[1]), true);
        CHECK(m.found && !m.unique && !m.confident && m.second != 0xffffffffu && 10u * m.first >= 9u * m.second);
        const auto n = ref.estimate(s.frame(1000, 1000, Mark::Dot), s.frame(1000 - d[0], 1000 - d[1], Mark::Dot), true);
        CHECK(n.found && n.unique && n.confident && n.dx == d[0] && n.dy == d[1]);
    }
}

TEST(hud_aim_refill_without_a_seed_or_a_trusted_motion) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    Scene s;
    PushHudAimReference ref(s.w, s.h, s.ten);
    const Plane clear(kPushHudAimPixels, 0);
    // Nothing rebuilt: no seed, no region, nothing written (a picture without a crosshair stays as HUD Guard left it).
    const Words a = s.frame(0, 0, Mark::None), b = s.frame(20, 0, Mark::None);
    const auto seedB = ref.seed(b, b);
    CHECK(!PushHudAimReference::any(pushHudAimRegionBits(seedB, clear, ref.params())));
    const auto m = ref.estimate(a, b, false);
    const auto regionB = ref.region(seedB, s.composed(Mark::None), a, b, clear, m);
    Words bIn = b;
    CHECK(ref.fill(bIn, a, b, regionB, regionB, m).written == 0 && bIn == b);
    Words g = b;
    CHECK(ref.restore(g, a, b, regionB, regionB, 0.5f) == 0);
    // A still picture (no trusted motion): the enclosed core and the ring still go, smoothly from outside the region (the
    // anti-aliased edge is not judged: a smooth fill of a textured background differs from it by more than the test's 30).
    const Words still = s.frame(5, 5, Mark::Dot), stillClean = s.guardClean(still, Mark::Dot), truth = s.frame(5, 5, Mark::None);
    const PushHudAimReference::Motion none;
    const auto r2 = ref.region(ref.seed(still, stillClean), s.composed(Mark::Dot), still, still, clear, none);
    Words in2 = stillClean;
    const auto f2 = ref.fill(in2, still, still, r2, r2, none);
    CHECK(f2.written > 150 && f2.moved == 0 && markLeft(s, in2, truth, Mark::Dot, false) < 0.02);
}

namespace hud_aim_test {
// A scene-level change (a flash, an exposure step): `codes` (10-bit) added to every channel of the scenery, the mark's
// white and dark pixels unchanged.
inline Words withLevel(const Scene& s, const Words& f, Mark m, int codes) { return withRamp(s, f, m, 0.0f, 0.0f, codes); }
// Pixels of the aim window outside the mark (and its anti-aliased edge) more than 40 luma codes off the true scenery.
inline int wrongOutsideMark(const Scene& s, const Words& f, const Words& truth, Mark m) {
    using namespace veyra::pipeline;
    const PushHudAimReference ref(s.w, s.h, s.ten);
    int n = 0;
    for (int y = 0; y < int(kPushHudAimWindow); ++y)
        for (int x = 0; x < int(kPushHudAimWindow); ++x) {
            const int px = ref.windowX() + x, py = ref.windowY() + y;
            if (s.markAt(m, std::uint32_t(px), std::uint32_t(py)) != 0) continue;
            const std::size_t i = std::size_t(py) * s.w + std::size_t(px);
            n += std::abs(int(pushHudAimLumaCode(f[i], s.ten)) - int(pushHudAimLumaCode(truth[i], s.ten))) > 40 ? 1 : 0;
        }
    return n;
}
// Crosshair pixels in the aim window of f: the mark's flat colours (white core, dark ring) where the true scenery is far
// from them (a copy of the mark moved anywhere in the window counts, not only the mark's own place).
inline int crosshairPixels(const Scene& s, const Words& f, const Words& truth, std::uint32_t white = 542) {
    using namespace veyra::pipeline;
    const auto codes = [&](std::uint32_t w) {
        const auto c = pushHudGuardUnpack(w, s.ten);
        return std::array<int, 3>{int(std::lround(c.r * 1023.0f)), int(std::lround(c.g * 1023.0f)), int(std::lround(c.b * 1023.0f))};
    };
    const auto closeTo = [](const std::array<int, 3>& c, int v, int tol) { return std::abs(c[0] - v) <= tol && std::abs(c[1] - v) <= tol && std::abs(c[2] - v) <= tol; };
    const PushHudAimReference ref(s.w, s.h, s.ten);
    int n = 0;
    for (int y = 0; y < int(kPushHudAimWindow); ++y)
        for (int x = 0; x < int(kPushHudAimWindow); ++x) {
            const std::size_t i = std::size_t(ref.windowY() + y) * s.w + std::size_t(ref.windowX() + x);
            const auto c = codes(f[i]), t = codes(truth[i]);
            if ((closeTo(c, int(white), 24) && !closeTo(t, int(white), 48)) || (closeTo(c, 40, 24) && !closeTo(t, 40, 48))) ++n;
        }
    return n;
}
}  // namespace hud_aim_test

// Review 1 M1 (3 Dec 2026): a pair whose A was pre-cleaned WITHOUT a seed (HUD Guard rebuilt nothing in A, so A keeps
// its crosshair, A's region is empty and A's input is A) and whose B was seeded: the second moving pair of a turn from
// rest, the first pair after aiming starts. The fill took A's input as a clean source anywhere in the window and copied
// A's whole crosshair (or a crescent of it) into B's input along d. Now A's input counts only inside A's own refilled
// hole and A's pixel only outside both regions (B's region stands in for A's mark). SDR and HDR10, d = 4, 10, 16 px.
TEST(hud_aim_transition_pair_takes_nothing_of_an_unseeded_a_s_crosshair) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {false, true})
        for (const int d : {4, 10, 16}) {
            Scene s;
            s.ten = ten;
            const Words a = s.frame(0, 0, Mark::Dot), b = s.frame(-d, -d / 2, Mark::Dot), bTruth = s.frame(-d, -d / 2, Mark::None);
            PushHudAimReference ref(s.w, s.h, s.ten);
            const Plane clear(kPushHudAimPixels, 0);
            const Words aIn = a;   // A ran the refill without a seed: its input is A, its region empty
            const Words bClean = s.guardClean(b, Mark::Dot);
            const auto seedB = ref.seed(b, bClean);
            auto m = ref.estimate(a, b, true);
            CHECK(m.confident && m.dx == d && m.dy == d / 2);
            const auto regionB = ref.regionChecked(seedB, s.composed(Mark::Dot), a, b, clear, m, &aIn);
            CHECK(PushHudAimReference::any(regionB));
            Words bIn = bClean;
            ref.fill(bIn, a, b, regionB, clear, m, &aIn);
            CHECK(crosshairPixels(s, bClean, bTruth) > 50);   // HUD Guard alone leaves the white core
            CHECK(crosshairPixels(s, bIn, bTruth) == 0);
            // Every moved sample came from outside both regions (A's own pixels there hold no mark).
            CHECK(markLeft(s, bIn, bTruth, Mark::Dot, false) < 0.02);
        }
}

// The turn from rest as the refill sees it: two still frames (HUD Guard protects nothing while everything is still: no
// seed), then the picture moves and HUD Guard rebuilds the ring (seeded). No pair may put a crosshair pixel into B's
// input once B is seeded, the first moving pair (A unseeded) included.
TEST(hud_aim_turn_from_rest_puts_no_crosshair_into_the_input) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    for (const bool ten : {false, true}) {
        Scene s;
        s.ten = ten;
        PushHudAimReference ref(s.w, s.h, s.ten);
        const Plane clear(kPushHudAimPixels, 0);
        struct Step { int ox, oy; bool seeded; };
        const Step steps[] = {{0, 0, false}, {0, 0, false}, {-6, 0, true}, {-14, -2, true}, {-24, -4, true}};
        Words prev, aIn;
        Plane regionA = clear;
        bool first = true;
        int seededPairs = 0;
        for (const auto& st : steps) {
            const Words b = s.frame(st.ox, st.oy, Mark::Dot), bTruth = s.frame(st.ox, st.oy, Mark::None);
            const Words bClean = st.seeded ? s.guardClean(b, Mark::Dot) : b;
            const auto seedB = ref.seed(b, bClean);
            const bool active = PushHudAimReference::any(pushHudAimRegionBits(seedB, clear, ref.params()));
            auto m = first ? PushHudAimReference::Motion{} : ref.estimate(prev, b, active);
            auto regionB = ref.regionChecked(seedB, s.composed(Mark::Dot), first ? b : prev, b, first ? clear : regionA, m, first ? nullptr : &aIn);
            const bool dropped = !first && ref.dropIfCoreLost(regionB, prev, b, regionA);   // the pair's core test (review 1 S3)
            Words bIn = bClean;
            if (active) ref.fill(bIn, first ? b : prev, b, regionB, first ? regionB : regionA, m, first ? nullptr : &aIn);
            if (st.seeded && !first) {
                ++seededPairs;
                CHECK(m.confident && !dropped);
                CHECK(crosshairPixels(s, bIn, bTruth) == 0);
            }
            regionA = active ? regionB : clear;
            prev = b;
            aIn = bIn;
            first = false;
        }
        CHECK(seededPairs == 3);
    }
}

// Re-check 1 N1 (3 Dec 2026): a scene-level change between A and B (a muzzle flash, an exposure step) of 30 / 45 / 60
// codes at d = 3, 6, 10 px, steady (A's input refilled in its own pair). The join test compared B(x) with A(x - d) without
// the level, so every pixel within reach of the seed joined; after the M1 source rule most of that square got the smooth
// fill. With the pair's level (the motion search's mean B - A at d) taken out, the region is no larger than without the
// change (without the term: 480 / 616 / 710 px against 332 / 332 / 342), B's refilled input outside the mark is as far
// from the true scenery as without the change, and over the aim window it is closer than HUD Guard's output (which
// keeps the mark's core). Outside the mark the refill is NOT as good as HUD Guard's output (23-31 pixels off against
// 0 here, a level change or not): the residual the review names for slow aim, one reason the refill is off by default.
TEST(hud_aim_level_change_does_not_inflate_the_region) {
    using namespace veyra::pipeline;
    using namespace hud_aim_test;
    const auto holes = [](const Plane& r) { int n = 0; for (const auto v : r) n += (v & kPushHudAimHole) ? 1 : 0; return n; };
    for (const bool ten : {true, false})
        for (const int d : {3, 6, 10}) {
            Scene s;
            s.ten = ten;
            const Words a = s.frame(300, 0, Mark::Dot), aClean = s.guardClean(a, Mark::Dot);
            const auto comp = s.composedZone(Mark::Dot);
            const Plane clear(kPushHudAimPixels, 0);
            int baseline = -1, outsideBaseline = -1;
            for (const int level : {0, 30, 45, 60}) {
                const Words b = withLevel(s, s.frame(300 - d, 0, Mark::Dot), Mark::Dot, level);
                const Words bTruth = withLevel(s, s.frame(300 - d, 0, Mark::None), Mark::None, level);
                const Words bClean = s.guardClean(b, Mark::Dot);
                PushHudAimReference ref(s.w, s.h, s.ten);
                const auto seedB = ref.seed(b, bClean);
                auto m = ref.estimate(a, b, true);
                CHECK(m.confident && m.dx == d && m.dy == 0);
                CHECK(std::abs(m.level - level) <= 3);
                PushHudAimReference::Motion back = m;
                back.dx = -m.dx; back.dy = -m.dy; back.level = -m.level;
                const auto regionA = ref.region(ref.seed(a, aClean), comp, b, a, clear, back);
                Words aIn = aClean;
                ref.fill(aIn, b, a, regionA, regionA, back);
                auto regionB = ref.regionChecked(seedB, comp, a, b, regionA, m, &aIn);
                CHECK(!ref.dropIfCoreLost(regionB, a, b, regionA));
                Words bIn = bClean;
                ref.fill(bIn, a, b, regionB, regionA, m, &aIn);
                const int n = holes(regionB), outside = wrongOutsideMark(s, bIn, bTruth, Mark::Dot);
                if (level == 0) { baseline = n; outsideBaseline = outside; }
                CHECK(baseline > 100 && n <= baseline);
                CHECK(outside <= outsideBaseline + 2);
                int inWindow = 0, guardWindow = 0;
                for (int y = 0; y < int(kPushHudAimWindow); ++y)
                    for (int x = 0; x < int(kPushHudAimWindow); ++x) {
                        const std::size_t i = std::size_t(ref.windowY() + y) * s.w + std::size_t(ref.windowX() + x);
                        const int t = int(pushHudAimLumaCode(bTruth[i], s.ten));
                        inWindow += std::abs(int(pushHudAimLumaCode(bIn[i], s.ten)) - t) > 40 ? 1 : 0;
                        guardWindow += std::abs(int(pushHudAimLumaCode(bClean[i], s.ten)) - t) > 40 ? 1 : 0;
                    }
                CHECK(inWindow < guardWindow);
            }
        }
}

// Re-check 1 N1, the coordinator's decision (3 Dec 2026): the refill is off by default in Package 19. It is created only
// with the test line VEYRA_TEST_RP_HUD_REFILL=1, which slipstream.ini may set (an on/off switch like the rollback lines);
// VEYRA_TEST_RP_LEGACY_HUD_REFILL / PACKAGE18 keep it off even with the line (EnhanceGraph.cpp logs which).
TEST(hud_aim_refill_is_an_opt_in_test_line) {
    using namespace veyra::pipeline;
    CHECK(std::string(kPushHudAimTestLine) == "VEYRA_TEST_RP_HUD_REFILL");
    CHECK(!pushHudAimEnabled(false, false) && pushHudAimEnabled(true, false) && !pushHudAimEnabled(true, true) && !pushHudAimEnabled(false, true));
    CHECK(veyra::engine::slipstreamFileMayApply("VEYRA_TEST_RP_HUD_REFILL") && veyra::engine::slipstreamPresenceSwitch("VEYRA_TEST_RP_HUD_REFILL"));
    CHECK(!veyra::engine::slipstreamFileMayApply("VEYRA_TEST_RP_HUD_REFILL_SOMETHING"));
}
