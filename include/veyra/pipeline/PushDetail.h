// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Package 19 stream "motion" (2 Dec 2026): "Detail restore" for generated frames. Pure rules and the CPU reference the
// GPU passes (shaders/PushDetail*.hlsl, pipeline/PushDetailPass.h) are checked against on WARP, bit for bit; no D3D12 here.
//
// Why (research S14_MOTION.md, his Package 18 crops): NVIDIA's generated frames are in the right place but keep about
// 0.14 of the real frames' energy at 0.25-0.5 cycles/px and 0.53 at 0.12-0.25 when the picture moves. Most of his game's
// finest detail is grain that is new in every real frame: averaging two real frames keeps about half of it and
// resampling at sub-pixel offsets takes most of the rest. The nearest real frame, moved by the motion of its region,
// has all of it. So each generated frame G at time t = index / multiplier gets the detail layer of the nearest real
// frame moved to where G shows that region, and only where G's own coarse picture agrees with that moved frame.
//
// All of it runs on the generator's buffers (pitch-linear 32-bit words: R10G10B10A2 HDR10 PQ codes or R8G8B8A8): A (the
// earlier real frame), B (the later one, or Turn assist's aligned copy, whatever the generator read) and G (what the
// generator returned). Code values are perceptual (PQ / gamma), so the detail layer moves in code units, as an
// unsharp-mask would; nothing is converted to linear light.
//
//   1. per pair: luma pyramid of A and B (means of 4 x 4 and of 16 x 16 pixels), and one motion vector v per 64 x 64 px
//      tile (B(x + v) = A(x)): an exhaustive search at 1/16 size (+-192 px), refined at 1/4 size (+-12 px), with a
//      parabola for the last quarter-pixel step: whole pixels;
//   2. per generated frame and tile: the whole-pixel shifts sA (around t v) and sB (around -(1 - t) v) with which A and
//      B best match G itself (+-3 px, every 4th pixel of the tile): the detail goes where NVIDIA put the region;
//   3. per pixel: PA(p) = A(p - sA), PB(p) = B(p - sB); LP = binomial blur of radius blurRadius (13 x 13 taps at the
//      default 6, separable, sigma 1.7 px); the gate of each source closes where
//      |luma LP(G) - luma LP(P)| (largest over 3 x 3) rises from gateLow to gateHigh codes (parallax, an object moving its
//      own way, uncovered picture, the entering strip, a protected HUD region); the nearer real frame has the weight
//      (A for t < 1/2, B for t > 1/2, half each at 1/2), the other one stands in where the nearer one's gate is closed;
//      G' = G + a (PA - LP PA) + b (PB - LP PB) - (a + b)(G - LP G) with a + b <= 1: G's own coarse picture is kept and
//      its detail layer is REPLACED by the real frames' (never added on top: nothing gets sharper than the real frames).
// Whole-pixel moves only: no resampling, so the moved detail keeps its full strength. The detail of a region can sit up
// to half a pixel off NVIDIA's sub-pixel placement; for grain that does not matter, for texture it is a quarter of a
// period at the finest band, which keeps the edge single.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace veyra::pipeline {

inline constexpr std::uint32_t kPushDetailTile = 64;      // px: one motion vector per tile (a multiple of the group)
inline constexpr std::uint32_t kPushDetailGroup = 16;     // px: work group edge of the transfer
inline constexpr std::int32_t kPushDetailCoarseWindow = 2;  // 1/16-size pixels around a tile's 4 x 4 (8 x 8 window)
inline constexpr std::int32_t kPushDetailRefineWindow = 4;  // 1/4-size pixels around a tile's 16 x 16 (24 x 24 window)
inline constexpr std::uint32_t kPushDetailFineStep = 4;   // the fine match samples every 4th pixel of the tile (16 x 16)

