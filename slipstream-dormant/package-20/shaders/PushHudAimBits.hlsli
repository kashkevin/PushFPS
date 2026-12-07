// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill (stream "s14-xhair"; pipeline/PushHudAimPass.h): what the per-pixel passes (seed, core, region,
// check, fill: 64 groups of 256 threads, one pixel each, group g holding rows 2g and 2g + 1 of the aim window) share.
// The window's bit planes are held word by word (32 px per word, 4 words per row: bit b of word w is the pixel
// x = (w % 4) * 32 + b, y = w / 4); the including shader declares, BEFORE including this file,
//   #define AIM_GS_PLANES n
// and the helpers below read its groupshared gBits (plane slot s at s * AIM_WORDS). Every index into gBits stays inside
// the array whatever the arguments (no reliance on && short-circuiting). The rules: pipeline/PushHudAim.h.
#include "PushHudAim.hlsli"

groupshared uint gBits[AIM_GS_PLANES * AIM_WORDS];
groupshared float gOffset[12];   // the brightness plane (fitPlane): mean r g b, slope x r g b, slope y r g b, centre u, v, valid

// The pixel of this thread in the window, and its word in the group's 8 words (0..7) and bit.
int2 groupPixel(uint gid, uint tid) { return int2(int(tid % AIM_WINDOW), int(gid * AIM_GROUP_ROWS + tid / AIM_WINDOW)); }
uint localWord(uint tid) { return (tid / AIM_WINDOW) * 4u + (tid % AIM_WINDOW) / 32u; }

// The word of plane slot s at row y, block cb (0 outside the window).
uint planeWord(uint s, int y, int cb) {
    const bool inside = y >= 0 && y < int(AIM_WINDOW) && cb >= 0 && cb < 4;
    const uint v = gBits[s * AIM_WORDS + (inside ? uint(y) * 4u + uint(cb) : 0u)];
    return inside ? v : 0u;
}
// One pixel of plane slot s (0 outside the window).
uint bitAt(uint s, int x, int y) {
    const bool inside = x >= 0 && y >= 0 && x < int(AIM_WINDOW) && y < int(AIM_WINDOW);
    const uint i = inside ? uint(y) * AIM_WINDOW + uint(x) : 0u;
    const uint v = (gBits[s * AIM_WORDS + (i >> 5)] >> (i & 31u)) & 1u;
    return inside ? v : 0u;
}
// Bit b of the result holds pixel x + k of the row (x = cb * 32 + b; prev, cur, next: blocks cb - 1, cb, cb + 1), |k| <= 31.
// (Shift counts stay in 1..31: HLSL masks a shift count to 5 bits.)
uint shiftedWord(uint prev, uint cur, uint next, int k) {
    if (k == 0) return cur;
    if (k > 0) return (cur >> uint(k)) | (next << uint(32 - k));
    return (cur << uint(-k)) | (prev >> uint(32 + k));
}
// Per bit of block cb of row y: any of the pixels x + k0 .. x + k1 of plane slot s (k0 <= k1, |k| <= 31).
uint spanRow(uint s, int y, int cb, int k0, int k1) {
    const uint prev = planeWord(s, y, cb - 1), cur = planeWord(s, y, cb), next = planeWord(s, y, cb + 1);
    uint r = 0u;
    for (int k = k0; k <= k1; ++k) r |= shiftedWord(prev, cur, next, k);
    return r;
}
// The bits of block cb within kMarginReach px of the window's centre column.
uint zoneColumns(int cb) {
    const int lo = max(int(AIM_WINDOW / 2u) - kMarginReach - cb * 32, 0), hi = min(int(AIM_WINDOW / 2u) + kMarginReach - cb * 32, 31);
    if (lo > hi) return 0u;
    const uint upTo = hi >= 31 ? 0xffffffffu : ((1u << uint(hi + 1)) - 1u);
    return upTo & ~((1u << uint(lo)) - 1u);
}
// The region's hole from its core (pushHudAimRegionBits): the core, and within kMarginReach px of the aim point
// (square) every pixel with a core pixel in the round margin (dx^2 + dy^2 <= kMargin^2 + kMargin).
uint holeWord(uint core, int y, int cb) {
    uint grown = 0u;
    if (abs(y - int(AIM_WINDOW / 2u)) <= kMarginReach) {
        for (int dy = -kMargin; dy <= kMargin; ++dy) {
            int hw = -1;   // the largest |dx| <= kMargin inside the round margin on this row (-1: none)
            for (int k = 0; k <= kMargin; ++k) if (k * k + dy * dy <= kMargin * kMargin + kMargin) hw = k;
            if (hw >= 0) grown |= spanRow(core, y + dy, cb, -hw, hw);
        }
        grown &= zoneColumns(cb);
    }
    return planeWord(core, y, cb) | grown;
}
// The ring around the hole: not in it, a hole pixel within 3 px (square).
uint ringWord(uint hole, int y, int cb) {
    uint near3 = 0u;
    for (int dy = -3; dy <= 3; ++dy) near3 |= spanRow(hole, y + dy, cb, -3, 3);
    return near3 & ~planeWord(hole, y, cb);
}

