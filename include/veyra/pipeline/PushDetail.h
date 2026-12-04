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
// frame moved to where G shows that region: only where A and B agree that the region moved as its tile did (one gate per
// pair, shared by all of its generated frames) and where G's own coarse picture is that moved region.
//
// All of it runs on the generator's buffers (pitch-linear 32-bit words: R10G10B10A2 HDR10 PQ codes or R8G8B8A8): A (the
// earlier real frame), B (the later one, or Turn assist's aligned copy, whatever the generator read: after HUD Guard's
// pre-clean) and G (what the generator returned). Code values are perceptual (PQ / gamma), so the detail layer moves in
// code units, as an unsharp mask would; nothing is converted to linear light.
//
//   1. per pair: luma pyramid of A and B (means of 4 x 4 and of 16 x 16 pixels), and one motion vector v per 64 x 64 px
//      tile (B(x + v) = A(x)): an exhaustive search at 1/16 size (+-192 px), refined at 1/4 size (+-12 px), with a
//      parabola for the last quarter-pixel step: whole pixels; then a 3 x 3 median of the tiles' vectors;
//   2. per real frame, ONCE (when it arrives as B; the next pair reuses it as A): its detail layer, HP = 16 c - LP16 with
//      LP the binomial blur of radius blurRadius (13 x 13 taps at the default 6, separable, sigma 1.7 px), and its LP
//      luma; a pixel whose blur window leaves the picture or touches a protected (HUD / centre box) pixel is no source;
//   3. per pair, ONCE: the gate in A's space (pushDetailPairGate): A's LP luma against B's at the same point moved by
//      its tile's vector, open below gateLow codes, closed above gateHigh (worst of 3 x 3, then a 3 x 3 mean for soft
//      edges). Where a region moves otherwise than its tile (an object against the pan, vegetation, the far side of a
//      depth edge), is uncovered or entering, or is screen-fixed while the picture moves, A and B disagree and the gate
//      closes, for every generated frame of the pair alike;
//   4. per generated frame and tile: the whole-pixel shifts sA (around t v) and sB (around -(1 - t) v) with which A and
//      B best match G itself (+-3 px, every 4th pixel of the tile; sB only where the frame takes detail from B): the
//      detail goes where NVIDIA put the region;
//   5. per pixel (pushDetailPixel): the pair's gate read at x - sA (it moves with the picture), times a veto where G's
//      own LP luma is not the source's (vetoLow .. vetoHigh codes: content the generator put elsewhere); the nearer real
//      frame gives the detail (A for t < 1/2, B for t > 1/2, half each at 1/2): G' = G + a (HP source - HP G), a <= 1:
//      G's coarse picture is kept and its detail layer REPLACED (never added to: nothing gets sharper than the real
//      frames). Never into a protected pixel.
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
    std::int32_t gateLow = 8;        // the pair's gate: |LP luma A(x) - LP luma B(x + v)| in 10-bit codes, open at or below
    std::int32_t gateHigh = 24;      //   and closed at or above (linear between)
    std::int32_t vetoLow = 8;        // the per-frame check: |LP luma G - LP luma of the moved source| (worst of 3 x 3) in 10-bit
    std::int32_t vetoHigh = 24;      //   codes, no effect at or below, closed at or above (content NVIDIA put elsewhere, an
                                     //   object that moved otherwise than its tile)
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
// The video memory the passes take (PushDetailPass, bytes): two real frames' pyramids and layers (two words per pixel and
// the 16-bit plane), the field, the gate and the output; with Turn assist a third pyramid and layer for its aligned frame
// (made at the first assisted pair). 3840 x 2160: 211,897,472 bytes, 297,044,672 with the aligned frame's.
inline std::uint64_t pushDetailMemoryBytes(std::uint32_t width, std::uint32_t height, std::uint32_t rowPitch, bool alignedFrame) {
    const PushDetailGeometry g = pushDetailGeometry(width, height);
    const std::uint64_t pyramid = std::uint64_t(g.w4) * g.h4 * 4 + std::uint64_t(g.w16) * g.h16 * 4;
    const std::uint64_t layer = std::uint64_t(width) * height * 8 + std::uint64_t((width + 1) / 2) * 4 * height;
    const std::uint64_t fixed = 512 + std::uint64_t(g.gx) * g.gy * 64 + std::uint64_t((width + 3) / 4) * 4 * height + std::uint64_t(rowPitch) * height;
    return (alignedFrame ? 3u : 2u) * (pyramid + layer) + fixed;
}
// Review 1 S6: past the process's video-memory budget D3D12 pages instead of failing, so "could not be created" is never
// reached there. The passes are made only when what is in use plus what they take stays within 85 % of the budget.
inline bool pushDetailFitsVideoMemory(std::uint64_t budget, std::uint64_t usage, std::uint64_t need) {
    return budget > 0 && (usage + need) * 100 <= budget * 85;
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
    // B's shift only where the frame takes detail from B (A's always: the pair's gate is read where A's point lands).
    const bool wantB = pushDetailWeightB(index, multiplier) > 0;
    std::uint32_t bestA = kPushDetailNoKey, bestB = kPushDetailNoKey;
    for (std::int32_t j = -r; j <= r; ++j)
        for (std::int32_t i = -r; i <= r; ++i) {
            const std::uint32_t c = std::uint32_t((j + r) * side + (i + r)), distance = std::uint32_t(std::abs(i) + std::abs(j));
            bestA = std::min(bestA, pushDetailFineCandidate(a, gen, tx, ty, cax + i, cay + j, c, distance, p));
            if (wantB) bestB = std::min(bestB, pushDetailFineCandidate(b, gen, tx, ty, cbx + i, cby + j, c, distance, p));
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

// 3. Per real frame, once (as B; reused as the next pair's A): its detail layer. The binomial weight k of tap i (0..2r)
// of a blur of radius r: C(2r, i); a row sums to 2^(2r).
inline constexpr std::int32_t pushDetailBinomial(std::int32_t r, std::int32_t i) {
    std::int32_t c = 1;
    for (std::int32_t k = 0; k < i; ++k) c = c * (2 * r - k) / (k + 1);
    return c;
}
// Protected: inside the centre box, or marked in the HUD mask (width x height, nonzero = a HUD pixel: Live HUD Lock's still
// HUD edges or anything HUD Guard plans to touch). No detail goes into such a pixel and none is taken from near one.
inline bool pushDetailProtected(std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height, std::int32_t half,
                                const std::uint8_t* mask = nullptr) {
    if (mask && mask[std::size_t(y) * width + std::size_t(x)] != 0) return true;
    if (half <= 0) return false;
    const std::int32_t cx = std::int32_t(width / 2), cy = std::int32_t(height / 2);
    return x >= cx - half && x < cx + half && y >= cy - half && y < cy + half;
}
// The low-pass of one pixel in integers, exactly as the GPU does it: each row of the (2r + 1)^2 window to x 16
// ((16 sum k c + 2^(2r-1)) >> 2r), then the column of those, again x 16 ((sum k row + 2^(2r-1)) >> 2r). Channels in 10-bit
// units (8-bit codes widened). `fetch(x, y)` returns the word at a window position.
template <class Fetch>
inline std::array<std::int32_t, 3> pushDetailLowPass16(Fetch&& fetch, std::int32_t x, std::int32_t y, std::int32_t r, bool tenBit) {
    const std::int32_t half = 1 << (2 * r - 1);
    std::array<std::int32_t, 3> col{0, 0, 0};
    for (std::int32_t j = -r; j <= r; ++j) {
        std::array<std::int32_t, 3> row{0, 0, 0};
        for (std::int32_t i = -r; i <= r; ++i) {
            const auto c = pushDetailRgb(fetch(x + i, y + j), tenBit);
            const std::int32_t k = pushDetailBinomial(r, i + r);
            row[0] += k * c[0]; row[1] += k * c[1]; row[2] += k * c[2];
        }
        const std::int32_t kj = pushDetailBinomial(r, j + r);
        for (std::size_t c = 0; c < 3; ++c) col[c] += kj * ((16 * row[c] + half) >> (2 * r));
    }
    for (std::size_t c = 0; c < 3; ++c) col[c] = (col[c] + half) >> (2 * r);
    return col;
}
// Luma of a low-pass colour (x 16, 0..16368).
inline std::int32_t pushDetailLuma16(const std::array<std::int32_t, 3>& lp) { return (54 * lp[0] + 183 * lp[1] + 19 * lp[2] + 128) >> 8; }
// A layer: two words per pixel. w0 = high-pass red | green << 16 (x 16, signed 16 bit: 16 c - LP), w1 = high-pass blue |
// LP luma << 16 (x 16, 14 bit) | 1 << 31 when the pixel is not usable as a source: its blur window leaves the picture or
// touches a protected pixel (so neither the HUD's pixels nor their halo in the blur are ever moved into the scenery).
struct PushDetailLayer {
    std::vector<std::uint32_t> words;   // 2 per pixel, row by row (width words per row each)
    std::uint32_t width = 0, height = 0;
    std::uint32_t w0(std::int32_t x, std::int32_t y) const { return words[2 * (std::size_t(y) * width + std::size_t(x))]; }
    std::uint32_t w1(std::int32_t x, std::int32_t y) const { return words[2 * (std::size_t(y) * width + std::size_t(x)) + 1]; }
};
inline constexpr std::uint32_t kPushDetailLayerInvalid = 0x80000000u;
inline std::int32_t pushDetailLayerHp(std::uint32_t w0, std::uint32_t w1, std::uint32_t c) {
    const std::uint32_t bits = c == 0 ? (w0 & 0xFFFFu) : c == 1 ? (w0 >> 16) : (w1 & 0xFFFFu);
    return std::int32_t(bits) - ((bits & 0x8000u) != 0 ? 65536 : 0);
}
inline std::int32_t pushDetailLayerLuma(std::uint32_t w1) { return std::int32_t((w1 >> 16) & 0x3FFFu); }
inline bool pushDetailLayerValid(std::uint32_t w1) { return (w1 & kPushDetailLayerInvalid) == 0; }
inline PushDetailLayer pushDetailLayer(const PushDetailImage& img, const PushDetailParams& p, const std::uint8_t* protectMask = nullptr) {
    const std::int32_t r = std::clamp(p.blurRadius, 2, 6), w = std::int32_t(img.width), h = std::int32_t(img.height);
    PushDetailLayer out;
    out.width = img.width; out.height = img.height;
    out.words.assign(2 * std::size_t(img.width) * img.height, 0);
    const auto clamped = [&](std::int32_t x, std::int32_t y) { return img.at(std::clamp(x, 0, w - 1), std::clamp(y, 0, h - 1)); };
    // A pixel's window touches a protected one: the protected set grown by r (rows, then columns).
    // (never named near / far: Windows' headers define those as empty macros)
    std::vector<std::uint8_t> rowNear(std::size_t(w) * h, 0), nearProtected(std::size_t(w) * h, 0);
    for (std::int32_t y = 0; y < h; ++y)
        for (std::int32_t x = 0; x < w; ++x)
            for (std::int32_t i = -r; i <= r && !rowNear[std::size_t(y) * w + x]; ++i) {
                const std::int32_t q = x + i;
                if (q >= 0 && q < w && pushDetailProtected(q, y, img.width, img.height, p.protectHalf, protectMask)) rowNear[std::size_t(y) * w + x] = 1;
            }
    for (std::int32_t y = 0; y < h; ++y)
        for (std::int32_t x = 0; x < w; ++x)
            for (std::int32_t j = -r; j <= r && !nearProtected[std::size_t(y) * w + x]; ++j) {
                const std::int32_t q = y + j;
                if (q >= 0 && q < h && rowNear[std::size_t(q) * w + x]) nearProtected[std::size_t(y) * w + x] = 1;
            }
    for (std::int32_t y = 0; y < h; ++y)
        for (std::int32_t x = 0; x < w; ++x) {
            const auto lp = pushDetailLowPass16(clamped, x, y, r, img.tenBit);
            const auto c = pushDetailRgb(img.at(x, y), img.tenBit);
            const bool inside = x >= r && y >= r && x + r < w && y + r < h;
            const bool valid = inside && !nearProtected[std::size_t(y) * w + x];
            const auto hp = [&](std::size_t k) { return std::uint32_t(16 * c[k] - lp[k]) & 0xFFFFu; };
            out.words[2 * (std::size_t(y) * w + x)] = hp(0) | (hp(1) << 16);
            out.words[2 * (std::size_t(y) * w + x) + 1] = hp(2) | (std::uint32_t(pushDetailLuma16(lp)) << 16) | (valid ? 0u : kPushDetailLayerInvalid);
        }
    return out;
}

// 3b. Per pair, once: each tile's vector refined at full size against the two layers' LP luma (+-2 px around the
// smoothed field, every 4th pixel of the tile, the same charge per px of distance as the frames' own match): the coarse
// search is good to a pixel or two, and the pair's gate below compares fine texture, which a 2 px error would close.
inline std::vector<PushDetailVector> pushDetailRefineField(const std::vector<PushDetailVector>& field, const PushDetailLayer& la, const PushDetailLayer& lb,
                                                           const PushDetailGeometry& g, const PushDetailParams& p) {
    constexpr std::int32_t kRange = 2, kSide = 2 * kRange + 1;
    std::vector<PushDetailVector> out = field;
    const std::int32_t w = std::int32_t(g.width), h = std::int32_t(g.height);
    const auto inside = [&](std::int32_t x, std::int32_t y) { return x >= 0 && y >= 0 && x < w && y < h; };
    for (std::uint32_t t = 0; t < field.size(); ++t) {
        const auto& v = field[t];
        if (!v.valid) continue;
        const std::int32_t x0 = std::int32_t((t % g.gx) * kPushDetailTile), y0 = std::int32_t((t / g.gx) * kPushDetailTile);
        // The samples every candidate can compare (A usable, B usable at all 25 candidate points), so that the means
        // are over the same picture; `area` = the samples with A usable.
        std::array<std::uint32_t, kSide * kSide> cost{};
        std::uint32_t count = 0, area = 0;
        for (std::uint32_t j = 0; j < kPushDetailTile / kPushDetailFineStep; ++j)
            for (std::uint32_t i = 0; i < kPushDetailTile / kPushDetailFineStep; ++i) {
                const std::int32_t x = x0 + std::int32_t(i * kPushDetailFineStep + 1), y = y0 + std::int32_t(j * kPushDetailFineStep + 1);
                if (!inside(x, y) || !pushDetailLayerValid(la.w1(x, y))) continue;
                ++area;
                bool all = true;
                for (std::int32_t c = 0; c < kSide * kSide && all; ++c) {
                    const std::int32_t bx = x + v.vx + c % kSide - kRange, by = y + v.vy + c / kSide - kRange;
                    all = inside(bx, by) && pushDetailLayerValid(lb.w1(bx, by));
                }
                if (!all) continue;
                ++count;
                const std::int32_t a = pushDetailLayerLuma(la.w1(x, y));
                for (std::int32_t c = 0; c < kSide * kSide; ++c)
                    cost[std::size_t(c)] += std::uint32_t(std::abs(a - pushDetailLayerLuma(lb.w1(x + v.vx + c % kSide - kRange, y + v.vy + c / kSide - kRange))));
            }
        if (area == 0 || count == 0 || count * 1000u < area * p.minValidPermille) continue;
        std::uint32_t best = kPushDetailNoKey;
        for (std::int32_t c = 0; c < kSide * kSide; ++c) {
            // the mean (x 16 luma, x 16 again) charged per px of distance like the frames' match (finePenalty is x 256)
            const std::uint32_t distance = std::uint32_t(std::abs(c % kSide - kRange) + std::abs(c / kSide - kRange));
            const std::uint32_t mean = std::min<std::uint32_t>((cost[std::size_t(c)] << 4) / count + distance * p.finePenalty, (1u << 19) - 1u);
            best = std::min(best, (mean << 12) | std::uint32_t(c));
        }
        out[t].vx = v.vx + std::int32_t(best & 4095u) % kSide - kRange;
        out[t].vy = v.vy + std::int32_t(best & 4095u) / kSide - kRange;
    }
    return out;
}

// 4. Per pair, once: the gate in A's space, shared by every generated frame of the pair (so a region is restored in all
// of them or in none). At x: the largest difference over the 3 x 3 around x between A's LP luma and B's at the same
// point moved by its tile's vector (B(x + v) = A(x)); it opens fully at gateLow codes and closes at gateHigh: a region
// moving otherwise than its tile (an object against the pan, vegetation, the other side of a depth edge), uncovered or
// entering picture, or screen-fixed content while the picture moves gets nothing. Then the smallest over 3 x 3 (two
// unrelated pictures, as A and B of vegetation are, agree by chance at a pixel here and there: such pockets close) and the
// mean over 3 x 3 (soft edges; a pixel whose own difference closes it stays closed). Scale 0..255 (one byte per pixel on
// the GPU).
inline std::int32_t pushDetailGateRamp(std::int32_t diff16, const PushDetailParams& p) {
    const std::int32_t lo = p.gateLow * 16, hi = p.gateHigh * 16;
    if (diff16 <= lo) return 255;
    if (diff16 >= hi) return 0;
    return ((hi - diff16) * 255) / (hi - lo);
}
inline std::vector<std::uint8_t> pushDetailPairGate(const PushDetailLayer& la, const PushDetailLayer& lb, const std::vector<PushDetailVector>& field,
                                                    const PushDetailGeometry& g, const PushDetailParams& p) {
    const std::int32_t w = std::int32_t(g.width), h = std::int32_t(g.height);
    std::vector<std::int32_t> raw(std::size_t(w) * h, 0);
    // The unsmoothed gate at x (-1 for "no comparison possible here").
    const auto diffAt = [&](std::int32_t x, std::int32_t y) -> std::int32_t {
        const auto& v = field[std::size_t(y / std::int32_t(kPushDetailTile)) * g.gx + std::size_t(x / std::int32_t(kPushDetailTile))];
        if (!v.valid) return -1;
        const std::int32_t bx = x + v.vx, by = y + v.vy;
        if (bx < 0 || by < 0 || bx >= w || by >= h) return -1;
        const std::uint32_t a1 = la.w1(x, y), b1 = lb.w1(bx, by);
        if (!pushDetailLayerValid(a1) || !pushDetailLayerValid(b1)) return -1;
        return std::abs(pushDetailLayerLuma(a1) - pushDetailLayerLuma(b1));
    };
    for (std::int32_t y = 0; y < h; ++y)
        for (std::int32_t x = 0; x < w; ++x) {
            std::int32_t worst = 0;
            bool ok = true;
            for (std::int32_t k = 0; k < 9 && ok; ++k) {
                const std::int32_t qx = x + k % 3 - 1, qy = y + k / 3 - 1;
                const std::int32_t d = qx < 0 || qy < 0 || qx >= w || qy >= h ? -1 : diffAt(qx, qy);
                if (d < 0) ok = false; else worst = std::max(worst, d);
            }
            raw[std::size_t(y) * w + x] = ok ? pushDetailGateRamp(worst, p) : 0;
        }
    // Outside the picture counts as closed for both steps.
    const auto at = [&](const std::vector<std::int32_t>& v, std::int32_t qx, std::int32_t qy) {
        return qx < 0 || qy < 0 || qx >= w || qy >= h ? 0 : v[std::size_t(qy) * w + qx];
    };
    std::vector<std::int32_t> eroded(std::size_t(w) * h, 0);
    for (std::int32_t y = 0; y < h; ++y)
        for (std::int32_t x = 0; x < w; ++x) {
            std::int32_t m = 255;
            for (std::int32_t k = 0; k < 9; ++k) m = std::min(m, at(raw, x + k % 3 - 1, y + k / 3 - 1));
            eroded[std::size_t(y) * w + x] = m;
        }
    std::vector<std::uint8_t> out(std::size_t(w) * h, 0);
    for (std::int32_t y = 0; y < h; ++y)
        for (std::int32_t x = 0; x < w; ++x) {
            std::int32_t sum = 0;
            for (std::int32_t k = 0; k < 9; ++k) sum += at(eroded, x + k % 3 - 1, y + k / 3 - 1);
            out[std::size_t(y) * w + x] = std::uint8_t((sum + 4) / 9);
        }
    return out;
}

// 5. Per generated frame: the transfer at one pixel. `shift` is the shift of the tile holding (x, y); `lg` is G's own
// layer (pushDetailLayer of G: its HP and LP luma, G clamped into the picture; its validity is not used). The pair's gate
// is read where A's moved point lands (x - sA): it moves with the picture, the same for every generated frame of the
// pair. Each source is checked against G itself: the largest difference over the 3 x 3 around x between G's LP luma and
// the moved source's (vetoLow .. vetoHigh codes) closes it where G does not show that region (NVIDIA put the content
// elsewhere, or an object there moved otherwise than its tile, so the tile's shift fetches the wrong picture). The nearer
// real frame gives the detail (A before t = 1/2, B after, half each at 1/2): G' = G + a (HP source - HP G), a <= 1: the
// detail layer is REPLACED, never added to.
inline std::int32_t pushDetailVeto(std::int32_t diff16, const PushDetailParams& p) {
    const std::int32_t lo = p.vetoLow * 16, hi = p.vetoHigh * 16;
    if (diff16 <= lo) return 256;
    if (diff16 >= hi) return 0;
    return ((hi - diff16) * 256) / (hi - lo);
}
struct PushDetailPixelTrace {
    std::int32_t gate = 0, vetoA = 0, vetoB = 0, a = 0, b = 0;
};
inline std::uint32_t pushDetailPixel(const PushDetailLayer& la, const PushDetailLayer& lb, const std::vector<std::uint8_t>& gate,
                                     const PushDetailLayer& lg, const PushDetailImage& gen, const PushDetailShift& s, std::int32_t x, std::int32_t y,
                                     std::uint32_t index, std::uint32_t multiplier, const PushDetailParams& p = {},
                                     PushDetailPixelTrace* trace = nullptr, const std::uint8_t* protectMask = nullptr) {
    const std::uint32_t g0 = gen.at(x, y);
    const std::int32_t w = std::int32_t(gen.width), h = std::int32_t(gen.height);
    const auto inside = [&](std::int32_t qx, std::int32_t qy) { return qx >= 0 && qy >= 0 && qx < w && qy < h; };
    if (trace) *trace = {};
    if (pushDetailProtected(x, y, gen.width, gen.height, p.protectHalf, protectMask) || !s.validA) return g0;
    const std::int32_t gx = x - s.ax, gy = y - s.ay;
    const std::int32_t gt = inside(gx, gy) ? std::int32_t(gate[std::size_t(gy) * w + gx]) : 0;
    if (gt == 0) return g0;
    const std::int32_t wB = pushDetailWeightB(index, multiplier), wA = 256 - wB;
    // One source: its weight (gate x check x share, 0..256) and its layer words at the moved point, or 0. `planned`: the
    // moved point itself must not be protected now (review 1 S2 c: A's layer was made with the plan of A's own pair, so a
    // HUD pixel first planned in this pair is not taken from A either; B's layer is made with this pair's plan).
    const auto source = [&](const PushDetailLayer& l, bool valid, std::int32_t sx, std::int32_t sy, std::int32_t share, bool planned,
                            std::uint32_t& s0, std::uint32_t& s1, std::int32_t& veto) {
        veto = 0;
        if (!valid || share == 0) return 0;
        if (planned && inside(x - sx, y - sy) && pushDetailProtected(x - sx, y - sy, gen.width, gen.height, p.protectHalf, protectMask)) return 0;
        std::int32_t worst = 0;
        for (std::int32_t k = 0; k < 9; ++k) {
            const std::int32_t qx = x + k % 3 - 1, qy = y + k / 3 - 1, ux = qx - sx, uy = qy - sy;
            if (!inside(ux, uy)) return 0;
            const std::uint32_t u1 = l.w1(ux, uy);
            if (!pushDetailLayerValid(u1)) return 0;
            const std::uint32_t g1 = lg.w1(std::clamp(qx, 0, w - 1), std::clamp(qy, 0, h - 1));
            worst = std::max(worst, std::abs(pushDetailLayerLuma(g1) - pushDetailLayerLuma(u1)));
        }
        s0 = l.w0(x - sx, y - sy); s1 = l.w1(x - sx, y - sy);
        veto = pushDetailVeto(worst, p);
        return (gt * veto * share) / 65280;   // 255 x 256: gate (0..255) x check (0..256) x share (0..256) -> 0..256
    };
    std::uint32_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
    std::int32_t vetoA = 0, vetoB = 0;
    const std::int32_t a = source(la, s.validA != 0, s.ax, s.ay, wA, true, a0, a1, vetoA);
    const std::int32_t b = source(lb, s.validB != 0, s.bx, s.by, wB, false, b0, b1, vetoB);
    if (trace) *trace = {gt, vetoA, vetoB, a, b};
    if (a + b == 0) return g0;
    const auto cg = pushDetailRgb(g0, gen.tenBit);
    const std::uint32_t gw0 = lg.w0(x, y), gw1 = lg.w1(x, y);
    std::uint32_t out = gen.tenBit ? (g0 & 0xC0000000u) : (g0 & 0xFF000000u);
    for (std::uint32_t c = 0; c < 3; ++c) {
        const std::int32_t hpG = pushDetailLayerHp(gw0, gw1, c);
        const std::int32_t hpA = a > 0 ? pushDetailLayerHp(a0, a1, c) : 0, hpB = b > 0 ? pushDetailLayerHp(b0, b1, c) : 0;
        const std::int32_t d = a * hpA + b * hpB - (a + b) * hpG;   // x 4096
        const std::int32_t v = std::clamp(cg[c] + ((d + 2048) >> 12), 0, 1023);
        if (gen.tenBit) out |= std::uint32_t(v) << (10 * c);
        else out |= std::uint32_t((v * 255 + 511) / 1023) << (8 * c);   // back to 8 bits: an unchanged channel keeps its code
    }
    return out;
}
// The whole frame (CPU reference): out has the generated frame's layout (gen.pitch words per row).
inline void pushDetailFrame(const PushDetailLayer& la, const PushDetailLayer& lb, const std::vector<std::uint8_t>& gate, const PushDetailImage& gen,
                            const std::vector<PushDetailShift>& shifts, const PushDetailGeometry& g, std::uint32_t index, std::uint32_t multiplier,
                            const PushDetailParams& p, std::uint32_t* out, const std::uint8_t* protectMask = nullptr,
                            std::vector<PushDetailPixelTrace>* traces = nullptr) {
    const PushDetailLayer lg = pushDetailLayer(gen, p);
    if (traces) traces->assign(std::size_t(g.width) * g.height, PushDetailPixelTrace{});
    for (std::uint32_t y = 0; y < g.height; ++y)
        for (std::uint32_t x = 0; x < g.width; ++x) {
            const auto& s = shifts[std::size_t(y / kPushDetailTile) * g.gx + x / kPushDetailTile];
            out[std::size_t(y) * gen.pitch + x] = pushDetailPixel(la, lb, gate, lg, gen, s, std::int32_t(x), std::int32_t(y), index, multiplier, p,
                                                                  traces ? &(*traces)[std::size_t(y) * g.width + x] : nullptr, protectMask);
        }
}

// The whole chain (CPU reference of PushDetailPass): per pair the layers, the field and the gate; per generated frame
// the shifts and the transfer.
struct PushDetailPair {
    PushDetailLayer a, b;
    std::vector<PushDetailVector> field;
    std::vector<std::uint8_t> gate;
};
inline PushDetailPair pushDetailPreparePair(const PushDetailImage& a, const PushDetailImage& b, const PushDetailGeometry& g, const PushDetailParams& p,
                                            const std::uint8_t* protectMask = nullptr) {
    PushDetailPair pair;
    pair.a = pushDetailLayer(a, p, protectMask);
    pair.b = pushDetailLayer(b, p, protectMask);
    pair.field = pushDetailRefineField(pushDetailSmooth(pushDetailCoarse(pushDetailPyramid(a, g), pushDetailPyramid(b, g), g, p), g), pair.a, pair.b, g, p);
    pair.gate = pushDetailPairGate(pair.a, pair.b, pair.field, g, p);
    return pair;
}
inline std::vector<PushDetailShift> pushDetailShifts(const PushDetailImage& a, const PushDetailImage& b, const PushDetailImage& gen,
                                                     const std::vector<PushDetailVector>& field, const PushDetailGeometry& g, std::uint32_t index,
                                                     std::uint32_t multiplier, const PushDetailParams& p) {
    std::vector<PushDetailShift> shifts(field.size());
    for (std::uint32_t ty = 0; ty < g.gy; ++ty)
        for (std::uint32_t tx = 0; tx < g.gx; ++tx)
            shifts[std::size_t(ty) * g.gx + tx] = pushDetailFineTile(a, b, gen, field[std::size_t(ty) * g.gx + tx], tx, ty, index, multiplier, p);
    return shifts;
}

}  // namespace veyra::pipeline