struct PushDetailParams {
    std::int32_t coarseRange = 12;   // 1/16-size pixels (+-192 px)
    std::int32_t refineRange = 3;    // 1/4-size pixels around the coarse result (+-12 px)
    std::int32_t fineRange = 3;      // px around t v (and -(1 - t) v), against the generated frame
    // The fine match's preference for the predicted shift: a candidate's mean absolute luma difference (x 256) is charged
    // this much per px of distance from the prediction (flat or repetitive tiles stay on the prediction).
    std::uint32_t finePenalty = 96;
    // The coarse search's preference for the picture's common motion (the median of the first search's tile vectors): a
    // candidate's mean (x 256) is charged this much per 1/16-size pixel of distance from it. A tile whose structure runs
    // along one direction (a horizon, water, a fence) matches equally well anywhere along it; without the charge it picks
    // any of those places.
    std::uint32_t coarsePenalty = 64;
    std::int32_t gateLow = 8;        // |luma LP(G) - luma LP(P)| in 10-bit codes: full transfer at or below
    std::int32_t gateHigh = 24;      //   and none at or above (linear between)
    std::uint32_t minValidPermille = 500;  // a candidate counts when this share of its window is inside both pictures
    // Protected box around the picture's centre (the crosshair / reticle region): no transfer into it and none taken
    // from it. Half size in px at the working size, 0 = none. Live HUD Lock / HUD Guard's own per-pixel plan protects
    // the rest of the HUD (the mask argument of pushDetailPixel; on the GPU their plan texture).
    std::int32_t protectHalf = 0;
    // Radius of the binomial blur that splits the coarse picture from the detail layer (2..6: 5 x 5 .. 13 x 13 taps,
    // separable; 6 is the most the GPU pass's group-shared tiles hold and the largest whose integer sums stay inside
    // 32 bits). A wider blur moves more of the 0.12-0.25 cycles/px band with the detail: on his crops (SIMULATED) 6
    // keeps 0.03 more of that band than 5 in every pair, with the same share of misregistered blocks.
    std::int32_t blurRadius = 6;
};

// A picture as the generator's buffers hold it: 32-bit words, `pitch` words per row.
struct PushDetailImage {
    const std::uint32_t* words = nullptr;
    std::uint32_t width = 0, height = 0, pitch = 0;
    bool tenBit = true;
    std::uint32_t at(std::int32_t x, std::int32_t y) const { return words[std::size_t(y) * pitch + std::size_t(x)]; }
    bool inside(std::int32_t x, std::int32_t y) const { return x >= 0 && y >= 0 && x < std::int32_t(width) && y < std::int32_t(height); }
};

