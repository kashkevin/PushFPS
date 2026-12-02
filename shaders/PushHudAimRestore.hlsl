// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the restore in a generated frame (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// PushHudAimReference::restore). One group over the aim window, in place, before HUD Guard's compose: every pixel of both
// frames' regions where A and B agree within moveCodes in every channel (markDriftCodes on the mark's own pixels, kCore in
// both: its level can change between A and B) gets A + t (B - A) (a still mark comes back whole; a moving background
// stays generated). Only when A's region is the frame before's (flags & 4).
#include "PushHudAim.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint> regionATex : register(t2);
Texture2D<uint> regionBTex : register(t3);
RWTexture2D<float4> genTex : register(u0);
RWByteAddressBuffer state : register(u1);

groupshared uint gRestored;

[numthreads(256, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    if ((state.Load(S_PAIR * 4u) & 2u) == 0u || (flags & 4u) == 0u) return;
    if (tid == 0u) gRestored = 0u;
    GroupMemoryBarrierWithGroupSync();
    const int2 win = int2(int(winX), int(winY));
    uint restored = 0u;
    for (uint i = tid; i < AIM_PIXELS; i += 256u) {
        const uint2 q = uint2(i % AIM_WINDOW, i / AIM_WINDOW);
        const uint ra = regionATex[q], rb = regionBTex[q];
        if ((ra & kHole) == 0u || (rb & kHole) == 0u) continue;
        const int2 p = win + int2(q);
        if (!insidePicture(p)) continue;
        const float4 av = aTex[p], bv = bTex[p];
        if (!agree(av, bv, ((ra & rb & kCore) != 0u) ? kMarkDriftCodes : kMoveCodes)) continue;
        const float3 ua = float3(codesOf(av)) / channelScale(), ub = float3(codesOf(bv)) / channelScale();
        const float3 m = ua + t * (ub - ua);
        genTex[p] = float4(quantize(m.r), quantize(m.g), quantize(m.b), av.a + t * (bv.a - av.a));
        restored += 1u;
    }
    InterlockedAdd(gRestored, restored);
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) state.Store((S_RESTORED + clamp(index, 1u, 4u) - 1u) * 4u, gRestored);
}
