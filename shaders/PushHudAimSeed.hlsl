// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the seed (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h PushHudAimReference::seed). One
// group over the 128 x 128 px aim window: the pixels HUD Guard rebuilt in B's input (its output differs from B) into
// this slot's region texture, their count, and a fresh record (the later passes run only with a seed).
#include "PushHudAim.hlsli"

Texture2D<float4> bTex : register(t0);
Texture2D<float4> cleanedTex : register(t1);   // HUD Guard's output for B (the generator's input copy)
RWTexture2D<uint> regionTex : register(u0);    // R8_UINT 128 x 128, this slot
RWByteAddressBuffer state : register(u1);

groupshared uint gCount;

[numthreads(256, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    if (tid == 0u) gCount = 0u;
    GroupMemoryBarrierWithGroupSync();
    uint n = 0u;
    for (uint i = tid; i < AIM_PIXELS; i += 256u) {
        const int2 p = int2(int(winX + i % AIM_WINDOW), int(winY + i / AIM_WINDOW));
        const bool seed = insidePicture(p) && differs(bTex[p], cleanedTex[p]);
        regionTex[uint2(i % AIM_WINDOW, i / AIM_WINDOW)] = seed ? kSeed : 0u;
        n += seed ? 1u : 0u;
    }
    InterlockedAdd(gCount, n);
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        state.Store(S_PAIR * 4u, gCount > 0u ? 2u : 0u);
        state.Store(S_SEED * 4u, gCount);
        [unroll] for (uint w = S_DX; w <= S_MOVED; ++w) state.Store(w * 4u, 0u);
        state.Store(S_FRAME * 4u, frameNo);
        state.Store(S_REGION * 4u, 0u);
        [unroll] for (uint r = S_RESTORED; r < S_RESTORED + 4u; ++r) state.Store(r * 4u, 0u);
    }
}
