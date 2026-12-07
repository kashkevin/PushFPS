#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// The aim refill (stream "s14-xhair", 2 Dec 2026): a better fill of what HUD Guard cleans in the 128 x 128 px aim window,
// on top of its rules and the soft-edge rule, which stay exactly as they are. Pure rules and the CPU reference that the
// GPU passes (pipeline/PushHudAimPass.h, shaders/PushHudAim*.hlsl) are checked against on WARP. No D3D12 here.
//
// Measured on the owner's crops with the soft-edge rule on (2 Dec, the newest 24 groups): no copy of the crosshair in 4
// of 10 groups with it, but NVIDIA's input still held a remnant in 6: the white core kept (a white star: the clean
// rebuilt the ring and filled it from the core), grey or dark ring discs, a dark arc, and on a rifle reticle dark smudges
// where the bars' black outlines were. Whatever reaches the generator is moved with the scenery or kept still and shows
// beside the restored mark (group 08: faint discs left and right of it). The cause is the fill, not the protection: the
// pixels next to the cleaned ones (the core, the outline, the anti-aliased edge) were neither cleaned nor kept out of
// the fill's samples. The refill, per real frame B, after HUD Guard's pre-clean:
//   1. Seed: the pixels HUD Guard rebuilt in B's input (its output differs from B).
//   2. Motion (only when there is a seed): the background's shift d from A to B in an annulus around the window (coarse
//      search on 4 x 4 sums of luma codes, +-320 px, then full resolution +-3 px; zero-mean absolute differences, so a
//      change of the picture's level between A and B does not mislead it), trusted only with texture, when it
//      explains the annulus clearly better than the picture left as it was (cost <= 4/5 of the plain unmoved cost, or
//      |d| <= 2), and when the coarse minimum is unique: the best candidate more than kPushHudAimUniqueReach coarse px
//      away, refined by +-1 coarse px like the best, costs clearly more (10 x best < 9 x second; review 1 S5: a periodic
//      surround, stripes, a fence or tiles, matches as well a period away, and such a d is neither used nor written as
//      the evidence file's shift). SIMULATED on 80 random synthetic scenes (the reference): every periodic surround
//      refused (46 of 46 pairs), 2 of 152 pairs with the right d refused; 4/5 refused 12 of 152.
//   3. Region: the seed; every pixel HUD Guard composes (protected or zone) that the seed encloses (a seed pixel within
//      closeReach px left, right, above and below: the white core inside a rebuilt ring, with or without motion); and
//      every pixel within `reach` px of the seed that does not move with the background (|B(x) - A(x - d) - level| above
//      mismatchCodes in luma, level = the pair's mean change B - A over the annulus at d (re-check 1 N1: without it a flash
//      joined every pixel near the seed), with a trusted d and A(x - d) outside A's region): the black outline beside a rebuilt bar,
//      a grey ring, the anti-aliased edge; all of it grown by `margin` px (round) within marginReach px of the aim point,
//      so neither fill takes a sample from a mark pixel that the rules above missed. Scenery that moves with the scenery
//      is otherwise left as it is.
//   4. Fill (B's input): from A along d, its brightness matched by a plane fitted over a ring just outside the region.
//      The source x - d is used only where it holds no mark: inside A's own refilled hole (A's input as the generator
//      holds it, refilled when A was the newest frame), or in neither A's region nor B's region (A's pixel; B's region
//      stands in for A's mark, which sits at the same place on screen, so a frame before that was pre-cleaned without
//      a seed - A's region empty - gives no mark pixel: review 1 M1); else smoothly from B's pixels outside the region
//      (16 directions, weights 1 / distance); never from a pixel of the region. The ring's plane and the local check
//      take their samples by the same rule. The generator then sees, in B's input, scenery that moves with the scenery
//      (A's input only where A's own pair refilled it: after a turn from rest A's remnant is still there).
//   5. Restore (each generated frame at t, before HUD Guard's compose): every pixel of both frames' regions where A and B
//      agree within moveCodes in every channel (markDriftCodes only where HUD Guard's plan holds the mark's soft-edge
//      zone or core in both frames: its level can change between A and B; review 1 S2) gets A + t (B - A), taken from
//      the two frames being shown: a still mark comes back whole, a moving background stays generated. HUD Guard's
//      compose then writes what it writes as before.
//   6. The mark's core across the pair (review 1 S2 / S3): when A's region is known and fewer than half of the core
//      pixels of both regions (seed and enclosed) would come back by that test (a level drift beyond the tolerance, or
//      no mark at all: HUD Guard's false positive on moving scenery), the refill is not applied: B's input stays as HUD
//      Guard (and the soft-edge rule) made it, this slot's region keeps only its core and zone bits (the next pair finds
//      no hole in A's region, so A's input is never a source, and judges its own core against this one), the restore
//      writes nothing, and the record says so (bit 16, evidence flag 4096, aimCoreLost); a drift that lasts keeps every
//      input as HUD Guard made it. NOT a guarantee that nothing of the mark is lost (re-check 1 N2): mark pixels that
//      HUD Guard's plan does not hold as Zone / MarkCore are restored only within moveCodes, joined pixels are never core,
//      and the test counts only the seed and enclosed pixels (often the zoned ring); a white core whose level keeps
//      changing by more than moveCodes can then be refilled and not restored (the reviewer's replica: 4156 white-core
//      pixel-frames missing against 3597 with HUD Guard alone, 44 generated frames). Open; the refill is off by default.
// OFF BY DEFAULT since re-check 1 (N1, 3 Dec 2026, the coordinator's decision for Package 19): a scene-level change of
// 25 codes or more while aiming (a muzzle flash, an exposure step) inflated the region, and after the M1 source rule most
// of it got the smooth fill: on the reviewer's replica worse than HUD Guard alone. The refill is created only with the
// test line VEYRA_TEST_RP_HUD_REFILL=1 (environment or slipstream.ini); VEYRA_TEST_RP_LEGACY_HUD_REFILL = 1 (or
// PACKAGE18 = 1) keeps it off even with the line (pushHudAimEnabled). The soft-edge rule stays on by default.
// Luma codes: 0..1023 integers from the frame's own encoding, computed the same way on the CPU and the GPU (10-bit PQ:
// BT.2020 weights; 8-bit sRGB: BT.709 weights, scaled to 10 bits), so the motion search finds the same d on both.
// Formats: R10G10B10A2 (HDR10) and R8G8B8A8 (SDR) words only; the FP16 output keeps HUD Guard's own fill.
#include "veyra/pipeline/PushHudGuard.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace veyra::pipeline {

