// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Stream "s12-hud" (25 Nov 2026): HUD Guard, the part of Live HUD Lock that keeps a small still overlay (crosshair, hit
// marker, text, a minimap's ring) out of frame generation. Pure rules and the CPU reference the GPU passes
// (shaders/PushHudGuard*.hlsl, pipeline/PushHudGuardPass.h) are checked against on WARP; no D3D12 here.
//
// Why (docs/drafts/HUD_GUARD.md; research HUD_GHOSTING.md): an interpolator moves every pixel with the motion of its
// block. A crosshair a few pixels wide is far smaller than any block, so it takes the background's motion: in a frame at
// time t between real frames A and B it appears at c + t d (from A, weight 1 - t) and c - (1 - t) d (from B, weight t),
// where d is the background's shift per real frame, and not at its place c. At 3X (t = 1/3, 2/3) that is four faint
// copies around the sharp one of the real frame: the "five copies" seen in a circular pan; at 2X two (three in all).
// Live HUD Lock (PushHudLock) puts the opaque core back at c but cannot remove the copies: they lie on moving pixels.
//
// What the guard does, per real frame B (against the previous real frame A, past frames only, nothing waits):
//   1. change = |luma(B) - luma(A)| and contrast = largest |luma(B) - luma(4-neighbour of B)|, encoded (perceptual)
//      values, both rounded to 1/255 (R8G8_UNORM). Luma (BT.709 weights for SDR, BT.2020 for HDR10 PQ, review SHOULD 3),
//      not every channel: the capture card's 4:2:0 chroma mixes a thin overlay's colour with the moving picture.
//   2. state per pixel (R32_UINT, pushHudGuardPackCell): `run` = real frames in a row still (change <= still);
//      `nearby` = frames of that run with a moving pixel (change > move) within `reach` px along one of 4 axes while at least
//      surroundShare of the 80 x 80 px around changed by more than `still` (a camera turn, not one object passing a still
//      scene; counted above `still`, not `move`, review 2 SHOULD 2: protection then starts over texture of range 0.10
//      too); `thin` =
//      frames with moving pixels on BOTH sides along one axis (an element at most 2 x reach - 1 px thick); `edge` =
//      frames of the run with contrast >= edge (a still STRUCTURE, not a flat patch); `held` = frames in a row a protected
//      pixel changed by more than `still` but at most `hold` (at most holdFrames, then released); `recent` = frames since
//      the pixel was last protected (review SHOULD 1: a crosshair that changes when he aims or fires re-arms after
//      rearmFrames still frames instead of stillFrames, its counts kept).
//   3. armed = run >= K and nearby >= nearFrames, K = rearmFrames while `recent`, else stillFrames;
//      protected = armed and, within `gate` px, a pixel with run >= its K and edge >= edgeFrames (review MUST 1: a flat
//      background pixel crossed by a fast thin object, or sky between moving trunks, has no still structure and motion
//      on one frame only: never protected); cleaned = protected and thin >= 1. Kept as the mask (bit 0 / bit 1).
//   4. pre-clean (generator input only, never shown): in the copy of B the generator reads, a pixel of the cleaned mask
//      grown by `grow` px takes the weighted mean (1 / distance) of the nearest pixel outside it along 8 directions
//      (fillReach px), so the generator never sees the overlay and draws no copies of it.
//   5. compose (each generated frame at time t): a protected pixel, and a pixel within `grow` px of one whose own change
//      is at most `move` (review SHOULD 4: no growth into moving picture, which made a double-image ring), is
//      A + t (B - A) of the real frames: the console's own pixels, in place in every frame; except a pixel of the cleaned
//      area whose real value matches the cleaned copy within backgroundMatch (review 2 SHOULD 1: background next to the
//      overlay, left to the generator).
// An overlay that appears is protected from its stillFrames-th real frame (200 ms at 30 FPS) once something has moved
// around it in nearFrames of them; when nothing moves (a still camera) nothing new is protected, which is harmless.
// Not protected: overlays that change with the picture (translucent below about 0.9 opacity), elements shown for less
// than 200 ms (hit markers), the first 200 ms of new text.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace veyra::pipeline {

