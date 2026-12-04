// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS HUD Guard, step 1 (pipeline/PushHudGuard.h, PushHudGuardReference::update): per pixel the luma change of this
// real frame against the previous one and the largest luma difference to its 4 neighbours in this frame, both rounded to
// 1/255 as R8G8_UNORM stores them (BT.709 weights, BT.2020 for HDR10 PQ); per 16 x 16 tile (one thread group) how many
// pixels moved (step 2's early-out and surround share); group (0, 0) also clears the evidence counters.
Texture2D<float4> currentTex : register(t0);
Texture2D<float4> previousTex : register(t1);
RWTexture2D<float2> changeTex : register(u0);
RWTexture2D<uint> tileTex : register(u1);
RWByteAddressBuffer counters : register(u2);
cbuffer Constants : register(b0) {
    uint width, height, reset, outputMode;   // outputMode: 0 sRGB, 1 scRGB (linear), 2 PQ
    float move, still, pad1, pad2;   // tiles count box-mean change above `still` (review 2 SHOULD 2, review 3 MUST 1)
    uint pad3, pad4, pad5, pad6;
};
float3 perceptual(float3 v) { return outputMode == 1 ? sqrt(max(v, 0) / 2.5) : v; }
float luma(float3 v) {
    return outputMode == 2 ? 0.2627 * v.r + 0.6780 * v.g + 0.0593 * v.b : 0.2126 * v.r + 0.7152 * v.g + 0.0722 * v.b;
}
float lumaAt(int2 p) { return luma(perceptual(currentTex[clamp(p, int2(0, 0), int2(width - 1, height - 1))].rgb)); }
float quantize(float c) { return floor(saturate(c) * 255.0 + 0.5) / 255.0; }
groupshared uint gMoving;
groupshared float gLumaA[18][18], gLumaB[18][18];   // review 3 MUST 1: the group's 16 x 16 luma plus a 1-px apron

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (gi == 0) gMoving = 0;
    // The tile's luma of B and A with a 1-px apron, clamped at the picture's edge (324 values, 256 threads).
    const int2 origin = int2(gid.xy) * 16 - 1;
    for (uint k = gi; k < 18 * 18; k += 256) {
        const int2 q = clamp(origin + int2(k % 18, k / 18), int2(0, 0), int2(width - 1, height - 1));
        gLumaB[k / 18][k % 18] = luma(perceptual(currentTex[q].rgb));
        gLumaA[k / 18][k % 18] = luma(perceptual(previousTex[q].rgb));
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x < width && id.y < height) {
        float2 q = float2(0, 0);
        if (reset == 0) {
            const int2 p = int2(id.xy);
            const float l = lumaAt(p);
            const float c = abs(l - luma(perceptual(previousTex[id.xy].rgb)));
            const float k = max(max(abs(l - lumaAt(p + int2(1, 0))), abs(l - lumaAt(p - int2(1, 0)))),
                                max(abs(l - lumaAt(p + int2(0, 1))), abs(l - lumaAt(p - int2(0, 1)))));
            q = float2(quantize(c), quantize(k));
        }
        changeTex[id.xy] = q;
        if (reset == 0) {
            // Changed for the surround count: the 3 x 3 box mean of luma moved more than `still` (CPU:
            // pushHudGuardBoxChange, same summation order, rounded to 1/4096): independent noise does not count.
            const uint2 l = id.xy - gid.xy * 16 + 1;
            float sa = 0, sb = 0;
            [unroll] for (int dy = -1; dy <= 1; ++dy)
                [unroll] for (int dx = -1; dx <= 1; ++dx) { sa += gLumaA[l.y + dy][l.x + dx]; sb += gLumaB[l.y + dy][l.x + dx]; }
            if (floor(abs(sb - sa) / 9.0 * 4096.0 + 0.5) / 4096.0 > still) InterlockedAdd(gMoving, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        tileTex[gid.xy] = gMoving;
        if (gid.x == 0 && gid.y == 0) { counters.Store4(0, uint4(0, 0, 0, 0)); counters.Store4(16, uint4(0, 0, 0, 0)); }
    }
}
