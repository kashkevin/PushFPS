// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS HUD Guard, fast path, the soft-edge rule (stream "s13-hud"; pipeline/PushHudFastPass.h; CPU reference:
// pipeline/PushHudGuard.h pairMarkStill). Once per pair and only while the rule is on: for every pixel of the mark
// window, whether it is a core pixel of the mark (plan bit 32) and whether it passes the mark test in the pair at hand
// (still, or changing less than its surround). 0 not core, 1 fails, 2 passes. Its cost is that of the window (256 x 256
// px at most, up to 18 picture loads each), whatever the picture holds; the sparse passes read the result.
Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint2> planTex : register(t2);
RWTexture2D<uint> voteTex : register(u0);
cbuffer Constants : register(b0) {
    uint width, height, winX, outputMode;
    float hold, pad0, pad1, pad2;
    uint winY, winW, ring, voteMille;
    uint cap8, winH, pad3, pad4;
};
#define PUSH_HUD_VOTE_PASS
#include "PushHudPair.hlsli"

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= winW || id.y >= winH) return;
    const int2 q = int2(winX, winY) + int2(id.xy);
    uint v = 0;
    if (q.x < int(width) && q.y < int(height) && (planTex[q].x & 32u) != 0) v = pairMarkStill(q) ? 2u : 1u;
    voteTex[id.xy] = v;
}