struct PushHudGuardParams {
    // Thresholds in SDR code values (0..1); HDR10 (PQ) uses them x pqScale (pushHudGuardModeParams): SDR's 0-203 nits
    // take about 58 % of the PQ code range (review SHOULD 2).
    float still = 0.015f;          // luma change still counted as the same pixel (about 4 SDR codes)
    float hold = 0.04f;            // a protected pixel may change up to this for holdFrames frames in a row
    float move = 0.03f;            // a change above this is motion (evidence for the surround)
    float edge = 0.05f;            // contrast to a 4-neighbour of a still structure
    // Compose (review 2 SHOULD 1): a pixel of the cleaned area whose real value is within this of the cleaned copy is
    // background beside the overlay (the cleaned copy is the background estimate): it keeps the generator's output, so a
    // thin object passing behind the crosshair is not painted over and an anti-aliased edge is left to the generator.
    float backgroundMatch = 0.03f;
    float pqScale = 0.6f;
    // Real frames in a row a pixel must stay still before it can be protected. 6 (200 ms at 30 FPS): on the synthetic
    // pans of tools/hud_guard_eval, 3 frames protected about 25 background pixels a frame whose luma happened to stay
    // put; 6 frames 0-0.03 (OFFLINE, CPU). A crosshair is on screen far longer than that before a turn.
    std::uint32_t stillFrames = 6;
    std::uint32_t rearmFrames = 2;     // the same for a pixel protected within the last recentFrames
    std::uint32_t nearFrames = 3;      // frames of the run with motion around (review MUST 1 a)
    std::uint32_t edgeFrames = 3;      // frames of the run with contrast >= edge (review MUST 1 b)
    std::uint32_t gate = 1;            // px around a protected pixel searched for such a structure (the inside of 3-px lines)
    // `nearby` counts a frame only when the picture around is mostly moving: at least surroundShare of the pixels of the
    // 5 x 5 tiles (80 x 80 px) around the pixel's own moved. A camera turn moves nearly everything around a crosshair; a
    // still camera with one object moving through (a thin bar 6 x 60 px at 20 px per frame moves about 11 % of those
    // pixels) does not, and without this the still scenery next to its path was protected and the object erased where it
    // jumped over it between two real frames (OFFLINE, tools/hud_guard_eval "DAMAGE thin bar").
    float surroundShare = 0.3f;
    std::uint32_t holdFrames = 2;      // review MUST 1 c: the hold ends on the 3rd changed frame in a row
    std::uint32_t recentFrames = 60;   // about 2 s at 30 FPS (6 bits in the state)
    std::uint32_t reach = 8;           // px searched along each axis for moving pixels
    std::uint32_t grow = 1;            // px the masks are grown by (anti-aliased edges)
    std::uint32_t fillReach = 12;      // px searched for unmasked pixels by the pre-clean
    // Stream "s13-hud": the mark at the aim point (a crosshair with a soft rim, an outline or a glow, or one that is not
    // fully opaque: its pixels change with the background in a turn, but LESS than the background). Off (false) =
    // Package 17's rule exactly. Inside the markWindow x markWindow px square at the exact centre:
    //   - per pixel two running means over about 8 real frames of moving surround: its own change and the mean change of
    //     8 points markRing px around it (pushHudGuardAccumulate). Their ratio is about 1 - opacity for a mark's pixel and
    //     about 1 for the picture behind it;
    //   - a pixel whose ratio is at most markStrong counts as still (while it changes by at most markCap), so a mark of
    //     opacity 0.55 and more is armed and protected by the usual rule (thin, an edge, motion around);
    //   - the mark's core (protected + thin now, or within the last recentFrames) and every pixel within markReach px of
    //     it whose ratio is at most markShare (its soft rim) are the zone: the pre-clean removes the whole zone and
    //     rebuilds it from the pixels outside, and the compose puts every zone pixel back;
    //   - both only while at least 60 % of the core pixels within markReach change less than markVote of their
    //     surround in the pair at hand (and there are at least markMinCore), and only pixels that changed by at most
    //     markCap: a mark that has gone, or a cut, is never restored or removed.
    bool mark = false;
    std::uint32_t markWindow = 256;
    std::uint32_t markReach = 4;
    std::uint32_t markSoft = 2;
    std::uint32_t markRing = 12;
    float markStrong = 0.2f;
    float markShare = 0.5f;
    float markVote = 0.6f;
    float markCap = 0.12f;
    std::uint32_t markMinCore = 3;
};
inline constexpr std::uint32_t kPushHudGuardMaxRun = 255, kPushHudGuardMaxCount = 15, kPushHudGuardMaxRecent = 63;
inline constexpr std::uint32_t kPushHudGuardTile = 16;   // tiles of moving-pixel counts (>= reach is required)
inline constexpr int kPushHudGuardSurroundTiles = 2;     // tiles each side for the surround share (5 x 5)
inline constexpr std::uint32_t kPushHudGuardAim = 128;   // the aim window: 128 x 128 px at the exact centre (review SHOULD 6)

// The thresholds the passes use for an output mode (0 sRGB, 1 scRGB, 2 HDR10 PQ).
inline PushHudGuardParams pushHudGuardModeParams(PushHudGuardParams p, unsigned outputMode) {
    if (outputMode == 2) { p.still *= p.pqScale; p.hold *= p.pqScale; p.move *= p.pqScale; p.edge *= p.pqScale; p.backgroundMatch *= p.pqScale; p.markCap *= p.pqScale; }
    return p;
}
// Stream "s13-hud": the plan of a real frame (R8: what the NEXT pair's pre-clean and compose do per pixel; the sparse
// passes of pipeline/PushHudFastPass.h read it instead of the mask). Bits:
inline constexpr std::uint8_t kPushHudPlanProtect = 1;     // protected (mask bit 0): composed when it holds still in the pair
inline constexpr std::uint8_t kPushHudPlanRing = 2;        // within `grow` px of a protected pixel: composed when it barely moves
inline constexpr std::uint8_t kPushHudPlanClean = 4;       // the pre-clean area (mask bit 1 grown by `grow`)
inline constexpr std::uint8_t kPushHudPlanZone = 8;        // the mark's zone (its core grown by markReach)
inline constexpr std::uint8_t kPushHudPlanCleanCore = 16;  // cleaned itself (mask bit 1)
inline constexpr std::uint8_t kPushHudPlanMarkCore = 32;   // the mark's core (cleaned now or protected and thin within recentFrames)
// Stream "s13-hud" (the owner, 30 Nov: the guard's cost must not grow without bound with the protected area; review 1
// MUST 2). The pre-clean, the one pass whose cost grew with the protected area, has a ceiling: a budget of cleaned
// pixels (mask bit 1, the cleanPx of the [hud-guard] line). It is a rule of the PLAN, decided for a plan from that
// plan's own count (never by cutting a list): while more pixels want a pre-clean than kPushHudGuardCleanBudget, only
// the kPushHudGuardCentreTiles x kPushHudGuardCentreTiles 16 x 16 tiles in the middle of the picture (the aim point)
// are kept for the pre-clean, until the count is below three quarters of the budget again. A tile that is not kept is
// "restore only": nothing of it is rebuilt in the generator's input, and the compose treats its pixels as not cleaned,
// so protected pixels that hold still in the pair are still written from the real frames at full strength (the guard
// without its pre-clean there, as under Lower delay). The composes are sparse too, but not budgeted: their worst case
// is every tile of the picture once, with one plan load per pixel.
// The value (review 1 MUST 2 b): a safety ceiling, not a working state. The owner's Package 17 session (1 673 lines,
// one a second): cleanPx 33.8k (p50), 138k (p90), 407k (p99), 417k (max). 600 000 is 44 % above that maximum, and the
// restriction ends below 450 000, above it too. In pixels, not tiles, because the pre-clean's cost follows the pixels
// it rebuilds; the tiles it visits are bounded by the picture (32 400 at 3840 x 2160) whatever they hold, and a count
// of tiles would say little: tools/hud_guard_eval --tiles (SIMULATED pictures) finds 30 to 71 protected pixels per
// tile for thin strokes and text, but single stray pixels fill a tile each.
inline constexpr std::uint32_t kPushHudGuardCleanBudget = 600000, kPushHudGuardCentreTiles = 40;
// The restriction of a plan: the state of the plan before it, the cleaned pixels of THIS plan.
constexpr bool pushHudGuardRestricted(bool restricted, std::uint32_t wanted, std::uint32_t budget) {
    return wanted > budget ? true : (std::uint64_t(wanted) * 4u < std::uint64_t(budget) * 3u ? false : restricted);
}
// What a pixel's plan bits are worth in a tile that is not kept: protect and ring only (nothing was rebuilt there).
inline constexpr std::uint8_t kPushHudPlanRestoreOnly = kPushHudPlanProtect | kPushHudPlanRing;
// Whether tile (tx, ty) of tilesX x tilesY lies in the centre square of `side` tiles.
constexpr bool pushHudGuardCentreTile(std::uint32_t tx, std::uint32_t ty, std::uint32_t tilesX, std::uint32_t tilesY, std::uint32_t side) {
    const std::int64_t dx = 2 * std::int64_t(tx) + 1 - std::int64_t(tilesX), dy = 2 * std::int64_t(ty) + 1 - std::int64_t(tilesY);
    return (dx < 0 ? -dx : dx) <= std::int64_t(side) && (dy < 0 ? -dy : dy) <= std::int64_t(side);
}
// The 8 surround points of the mark rule, in units of markRing (diagonals at 3/4).
inline constexpr int kPushHudGuardRing[8][2] = {{4, 0}, {-4, 0}, {0, 4}, {0, -4}, {3, 3}, {-3, -3}, {3, -3}, {-3, 3}};
inline std::uint32_t pushHudGuardCode8(float quantized) { return std::uint32_t(std::floor(std::clamp(quantized, 0.0f, 1.0f) * 255.0f + 0.5f)); }
// "Changes less than its surround" in one pair: c8 = the pixel's change, s8 = the sum of the 8 surround points' changes
// (all in 1/255); integers so the GPU decides the same.
inline bool pushHudGuardRelativeStill(std::uint32_t c8, std::uint32_t s8, const PushHudGuardParams& p) {
    const std::uint32_t share = std::uint32_t(std::floor(double(p.markVote) * 1000.0 + 0.5));
    return c8 * 8000u <= share * s8 && c8 <= pushHudGuardCode8(p.markCap);
}
// The running means of the mark rule in one word: own change (low 16 bits, about 8 x the mean) and surround change (high
// 16 bits, about 8 x the mean of the 8 points). Updated only while the surround moves (a still camera teaches nothing).
inline std::uint32_t pushHudGuardAccumulate(std::uint32_t acc, std::uint32_t c8, std::uint32_t s8, const PushHudGuardParams& p) {
    if (s8 < 8u * pushHudGuardCode8(p.move)) return acc;
    std::uint32_t own = acc & 0xffffu, around = acc >> 16;
    own = own - (own >> 3) + std::min(c8, 255u);
    around = around - (around >> 3) + (std::min(s8, 2040u) >> 3);
    return own | (around << 16);
}
// The pixel's ratio is at most `share` (and there is enough evidence: the surround mean has reached half of `move`).
inline bool pushHudGuardAttenuated(std::uint32_t acc, float share, const PushHudGuardParams& p) {
    const std::uint32_t own = acc & 0xffffu, around = acc >> 16;
    return around >= 4u * pushHudGuardCode8(p.move) && own * 1000u <= std::uint32_t(std::floor(double(share) * 1000.0 + 0.5)) * around;
}
inline bool pushHudGuardMarkWindow(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h, const PushHudGuardParams& p) {
    const std::int64_t half = std::int64_t(p.markWindow / 2), cx = std::int64_t(w / 2), cy = std::int64_t(h / 2);
    return std::int64_t(x) >= cx - half && std::int64_t(x) < cx + half && std::int64_t(y) >= cy - half && std::int64_t(y) < cy + half;
}

