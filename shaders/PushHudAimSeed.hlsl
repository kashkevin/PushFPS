// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the seed (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h PushHudAimReference::seed).
// 64 groups of 256 threads, one pixel of the 128 x 128 px aim window each (PushHudAimBits.hlsli): the pixels HUD Guard
// rebuilt in B's input (its output differs from B) into this slot's region texture and the seed plane, their count and
// the record's seed bit (the later passes run only with a seed); the other planes the region needs from this frame's
// inputs (what HUD Guard's plan composes and where it holds the mark's zone; A's region: its hole, core and zone); and,
// when the motion is searched, A's texture over the
// full-resolution annulus for the trust test (every group a part of its samples). find() zeroes the record before.
#define AIM_GS_PLANES 1u
#include "PushHudAimBits.hlsli"

Texture2D<float4> bTex : register(t0);
Texture2D<float4> cleanedTex : register(t1);   // HUD Guard's output for B (the generator's input copy)
Texture2D<uint2> planTex : register(t2);       // HUD Guard's plan (x: kPushHudPlan* bits)
Texture2D<uint> regionATex : register(t3);     // A's region (read when flags & 4)
Texture2D<float4> aTex : register(t4);
RWTexture2D<uint> regionTex : register(u0);    // R8_UINT 128 x 128, this slot
RWByteAddressBuffer state : register(u1);
RWByteAddressBuffer planes : register(u2);

groupshared uint gWords[48];   // the group's 8 words of the seed, composed, A's hole, zone, A's core and A's zone planes
groupshared uint gCount, gTexSum, gTexN;

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    if (tid < 48u) gWords[tid] = 0u;
    if (tid == 0u) { gCount = 0u; gTexSum = 0u; gTexN = 0u; }
    GroupMemoryBarrierWithGroupSync();
    const int2 q = groupPixel(gid.x, tid);
    const int2 p = int2(int(winX), int(winY)) + q;
    const bool inside = insidePicture(p);
    bool seed = false, comp = false, zone = false;
    if (inside) {
        seed = differs(bTex[p], cleanedTex[p]);
        const uint plan = planTex[p].x;
        comp = (plan & (1u | 8u)) != 0u;
        zone = (plan & kPlanZone) != 0u;
    }
    regionTex[uint2(q)] = seed ? kSeed : 0u;
    const uint ra = (flags & 4u) != 0u ? regionATex[uint2(q)] : 0u;
    const uint lw = localWord(tid), bit = 1u << (uint(q.x) & 31u);
    if (seed) { InterlockedOr(gWords[lw], bit); InterlockedAdd(gCount, 1u); }
    if (comp) InterlockedOr(gWords[8u + lw], bit);
    if ((ra & kHole) != 0u) InterlockedOr(gWords[16u + lw], bit);
    if (zone) InterlockedOr(gWords[24u + lw], bit);
    if ((ra & kCore) != 0u) InterlockedOr(gWords[32u + lw], bit);
    if ((ra & kZone) != 0u) InterlockedOr(gWords[40u + lw], bit);
    // A's texture over the full-resolution annulus (radius kFineInner..kFineOuter, every 2nd px): the trust test's samples
    // (PushHudAimReference::estimate), only when the motion is searched (flags 1, not 2).
    if ((flags & 1u) != 0u && (flags & 2u) == 0u) {
        const int side = kFineOuter + 1;
        const int i = int(gid.x * 256u + tid);
        if (i < side * side) {
            const int x = 2 * (i % side) - kFineOuter, y = 2 * (i / side) - kFineOuter;
            const int r2 = x * x + y * y;
            const int2 a = int2(int(width / 2u), int(height / 2u)) + int2(x, y);
            if (r2 >= kFineInner * kFineInner && r2 <= kFineOuter * kFineOuter && insidePicture(a) && insidePicture(a + int2(1, 1))) {
                const uint c0 = lumaOf(aTex[a]), c1 = lumaOf(aTex[a + int2(1, 0)]), c2 = lumaOf(aTex[a + int2(0, 1)]);
                InterlockedAdd(gTexSum, (c0 > c1 ? c0 - c1 : c1 - c0) + (c0 > c2 ? c0 - c2 : c2 - c0));
                InterlockedAdd(gTexN, 1u);
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid < 48u) {   // PL_SEED, PL_COMP, PL_HOLEA, then PL_ZONE, PL_COREA, PL_ZONEA
        const uint s = tid / 8u;
        planes.Store(((s < 3u ? s : s + 3u) * AIM_WORDS + gid.x * 8u + tid % 8u) * 4u, gWords[tid]);
    }
    if (tid == 0u) {
        if (gCount > 0u) { state.InterlockedAdd(S_SEED * 4u, gCount); state.InterlockedOr(S_PAIR * 4u, 2u); }
        if (gTexN > 0u) { state.InterlockedAdd(W_TEXSUM * 4u, gTexSum); state.InterlockedAdd(W_TEXN * 4u, gTexN); }
        if (gid.x == 0u) state.Store(S_FRAME * 4u, frameNo);
    }
}