inline constexpr std::uint32_t kPushHudAimWindow = 128;    // HUD Guard's aim window (kPushHudGuardAim), at the exact centre
inline constexpr std::uint32_t kPushHudAimPixels = kPushHudAimWindow * kPushHudAimWindow;
inline constexpr std::uint32_t kPushHudAimCoarse = 4;      // the motion search's coarse scale
inline constexpr std::uint32_t kPushHudAimRegion = 192;    // coarse region side in coarse px (768 px around the centre)
inline constexpr std::uint32_t kPushHudAimInvalid = 0xffffu;   // a coarse pixel whose 4 x 4 block leaves the picture
inline constexpr int kPushHudAimSearch = 80;               // coarse candidates: +-80 coarse px (+-320 px) in steps of 2
inline constexpr int kPushHudAimRefine = 3;                // full-resolution candidates: +-3 px around the coarse result x 4
inline constexpr std::uint32_t kPushHudAimCoarseSide = std::uint32_t(kPushHudAimSearch) + 1;   // 81 x 81 coarse candidates
inline constexpr std::uint32_t kPushHudAimFineSide = 2u * std::uint32_t(kPushHudAimRefine) + 1u;   // 7 x 7 fine candidates
inline constexpr int kPushHudAimUniqueReach = 4;           // the unique-minimum test looks beyond +-4 coarse px (16 px) of the best
// The test line that creates the refill (off by default, re-check 1 N1), and the rule: only with the line and without the
// rollback.
inline constexpr const char* kPushHudAimTestLine = "VEYRA_TEST_RP_HUD_REFILL";
constexpr bool pushHudAimEnabled(bool testLine, bool legacy) { return testLine && !legacy; }

struct PushHudAimParams {
    std::uint32_t closeReach = 16;     // a composed pixel with seed pixels within this many px left, right, up and down is enclosed
    std::uint32_t reach = 8;           // px around the seed (square) where a pixel that does not move with the background joins
    std::uint32_t margin = 2;          // the region grown by this (round) ...
    std::uint32_t marginReach = 40;    // ... where the pixel lies within this many px of the aim point (each axis): the crosshair
    std::uint32_t mismatchCodes = 24;  // ... |luma B(x) - luma A(x - d)| above this (luma codes)
    std::uint32_t moveCodes = 24;      // restore: A and B agree when every channel differs by at most this (10-bit codes; 8-bit: / 4)
    std::uint32_t markDriftCodes = 64; // ... where HUD Guard's plan holds the mark's soft-edge zone or core in both frames
                                       // (kPushHudAimZone): RTX Video HDR runs before the generator and gives the mark a
                                       // scene-dependent level (measured on the owner's crops: -51 and +30 codes between
                                       // A and B on the white core); never on other pixels (review 1 S2)
    std::uint32_t coreMin = 8;         // core pixels in both regions needed before the pair's core test may refuse (step 6)
    std::uint32_t ringInner = 10, ringOuter = 18;     // coarse annulus (40-72 px)
    std::uint32_t fineInner = 40, fineOuter = 72;     // full-resolution annulus (every 2nd px each way)
    std::uint32_t minValidMille = 500; // a candidate counts with at least this share (per mille) of its annulus inside the picture
    std::uint32_t minTexture = 4;      // mean |gradient| of the annulus in A, luma codes: below it d is not trusted
    std::uint32_t fillReach = 48;      // px the fallback fill looks for a pixel outside the region
};

// Region bits of an aim-window pixel (R8; the region pass writes them, the fill and restore passes read them; the next
// real frame reads them as A's).
inline constexpr std::uint32_t kPushHudAimHole = 1,      // refilled
                               kPushHudAimCore = 2,      // the mark's own: the seed or a composed pixel it encloses
                               kPushHudAimRing = 4,      // 3 px outside the region: where the fill's brightness plane is fitted
                               kPushHudAimSeed = 8,      // HUD Guard rebuilt it
                               kPushHudAimZone = 16;     // HUD Guard's plan holds the mark's soft-edge zone or core here