// A value as the GPU stores it (R8_UNORM): clamped and rounded to 1/255.
inline float pushHudGuardQuantize(float c) {
    const float v = std::clamp(c, 0.0f, 1.0f);
    return std::floor(v * 255.0f + 0.5f) / 255.0f;
}
inline float pushHudGuardLuma(float r, float g, float b, bool pq) {
    return pq ? 0.2627f * r + 0.6780f * g + 0.0593f * b : 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

struct PushHudGuardColor { float r = 0, g = 0, b = 0, a = 0; };
// R8G8B8A8_UNORM or R10G10B10A2_UNORM words (encoded values: sRGB / PQ codes). In the reference, ten-bit means HDR10 PQ.
inline PushHudGuardColor pushHudGuardUnpack(std::uint32_t w, bool tenBit) {
    if (tenBit) return {float(w & 1023u) / 1023.0f, float((w >> 10) & 1023u) / 1023.0f, float((w >> 20) & 1023u) / 1023.0f, float(w >> 30) / 3.0f};
    return {float(w & 255u) / 255.0f, float((w >> 8) & 255u) / 255.0f, float((w >> 16) & 255u) / 255.0f, float(w >> 24) / 255.0f};
}
inline std::uint32_t pushHudGuardPack(const PushHudGuardColor& c, bool tenBit) {
    const auto q = [](float v, float scale) { return std::uint32_t(std::floor(std::clamp(v, 0.0f, 1.0f) * scale + 0.5f)); };
    if (tenBit) return q(c.r, 1023.0f) | (q(c.g, 1023.0f) << 10) | (q(c.b, 1023.0f) << 20) | (q(c.a, 3.0f) << 30);
    return q(c.r, 255.0f) | (q(c.g, 255.0f) << 8) | (q(c.b, 255.0f) << 16) | (q(c.a, 255.0f) << 24);
}
inline float pushHudGuardWordLuma(std::uint32_t w, bool tenBit) {
    const auto c = pushHudGuardUnpack(w, tenBit);
    return pushHudGuardLuma(c.r, c.g, c.b, tenBit);
}
// |box3(B) - box3(A)| of luma planes at (x, y), edges clamped, summed row by row as the GPU does, rounded to 1/4096.
inline float pushHudGuardBoxChange(const std::vector<float>& la, const std::vector<float>& lb, std::uint32_t w, std::uint32_t h, int x, int y) {
    float sa = 0, sb = 0;
    for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
            const std::size_t j = std::size_t(std::clamp(y + dy, 0, int(h) - 1)) * w + std::size_t(std::clamp(x + dx, 0, int(w) - 1));
            sa += la[j];
            sb += lb[j];
        }
    return std::floor(std::fabs(sb - sa) / 9.0f * 4096.0f + 0.5f) / 4096.0f;
}
inline float pushHudGuardChange(std::uint32_t a, std::uint32_t b, bool tenBit) {
    return pushHudGuardQuantize(std::fabs(pushHudGuardWordLuma(b, tenBit) - pushHudGuardWordLuma(a, tenBit)));
}

