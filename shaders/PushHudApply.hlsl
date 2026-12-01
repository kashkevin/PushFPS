// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS Live HUD Lock + HUD Guard, fast path (stream "s13-hud"; pipeline/PushHudFastPass.h; CPU reference:
// pipeline/PushHudGuard.h composesPrior / composePrior). Sparse passes on a generated frame in place of Package 17's
// three whole-picture passes: one thread group per listed tile (PushHudPlan), reading and writing the generated frame
// in place; dispatched once for Live HUD Lock over its tile list (flags 16) and once for HUD Guard over its own
// (flags 1). A guard tile whose list entry has bit 31 set is "restore only" in this plan (not kept for the pre-clean,
// PushHudList): only its protect and ring bits count, as nothing of it was rebuilt. The plan was learned up to the
// pair's FIRST real frame; every pixel is checked against the pair at hand before it is written, so nothing that
// changed between A and B is ever written:
//   Live HUD Lock   weight plan.y, only where the largest channel change A -> B is below 0.02 (its own rule)
//   HUD Guard       protected: luma change <= hold; grown ring: <= move; the mark's zone: <= cap and the mark alive
//                   -> A + t (B - A); a pixel of the clean area that equals the rebuilt background keeps the generator's
// lockFromB (a predicted frame, which follows B): the lock's pixels come from B, and t = 1 gives B to the guard.
Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint2> planTex : register(t2);
Texture2D<float4> cleanedTex : register(t3);   // the generator's input of B (only read when flags & 2)
Texture2D<uint> listTex : register(t4);
Texture2D<uint> voteTex : register(t5);        // PushHudVote's result for this pair (only read when flags & 8)
RWTexture2D<float4> outTex : register(u0);
cbuffer Constants : register(b0) {
    uint width, height, tilesX, outputMode;    // outputMode: 0 sRGB, 1 scRGB (linear), 2 PQ
    float t, hold, move, backgroundMatch;
    uint flags, reach, winXY, winWH;           // flags: 1 guard part, 2 cleaned pair, 4 lock from B, 8 mark rule, 16 lock part,
                                               // 32 the pair after the rule was switched off (zone restored, not rebuilt in B)
    uint cap8, minCore, grow, pad0;            // winXY / winWH: the mark window, x | y << 16 and w | h << 16
};
#include "PushHudPair.hlsli"

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint entry = listTex[uint2(gid.x % tilesX, gid.x / tilesX)];
    const uint tile = entry & 0x7fffffffu;
    const int2 p = int2(tile % tilesX, tile / tilesX) * 16 + int2(gtid.xy);
    if (p.x >= int(width) || p.y >= int(height)) return;
    const uint2 plan = planTex[p];
    const uint f = (flags & 1u) != 0 ? ((entry >> 31) != 0 ? (plan.x & 3u) : plan.x) : 0u, w8 = (flags & 16u) != 0 ? plan.y : 0u;
    if ((f & (1u | 2u | 8u)) == 0 && w8 == 0) return;
    const float4 a = aTex[p], b = bTex[p];
    float4 o = outTex[p];
    bool wrote = false;
    if (w8 != 0) {
        const float3 d = abs(perceptual(b.rgb) - perceptual(a.rgb));
        if (max(d.r, max(d.g, d.b)) < 0.02) {
            o.rgb = lerp(o.rgb, (flags & 4u) != 0 ? b.rgb : a.rgb, float(w8) / 255.0);
            wrote = true;
        }
    }
    if ((f & (1u | 2u | 8u)) != 0) {
        const float c = pairChange(p);
        bool hit = ((f & 1u) != 0 && c <= hold) || ((f & 2u) != 0 && c <= move);
        if (!hit && (f & 8u) != 0 && (flags & 8u) != 0 && code8(c) <= cap8) hit = pairZoneAlive(p);
        if (hit && (flags & 2u) != 0 && (f & ((flags & 32u) != 0 ? 4u : (4u | 8u))) != 0 &&
            abs(luma(perceptual(b.rgb)) - luma(perceptual(cleanedTex[p].rgb))) <= backgroundMatch) hit = false;
        if (hit) { o = a + t * (b - a); wrote = true; }
    }
    if (wrote) outTex[p] = o;
}
