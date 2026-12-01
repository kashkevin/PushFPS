// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS HUD Guard, fast path (stream "s13-hud"; pipeline/PushHudFastPass.h; CPU reference: pipeline/PushHudGuard.h
// cleansPrior / cleanPrior): the pre-clean of frame generation's input, sparse. The caller has copied the real frame B
// into the output; this pass visits only the tiles of the clean list (PushHudPlan) and rebuilds, from the nearest pixels
// outside the clean area and the mark's zone along 8 directions (weights 1 / distance), every pixel whose element is
// still there in the pair at hand: the clean area beside a cleaned pixel that holds still, the mark's zone while the
// mark is alive. Nothing else is written.
Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint2> planTex : register(t2);
Texture2D<uint> listTex : register(t3);
Texture2D<uint> voteTex : register(t4);        // PushHudVote's result for this pair (only read when flags & 8)
RWTexture2D<float4> outTex : register(u0);
cbuffer Constants : register(b0) {
    uint width, height, tilesX, outputMode;
    float hold, pad0, pad1, pad2;
    uint flags, reach, winXY, winWH;           // flags: 8 mark rule; the mark window, x | y << 16 and w | h << 16
    uint pad3, minCore, grow, fillReach;
};
#include "PushHudPair.hlsli"

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tile = listTex[uint2(gid.x % tilesX, gid.x / tilesX)];
    const int2 p = int2(tile % tilesX, tile / tilesX) * 16 + int2(gtid.xy);
    if (p.x >= int(width) || p.y >= int(height)) return;
    const uint f = planTex[p].x;
    if ((f & (4u | 8u)) == 0) return;
    bool rebuild = (f & 4u) != 0 && pairRingAlive(p);
    if (!rebuild && (f & 8u) != 0 && (flags & 8u) != 0) rebuild = pairZoneAlive(p);
    if (!rebuild) return;
    const int2 dirs[8] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1), int2(1, -1), int2(-1, 1)};
    float3 sum = 0;
    float weight = 0;
    [loop] for (int d = 0; d < 8; ++d)
        [loop] for (uint k = 1; k <= fillReach; ++k) {
            const int2 q = p + dirs[d] * int(k);
            if (q.x < 0 || q.y < 0 || q.x >= int(width) || q.y >= int(height)) break;
            if ((planTex[q].x & (4u | 8u)) != 0) continue;
            const float w = 1.0 / float(k);
            sum += w * bTex[q].rgb;
            weight += w;
            break;
        }
    if (weight > 0) outTex[p] = float4(sum / weight, bTex[p].a);
}