// Luma codes 0..1023 of a pixel word (integers: the GPU computes the same from the channel codes).
constexpr std::uint32_t pushHudAimLumaCode(std::uint32_t word, bool tenBit) {
    if (tenBit) return ((word & 1023u) * 2627u + ((word >> 10) & 1023u) * 6780u + ((word >> 20) & 1023u) * 593u + 5000u) / 10000u;
    const std::uint32_t y8 = ((word & 255u) * 2126u + ((word >> 8) & 255u) * 7152u + ((word >> 16) & 255u) * 722u + 5000u) / 10000u;
    return (y8 * 1023u + 127u) / 255u;
}
// The colour channels of two words differ (alpha is not looked at).
constexpr bool pushHudAimDiffers(std::uint32_t x, std::uint32_t y, bool tenBit) { return ((x ^ y) & (tenBit ? 0x3fffffffu : 0x00ffffffu)) != 0; }
// Every channel of two words within `codes` (10-bit codes; 8-bit words: codes / 4).
constexpr bool pushHudAimAgree(std::uint32_t x, std::uint32_t y, bool tenBit, std::uint32_t codes) {
    const std::uint32_t bits = tenBit ? 10u : 8u, mask = (1u << bits) - 1u, limit = tenBit ? codes : codes / 4u;
    for (std::uint32_t c = 0; c < 3; ++c) {
        const std::uint32_t a = (x >> (c * bits)) & mask, b = (y >> (c * bits)) & mask;
        if ((a > b ? a - b : b - a) > limit) return false;
    }
    return true;
}
// Round dilation of a window bit plane by r px: offsets with dx^2 + dy^2 <= r^2 + r (bits outside the window are clear).
inline std::vector<std::uint8_t> pushHudAimDilateRound(const std::vector<std::uint8_t>& in, std::uint32_t r) {
    const int n = int(kPushHudAimWindow), rr = int(r);
    std::vector<std::uint8_t> out(in.size(), 0);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            std::uint8_t v = 0;
            for (int dy = -rr; dy <= rr && !v; ++dy)
                for (int dx = -rr; dx <= rr && !v; ++dx) {
                    if (dx * dx + dy * dy > rr * rr + rr) continue;
                    const int qx = x + dx, qy = y + dy;
                    if (qx >= 0 && qy >= 0 && qx < n && qy < n) v = in[std::size_t(qy * n + qx)] ? 1 : 0;
                }
            out[std::size_t(y * n + x)] = v;
        }
    return out;
}
// Square dilation of a window bit plane by r px (bits outside the window count as clear).
inline std::vector<std::uint8_t> pushHudAimDilate(const std::vector<std::uint8_t>& in, std::uint32_t r) {
    const int n = int(kPushHudAimWindow), rr = int(r);
    std::vector<std::uint8_t> row(in.size(), 0), out(in.size(), 0);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            std::uint8_t v = 0;
            for (int k = std::max(0, x - rr); k <= std::min(n - 1, x + rr) && !v; ++k) v = in[std::size_t(y * n + k)] ? 1 : 0;
            row[std::size_t(y * n + x)] = v;
        }
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            std::uint8_t v = 0;
            for (int k = std::max(0, y - rr); k <= std::min(n - 1, y + rr) && !v; ++k) v = row[std::size_t(k * n + x)];
            out[std::size_t(y * n + x)] = v;
        }
    return out;
}
// The pixels HUD Guard composes that the seed encloses: a seed pixel within closeReach px in each of the four directions
// (window planes, 1 = yes; the seed itself is not in the result).
inline std::vector<std::uint8_t> pushHudAimEnclosed(const std::vector<std::uint8_t>& seed, const std::vector<std::uint8_t>& composed, const PushHudAimParams& p) {
    const int n = int(kPushHudAimWindow), reach = int(p.closeReach);
    std::vector<std::uint8_t> out(seed.size(), 0);
    const auto at = [&](int x, int y) { return x >= 0 && y >= 0 && x < n && y < n && seed[std::size_t(y * n + x)] != 0; };
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const std::size_t i = std::size_t(y * n + x);
            if (seed[i] || !composed[i]) continue;
            bool l = false, r = false, u = false, d = false;
            for (int k = 1; k <= reach && !(l && r && u && d); ++k) {
                l = l || at(x - k, y); r = r || at(x + k, y); u = u || at(x, y - k); d = d || at(x, y + k);
            }
            out[i] = std::uint8_t((l && r && u && d) ? 1 : 0);
        }
    return out;
}
// The coarse minimum is unique (review 1 S5): no candidate beyond kPushHudAimUniqueReach coarse px of the best, or the
// best of those costs clearly more (both refined by +-1 coarse px; strictly: equal zero costs, a periodic surround matched
// exactly, are not unique).
constexpr bool pushHudAimUnique(std::uint32_t best, bool secondValid, std::uint32_t second) { return !secondValid || 10u * best < 9u * second; }
// d is trusted: texture in the annulus, and it explains the annulus clearly better than no motion (or is at most 2 px).
inline bool pushHudAimTrusted(std::uint32_t texture, std::uint32_t cost, std::uint32_t still, bool stillValid, int dx, int dy, const PushHudAimParams& p) {
    if (texture < p.minTexture) return false;
    if (std::max(std::abs(dx), std::abs(dy)) <= 2) return true;
    return stillValid && 5u * cost <= 4u * still;
}
// The region bits from the seed plane and the plane of pixels that join it (both window planes, 1 = yes): the hole (their
// union grown by margin near the aim point), the ring 3 px around it, and the core (the seed and `enclosed`, when given).
inline std::vector<std::uint8_t> pushHudAimRegionBits(const std::vector<std::uint8_t>& seed, const std::vector<std::uint8_t>& joined, const PushHudAimParams& p,
                                                      const std::vector<std::uint8_t>* enclosed = nullptr, const std::vector<std::uint8_t>* zone = nullptr) {
    std::vector<std::uint8_t> core(seed.size(), 0);
    for (std::size_t i = 0; i < core.size(); ++i) core[i] = std::uint8_t((seed[i] || joined[i]) ? 1 : 0);
    const auto grown = pushHudAimDilateRound(core, p.margin);
    std::vector<std::uint8_t> hole(seed.size(), 0);
    const int half = int(kPushHudAimWindow / 2), lim = int(p.marginReach);
    for (int y = 0; y < int(kPushHudAimWindow); ++y)
        for (int x = 0; x < int(kPushHudAimWindow); ++x) {
            const std::size_t i = std::size_t(y) * kPushHudAimWindow + std::size_t(x);
            const bool nearAim = std::abs(x - half) <= lim && std::abs(y - half) <= lim;
            hole[i] = std::uint8_t((core[i] || (nearAim && grown[i])) ? 1 : 0);
        }
    const auto ring = pushHudAimDilate(hole, 3);
    std::vector<std::uint8_t> bits(seed.size(), 0);
    for (std::size_t i = 0; i < bits.size(); ++i)
        bits[i] = std::uint8_t((hole[i] ? kPushHudAimHole : 0u) | ((ring[i] && !hole[i]) ? kPushHudAimRing : 0u) | (seed[i] ? kPushHudAimSeed : 0u) |
                               ((seed[i] || (enclosed && (*enclosed)[i])) ? kPushHudAimCore : 0u) | ((zone && (*zone)[i]) ? kPushHudAimZone : 0u));
    return bits;
}
// A round half away from zero of t * d as both sides compute it (float).
inline int pushHudAimShift(float t, int d) {
    const float v = t * float(d);
    return int(v >= 0 ? std::floor(v + 0.5f) : -std::floor(-v + 0.5f));
}
// A motion candidate and the order of the search (the GPU reduces with the same comparator: a total order, so the
// reduction's grouping does not change the result).
// mean: the candidate's mean difference B - A over its samples, luma codes (the level change it takes out; re-check 1 N1).
struct PushHudAimCost { bool valid = false; std::uint32_t cost = 0, share = 0; int dx = 0, dy = 0; int mean = 0; };
inline PushHudAimCost pushHudAimBetter(const PushHudAimCost& x, const PushHudAimCost& y) {
    if (!y.valid) return x;
    if (!x.valid) return y;
    if (y.cost != x.cost) return y.cost < x.cost ? y : x;
    const int mx = std::abs(x.dx) + std::abs(x.dy), my = std::abs(y.dx) + std::abs(y.dy);
    if (mx != my) return my < mx ? y : x;
    if (y.dy != x.dy) return y.dy < x.dy ? y : x;
    return y.dx < x.dx ? y : x;
}
// The mean of `valid` differences summing to `diff`, rounded half away from zero (integers on both sides).
constexpr std::int32_t pushHudAimMeanCode(std::int32_t diff, std::uint32_t valid) {
    if (valid == 0) return 0;
    const std::int32_t n = std::int32_t(valid);
    return diff >= 0 ? (diff + n / 2) / n : -((-diff + n / 2) / n);
}
// The cost of a candidate from its sum of absolute differences over `valid` of `total` samples (integers on both sides).
inline PushHudAimCost pushHudAimCostOf(std::uint32_t sum, std::uint32_t valid, std::uint32_t total, int dx, int dy, const PushHudAimParams& p) {
    PushHudAimCost r;
    r.dx = dx; r.dy = dy;
    r.valid = total > 0 && valid > 0 && valid * 1000u >= p.minValidMille * total;
    if (r.valid) { r.cost = sum * 64u / valid; r.share = valid * 1000u / total; }
    return r;
}

