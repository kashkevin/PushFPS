// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the motion search's coarse image of B (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// PushHudAimReference::coarse): 4 x 4 sums of luma codes in the 768 x 768 px region around the centre, 0xffff where a
// block leaves the picture. Kept per slot: the next pair reads it as A's.
#include "PushHudAim.hlsli"

Texture2D<float4> bTex : register(t0);
RWTexture2D<uint> coarseTex : register(u0);   // R16_UINT 192 x 192, this slot

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= uint(AIM_REGION) || id.y >= uint(AIM_REGION)) return;
    const int ox = int(width / 2u) - AIM_REGION * AIM_COARSE / 2, oy = int(height / 2u) - AIM_REGION * AIM_COARSE / 2;
    const int2 p0 = int2(ox + int(id.x) * AIM_COARSE, oy + int(id.y) * AIM_COARSE);
    uint v = AIM_INVALID;
    if (insidePicture(p0) && insidePicture(p0 + int2(3, 3))) {
        v = 0u;
        [unroll] for (int y = 0; y < 4; ++y)
            [unroll] for (int x = 0; x < 4; ++x) v += lumaOf(bTex[p0 + int2(x, y)]);
    }
    coarseTex[id.xy] = v;
}