// Channels of a word in 10-bit units (8-bit codes are widened by repeating their top bits: 255 -> 1023).
inline std::array<std::int32_t, 3> pushDetailRgb(std::uint32_t w, bool tenBit) {
    if (tenBit) return {std::int32_t(w & 1023u), std::int32_t((w >> 10) & 1023u), std::int32_t((w >> 20) & 1023u)};
    const auto widen = [](std::uint32_t c) { return std::int32_t((c << 2) | (c >> 6)); };
    return {widen(w & 255u), widen((w >> 8) & 255u), widen((w >> 16) & 255u)};
}
// Perceptual luma in 10-bit code units (the BT.2020 / BT.709 weights of the codes, as the rest of the pipeline's tests).
inline std::int32_t pushDetailLuma(std::uint32_t w, bool tenBit) {
    const auto c = pushDetailRgb(w, tenBit);
    return (54 * c[0] + 183 * c[1] + 19 * c[2] + 128) >> 8;
}
// floor(a / b) for b > 0, and the nearest integer to a / b (halves away from minus infinity).
inline std::int32_t pushDetailFloorDiv(std::int32_t a, std::int32_t b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
inline std::int32_t pushDetailRoundDiv(std::int32_t a, std::int32_t b) { return pushDetailFloorDiv(2 * a + b, 2 * b); }

struct PushDetailGeometry {
    std::uint32_t width = 0, height = 0;
    std::uint32_t w4 = 0, h4 = 0, w16 = 0, h16 = 0;   // the pyramid
    std::uint32_t gx = 0, gy = 0;                     // tiles
    bool valid() const { return width >= kPushDetailTile && height >= kPushDetailTile; }
};
inline PushDetailGeometry pushDetailGeometry(std::uint32_t width, std::uint32_t height) {
    PushDetailGeometry g;
    g.width = width; g.height = height;
    g.w4 = (width + 3) / 4; g.h4 = (height + 3) / 4;
    g.w16 = (g.w4 + 3) / 4; g.h16 = (g.h4 + 3) / 4;
    g.gx = (width + kPushDetailTile - 1) / kPushDetailTile; g.gy = (height + kPushDetailTile - 1) / kPushDetailTile;
    return g;
}

// 1. The luma pyramid: means of 4 x 4 pixels (coordinates clamped into the picture) and of 4 x 4 of those.
struct PushDetailPyramid {
    std::vector<std::uint32_t> y4, y16;
};
inline PushDetailPyramid pushDetailPyramid(const PushDetailImage& img, const PushDetailGeometry& g) {
    PushDetailPyramid p;
    p.y4.assign(std::size_t(g.w4) * g.h4, 0);
    p.y16.assign(std::size_t(g.w16) * g.h16, 0);
    for (std::uint32_t y = 0; y < g.h4; ++y)
        for (std::uint32_t x = 0; x < g.w4; ++x) {
            std::int32_t sum = 0;
            for (std::int32_t j = 0; j < 4; ++j)
                for (std::int32_t i = 0; i < 4; ++i) {
                    const std::int32_t sx = std::min(std::int32_t(x * 4) + i, std::int32_t(g.width) - 1);
                    const std::int32_t sy = std::min(std::int32_t(y * 4) + j, std::int32_t(g.height) - 1);
                    sum += pushDetailLuma(img.at(sx, sy), img.tenBit);
                }
            p.y4[std::size_t(y) * g.w4 + x] = std::uint32_t((sum + 8) >> 4);
        }
    for (std::uint32_t y = 0; y < g.h16; ++y)
        for (std::uint32_t x = 0; x < g.w16; ++x) {
            std::uint32_t sum = 0;
            for (std::uint32_t j = 0; j < 4; ++j)
                for (std::uint32_t i = 0; i < 4; ++i)
                    sum += p.y4[std::size_t(std::min(y * 4 + j, g.h4 - 1)) * g.w4 + std::min(x * 4 + i, g.w4 - 1)];
            p.y16[std::size_t(y) * g.w16 + x] = (sum + 8) >> 4;
        }
    return p;
}

// The search key of a candidate: normalised cost (mean absolute difference x 256) above the candidate's scan index, so
// the smallest key is the best candidate and ties go to the earliest in scan order (dy outer, dx inner, from -range).
inline std::uint32_t pushDetailKey(std::uint32_t cost, std::uint32_t count, std::uint32_t index) {
    const std::uint32_t mean = std::min<std::uint32_t>((cost << 8) / std::max<std::uint32_t>(count, 1u), (1u << 19) - 1u);
    return (mean << 12) | (index & 4095u);
}
inline constexpr std::uint32_t kPushDetailNoKey = 0xFFFFFFFFu;

// One candidate of a window search on a luma plane (w x h): window [x0, x1) x [y0, y1) of `a` (clipped to the plane),
// against `b` moved by (dx, dy). Returns the key, or kPushDetailNoKey when too little of the window is in both.
inline std::uint32_t pushDetailCandidate(const std::uint32_t* a, const std::uint32_t* b, std::int32_t w, std::int32_t h, std::int32_t x0,
                                         std::int32_t y0, std::int32_t x1, std::int32_t y1, std::int32_t dx, std::int32_t dy, std::uint32_t index,
                                         std::uint32_t minValidPermille) {
    x0 = std::max(x0, 0); y0 = std::max(y0, 0); x1 = std::min(x1, w); y1 = std::min(y1, h);
    if (x1 <= x0 || y1 <= y0) return kPushDetailNoKey;
    const std::uint32_t area = std::uint32_t((x1 - x0) * (y1 - y0));
    std::uint32_t cost = 0, count = 0;
    for (std::int32_t y = y0; y < y1; ++y)
        for (std::int32_t x = x0; x < x1; ++x) {
            const std::int32_t bx = x + dx, by = y + dy;
            if (bx < 0 || by < 0 || bx >= w || by >= h) continue;
            const std::int32_t d = std::int32_t(a[std::size_t(y) * std::size_t(w) + std::size_t(x)]) - std::int32_t(b[std::size_t(by) * std::size_t(w) + std::size_t(bx)]);
            cost += std::uint32_t(d < 0 ? -d : d);
            ++count;
        }
    if (count * 1000u < area * minValidPermille) return kPushDetailNoKey;
    return pushDetailKey(cost, count, index);
}

// 1. The tile's motion vector, A to B (B(x + v) = A(x)), in whole pixels. valid = 0 when no candidate had enough
// overlap at 1/16 size.
struct PushDetailVector {
    std::int32_t vx = 0, vy = 0;
    std::uint32_t valid = 0;
};
// The parabola through three keys' costs around the best: the quarter-pixel step (-2..2) at full size.
inline std::int32_t pushDetailParabola(std::uint32_t before, std::uint32_t best, std::uint32_t after) {
    if (before == kPushDetailNoKey || after == kPushDetailNoKey) return 0;
    const std::int32_t cm = std::int32_t(before >> 12), c0 = std::int32_t(best >> 12), cp = std::int32_t(after >> 12);
    const std::int32_t den = 2 * (cm - 2 * c0 + cp);
    if (den <= 0) return 0;
    return std::clamp(pushDetailFloorDiv(8 * (cm - cp) + den, 2 * den), -2, 2);
}
// The coarse stage at 1/16 size for one tile: the best candidate's key (kPushDetailNoKey when none had enough overlap).
// common: the picture's common motion in 1/16-size pixels (charged coarsePenalty per pixel of L1 distance) or none.
inline std::uint32_t pushDetailCoarseSearch(const PushDetailPyramid& a, const PushDetailPyramid& b, const PushDetailGeometry& g,
                                            std::uint32_t tx, std::uint32_t ty, const PushDetailParams& p, bool useCommon, std::int32_t commonX,
                                            std::int32_t commonY) {
    const std::int32_t r16 = p.coarseRange, side16 = std::int32_t(2 * r16 + 1);
    const std::int32_t cx16 = std::int32_t(tx) * 4, cy16 = std::int32_t(ty) * 4;
    std::uint32_t best = kPushDetailNoKey;
    for (std::int32_t dy = -r16; dy <= r16; ++dy)
        for (std::int32_t dx = -r16; dx <= r16; ++dx) {
            const std::uint32_t index = std::uint32_t((dy + r16) * side16 + (dx + r16));
            std::uint32_t key = pushDetailCandidate(a.y16.data(), b.y16.data(), std::int32_t(g.w16), std::int32_t(g.h16),
                                                    cx16 - kPushDetailCoarseWindow, cy16 - kPushDetailCoarseWindow,
                                                    cx16 + 4 + kPushDetailCoarseWindow, cy16 + 4 + kPushDetailCoarseWindow, dx, dy, index, p.minValidPermille);
            if (key != kPushDetailNoKey && useCommon) {
                const std::uint32_t distance = std::uint32_t(std::abs(dx - commonX) + std::abs(dy - commonY));
                const std::uint32_t mean = std::min<std::uint32_t>((key >> 12) + distance * p.coarsePenalty, (1u << 19) - 1u);
                key = (mean << 12) | (key & 4095u);
            }
            best = std::min(best, key);
        }
    return best;
}
// The picture's common motion at 1/16 size: the component-wise median (lower middle) of the tiles' unpenalised bests.
struct PushDetailCommon {
    std::int32_t x = 0, y = 0;
    bool valid = false;
};
inline PushDetailCommon pushDetailCommonMotion(const PushDetailPyramid& a, const PushDetailPyramid& b, const PushDetailGeometry& g,
                                               const PushDetailParams& p = {}) {
    std::vector<std::int32_t> xs, ys;
    const std::int32_t r16 = p.coarseRange, side16 = 2 * r16 + 1;
    for (std::uint32_t ty = 0; ty < g.gy; ++ty)
        for (std::uint32_t tx = 0; tx < g.gx; ++tx) {
            const std::uint32_t key = pushDetailCoarseSearch(a, b, g, tx, ty, p, false, 0, 0);
            if (key == kPushDetailNoKey) continue;
            xs.push_back(std::int32_t(key & 4095u) % side16 - r16);
            ys.push_back(std::int32_t(key & 4095u) / side16 - r16);
        }
    PushDetailCommon c;
    if (xs.empty()) return c;
    std::sort(xs.begin(), xs.end()); std::sort(ys.begin(), ys.end());
    c.x = xs[(xs.size() - 1) / 2]; c.y = ys[(ys.size() - 1) / 2]; c.valid = true;
    return c;
}
inline PushDetailVector pushDetailCoarseTile(const PushDetailPyramid& a, const PushDetailPyramid& b, const PushDetailGeometry& g,
                                             std::uint32_t tx, std::uint32_t ty, const PushDetailParams& p = {}, const PushDetailCommon& common = {}) {
    PushDetailVector out;
    const std::int32_t r16 = p.coarseRange, side16 = std::int32_t(2 * r16 + 1);
    const std::uint32_t best = pushDetailCoarseSearch(a, b, g, tx, ty, p, common.valid, common.x, common.y);
    if (best == kPushDetailNoKey) return out;
    const std::int32_t d16x = std::int32_t(best & 4095u) % side16 - r16, d16y = std::int32_t(best & 4095u) / side16 - r16;
    const std::int32_t r4 = p.refineRange, side4 = 2 * r4 + 1;
    const std::int32_t cx4 = std::int32_t(tx) * 16, cy4 = std::int32_t(ty) * 16;
    std::vector<std::uint32_t> keys(std::size_t(side4 * side4), kPushDetailNoKey);
    std::uint32_t best4 = kPushDetailNoKey;
    for (std::int32_t j = -r4; j <= r4; ++j)
        for (std::int32_t i = -r4; i <= r4; ++i) {
            const std::uint32_t index = std::uint32_t((j + r4) * side4 + (i + r4));
            const std::uint32_t key = pushDetailCandidate(a.y4.data(), b.y4.data(), std::int32_t(g.w4), std::int32_t(g.h4),
                                                          cx4 - kPushDetailRefineWindow, cy4 - kPushDetailRefineWindow,
                                                          cx4 + 16 + kPushDetailRefineWindow, cy4 + 16 + kPushDetailRefineWindow,
                                                          4 * d16x + i, 4 * d16y + j, index, p.minValidPermille);
            keys[index] = key;
            best4 = std::min(best4, key);
        }
    out.valid = 1;
    if (best4 == kPushDetailNoKey) { out.vx = 16 * d16x; out.vy = 16 * d16y; return out; }
    const std::int32_t bi = std::int32_t(best4 & 4095u) % side4 - r4, bj = std::int32_t(best4 & 4095u) / side4 - r4;
    const auto keyAt = [&](std::int32_t i, std::int32_t j) {
        return (i < -r4 || i > r4 || j < -r4 || j > r4) ? kPushDetailNoKey : keys[std::size_t((j + r4) * side4 + (i + r4))];
    };
    out.vx = 4 * (4 * d16x + bi) + pushDetailParabola(keyAt(bi - 1, bj), best4, keyAt(bi + 1, bj));
    out.vy = 4 * (4 * d16y + bj) + pushDetailParabola(keyAt(bi, bj - 1), best4, keyAt(bi, bj + 1));
    return out;
}
inline std::vector<PushDetailVector> pushDetailCoarse(const PushDetailPyramid& a, const PushDetailPyramid& b, const PushDetailGeometry& g,
                                                      const PushDetailParams& p = {}) {
    const auto common = pushDetailCommonMotion(a, b, g, p);
    std::vector<PushDetailVector> out(std::size_t(g.gx) * g.gy);
    for (std::uint32_t ty = 0; ty < g.gy; ++ty)
        for (std::uint32_t tx = 0; tx < g.gx; ++tx) out[std::size_t(ty) * g.gx + tx] = pushDetailCoarseTile(a, b, g, tx, ty, p, common);
    return out;
}

// 1b. The field as the fine stage uses it: per tile the component-wise median of the valid vectors of its 3 x 3
// neighbourhood (itself included; the lower middle of an even count). One wrong tile (little texture, a corner) does not
// move its prediction.
inline std::vector<PushDetailVector> pushDetailSmooth(const std::vector<PushDetailVector>& v, const PushDetailGeometry& g) {
    std::vector<PushDetailVector> out(v.size());
    for (std::int32_t ty = 0; ty < std::int32_t(g.gy); ++ty)
        for (std::int32_t tx = 0; tx < std::int32_t(g.gx); ++tx) {
            std::array<std::int32_t, 9> xs{}, ys{};
            std::uint32_t n = 0;
            for (std::int32_t j = -1; j <= 1; ++j)
                for (std::int32_t i = -1; i <= 1; ++i) {
                    const std::int32_t x = tx + i, y = ty + j;
                    if (x < 0 || y < 0 || x >= std::int32_t(g.gx) || y >= std::int32_t(g.gy)) continue;
                    const auto& t = v[std::size_t(y) * g.gx + std::size_t(x)];
                    if (!t.valid) continue;
                    xs[n] = t.vx; ys[n] = t.vy; ++n;
                }
            auto& o = out[std::size_t(ty) * g.gx + std::size_t(tx)];
            if (n == 0) continue;
            std::sort(xs.begin(), xs.begin() + n); std::sort(ys.begin(), ys.begin() + n);
            o.vx = xs[(n - 1) / 2]; o.vy = ys[(n - 1) / 2]; o.valid = 1;
        }
    return out;
}

// The weight of B in a generated frame at index / multiplier (x 256): 0 up to t = 1/3, 256 from t = 2/3, linear between
// (2X: 128, half each).
inline std::int32_t pushDetailWeightB(std::uint32_t index, std::uint32_t multiplier) {
    if (multiplier == 0) return 0;
    return std::clamp((768 * std::int32_t(index) - 256 * std::int32_t(multiplier)) / std::int32_t(multiplier), 0, 256);
}

// 2. Per generated frame and tile: the whole-pixel shifts of A and of B that match the generated frame itself.
struct PushDetailShift {
    std::int32_t ax = 0, ay = 0, bx = 0, by = 0;
    std::uint32_t validA = 0, validB = 0;
};
// A fine sample: the mean luma of the 2 x 2 pixels from (x, y) (grain halved; both pictures alike).
inline std::int32_t pushDetailQuad(const PushDetailImage& img, std::int32_t x, std::int32_t y) {
    return (pushDetailLuma(img.at(x, y), img.tenBit) + pushDetailLuma(img.at(x + 1, y), img.tenBit) + pushDetailLuma(img.at(x, y + 1), img.tenBit) +
            pushDetailLuma(img.at(x + 1, y + 1), img.tenBit) + 2) >> 2;
}
// distance = |offset x| + |offset y| from the prediction, charged finePenalty per px on the mean.
inline std::uint32_t pushDetailFineCandidate(const PushDetailImage& src, const PushDetailImage& gen, std::uint32_t tx, std::uint32_t ty,
                                             std::int32_t sx, std::int32_t sy, std::uint32_t index, std::uint32_t distance, const PushDetailParams& p) {
    std::uint32_t cost = 0, count = 0, area = 0;
    const std::int32_t x0 = std::int32_t(tx * kPushDetailTile), y0 = std::int32_t(ty * kPushDetailTile);
    for (std::uint32_t j = 0; j < kPushDetailTile / kPushDetailFineStep; ++j)
        for (std::uint32_t i = 0; i < kPushDetailTile / kPushDetailFineStep; ++i) {
            const std::int32_t x = x0 + std::int32_t(i * kPushDetailFineStep + 1), y = y0 + std::int32_t(j * kPushDetailFineStep + 1);
            if (!gen.inside(x + 1, y + 1)) continue;
            ++area;
            if (!src.inside(x - sx, y - sy) || !src.inside(x + 1 - sx, y + 1 - sy)) continue;
            const std::int32_t d = pushDetailQuad(gen, x, y) - pushDetailQuad(src, x - sx, y - sy);
            cost += std::uint32_t(d < 0 ? -d : d);
            ++count;
        }
    if (area == 0 || count == 0 || count * 1000u < area * p.minValidPermille) return kPushDetailNoKey;
    const std::uint32_t mean = std::min<std::uint32_t>((cost << 8) / count + distance * p.finePenalty, (1u << 19) - 1u);
    return (mean << 12) | (index & 4095u);
}
inline PushDetailShift pushDetailFineTile(const PushDetailImage& a, const PushDetailImage& b, const PushDetailImage& gen, const PushDetailVector& v,
                                          std::uint32_t tx, std::uint32_t ty, std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p = {}) {
    PushDetailShift out;
    if (!v.valid || multiplier < 2 || index == 0 || index >= multiplier) return out;
    const std::int32_t m = std::int32_t(multiplier), k = std::int32_t(index);
    const std::int32_t cax = pushDetailRoundDiv(k * v.vx, m), cay = pushDetailRoundDiv(k * v.vy, m);
    const std::int32_t cbx = -pushDetailRoundDiv((m - k) * v.vx, m), cby = -pushDetailRoundDiv((m - k) * v.vy, m);
    const std::int32_t r = p.fineRange, side = 2 * r + 1;
    std::uint32_t bestA = kPushDetailNoKey, bestB = kPushDetailNoKey;
    for (std::int32_t j = -r; j <= r; ++j)
        for (std::int32_t i = -r; i <= r; ++i) {
            const std::uint32_t c = std::uint32_t((j + r) * side + (i + r)), distance = std::uint32_t(std::abs(i) + std::abs(j));
            bestA = std::min(bestA, pushDetailFineCandidate(a, gen, tx, ty, cax + i, cay + j, c, distance, p));
            bestB = std::min(bestB, pushDetailFineCandidate(b, gen, tx, ty, cbx + i, cby + j, c, distance, p));
        }
    // A best match on the edge of the range is no match: the tile keeps the prediction itself and the per-pixel gate
    // decides (a whole tile without transfer would show as a soft square among sharp ones).
    const auto offset = [&](std::uint32_t key, std::int32_t& i, std::int32_t& j) {
        i = std::int32_t(key & 4095u) % side - r; j = std::int32_t(key & 4095u) / side - r;
        if (std::abs(i) == r || std::abs(j) == r) i = j = 0;
    };
    if (bestA != kPushDetailNoKey) {
        std::int32_t i = 0, j = 0; offset(bestA, i, j);
        out.validA = 1; out.ax = cax + i; out.ay = cay + j;
    }
    if (bestB != kPushDetailNoKey) {
        std::int32_t i = 0, j = 0; offset(bestB, i, j);
        out.validB = 1; out.bx = cbx + i; out.by = cby + j;
    }
    return out;
}

// 3. The transfer. The binomial weight k of tap i (0..2r) of a blur of radius r: C(2r, i); a row sums to 2^(2r).
inline constexpr std::int32_t pushDetailBinomial(std::int32_t r, std::int32_t i) {
    std::int32_t c = 1;
    for (std::int32_t k = 0; k < i; ++k) c = c * (2 * r - k) / (k + 1);
    return c;
}
// The separable blur in integers, exactly as the GPU does it: each row of the (2r + 1)^2 window to x 16
// ((16 sum k x + 2^(2r-1)) >> 2r), then the column of those to x 256 (the same rounding). Channels in 10-bit units.
// Protected: inside the centre box, or marked in the HUD mask (width x height, nonzero = a HUD pixel: locked by Live HUD
// Lock or in HUD Guard's plan). No detail goes into such a pixel and none is taken from one.
inline bool pushDetailProtected(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height, std::int32_t half,
                                const std::uint8_t* mask = nullptr) {
    if (mask && mask[std::size_t(y) * width + std::size_t(x)] != 0) return true;
    if (half <= 0) return false;
    const std::int32_t cx = std::int32_t(width / 2), cy = std::int32_t(height / 2);
    return x >= cx - half && x < cx + half && y >= cy - half && y < cy + half;
}
// The gate (0..256) of a luma difference of the blurred pictures (x 256 fixed point, 10-bit code units).
inline std::int32_t pushDetailGate(std::int32_t diff256, const PushDetailParams& p) {
    const std::int32_t lo = p.gateLow * 256, hi = p.gateHigh * 256;
    if (diff256 <= lo) return 256;
    if (diff256 >= hi) return 0;
    return ((hi - diff256) * 256) / (hi - lo);
}
// The output of one pixel. `shift` is the shift of the tile holding (x, y). Out of the picture everything is clamped
// into it for G; a moved source that leaves the picture anywhere in its 7 x 7 neighbourhood has no gate there.
struct PushDetailPixelTrace {
    std::int32_t gateA = 0, gateB = 0, a = 0, b = 0;
};
inline std::uint32_t pushDetailPixel(const PushDetailImage& srcA, const PushDetailImage& srcB, const PushDetailImage& gen, const PushDetailShift& s,
                                     std::int32_t x, std::int32_t y, std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p = {},
                                     PushDetailPixelTrace* trace = nullptr, const std::uint8_t* protectMask = nullptr) {
    const std::uint32_t g0 = gen.at(x, y);
    const auto genAt = [&](std::int32_t qx, std::int32_t qy) {
        return gen.at(std::clamp(qx, 0, std::int32_t(gen.width) - 1), std::clamp(qy, 0, std::int32_t(gen.height) - 1));
    };
    // LP (x 256) of the three pictures at q; for a source false when any of its samples is outside its picture.
    const std::int32_t r = std::clamp(p.blurRadius, 2, 6);
    const std::int32_t half = 1 << (2 * r - 1);
    const auto blur = [&](auto&& fetch, std::int32_t qx, std::int32_t qy, std::array<std::int32_t, 3>& lp) {
        std::array<std::int32_t, 3> col{0, 0, 0};
        for (std::int32_t j = -r; j <= r; ++j) {
            std::array<std::int32_t, 3> row{0, 0, 0};
            for (std::int32_t i = -r; i <= r; ++i) {
                std::uint32_t w = 0;
                if (!fetch(qx + i, qy + j, w)) return false;
                const auto c = pushDetailRgb(w, gen.tenBit);
                const std::int32_t k = pushDetailBinomial(r, i + r);
                row[0] += k * c[0]; row[1] += k * c[1]; row[2] += k * c[2];
            }
            const std::int32_t kj = pushDetailBinomial(r, j + r);
            for (std::size_t c = 0; c < 3; ++c) col[c] += kj * ((16 * row[c] + half) >> (2 * r));
        }
        for (std::size_t c = 0; c < 3; ++c) lp[c] = (16 * col[c] + half) >> (2 * r);
        return true;
    };
    const auto fetchG = [&](std::int32_t qx, std::int32_t qy, std::uint32_t& w) { w = genAt(qx, qy); return true; };
    const auto fetchSrc = [&](const PushDetailImage& src, std::int32_t sx, std::int32_t sy, bool valid) {
        return [&src, sx, sy, valid, &p, &gen, protectMask](std::int32_t qx, std::int32_t qy, std::uint32_t& w) {
            const std::int32_t ux = qx - sx, uy = qy - sy;
            if (!valid || !src.inside(ux, uy)) return false;
            if (pushDetailProtected(ux, uy, gen.width, gen.height, p.protectHalf, protectMask)) return false;
            w = src.at(ux, uy);
            return true;
        };
    };
    const auto fa = fetchSrc(srcA, s.ax, s.ay, s.validA != 0), fb = fetchSrc(srcB, s.bx, s.by, s.validB != 0);
    // The blur of the per-pixel luma (x 256; the same separable rounding), false when a sample is missing.
    const auto blurLuma = [&](auto&& fetch, std::int32_t qx, std::int32_t qy, std::int32_t& lp) {
        std::int32_t col = 0;
        for (std::int32_t j = -r; j <= r; ++j) {
            std::int32_t row = 0;
            for (std::int32_t i = -r; i <= r; ++i) {
                std::uint32_t w = 0;
                if (!fetch(qx + i, qy + j, w)) return false;
                row += pushDetailBinomial(r, i + r) * pushDetailLuma(w, gen.tenBit);
            }
            col += pushDetailBinomial(r, j + r) * ((16 * row + half) >> (2 * r));
        }
        lp = (16 * col + half) >> (2 * r);
        return true;
    };
    // The gate of a source: the largest difference of the blurred lumas over the 3 x 3 around (x, y).
    std::array<std::int32_t, 9> lumaG{};
    for (std::int32_t k = 0; k < 9; ++k) blurLuma(fetchG, x + k % 3 - 1, y + k / 3 - 1, lumaG[std::size_t(k)]);
    const auto gateOf = [&](auto&& fetch) {
        std::int32_t worst = 0;
        for (std::int32_t k = 0; k < 9; ++k) {
            std::int32_t ls = 0;
            if (!blurLuma(fetch, x + k % 3 - 1, y + k / 3 - 1, ls)) return 0;
            worst = std::max(worst, std::abs(lumaG[std::size_t(k)] - ls));
        }
        return pushDetailGate(worst, p);
    };
    const bool protectedHere = pushDetailProtected(x, y, gen.width, gen.height, p.protectHalf, protectMask);
    const std::int32_t gA = protectedHere ? 0 : gateOf(fa), gB = protectedHere ? 0 : gateOf(fb);
    const std::int32_t wB = pushDetailWeightB(index, multiplier), wA = 256 - wB;
    const std::int32_t a = (gA * (wA + ((wB * (256 - gB)) >> 8))) >> 8;
    const std::int32_t b = (gB * (wB + ((wA * (256 - gA)) >> 8))) >> 8;
    if (trace) *trace = {gA, gB, a, b};
    if (a + b == 0) return g0;
    std::array<std::int32_t, 3> lg{}, la{}, lb{};
    blur(fetchG, x, y, lg);
    if (a > 0) blur(fa, x, y, la);
    if (b > 0) blur(fb, x, y, lb);
    std::uint32_t wa = 0, wb = 0;
    if (a > 0) fa(x, y, wa);
    if (b > 0) fb(x, y, wb);
    const auto cg = pushDetailRgb(g0, gen.tenBit), ca = pushDetailRgb(wa, gen.tenBit), cb = pushDetailRgb(wb, gen.tenBit);
    std::uint32_t out = gen.tenBit ? (g0 & 0xC0000000u) : (g0 & 0xFF000000u);
    for (std::size_t c = 0; c < 3; ++c) {
        const std::int32_t hpG = 256 * cg[c] - lg[c];
        const std::int32_t hpA = a > 0 ? 256 * ca[c] - la[c] : 0, hpB = b > 0 ? 256 * cb[c] - lb[c] : 0;
        const std::int32_t d = a * hpA + b * hpB - (a + b) * hpG;   // x 65536
        std::int32_t v = cg[c] + ((d + 32768) >> 16);
        v = std::clamp(v, 0, 1023);
        if (gen.tenBit) out |= std::uint32_t(v) << (10 * c);
        else {
            // back to 8 bits: the unchanged channel keeps its exact code (the widening above is undone exactly)
            const std::int32_t code = (v * 255 + 511) / 1023;
            out |= std::uint32_t(code) << (8 * c);
        }
    }
    return out;
}
// The whole frame (CPU reference): out has the generated frame's layout (gen.pitch words per row).
inline void pushDetailFrame(const PushDetailImage& a, const PushDetailImage& b, const PushDetailImage& gen, const std::vector<PushDetailShift>& shifts,
                            const PushDetailGeometry& g, std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p, std::uint32_t* out,
                            const std::uint8_t* protectMask = nullptr) {
    for (std::uint32_t y = 0; y < g.height; ++y)
        for (std::uint32_t x = 0; x < g.width; ++x) {
            const auto& s = shifts[std::size_t(y / kPushDetailTile) * g.gx + x / kPushDetailTile];
            out[std::size_t(y) * gen.pitch + x] = pushDetailPixel(a, b, gen, s, std::int32_t(x), std::int32_t(y), index, multiplier, p, nullptr, protectMask);
        }
}
// The whole chain of one generated frame (CPU reference of PushDetailPass): pyramid, coarse field, smoothing, fine
// shifts, transfer.
inline std::vector<PushDetailShift> pushDetailShifts(const PushDetailImage& a, const PushDetailImage& b, const PushDetailImage& gen,
                                                     const PushDetailGeometry& g, std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p) {
    const auto pa = pushDetailPyramid(a, g), pb = pushDetailPyramid(b, g);
    const auto field = pushDetailSmooth(pushDetailCoarse(pa, pb, g, p), g);
    std::vector<PushDetailShift> shifts(field.size());
    for (std::uint32_t ty = 0; ty < g.gy; ++ty)
        for (std::uint32_t tx = 0; tx < g.gx; ++tx)
            shifts[std::size_t(ty) * g.gx + tx] = pushDetailFineTile(a, b, gen, field[std::size_t(ty) * g.gx + tx], tx, ty, index, multiplier, p);
    return shifts;
}

}  // namespace veyra::pipeline