// The CPU reference. Frames are pixel words (pushHudGuardPack / Unpack), w x h, one format (tenBit = R10G10B10A2 PQ);
// region planes are window-sized (kPushHudAimPixels).
class PushHudAimReference {
public:
    // checkFailed: the search trusted d, the local check around the region did not (regionChecked).
    // unique: the coarse minimum passed pushHudAimUnique (first, second: the costs it compared; second 0xffffffff = none).
    struct Motion {
        bool found = false, confident = false, checkFailed = false, unique = true;
        int dx = 0, dy = 0;
        std::uint32_t texture = 0, share = 0, cost = 0, still = 0, first = 0, second = 0xffffffffu;
        int level = 0;   // the pair's level change B - A at d (the best candidate's mean), taken out of the join test (re-check 1 N1)
    };
    struct Fill { std::uint32_t written = 0, moved = 0; };
    PushHudAimReference(std::uint32_t w, std::uint32_t h, bool tenBit, PushHudAimParams p = {}) : w_(w), h_(h), ten_(tenBit), p_(p) {
        wx_ = int(w_ / 2) - int(kPushHudAimWindow / 2);
        wy_ = int(h_ / 2) - int(kPushHudAimWindow / 2);
    }
    const PushHudAimParams& params() const { return p_; }
    int windowX() const { return wx_; }
    int windowY() const { return wy_; }

