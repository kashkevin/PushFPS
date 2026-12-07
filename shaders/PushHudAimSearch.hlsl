// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the coarse motion search (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// PushHudAimReference::estimate / coarseCost): every 2nd coarse shift in +-80 coarse px (81 x 81 candidates, 32 per
// group of 256 threads, 8 threads per candidate), the mean absolute difference of the coarse annulus (radius 10-18 coarse
// px) of A against B moved by the candidate, zero-mean (the candidate's mean difference taken out first: a change of the
// picture's level does not mislead it); each group writes its best (the search's comparator: a total order, so grouping
// does not matter) and every candidate's cost (at AIM_COSTS: the unique-minimum test, review 1 S5). Nothing without a
// seed in B, on a reset pair or without A's coarse image (flags 1 / 2).
#include "PushHudAim.hlsli"

Texture2D<uint> coarseA : register(t0);
Texture2D<uint> coarseB : register(t1);
RWByteAddressBuffer state : register(u0);
RWByteAddressBuffer search : register(u1);    // per group: one candidate (storeCost)

groupshared uint gTotal[32], gGood[32], gSum[32];
groupshared int gDiff[32];
groupshared uint gValid[32], gCost[32], gShare[32];
groupshared int gDx[32], gDy[32];

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x, slot = tid / AIM_SEARCH_LANES, lane = tid % AIM_SEARCH_LANES;
    const uint pair = state.Load(S_PAIR * 4u);
    const bool active = (pair & 3u) != 0u && (flags & 1u) != 0u && (flags & 2u) == 0u;
    if (!active) {   // uniform
        if (tid == 0u) storeCost(search, gid.x, invalidCost());
        return;
    }
    const uint k = gid.x * 32u + slot;
    const bool candidate = k < AIM_COARSE_SIDE * AIM_COARSE_SIDE;
    const int dx = -AIM_SEARCH + 2 * int(k % AIM_COARSE_SIDE), dy = -AIM_SEARCH + 2 * int(k / AIM_COARSE_SIDE);
    if (tid < 32u) { gTotal[tid] = 0u; gGood[tid] = 0u; gSum[tid] = 0u; gDiff[tid] = 0; }
    GroupMemoryBarrierWithGroupSync();
    const int c = AIM_REGION / 2, side = 2 * kRingOuter;
    [loop] for (int phase = 0; phase < 2; ++phase) {
        const int mean = phase == 0 ? 0 : meanCode(gDiff[slot], gGood[slot]);
        uint total = 0u, good = 0u, sum = 0u;
        int diff = 0;
        if (candidate) {
            for (int i = int(lane); i < side * side; i += int(AIM_SEARCH_LANES)) {
                const int x = i % side - kRingOuter, y = i / side - kRingOuter;
                const int r4 = (2 * x + 1) * (2 * x + 1) + (2 * y + 1) * (2 * y + 1);
                if (r4 < 4 * kRingInner * kRingInner || r4 > 4 * kRingOuter * kRingOuter) continue;
                total += 1u;
                const int2 a = int2(c + x, c + y), b = a + int2(dx, dy);
                if (b.x < 0 || b.y < 0 || b.x >= AIM_REGION || b.y >= AIM_REGION) continue;
                const uint va = coarseA[a], vb = coarseB[b];
                if (va == AIM_INVALID || vb == AIM_INVALID) continue;
                const int dd = int(vb) - int(va);
                good += 1u; diff += dd; sum += uint(abs(dd - mean));
            }
        }
        if (phase == 0) { InterlockedAdd(gTotal[slot], total); InterlockedAdd(gGood[slot], good); InterlockedAdd(gDiff[slot], diff); }
        else InterlockedAdd(gSum[slot], sum);
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0u) {
        Cost r = invalidCost();
        if (candidate) {
            r = costOf(gSum[slot], gGood[slot], gTotal[slot], dx, dy);
            search.Store(AIM_COSTS + k * 4u, r.valid != 0u ? r.cost : 0xffffffffu);
        }
        gValid[slot] = r.valid; gCost[slot] = r.cost; gShare[slot] = r.share; gDx[slot] = r.dx; gDy[slot] = r.dy;
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 16u; s > 0u; s >>= 1) {
        if (tid < s) {
            Cost x, y;
            x.valid = gValid[tid]; x.cost = gCost[tid]; x.share = gShare[tid]; x.dx = gDx[tid]; x.dy = gDy[tid];
            y.valid = gValid[tid + s]; y.cost = gCost[tid + s]; y.share = gShare[tid + s]; y.dx = gDx[tid + s]; y.dy = gDy[tid + s];
            const Cost m = better(x, y);
            gValid[tid] = m.valid; gCost[tid] = m.cost; gShare[tid] = m.share; gDx[tid] = m.dx; gDy[tid] = m.dy;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid == 0u) {
        Cost r;
        r.valid = gValid[0]; r.cost = gCost[0]; r.share = gShare[0]; r.dx = gDx[0]; r.dy = gDy[0];
        storeCost(search, gid.x, r);
    }
}
