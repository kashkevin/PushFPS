// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the restore in a generated frame (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// PushHudAimReference::restore). 64 groups of 256 threads, one pixel of the aim window each (group g: rows 2g, 2g + 1),
// in place, before HUD Guard's compose: every pixel of both frames' regions where A and B agree within moveCodes in
// every channel (markDriftCodes only where both regions have kZone, HUD Guard's plan of the mark's soft-edge zone and
// core: its level can change between A and B; review 1 S2) gets A + t (B - A) (a still mark comes back whole; a moving
// background stays generated). Only when A's region is the frame before's (flags & 4), and not after a pair whose core
// was lost (record bit 16: the fill pass cleared this slot's region too).
#include "PushHudAim.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint> regionATex : register(t2);
Texture2D<uint> regionBTex : register(t3);
RWTexture2D<float4> genTex : register(u0);
RWByteAddressBuffer state : register(u1);

groupshared uint gRestored;

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    const uint pair = state.Load(S_PAIR * 4u);
    if ((pair & 2u) == 0u || (pair & 16u) != 0u || (flags & 4u) == 0u) return;
    if (tid == 0u) gRestored = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint2 q = uint2(tid % AIM_WINDOW, gid.x * AIM_GROUP_ROWS + tid / AIM_WINDOW);
    const uint ra = regionATex[q], rb = regionBTex[q];
    const int2 p = int2(int(winX), int(winY)) + int2(q);
    if ((ra & kHole) != 0u && (rb & kHole) != 0u && insidePicture(p)) {
        const float4 av = aTex[p], bv = bTex[p];
        if (agree(av, bv, ((ra & rb & kZone) != 0u) ? kMarkDriftCodes : kMoveCodes)) {
            const float3 ua = float3(codesOf(av)) / channelScale(), ub = float3(codesOf(bv)) / channelScale();
            const float3 m = ua + t * (ub - ua);
            genTex[p] = float4(quantize(m.r), quantize(m.g), quantize(m.b), av.a + t * (bv.a - av.a));
            InterlockedAdd(gRestored, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u && gRestored > 0u) state.InterlockedAdd((S_RESTORED + clamp(index, 1u, 4u) - 1u) * 4u, gRestored);
}