    // ---- 1. The seed of B's region: b = B, cleaned = HUD Guard's output for B (its pre-clean). ----
    std::vector<std::uint8_t> seed(const std::vector<std::uint32_t>& b, const std::vector<std::uint32_t>& cleaned) const {
        std::vector<std::uint8_t> s(kPushHudAimPixels, 0);
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                const int px = wx_ + int(x), py = wy_ + int(y);
                if (!inside(px, py)) continue;
                const std::size_t i = std::size_t(py) * w_ + std::size_t(px);
                s[std::size_t(y) * kPushHudAimWindow + x] = std::uint8_t(pushHudAimDiffers(b[i], cleaned[i], ten_) ? 1 : 0);
            }
        return s;
    }
    // ---- 3. B's region: the seed and every pixel within reach of it that does not move with the background. regionA:
    // A's region (the frame before's; all clear when unknown). ----
    // composed: whole-picture plane from HUD Guard's plan: bit 0 the pixel is composed (protected or zone), bit 1 the plan
    // holds the mark's soft-edge zone or core there (kPushHudPlanZone | kPushHudPlanMarkCore: the region's kPushHudAimZone).
    std::vector<std::uint8_t> region(const std::vector<std::uint8_t>& seedB, const std::vector<std::uint8_t>& composed, const std::vector<std::uint32_t>& a,
                                     const std::vector<std::uint32_t>& b, const std::vector<std::uint8_t>& regionA, const Motion& m) const {
        std::vector<std::uint8_t> joined(kPushHudAimPixels, 0), comp(kPushHudAimPixels, 0), zone(kPushHudAimPixels, 0);
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                const int px = wx_ + int(x), py = wy_ + int(y);
                if (!inside(px, py)) continue;
                const std::uint8_t c = composed[std::size_t(py) * w_ + std::size_t(px)];
                comp[std::size_t(y) * kPushHudAimWindow + x] = std::uint8_t((c & 1u) ? 1 : 0);
                zone[std::size_t(y) * kPushHudAimWindow + x] = std::uint8_t((c & 2u) ? 1 : 0);
            }
        const auto enclosed = pushHudAimEnclosed(seedB, comp, p_);
        joined = enclosed;
        if (m.confident) {
            const auto nearSeed = pushHudAimDilate(seedB, p_.reach);   // (not "near": a macro in Windows headers)
            for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
                for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                    const std::size_t k = std::size_t(y) * kPushHudAimWindow + x;
                    if (!nearSeed[k] || seedB[k]) continue;
                    const int px = wx_ + int(x), py = wy_ + int(y), sx = px - m.dx, sy = py - m.dy;
                    if (!inside(px, py) || !inside(sx, sy) || holeAt(regionA, sx, sy)) continue;
                    // Re-check 1 N1: the pair's level change at d (m.level) taken out first, so a flash or an exposure step
                    // does not join every pixel near the seed.
                    const int mismatch = int(code(b, px, py)) - int(code(a, sx, sy)) - m.level;
                    if (std::abs(mismatch) > int(p_.mismatchCodes)) joined[k] = 1;
                }
        }
        return pushHudAimRegionBits(seedB, joined, p_, &enclosed, &zone);
    }
    // ---- 3b. The local check of d (what the product runs): with a trusted d the brightness plane is fitted over the
    // region's ring, and at least half of the ring's samples must then match A's input moved by d within mismatchCodes
    // (luma codes, after the plane). Otherwise d is not used for this pair (m.confident cleared, m.checkFailed set) and
    // the region is built again without it. Measured on the owner's crops: a wrong d (the offline search could not see
    // the true one) matched 3 % of its ring and filled the region with a block of other scenery; every d that the
    // pictures confirm matched 56-100 %. ----
    std::vector<std::uint8_t> regionChecked(const std::vector<std::uint8_t>& seedB, const std::vector<std::uint8_t>& composed, const std::vector<std::uint32_t>& a,
                                            const std::vector<std::uint32_t>& b, const std::vector<std::uint8_t>& regionA, Motion& m,
                                            const std::vector<std::uint32_t>* aIn = nullptr) const {
        auto r = region(seedB, composed, a, b, regionA, m);
        if (!m.confident || !any(r) || localCheck(b, a, -m.dx, -m.dy, r, regionA, aIn)) return r;   // no seed: nothing runs
        m.confident = false;
        m.checkFailed = true;
        return region(seedB, composed, a, b, regionA, m);
    }
    static bool any(const std::vector<std::uint8_t>& region) {
        return std::any_of(region.begin(), region.end(), [](std::uint8_t v) { return (v & kPushHudAimHole) != 0; });
    }

    // ---- 2. Motion A -> B. Nothing without a seed in B or on a reset pair (no A of the same shot). ----
    Motion estimate(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool active, bool reset = false) const {
        Motion m;
        if (!active || reset) return m;
        const auto ca = coarse(a), cb = coarse(b);
        PushHudAimCost bestC;
        std::vector<PushHudAimCost> all;
        all.reserve(std::size_t(kPushHudAimCoarseSide) * kPushHudAimCoarseSide);
        for (int dy = -kPushHudAimSearch; dy <= kPushHudAimSearch; dy += 2)
            for (int dx = -kPushHudAimSearch; dx <= kPushHudAimSearch; dx += 2) {
                all.push_back(coarseCost(ca, cb, dx, dy));
                bestC = pushHudAimBetter(bestC, all.back());
            }
        if (!bestC.valid) return m;
        PushHudAimCost fine1 = bestC;
        for (int dy = bestC.dy - 1; dy <= bestC.dy + 1; ++dy)
            for (int dx = bestC.dx - 1; dx <= bestC.dx + 1; ++dx)
                if (dx != bestC.dx || dy != bestC.dy) fine1 = pushHudAimBetter(fine1, coarseCost(ca, cb, dx, dy));
        // The unique-minimum test (review 1 S5) on equally refined costs: the best refined by +-1 coarse px (fine1) against
        // the cheapest grid candidate beyond kPushHudAimUniqueReach coarse px of the grid's best (the first in the
        // search's order among equal costs), refined the same way. (Unrefined, the 8 px grid's quantization made the
        // true minimum of a fine texture look no better than a far one.)
        m.first = fine1.cost;
        const PushHudAimCost* second = nullptr;
        for (const auto& c : all)
            if (c.valid && std::max(std::abs(c.dx - bestC.dx), std::abs(c.dy - bestC.dy)) > kPushHudAimUniqueReach && (!second || c.cost < second->cost)) second = &c;
        if (second) {
            m.second = second->cost;
            for (int dy = second->dy - 1; dy <= second->dy + 1; ++dy)
                for (int dx = second->dx - 1; dx <= second->dx + 1; ++dx) {
                    if (dx == second->dx && dy == second->dy) continue;
                    const auto c = coarseCost(ca, cb, dx, dy);
                    if (c.valid) m.second = std::min(m.second, c.cost);
                }
        }
        m.unique = pushHudAimUnique(m.first, m.second != 0xffffffffu, m.second);
        PushHudAimCost bestF;
        const int cx = int(kPushHudAimCoarse) * fine1.dx, cy = int(kPushHudAimCoarse) * fine1.dy;
        for (int dy = cy - kPushHudAimRefine; dy <= cy + kPushHudAimRefine; ++dy)
            for (int dx = cx - kPushHudAimRefine; dx <= cx + kPushHudAimRefine; ++dx) bestF = pushHudAimBetter(bestF, fineCost(a, b, dx, dy));
        if (!bestF.valid) return m;
        // The unmoved alternative is the picture left as it was, level included (plain absolute differences): a level
        // change between A and B is not explained by no motion. (Measured on the owner's crops: with a zero-mean
        // alternative a group whose level fell by about 30 codes lost the trust its moved fill had earned.)
        const PushHudAimCost still = fineCost(a, b, 0, 0, false);
        m.found = true; m.dx = bestF.dx; m.dy = bestF.dy; m.share = bestF.share; m.cost = bestF.cost; m.still = still.valid ? still.cost : 0u;
        m.level = bestF.mean;
        m.texture = texture(a);
        m.confident = pushHudAimTrusted(m.texture, m.cost, m.still, still.valid, m.dx, m.dy, p_) && m.unique;
        return m;
    }

    // ---- 4. Fill B's region in bIn (HUD Guard's output for B). regionA: A's region (the frame before's, empty when it had
    // no seed; pass regionB or an empty plane when it is not known: B's region stands in either way). aIn: A's input as the
    // generator holds it (the frame before ran the refill), or null: used only inside A's hole (usable / source). ----
    Fill fill(std::vector<std::uint32_t>& bIn, const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b,
              const std::vector<std::uint8_t>& regionB, const std::vector<std::uint8_t>& regionA, const Motion& m,
              const std::vector<std::uint32_t>* aIn = nullptr) const {
        Fill r;
        const auto offset = ringOffset(b, a, -m.dx, -m.dy, regionB, regionA, aIn);
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                const std::uint32_t bits = regionB[y * kPushHudAimWindow + x];
                if (!(bits & kPushHudAimHole)) continue;
                const int px = wx_ + int(x), py = wy_ + int(y);
                if (!inside(px, py)) continue;
                std::uint32_t word = 0;
                bool done = false;
                if (m.confident && offset.valid) {
                    const int sx = px - m.dx, sy = py - m.dy;
                    if (inside(sx, sy) && usable(aIn, regionA, regionB, sx, sy)) {
                        word = shifted(source(a, aIn, regionA, sx, sy), offset, int(x), int(y)); done = true; ++r.moved;
                    }
                }
                if (!done) done = smooth(b, regionB, px, py, word);
                if (!done) continue;
                const std::size_t i = std::size_t(py) * w_ + std::size_t(px);
                bIn[i] = word;
                ++r.written;
            }
        return r;
    }

    // ---- 6. The mark's core across the pair (step 6 above): the core pixels of both regions and how many of them the
    // restore would bring back. lost(): the refill is not applied to this pair (B's input stays as HUD Guard made it,
    // this slot's region is cleared, nothing is restored). Nothing to judge without A's region (regionA all clear). ----
    struct CoreAgreement {
        std::uint32_t n = 0, ok = 0, min = 8;
        bool lost() const { return n >= min && 2u * ok < n; }
    };
    CoreAgreement coreAgreement(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, const std::vector<std::uint8_t>& regionA,
                                const std::vector<std::uint8_t>& regionB) const {
        CoreAgreement c;
        c.min = p_.coreMin;
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                const std::size_t k = std::size_t(y) * kPushHudAimWindow + x;
                if (!(regionA[k] & kPushHudAimCore) || !(regionB[k] & kPushHudAimCore)) continue;
                const int px = wx_ + int(x), py = wy_ + int(y);
                if (!inside(px, py)) continue;
                const std::size_t i = std::size_t(py) * w_ + std::size_t(px);
                ++c.n;
                c.ok += pushHudAimAgree(a[i], b[i], ten_, codesAt(regionA[k], regionB[k])) ? 1u : 0u;
            }
        return c;
    }
    // What the product does with it (the fill pass): a lost core clears B's region but its core and zone bits (fill and
    // restore then write nothing; the next pair finds no hole in A's region, so A's input, which HUD Guard alone made,
    // is never a source, and it still judges its own core against this one: a drift that lasts keeps both inputs as HUD
    // Guard made them, pair after pair) and returns true.
    bool dropIfCoreLost(std::vector<std::uint8_t>& regionB, const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b,
                        const std::vector<std::uint8_t>& regionA) const {
        if (!coreAgreement(a, b, regionA, regionB).lost()) return false;
        for (auto& v : regionB) v = std::uint8_t(v & (kPushHudAimCore | kPushHudAimZone));
        return true;
    }
    // The restore's tolerance at a pixel of both regions (review 1 S2: markDriftCodes only on the plan's zone / mark core
    // in both frames).
    std::uint32_t codesAt(std::uint8_t bitsA, std::uint8_t bitsB) const {
        return ((bitsA & kPushHudAimZone) && (bitsB & kPushHudAimZone)) ? p_.markDriftCodes : p_.moveCodes;
    }

    // ---- 5. Restore in a generated frame at t: every pixel of both regions where A and B agree (codesAt: within
    // markDriftCodes on the plan's zone / mark core in both frames, elsewhere within moveCodes). Not after a pair whose
    // core was lost (coreAgreement). ----
    std::uint32_t restore(std::vector<std::uint32_t>& gen, const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b,
                          const std::vector<std::uint8_t>& regionA, const std::vector<std::uint8_t>& regionB, float t) const {
        std::uint32_t written = 0;
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                const std::size_t k = std::size_t(y) * kPushHudAimWindow + x;
                if (!(regionA[k] & kPushHudAimHole) || !(regionB[k] & kPushHudAimHole)) continue;
                const int px = wx_ + int(x), py = wy_ + int(y);
                if (!inside(px, py)) continue;
                const std::size_t i = std::size_t(py) * w_ + std::size_t(px);
                if (!pushHudAimAgree(a[i], b[i], ten_, codesAt(regionA[k], regionB[k]))) continue;
                gen[i] = lerpWord(a[i], b[i], t);
                ++written;
            }
        return written;
    }