struct PushHudGuardCell { std::uint32_t run = 0, nearby = 0, thin = 0, edge = 0, held = 0, recent = 0; };
// The GPU's state word (R32_UINT): run 8 bits | nearby 4 | thin 4 | edge 4 | held 2 | recent 6.
inline std::uint32_t pushHudGuardPackCell(const PushHudGuardCell& c) {
    return c.run | (c.nearby << 8) | (c.thin << 12) | (c.edge << 16) | (c.held << 20) | (c.recent << 22);
}
inline PushHudGuardCell pushHudGuardUnpackCell(std::uint32_t w) {
    return {w & 255u, (w >> 8) & 15u, (w >> 12) & 15u, (w >> 16) & 15u, (w >> 20) & 3u, (w >> 22) & 63u};
}
inline std::uint32_t pushHudGuardArmFrames(const PushHudGuardCell& c, const PushHudGuardParams& p) { return c.recent > 0 ? p.rearmFrames : p.stillFrames; }
inline bool pushHudGuardArmed(const PushHudGuardCell& c, const PushHudGuardParams& p) { return c.run >= pushHudGuardArmFrames(c, p) && c.nearby >= p.nearFrames; }
inline bool pushHudGuardStructure(const PushHudGuardCell& c, const PushHudGuardParams& p) { return c.run >= pushHudGuardArmFrames(c, p) && c.edge >= p.edgeFrames; }

// The surround rule in integers (the GPU compares the same products): moved >= surroundShare x pixels.
inline bool pushHudGuardSurroundMoving(std::uint64_t moved, std::uint64_t pixels, const PushHudGuardParams& p) {
    return pixels > 0 && double(moved) * 1000.0 >= std::floor(double(p.surroundShare) * 1000.0 + 0.5) * double(pixels);
}

// One step of a pixel's state. wasProtected: the pixel's mask bit of the previous frame; scan results and contrast
// from this frame.
inline PushHudGuardCell pushHudGuardStep(PushHudGuardCell c, float change, float contrast, bool nearMoving, bool thinMoving, bool wasProtected,
                                         const PushHudGuardParams& p, bool relativeStill = false) {
    if (!wasProtected && c.recent > 0) --c.recent;
    // relativeStill (stream "s13-hud", the mark window only): a pixel that has been changing far less than its surround
    // (pushHudGuardAttenuated at markStrong, change at most markCap) counts as still: a mark over a turning background.
    if (change <= p.still || relativeStill) {
        c.run = std::min(c.run + 1u, kPushHudGuardMaxRun);
        c.held = 0;
    } else if (wasProtected && change <= p.hold && c.held < p.holdFrames) {
        ++c.held;   // the run goes on
    } else {
        // Released on this frame. A pixel protected until now re-arms quickly (its counts kept, `recent`).
        PushHudGuardCell r;
        r.recent = wasProtected ? std::min(p.recentFrames, kPushHudGuardMaxRecent) : c.recent;
        if (r.recent > 0) { r.nearby = c.nearby; r.thin = c.thin; r.edge = c.edge; }
        return r;
    }
    if (nearMoving) c.nearby = std::min(c.nearby + 1u, kPushHudGuardMaxCount);
    if (thinMoving) c.thin = std::min(c.thin + 1u, kPushHudGuardMaxCount);
    // Up and down: a structure has contrast in most frames (a crosshair against the picture behind it); a sky pixel that
    // a passing trunk touches now and then does not (review MUST 1 b, made stricter after the irregular-trunk scene).
    if (contrast >= p.edge) c.edge = std::min(c.edge + 1u, kPushHudGuardMaxCount);
    else if (c.edge > 0) --c.edge;
    return c;
}

// The middle tenth of the picture in each direction, and the 128 x 128 aim window at the exact centre.
inline bool pushHudGuardCentre(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    const std::int64_t dx = std::llabs(2 * std::int64_t(x) + 1 - std::int64_t(w)), dy = std::llabs(2 * std::int64_t(y) + 1 - std::int64_t(h));
    return dx * 10 <= std::int64_t(w) && dy * 10 <= std::int64_t(h);
}
inline bool pushHudGuardAim(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    const std::int64_t half = kPushHudGuardAim / 2, cx = std::int64_t(w / 2), cy = std::int64_t(h / 2);
    return std::int64_t(x) >= cx - half && std::int64_t(x) < cx + half && std::int64_t(y) >= cy - half && std::int64_t(y) < cy + half;
}

struct PushHudGuardCounts {
    std::uint64_t protect = 0, clean = 0, centreProtect = 0, centreClean = 0, aimProtect = 0, aimClean = 0;   // pixels, before growing
    std::uint32_t aimRunMax = 0;   // the longest still run in the aim window (0: nothing still there)
};