// A's input in the fill and the checks: inside the window A's refilled input when it is the frame before's (flags & 8).
bool inWindow(int2 p) { const int2 w = p - int2(int(winX), int(winY)); return w.x >= 0 && w.y >= 0 && w.x < int(AIM_WINDOW) && w.y < int(AIM_WINDOW); }

// The brightness plane from the ring's sums (record words W_PLANE..: n, u, v, uu, uv, vv, then per channel d, u d, v d),
// into gOffset (pipeline/PushHudAim.h ringOffset: the same formulas, in this order). Thread 0 only.
void fitPlane(RWByteAddressBuffer rec) {
    int sums[15];
    [unroll] for (uint k = 0u; k < 15u; ++k) sums[k] = asint(rec.Load((W_PLANE + k) * 4u));
    const bool valid = sums[0] >= 8;
    const float fn = float(max(sums[0], 1)), mx = float(sums[1]) / fn, my = float(sums[2]) / fn;
    const float cxx = float(sums[3]) - float(sums[1]) * mx + 4.0f * fn, cyy = float(sums[5]) - float(sums[2]) * my + 4.0f * fn;
    const float cxy = float(sums[4]) - float(sums[1]) * my;
    const float det = cxx * cyy - cxy * cxy;
    [unroll] for (uint c = 0u; c < 3u; ++c) {
        const float mean = float(sums[6 + c]) / fn;
        const float bx = float(sums[9 + c]) - float(sums[1]) * mean, by = float(sums[12 + c]) - float(sums[2]) * mean;
        gOffset[c] = valid ? mean : 0.0f;
        gOffset[3 + c] = (valid && det > 0.0f) ? (cyy * bx - cxy * by) / det : 0.0f;
        gOffset[6 + c] = (valid && det > 0.0f) ? (cxx * by - cxy * bx) / det : 0.0f;
    }
    gOffset[9] = mx; gOffset[10] = my; gOffset[11] = valid ? 1.0f : 0.0f;
}
// The plane per channel at window pixel (x, y), in channel codes.
float3 planeAt(int x, int y) {
    const float du = float(x - 64) - gOffset[9], dv = float(y - 64) - gOffset[10];
    return float3(gOffset[0], gOffset[1], gOffset[2]) + float3(gOffset[3], gOffset[4], gOffset[5]) * du + float3(gOffset[6], gOffset[7], gOffset[8]) * dv;
}
// Its luma, in luma codes (10-bit scale; PushHudAimReference::planeLuma).
float planeLumaAt(int x, int y) {
    const float3 c = planeAt(x, y);
    if (tenBit != 0u) return 0.2627f * c.x + 0.678f * c.y + 0.0593f * c.z;
    return (0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z) * (1023.0f / 255.0f);
}