private:
    // Per channel in codes: the brightness the moved fill is corrected by, a plane over the window (its value at the ring's
    // centre, its slopes per px; u, v = window x, y - 64).
    struct Offset { bool valid = false; float mean[3] = {}, gx[3] = {}, gy[3] = {}; float mx = 0, my = 0; };
    int channelMax() const { return ten_ ? 1023 : 255; }
    std::array<int, 3> channels(std::uint32_t w) const {
        if (ten_) return {int(w & 1023u), int((w >> 10) & 1023u), int((w >> 20) & 1023u)};
        return {int(w & 255u), int((w >> 8) & 255u), int((w >> 16) & 255u)};
    }
    std::uint32_t withChannels(std::uint32_t w, const std::array<int, 3>& c) const {
        if (ten_) return (w & 0xc0000000u) | std::uint32_t(c[0]) | (std::uint32_t(c[1]) << 10) | (std::uint32_t(c[2]) << 20);
        return (w & 0xff000000u) | std::uint32_t(c[0]) | (std::uint32_t(c[1]) << 8) | (std::uint32_t(c[2]) << 16);
    }
    bool inside(int x, int y) const { return x >= 0 && y >= 0 && x < int(w_) && y < int(h_); }
    bool inWindow(int px, int py) const { return px >= wx_ && py >= wy_ && px < wx_ + int(kPushHudAimWindow) && py < wy_ + int(kPushHudAimWindow); }
    // Review 1 M1 (3 Dec 2026): A's input is a clean source only where A's own refill wrote it (A's hole, with aIn known).
    // Elsewhere A's pixel counts only outside both regions: B's region stands in for A's mark, which sits at the same place
    // on screen. (Before: anywhere in the window once aIn was known, so a pair whose A was pre-cleaned without a seed, A's
    // region empty, copied A's whole crosshair into B's input along d.)
    bool refilledSource(const std::vector<std::uint32_t>* aIn, const std::vector<std::uint8_t>& regionA, int x, int y) const {
        return aIn && inWindow(x, y) && holeAt(regionA, x, y);
    }
    bool usable(const std::vector<std::uint32_t>* aIn, const std::vector<std::uint8_t>& regionA, const std::vector<std::uint8_t>& regionB, int x, int y) const {
        return refilledSource(aIn, regionA, x, y) || (!holeAt(regionA, x, y) && !holeAt(regionB, x, y));
    }
    // The sample of A at (x, y): A's refilled input in A's hole when it is known, else A.
    std::uint32_t source(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>* aIn, const std::vector<std::uint8_t>& regionA, int x, int y) const {
        const std::size_t i = std::size_t(y) * w_ + std::size_t(x);
        return refilledSource(aIn, regionA, x, y) ? (*aIn)[i] : a[i];
    }
    bool holeAt(const std::vector<std::uint8_t>& region, int px, int py) const {
        const int x = px - wx_, y = py - wy_;
        if (x < 0 || y < 0 || x >= int(kPushHudAimWindow) || y >= int(kPushHudAimWindow)) return false;
        return (region[std::size_t(y) * kPushHudAimWindow + std::size_t(x)] & kPushHudAimHole) != 0;
    }
    std::uint32_t code(const std::vector<std::uint32_t>& f, int x, int y) const { return pushHudAimLumaCode(f[std::size_t(y) * w_ + std::size_t(x)], ten_); }
    // The plane of target(x) - source(x + (sx, sy)) per channel, fitted by least squares over the ring bits where the
    // source place is inside the picture and in neither region (A's input counts where it is known). Integer sums in
    // window coordinates centred on 64 and the same float formulas as the GPU; the slopes are damped (4 px^2 per sample
    // added to the spread), so a ring too narrow to show a slope gives about the constant mean. Measured on the owner's
    // crops (group 08 of the newest set): a constant offset left a faint outline where the brightness drifts across the
    // region; the plane removes most of it. Invalid with fewer than 8 samples.
    Offset ringOffset(const std::vector<std::uint32_t>& target, const std::vector<std::uint32_t>& a, int sx, int sy,
                      const std::vector<std::uint8_t>& regionB, const std::vector<std::uint8_t>& regionA, const std::vector<std::uint32_t>* aIn) const {
        Offset o;
        std::int32_t n = 0, su = 0, sv = 0, suu = 0, suv = 0, svv = 0, sd[3] = {}, sud[3] = {}, svd[3] = {};
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                if (!(regionB[y * kPushHudAimWindow + x] & kPushHudAimRing)) continue;
                const int px = wx_ + int(x), py = wy_ + int(y), qx = px + sx, qy = py + sy;
                if (!inside(px, py) || !inside(qx, qy)) continue;
                if (!usable(aIn, regionA, regionB, qx, qy)) continue;
                const auto t = channels(target[std::size_t(py) * w_ + std::size_t(px)]);
                const auto s = channels(source(a, aIn, regionA, qx, qy));
                const std::int32_t u = std::int32_t(x) - 64, v = std::int32_t(y) - 64;
                ++n; su += u; sv += v; suu += u * u; suv += u * v; svv += v * v;
                for (std::size_t c = 0; c < 3; ++c) { const std::int32_t d = t[c] - s[c]; sd[c] += d; sud[c] += u * d; svd[c] += v * d; }
            }
        if (n < 8) return o;
        const float fn = float(n);
        o.mx = float(su) / fn; o.my = float(sv) / fn;
        const float cxx = float(suu) - float(su) * o.mx + 4.0f * fn, cyy = float(svv) - float(sv) * o.my + 4.0f * fn, cxy = float(suv) - float(su) * o.my;
        const float det = cxx * cyy - cxy * cxy;
        for (std::size_t c = 0; c < 3; ++c) {
            o.mean[c] = float(sd[c]) / fn;
            const float bx = float(sud[c]) - float(su) * o.mean[c], by = float(svd[c]) - float(sv) * o.mean[c];
            o.gx[c] = det > 0.0f ? (cyy * bx - cxy * by) / det : 0.0f;
            o.gy[c] = det > 0.0f ? (cxx * by - cxy * bx) / det : 0.0f;
        }
        o.valid = true;
        return o;
    }
    // The plane's luma at window pixel (x, y), in luma codes (10-bit scale; the weights of pushHudAimLumaCode).
    float planeLuma(const Offset& o, int x, int y) const {
        const float du = float(x - 64) - o.mx, dv = float(y - 64) - o.my;
        float c[3] = {};
        for (std::size_t k = 0; k < 3; ++k) c[k] = o.mean[k] + o.gx[k] * du + o.gy[k] * dv;
        if (ten_) return 0.2627f * c[0] + 0.678f * c[1] + 0.0593f * c[2];
        return (0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]) * (1023.0f / 255.0f);
    }
    // The local check (regionChecked): the ring's samples, as ringOffset takes them, that match within mismatchCodes.
    bool localCheck(const std::vector<std::uint32_t>& target, const std::vector<std::uint32_t>& a, int sx, int sy,
                    const std::vector<std::uint8_t>& regionB, const std::vector<std::uint8_t>& regionA, const std::vector<std::uint32_t>* aIn) const {
        const auto o = ringOffset(target, a, sx, sy, regionB, regionA, aIn);
        if (!o.valid) return false;
        std::uint32_t n = 0, ok = 0;
        for (std::uint32_t y = 0; y < kPushHudAimWindow; ++y)
            for (std::uint32_t x = 0; x < kPushHudAimWindow; ++x) {
                if (!(regionB[y * kPushHudAimWindow + x] & kPushHudAimRing)) continue;
                const int px = wx_ + int(x), py = wy_ + int(y), qx = px + sx, qy = py + sy;
                if (!inside(px, py) || !inside(qx, qy)) continue;
                if (!usable(aIn, regionA, regionB, qx, qy)) continue;
                const float diff = float(std::int32_t(code(target, px, py)) - std::int32_t(pushHudAimLumaCode(source(a, aIn, regionA, qx, qy), ten_)));
                ++n;
                ok += std::fabs(diff - planeLuma(o, int(x), int(y))) <= float(p_.mismatchCodes) ? 1u : 0u;
            }
        return n > 0 && 2u * ok >= n;
    }
    // The moved sample corrected by the plane at window pixel (x, y).
    std::uint32_t shifted(std::uint32_t word, const Offset& o, int x, int y) const {
        auto c = channels(word);
        const float du = float(x - 64) - o.mx, dv = float(y - 64) - o.my;
        for (std::size_t k = 0; k < 3; ++k) {
            const float off = o.mean[k] + o.gx[k] * du + o.gy[k] * dv;
            c[k] = std::clamp(int(std::floor(float(c[k]) + off + 0.5f)), 0, channelMax());
        }
        return withChannels(word, c);
    }
    // 4 x 4 sums of luma codes in the coarse region (its origin: centre - 384, may lie outside: invalid blocks).
    std::vector<std::uint16_t> coarse(const std::vector<std::uint32_t>& f) const {
        std::vector<std::uint16_t> c(std::size_t(kPushHudAimRegion) * kPushHudAimRegion, std::uint16_t(kPushHudAimInvalid));
        const int ox = int(w_ / 2) - int(kPushHudAimRegion * kPushHudAimCoarse / 2), oy = int(h_ / 2) - int(kPushHudAimRegion * kPushHudAimCoarse / 2);
        for (std::uint32_t j = 0; j < kPushHudAimRegion; ++j)
            for (std::uint32_t i = 0; i < kPushHudAimRegion; ++i) {
                const int x0 = ox + int(i * kPushHudAimCoarse), y0 = oy + int(j * kPushHudAimCoarse);
                if (!inside(x0, y0) || !inside(x0 + 3, y0 + 3)) continue;
                std::uint32_t s = 0;
                for (int y = 0; y < 4; ++y)
                    for (int x = 0; x < 4; ++x) s += code(f, x0 + x, y0 + y);
                c[std::size_t(j) * kPushHudAimRegion + i] = std::uint16_t(s);
            }
        return c;
    }
    // The coarse and the full-resolution costs are zero-mean: the mean difference B - A over the candidate's samples
    // (pushHudAimMeanCode) is taken out before the absolute differences are summed, so a change of the whole picture's
    // level between A and B (RTX Video HDR, an exposure change; the owner's crops: up to about 50 codes) does not pull the
    // search to another place whose brightness happens to match. Two passes over the samples, integers on both sides.
    PushHudAimCost coarseCost(const std::vector<std::uint16_t>& ca, const std::vector<std::uint16_t>& cb, int dx, int dy) const {
        const int c = int(kPushHudAimRegion / 2), ro = int(p_.ringOuter), ri = int(p_.ringInner), n = int(kPushHudAimRegion);
        std::uint32_t total = 0, valid = 0, sum = 0;
        std::int32_t diff = 0;
        for (int phase = 0; phase < 2; ++phase) {
            const std::int32_t mean = phase == 0 ? 0 : pushHudAimMeanCode(diff, valid);
            for (int y = -ro; y < ro; ++y)
                for (int x = -ro; x < ro; ++x) {
                    // the coarse pixel's centre at (c + x + 0.5, c + y + 0.5): radius^2 x 4 = (2x + 1)^2 + (2y + 1)^2
                    const int r4 = (2 * x + 1) * (2 * x + 1) + (2 * y + 1) * (2 * y + 1);
                    if (r4 < 4 * ri * ri || r4 > 4 * ro * ro) continue;
                    if (phase == 0) ++total;
                    const int ax = c + x, ay = c + y, bx = ax + dx, by = ay + dy;
                    if (bx < 0 || by < 0 || bx >= n || by >= n) continue;
                    const std::uint32_t va = ca[std::size_t(ay) * kPushHudAimRegion + std::size_t(ax)], vb = cb[std::size_t(by) * kPushHudAimRegion + std::size_t(bx)];
                    if (va == kPushHudAimInvalid || vb == kPushHudAimInvalid) continue;
                    const std::int32_t d = std::int32_t(vb) - std::int32_t(va);
                    if (phase == 0) { ++valid; diff += d; }
                    else sum += std::uint32_t(std::abs(d - mean));
                }
        }
        return pushHudAimCostOf(sum, valid, total, dx, dy, p_);
    }
    // zeroMean false: plain absolute differences (the unmoved alternative of the trust test).
    PushHudAimCost fineCost(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, int dx, int dy, bool zeroMean = true) const {
        const int cx = int(w_ / 2), cy = int(h_ / 2), ro = int(p_.fineOuter), ri = int(p_.fineInner);
        std::uint32_t total = 0, valid = 0, sum = 0;
        std::int32_t diff = 0;
        for (int phase = 0; phase < 2; ++phase) {
            const std::int32_t mean = (phase == 0 || !zeroMean) ? 0 : pushHudAimMeanCode(diff, valid);
            for (int y = -ro; y <= ro; y += 2)
                for (int x = -ro; x <= ro; x += 2) {
                    const int r2 = x * x + y * y;
                    if (r2 < ri * ri || r2 > ro * ro) continue;
                    if (phase == 0) ++total;
                    const int ax = cx + x, ay = cy + y, bx = ax + dx, by = ay + dy;
                    if (!inside(ax, ay) || !inside(bx, by)) continue;
                    const std::int32_t d = std::int32_t(code(b, bx, by)) - std::int32_t(code(a, ax, ay));
                    if (phase == 0) { ++valid; diff += d; }
                    else sum += std::uint32_t(std::abs(d - mean));
                }
        }
        auto r = pushHudAimCostOf(sum, valid, total, dx, dy, p_);
        r.mean = zeroMean ? pushHudAimMeanCode(diff, valid) : 0;
        return r;
    }
    // Mean |gradient| of A over the fine annulus (luma codes): a flat surround gives no trustworthy d.
    std::uint32_t texture(const std::vector<std::uint32_t>& a) const {
        const int cx = int(w_ / 2), cy = int(h_ / 2), ro = int(p_.fineOuter), ri = int(p_.fineInner);
        std::uint32_t n = 0, s = 0;
        for (int y = -ro; y <= ro; y += 2)
            for (int x = -ro; x <= ro; x += 2) {
                const int r2 = x * x + y * y, ax = cx + x, ay = cy + y;
                if (r2 < ri * ri || r2 > ro * ro || !inside(ax, ay) || !inside(ax + 1, ay + 1)) continue;
                const std::uint32_t c0 = code(a, ax, ay), c1 = code(a, ax + 1, ay), c2 = code(a, ax, ay + 1);
                s += (c0 > c1 ? c0 - c1 : c1 - c0) + (c0 > c2 ? c0 - c2 : c2 - c0);
                ++n;
            }
        return n ? s / n : 0u;
    }
    // The smooth fill of a region pixel from f's pixels outside the region: 16 directions, the first such pixel in each,
    // weight 1 / distance.
    bool smooth(const std::vector<std::uint32_t>& f, const std::vector<std::uint8_t>& region, int px, int py, std::uint32_t& word) const {
        static constexpr int dirs[16][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1},
                                            {2, 1}, {-2, -1}, {2, -1}, {-2, 1}, {1, 2}, {-1, -2}, {1, -2}, {-1, 2}};
        float r = 0, g = 0, bl = 0, sum = 0;
        for (const auto& d : dirs) {
            const float step = std::sqrt(float(d[0] * d[0] + d[1] * d[1]));
            for (std::uint32_t k = 1; k <= p_.fillReach; ++k) {
                const int qx = px + d[0] * int(k), qy = py + d[1] * int(k);
                if (!inside(qx, qy)) break;
                if (holeAt(region, qx, qy)) continue;
                const auto c = pushHudGuardUnpack(f[std::size_t(qy) * w_ + std::size_t(qx)], ten_);
                const float wgt = 1.0f / (step * float(k));
                r += wgt * c.r; g += wgt * c.g; bl += wgt * c.b; sum += wgt;
                break;
            }
        }
        if (sum <= 0) return false;
        auto c = pushHudGuardUnpack(f[std::size_t(py) * w_ + std::size_t(px)], ten_);
        c.r = r / sum; c.g = g / sum; c.b = bl / sum;
        word = pushHudGuardPack(c, ten_);
        return true;
    }
    std::uint32_t lerpWord(std::uint32_t wa, std::uint32_t wb, float t) const {
        const auto ca = pushHudGuardUnpack(wa, ten_), cb = pushHudGuardUnpack(wb, ten_);
        return pushHudGuardPack({ca.r + t * (cb.r - ca.r), ca.g + t * (cb.g - ca.g), ca.b + t * (cb.b - ca.b), ca.a + t * (cb.a - ca.a)}, ten_);
    }

    std::uint32_t w_, h_;
    bool ten_;
    PushHudAimParams p_;
    int wx_ = 0, wy_ = 0;
};

}  // namespace veyra::pipeline