// The four scan axes (both directions of each are searched).
inline constexpr int kPushHudGuardAxes[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
// Eight fill directions of the pre-clean.
inline constexpr int kPushHudGuardFill[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {1, -1}, {-1, 1}};

// CPU reference of the whole guard (what the GPU passes must give). tenBit = HDR10 PQ words (thresholds x pqScale,
// BT.2020 luma), else SDR RGBA8 words.
class PushHudGuardReference {
public:
    PushHudGuardReference(std::uint32_t w, std::uint32_t h, PushHudGuardParams rules = {})
        : w_(w), h_(h), base_(rules), p_(rules), cells_(std::size_t(w) * h), change_(std::size_t(w) * h, 0.0f), contrast_(std::size_t(w) * h, 0.0f),
          mask_(std::size_t(w) * h, 0), plan_(std::size_t(w) * h, 0), acc_(std::size_t(w) * h, 0) {}

    const PushHudGuardParams& params() const { return p_; }
    // The mark rule switched live (PushHudGuardPass::setMark): switched on, its running means start from zero.
    // Review 2 NEW MUST 1: switched off, the plan in force still holds the mark's zone, and A's input of the next pair
    // had it rebuilt. That one pair (until update()) restores the zone without rebuilding it in B (restoreZone false:
    // tests only, the behaviour before the fix).
    void setMark(bool on, bool restoreZone = true) {
        if (on && !p_.mark) std::fill(acc_.begin(), acc_.end(), 0u);
        zoneRestore_ = !on && p_.mark && restoreZone;
        base_.mark = p_.mark = on;
    }
    bool zoneRestore() const { return zoneRestore_; }
    std::uint32_t width() const { return w_; }
    std::uint32_t height() const { return h_; }
    const PushHudGuardCell& cell(std::uint32_t x, std::uint32_t y) const { return cells_[std::size_t(y) * w_ + x]; }
    float change(std::uint32_t x, std::uint32_t y) const { return change_[std::size_t(y) * w_ + x]; }
    float contrast(std::uint32_t x, std::uint32_t y) const { return contrast_[std::size_t(y) * w_ + x]; }
    // Mask bits of the last update: 1 protected, 2 cleaned.
    std::uint8_t mask(std::uint32_t x, std::uint32_t y) const { return mask_[std::size_t(y) * w_ + x]; }
    bool isProtected(std::uint32_t x, std::uint32_t y) const { return (mask(x, y) & 1u) != 0; }
    bool isCleaned(std::uint32_t x, std::uint32_t y) const { return (mask(x, y) & 2u) != 0; }

    // B (this real frame) against A (the previous one). reset: no valid A (start, seek, settings change): start over.
    PushHudGuardCounts update(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, bool reset) {
        p_ = pushHudGuardModeParams(base_, tenBit ? 2u : 0u);
        PushHudGuardCounts counts;
        if (reset) {
            std::fill(cells_.begin(), cells_.end(), PushHudGuardCell{});
            std::fill(change_.begin(), change_.end(), 0.0f);
            std::fill(contrast_.begin(), contrast_.end(), 0.0f);
            std::fill(mask_.begin(), mask_.end(), std::uint8_t(0));
            std::fill(plan_.begin(), plan_.end(), std::uint8_t(0));
            std::fill(acc_.begin(), acc_.end(), 0u);
            return counts;
        }
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                const std::size_t i = std::size_t(y) * w_ + x;
                change_[i] = pushHudGuardChange(a[i], b[i], tenBit);
                const float l = pushHudGuardWordLuma(b[i], tenBit);
                float c = 0;
                const int nx[4] = {int(x) + 1, int(x) - 1, int(x), int(x)}, ny[4] = {int(y), int(y), int(y) + 1, int(y) - 1};
                for (int k = 0; k < 4; ++k) {
                    const int qx = std::clamp(nx[k], 0, int(w_) - 1), qy = std::clamp(ny[k], 0, int(h_) - 1);
                    c = std::max(c, std::fabs(l - pushHudGuardWordLuma(b[std::size_t(qy) * w_ + std::size_t(qx)], tenBit)));
                }
                contrast_[i] = pushHudGuardQuantize(c);
            }
        // Changed pixels per 16 x 16 tile (the GPU's change pass counts the same per thread group): the change of the 3 x 3
        // box mean of luma (edges clamped) above `still` (review 3 MUST 1: the box divides independent frame-to-frame noise,
        // film grain or capture noise, by 3, so a still grainy scene never looks like a moving surround; coherent motion is
        // kept). The difference is rounded to 1/4096 so the GPU's sums count the same pixels. The axis scan and the early-out
        // use the per-pixel change (> move) as before.
        const std::uint32_t tx = (w_ + kPushHudGuardTile - 1) / kPushHudGuardTile, ty = (h_ + kPushHudGuardTile - 1) / kPushHudGuardTile;
        std::vector<std::uint32_t> tiles(std::size_t(tx) * ty, 0);
        std::vector<float> la(std::size_t(w_) * h_), lb(la.size());
        for (std::size_t i = 0; i < la.size(); ++i) { la[i] = pushHudGuardWordLuma(a[i], tenBit); lb[i] = pushHudGuardWordLuma(b[i], tenBit); }
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x)
                if (pushHudGuardBoxChange(la, lb, w_, h_, int(x), int(y)) > p_.still) ++tiles[std::size_t(y / kPushHudGuardTile) * tx + x / kPushHudGuardTile];
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                const std::size_t i = std::size_t(y) * w_ + x;
                bool nearMoving = false, thinMoving = false;
                scan(x, y, nearMoving, thinMoving);
                if (nearMoving && !surroundMoving(tiles, tx, ty, x / kPushHudGuardTile, y / kPushHudGuardTile)) nearMoving = thinMoving = false;
                bool relative = false;
                if (p_.mark && pushHudGuardMarkWindow(x, y, w_, h_, p_)) {
                    const std::uint32_t c8 = pushHudGuardCode8(change_[i]);
                    acc_[i] = pushHudGuardAccumulate(acc_[i], c8, surround8(change_, int(x), int(y)), p_);
                    relative = c8 <= pushHudGuardCode8(p_.markCap) && pushHudGuardAttenuated(acc_[i], p_.markStrong, p_);
                }
                cells_[i] = pushHudGuardStep(cells_[i], change_[i], contrast_[i], nearMoving, thinMoving, (mask_[i] & 1u) != 0, p_, relative);
            }
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                const auto& c = cells_[std::size_t(y) * w_ + x];
                const bool aim = pushHudGuardAim(x, y, w_, h_);
                if (aim) counts.aimRunMax = std::max(counts.aimRunMax, c.run);
                std::uint8_t m = 0;
                if (pushHudGuardArmed(c, p_) && structureNear(int(x), int(y))) {
                    m = c.thin >= 1 ? 3 : 1;
                    ++counts.protect;
                    const bool centre = pushHudGuardCentre(x, y, w_, h_);
                    if (centre) ++counts.centreProtect;
                    if (aim) ++counts.aimProtect;
                    if (m & 2u) { ++counts.clean; if (centre) ++counts.centreClean; if (aim) ++counts.aimClean; }
                }
                mask_[std::size_t(y) * w_ + x] = m;
            }
        buildPlan();
        zoneRestore_ = false;
        return counts;
    }
    // Stream "s13-hud": the plan of the last update (kPushHudPlan* bits), used for the NEXT pair by cleanPrior / composePrior.
    std::uint8_t plan(std::uint32_t x, std::uint32_t y) const { return plan_[std::size_t(y) * w_ + x]; }
    // The pre-clean's budget of cleaned pixels (see kPushHudGuardCleanBudget) and what the last plan made of it.
    void setBudget(std::uint32_t cleanedPixels, std::uint32_t centreTiles) { budget_ = cleanedPixels; centreTiles_ = centreTiles; }
    bool restricted() const { return restricted_; }
    std::uint32_t cleanWanted() const { return cleanWanted_; }             // cleaned pixels of the plan (what the budget is compared with)
    std::uint32_t cleanTilesAll() const { return cleanTilesAll_; }         // tiles with anything to rebuild, before the budget
    std::uint32_t cleanTiles() const { return cleanTiles_; }               // ... that the pre-clean visits
    std::uint32_t guardTiles() const { return guardTiles_; }               // tiles the guard's compose visits
    // Whether the tile of this pixel is kept for the pre-clean in the last plan.
    bool kept(int x, int y) const {
        return !restricted_ || pushHudGuardCentreTile(std::uint32_t(x) / kPushHudGuardTile, std::uint32_t(y) / kPushHudGuardTile,
                                                      (w_ + kPushHudGuardTile - 1) / kPushHudGuardTile, (h_ + kPushHudGuardTile - 1) / kPushHudGuardTile, centreTiles_);
    }
    // The plan bits the passes act on: outside the kept tiles only protect and ring.
    std::uint8_t planInForce(int x, int y) const {
        const std::uint8_t f = plan_[std::size_t(y) * w_ + std::size_t(x)];
        return kept(x, y) ? f : std::uint8_t(f & kPushHudPlanRestoreOnly);
    }
    std::uint32_t accumulated(std::uint32_t x, std::uint32_t y) const { return acc_[std::size_t(y) * w_ + x]; }
    // The pair's own evidence (nothing here was learned from B): the change of a pixel between A and B as the passes
    // compute it, and the tests built on it.
    float pairChange(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, int x, int y) const {
        const std::size_t i = std::size_t(std::clamp(y, 0, int(h_) - 1)) * w_ + std::size_t(std::clamp(x, 0, int(w_) - 1));
        return pushHudGuardChange(a[i], b[i], tenBit);
    }
    // The mark test of one pixel in the pair: still, or changing less than markVote of its surround (never more than markCap).
    bool pairMarkStill(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, int x, int y) const {
        const float c = pairChange(a, b, tenBit, x, y);
        if (c <= p_.hold) return true;
        std::uint32_t s8 = 0;
        for (const auto& o : kPushHudGuardRing) {
            const int r = int(p_.markRing);
            s8 += pushHudGuardCode8(pairChange(a, b, tenBit, x + o[0] * r / 4, y + o[1] * r / 4));
        }
        return pushHudGuardRelativeStill(pushHudGuardCode8(c), s8, p_);
    }
    // The mark is there in this pair: at least 60 % of its core pixels within markReach pass the mark test.
    bool pairZoneAlive(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, int x, int y) const {
        const int r = int(p_.markReach);
        std::uint32_t n = 0, good = 0;
        for (int dy = -r; dy <= r; ++dy)
            for (int dx = -r; dx <= r; ++dx) {
                const int qx = x + dx, qy = y + dy;
                if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_) || !(plan_[std::size_t(qy) * w_ + std::size_t(qx)] & kPushHudPlanMarkCore)) continue;
                ++n;
                good += pairMarkStill(a, b, tenBit, qx, qy) ? 1u : 0u;
            }
        return n >= p_.markMinCore && good * 5u >= n * 3u;
    }
    // A cleaned pixel within `grow` px holds still in the pair (the element is still there).
    bool pairRingAlive(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, int x, int y) const {
        const int g = int(p_.grow);
        for (int dy = -g; dy <= g; ++dy)
            for (int dx = -g; dx <= g; ++dx) {
                const int qx = x + dx, qy = y + dy;
                if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_)) continue;
                if ((plan_[std::size_t(qy) * w_ + std::size_t(qx)] & kPushHudPlanCleanCore) && pairChange(a, b, tenBit, qx, qy) <= p_.hold) return true;
            }
        return false;
    }
    // Whether the pre-clean of the pair A -> B rebuilds this pixel of B (plan of A; decided from A and B alone).
    bool cleansPrior(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, int x, int y) const {
        const std::uint8_t f = planInForce(x, y);
        return ((f & kPushHudPlanClean) && pairRingAlive(a, b, tenBit, x, y)) || (p_.mark && (f & kPushHudPlanZone) && pairZoneAlive(a, b, tenBit, x, y));
    }
    // Stream "s13-hud": the pre-clean of B with the plan learned up to A (call BEFORE update(a, b)). A pixel is rebuilt
    // only while its element is still there in this pair, from the nearest pixels outside the clean area and the zone.
    std::vector<std::uint32_t> cleanPrior(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit) const {
        std::vector<std::uint32_t> out = b;
        const std::uint8_t area = kPushHudPlanClean | kPushHudPlanZone;
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                if (!(plan_[std::size_t(y) * w_ + x] & area) || !cleansPrior(a, b, tenBit, int(x), int(y))) continue;
                float r = 0, g = 0, bl = 0, sum = 0;
                for (const auto& d : kPushHudGuardFill)
                    for (std::uint32_t k = 1; k <= p_.fillReach; ++k) {
                        const int qx = int(x) + d[0] * int(k), qy = int(y) + d[1] * int(k);
                        if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_)) break;
                        if (plan_[std::size_t(qy) * w_ + std::size_t(qx)] & area) continue;
                        const auto c = pushHudGuardUnpack(b[std::size_t(qy) * w_ + std::size_t(qx)], tenBit);
                        const float wgt = 1.0f / float(k);
                        r += wgt * c.r; g += wgt * c.g; bl += wgt * c.b; sum += wgt;
                        break;
                    }
                if (sum <= 0) continue;
                auto c = pushHudGuardUnpack(b[std::size_t(y) * w_ + x], tenBit);
                c.r = r / sum; c.g = g / sum; c.b = bl / sum;
                out[std::size_t(y) * w_ + x] = pushHudGuardPack(c, tenBit);
            }
        return out;
    }
    // Whether the compose of the pair A -> B writes this pixel (plan of A; decided from A, B and the cleaned copy alone).
    // Every pixel it writes changed by at most `hold` between A and B, or (the mark's zone) by at most markCap: nothing
    // that was replaced by other content between A and B is ever written (no stale patch).
    bool composesPrior(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, bool tenBit, int x, int y,
                       const std::vector<std::uint32_t>* bClean) const {
        const std::size_t i = std::size_t(y) * w_ + std::size_t(x);
        const std::uint8_t f = planInForce(x, y);
        if (!(f & (kPushHudPlanProtect | kPushHudPlanRing | kPushHudPlanZone))) return false;
        const float c = pairChange(a, b, tenBit, x, y);
        // The zone acts while the rule is on, and in the pair after it was switched off (zoneRestore_): there B's zone was
        // not rebuilt, so B equals its "cleaned" copy and the background test below would skip every zone pixel.
        const bool zoneOn = p_.mark || zoneRestore_;
        const bool hit = ((f & kPushHudPlanProtect) && c <= p_.hold) || ((f & kPushHudPlanRing) && c <= p_.move) ||
                         (zoneOn && (f & kPushHudPlanZone) && pushHudGuardCode8(c) <= pushHudGuardCode8(p_.markCap) && pairZoneAlive(a, b, tenBit, x, y));
        if (!hit) return false;
        if (bClean && (f & (kPushHudPlanClean | (zoneRestore_ ? 0 : kPushHudPlanZone))) &&
            std::fabs(pushHudGuardWordLuma(b[i], tenBit) - pushHudGuardWordLuma((*bClean)[i], tenBit)) <= p_.backgroundMatch) return false;
        return true;
    }
    void composePrior(std::vector<std::uint32_t>& generated, const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, float t, bool tenBit,
                      const std::vector<std::uint32_t>* bClean = nullptr) const {
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                if (!composesPrior(a, b, tenBit, int(x), int(y), bClean)) continue;
                const std::size_t i = std::size_t(y) * w_ + x;
                const auto ca = pushHudGuardUnpack(a[i], tenBit), cb = pushHudGuardUnpack(b[i], tenBit);
                generated[i] = pushHudGuardPack({ca.r + t * (cb.r - ca.r), ca.g + t * (cb.g - ca.g), ca.b + t * (cb.b - ca.b), ca.a + t * (cb.a - ca.a)}, tenBit);
            }
    }
    // The pre-clean mask: any cleaned pixel within `grow` px.
    bool cleanMask(int x, int y) const { return grownAny(x, y, 2u); }
    // The compose mask: protected, or within `grow` px of a protected pixel and not itself moving.
    bool protectMask(int x, int y) const {
        if (x < 0 || y < 0 || x >= int(w_) || y >= int(h_)) return false;
        if (mask_[std::size_t(y) * w_ + std::size_t(x)] & 1u) return true;
        return change_[std::size_t(y) * w_ + std::size_t(x)] <= p_.move && grownAny(x, y, 1u);
    }

    // Pre-clean of B (the generator's input copy): cleanMask pixels from the nearest unmasked pixels along 8 directions.
    std::vector<std::uint32_t> clean(const std::vector<std::uint32_t>& b, bool tenBit) const {
        std::vector<std::uint32_t> out = b;
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                if (!cleanMask(int(x), int(y))) continue;
                float r = 0, g = 0, bl = 0, sum = 0;
                for (const auto& d : kPushHudGuardFill)
                    for (std::uint32_t k = 1; k <= p_.fillReach; ++k) {
                        const int qx = int(x) + d[0] * int(k), qy = int(y) + d[1] * int(k);
                        if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_)) break;
                        if (cleanMask(qx, qy)) continue;
                        const auto c = pushHudGuardUnpack(b[std::size_t(qy) * w_ + std::size_t(qx)], tenBit);
                        const float wgt = 1.0f / float(k);
                        r += wgt * c.r; g += wgt * c.g; bl += wgt * c.b; sum += wgt;
                        break;
                    }
                if (sum <= 0) continue;   // nothing unmasked within reach: left as it is
                auto c = pushHudGuardUnpack(b[std::size_t(y) * w_ + x], tenBit);
                c.r = r / sum; c.g = g / sum; c.b = bl / sum;
                out[std::size_t(y) * w_ + x] = pushHudGuardPack(c, tenBit);
            }
        return out;
    }
    // Compose of a generated frame at time t (0 = A, 1 = B): protectMask pixels from the real frames. bClean: this pair's
    // cleaned copy of B (null when it was not cleaned): background beside the overlay keeps the generator's output.
    void compose(std::vector<std::uint32_t>& generated, const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b, float t, bool tenBit,
                 const std::vector<std::uint32_t>* bClean = nullptr) const {
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                if (!protectMask(int(x), int(y))) continue;
                const std::size_t i = std::size_t(y) * w_ + x;
                if (bClean && cleanMask(int(x), int(y)) &&
                    std::fabs(pushHudGuardWordLuma(b[i], tenBit) - pushHudGuardWordLuma((*bClean)[i], tenBit)) <= p_.backgroundMatch) continue;
                const auto ca = pushHudGuardUnpack(a[i], tenBit), cb = pushHudGuardUnpack(b[i], tenBit);
                generated[i] = pushHudGuardPack({ca.r + t * (cb.r - ca.r), ca.g + t * (cb.g - ca.g), ca.b + t * (cb.b - ca.b), ca.a + t * (cb.a - ca.a)}, tenBit);
            }
    }

