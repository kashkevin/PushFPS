// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the coarse motion search (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// PushHudAimReference::estimate / coarseCost): every 2nd coarse shift in +-80 coarse px (81 x 81 candidates, 64 per
// group), the mean absolute difference of the coarse annulus (radius 10-18 coarse px) of A against B moved by the
// candidate, zero-mean (the candidate's mean difference taken out first: a change of the picture's level does not
// mislead it); each group writes its best (the search's comparator: a total order, so grouping does not matter).
// Nothing without a seed in B, on a reset pair or without A's coarse image (flags 1 / 2).
#include "PushHudAim.hlsli"

Texture2D<uint> coarseA : register(t0);
Texture2D<uint> coarseB : register(t1);
RWByteAddressBuffer state : register(u0);
RWByteAddressBuffer search : register(u1);    // per group: one candidate (storeCost)

groupshared uint gValid[64], gCost[64], gShare[64];
groupshared int gDx[64], gDy[64];

Cost coarseCost(int dx, int dy) {
    const int c = AIM_REGION / 2;
    uint total = 0u, valid = 0u, sum = 0u;
    int diff = 0;
    [loop] for (int phase = 0; phase < 2; ++phase) {
        const int mean = phase == 0 ? 0 : meanCode(diff, valid);
        [loop] for (int y = -kRingOuter; y < kRingOuter; ++y)
            [loop] for (int x = -kRingOuter; x < kRingOuter; ++x) {
                const int r4 = (2 * x + 1) * (2 * x + 1) + (2 * y + 1) * (2 * y + 1);
                if (r4 < 4 * kRingInner * kRingInner || r4 > 4 * kRingOuter * kRingOuter) continue;
                if (phase == 0) total += 1u;
                const int2 a = int2(c + x, c + y), b = a + int2(dx, dy);
                if (b.x < 0 || b.y < 0 || b.x >= AIM_REGION || b.y >= AIM_REGION) continue;
                const uint va = coarseA[a], vb = coarseB[b];
                if (va == AIM_INVALID || vb == AIM_INVALID) continue;
                const int d = int(vb) - int(va);
                if (phase == 0) { valid += 1u; diff += d; }
                else sum += uint(abs(d - mean));
            }
    }
    return costOf(sum, valid, total, dx, dy);
}

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x, k = gid.x * 64u + tid;
    const uint pair = state.Load(S_PAIR * 4u);
    const bool active = (pair & 3u) != 0u && (flags & 1u) != 0u && (flags & 2u) == 0u;
    Cost c = invalidCost();
    if (active && k < AIM_COARSE_SIDE * AIM_COARSE_SIDE) c = coarseCost(-AIM_SEARCH + 2 * int(k % AIM_COARSE_SIDE), -AIM_SEARCH + 2 * int(k / AIM_COARSE_SIDE));
    gValid[tid] = c.valid; gCost[tid] = c.cost; gShare[tid] = c.share; gDx[tid] = c.dx; gDy[tid] = c.dy;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 32u; s > 0u; s >>= 1) {
        if (tid < s) {
            Cost x, y;
            x.valid = gValid[tid]; x.cost = gCost[tid]; x.share = gShare[tid]; x.dx = gDx[tid]; x.dy = gDy[tid];
            y.valid = gValid[tid + s]; y.cost = gCost[tid + s]; y.share = gShare[tid + s]; y.dx = gDx[tid + s]; y.dy = gDy[tid + s];
            const Cost r = better(x, y);
            gValid[tid] = r.valid; gCost[tid] = r.cost; gShare[tid] = r.share; gDx[tid] = r.dx; gDy[tid] = r.dy;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid == 0u) {
        Cost r;
        r.valid = gValid[0]; r.cost = gCost[0]; r.share = gShare[0]; r.dx = gDx[0]; r.dy = gDy[0];
        storeCost(search, gid.x, r);
    }
}