private:
    // The sum of the change (1/255) at the 8 surround points of the mark rule, edges clamped.
    std::uint32_t surround8(const std::vector<float>& change, int x, int y) const {
        std::uint32_t s8 = 0;
        const int r = int(p_.markRing);
        for (const auto& o : kPushHudGuardRing) {
            const int qx = std::clamp(x + o[0] * r / 4, 0, int(w_) - 1), qy = std::clamp(y + o[1] * r / 4, 0, int(h_) - 1);
            s8 += pushHudGuardCode8(change[std::size_t(qy) * w_ + std::size_t(qx)]);
        }
        return s8;
    }
    void buildPlan() {
        std::vector<std::uint8_t> core(plan_.size(), 0);
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                const std::size_t i = std::size_t(y) * w_ + x;
                const std::uint8_t m = mask_[i];
                std::uint8_t f = 0;
                if (m & 1u) f |= kPushHudPlanProtect;
                else if (grownAny(int(x), int(y), 1u)) f |= kPushHudPlanRing;
                if (grownAny(int(x), int(y), 2u)) f |= kPushHudPlanClean;
                if (m & 2u) f |= kPushHudPlanCleanCore;
                if (p_.mark && pushHudGuardMarkWindow(x, y, w_, h_, p_) && ((m & 2u) || (cells_[i].recent > 0 && cells_[i].thin >= 1))) {
                    f |= kPushHudPlanMarkCore;
                    core[i] = 1;
                }
                plan_[i] = f;
            }
        if (p_.mark) buildZone(core);
        // The tiles of this plan and its restriction (review 1 MUST 2: decided from this plan's own count).
        const std::uint32_t tx = (w_ + kPushHudGuardTile - 1) / kPushHudGuardTile, ty = (h_ + kPushHudGuardTile - 1) / kPushHudGuardTile;
        std::vector<std::uint8_t> tiles(std::size_t(tx) * ty, 0);
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                const std::uint8_t f = plan_[std::size_t(y) * w_ + x];
                std::uint8_t& t = tiles[std::size_t(y / kPushHudGuardTile) * tx + x / kPushHudGuardTile];
                if (f & (kPushHudPlanProtect | kPushHudPlanRing | kPushHudPlanZone)) t |= 1u;
                if (f & (kPushHudPlanClean | kPushHudPlanZone)) t |= 2u;
            }
        cleanTilesAll_ = guardTiles_ = cleanTiles_ = cleanWanted_ = 0;
        for (const std::uint8_t t : tiles) { guardTiles_ += t & 1u; cleanTilesAll_ += (t >> 1) & 1u; }
        for (const std::uint8_t f : plan_) cleanWanted_ += (f & kPushHudPlanCleanCore) ? 1u : 0u;
        restricted_ = pushHudGuardRestricted(restricted_, cleanWanted_, budget_);
        for (std::uint32_t y = 0; y < ty; ++y)
            for (std::uint32_t x = 0; x < tx; ++x)
                if ((tiles[std::size_t(y) * tx + x] & 2u) && (!restricted_ || pushHudGuardCentreTile(x, y, tx, ty, centreTiles_))) ++cleanTiles_;
    }
    void buildZone(const std::vector<std::uint8_t>& core) {
        // The zone: the core, and every pixel within markSoft px of a pixel OUTSIDE the core (and not protected) that has
        // been changing less than its surround (the soft rim: its inner part is found by the ratio, its faint outer part
        // by being next to it), near the core. A mark without a rim has no such pixel: its zone is its core, as Package 17.
        const int soft = int(p_.markSoft), r = int(p_.markReach) + soft;
        for (std::uint32_t y = 0; y < h_; ++y)
            for (std::uint32_t x = 0; x < w_; ++x) {
                if (!pushHudGuardMarkWindow(x, y, w_, h_, p_)) continue;
                const std::size_t i = std::size_t(y) * w_ + x;
                if (core[i]) { plan_[i] |= kPushHudPlanZone; continue; }
                bool rim = false, nearCore = false;
                for (int dy = -soft; dy <= soft && !rim; ++dy)
                    for (int dx = -soft; dx <= soft && !rim; ++dx) {
                        const int qx = int(x) + dx, qy = int(y) + dy;
                        if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_) || !pushHudGuardMarkWindow(std::uint32_t(qx), std::uint32_t(qy), w_, h_, p_)) continue;
                        const std::size_t q = std::size_t(qy) * w_ + std::size_t(qx);
                        rim = !core[q] && !(mask_[q] & 1u) && pushHudGuardAttenuated(acc_[q], p_.markShare, p_);
                    }
                if (!rim) continue;
                for (int dy = -r; dy <= r && !nearCore; ++dy)
                    for (int dx = -r; dx <= r && !nearCore; ++dx) {
                        const int qx = int(x) + dx, qy = int(y) + dy;
                        if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_)) continue;
                        nearCore = core[std::size_t(qy) * w_ + std::size_t(qx)] != 0;
                    }
                if (nearCore) plan_[i] |= kPushHudPlanZone;
            }
    }
    bool moving(int x, int y) const {
        if (x < 0 || y < 0 || x >= int(w_) || y >= int(h_)) return false;
        return change_[std::size_t(y) * w_ + std::size_t(x)] > p_.move;
    }
    void scan(std::uint32_t x, std::uint32_t y, bool& nearMoving, bool& thinMoving) const {
        for (const auto& axis : kPushHudGuardAxes) {
            bool plus = false, minus = false;
            for (std::uint32_t k = 1; k <= p_.reach && !plus; ++k) plus = moving(int(x) + axis[0] * int(k), int(y) + axis[1] * int(k));
            for (std::uint32_t k = 1; k <= p_.reach && !minus; ++k) minus = moving(int(x) - axis[0] * int(k), int(y) - axis[1] * int(k));
            nearMoving = nearMoving || plus || minus;
            thinMoving = thinMoving || (plus && minus);
        }
    }
    // At least surroundShare of the pixels of the 5 x 5 tiles around tile (cx, cy) moved (tiles outside the picture are
    // not counted; edge tiles count their real pixels).
    bool surroundMoving(const std::vector<std::uint32_t>& tiles, std::uint32_t tx, std::uint32_t ty, std::uint32_t cx, std::uint32_t cy) const {
        std::uint64_t moved = 0, pixels = 0;
        for (int dy = -kPushHudGuardSurroundTiles; dy <= kPushHudGuardSurroundTiles; ++dy)
            for (int dx = -kPushHudGuardSurroundTiles; dx <= kPushHudGuardSurroundTiles; ++dx) {
                const int qx = int(cx) + dx, qy = int(cy) + dy;
                if (qx < 0 || qy < 0 || qx >= int(tx) || qy >= int(ty)) continue;
                moved += tiles[std::size_t(qy) * tx + std::size_t(qx)];
                const std::uint32_t pw = std::min(kPushHudGuardTile, w_ - std::uint32_t(qx) * kPushHudGuardTile);
                const std::uint32_t ph = std::min(kPushHudGuardTile, h_ - std::uint32_t(qy) * kPushHudGuardTile);
                pixels += std::uint64_t(pw) * ph;
            }
        return pushHudGuardSurroundMoving(moved, pixels, p_);
    }
    bool structureNear(int x, int y) const {
        const int g = int(p_.gate);
        for (int dy = -g; dy <= g; ++dy)
            for (int dx = -g; dx <= g; ++dx) {
                const int qx = x + dx, qy = y + dy;
                if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_)) continue;
                if (pushHudGuardStructure(cells_[std::size_t(qy) * w_ + std::size_t(qx)], p_)) return true;
            }
        return false;
    }
    bool grownAny(int x, int y, std::uint8_t bit) const {
        const int g = int(p_.grow);
        for (int dy = -g; dy <= g; ++dy)
            for (int dx = -g; dx <= g; ++dx) {
                const int qx = x + dx, qy = y + dy;
                if (qx < 0 || qy < 0 || qx >= int(w_) || qy >= int(h_)) continue;
                if (mask_[std::size_t(qy) * w_ + std::size_t(qx)] & bit) return true;
            }
        return false;
    }

    std::uint32_t w_, h_;
    PushHudGuardParams base_, p_;
    std::vector<PushHudGuardCell> cells_;
    std::vector<float> change_, contrast_;
    std::vector<std::uint8_t> mask_, plan_;
    std::vector<std::uint32_t> acc_;   // the mark rule's running means (window pixels only)
    std::uint32_t budget_ = kPushHudGuardCleanBudget, centreTiles_ = kPushHudGuardCentreTiles;
    std::uint32_t cleanWanted_ = 0, cleanTilesAll_ = 0, cleanTiles_ = 0, guardTiles_ = 0;
    bool restricted_ = false;
    bool zoneRestore_ = false;   // the pair after the mark rule was switched off (cleared by update())
};

// The evidence line (one a second; pipeline/PushHudGuardPass.cpp): shares in per mille of the picture.
inline double pushHudGuardPerMille(std::uint64_t pixels, std::uint64_t total) { return total ? 1000.0 * double(pixels) / double(total) : 0.0; }

}  // namespace veyra::pipeline
