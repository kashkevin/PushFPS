// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the full-resolution motion candidates (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// PushHudAimReference::estimate / fineCost). One group per candidate of the 7 x 7 around 4 x the refined coarse result,
// and one more for no motion at all (the trust test): every group first takes the best of the coarse groups and refines
// it by +-1 coarse px (the same for all groups), then measures its own candidate over the full-resolution annulus
// (radius 40-72 px, every 2nd px) of A against B. One more group (AIM_FINE_SECOND) runs the unique-minimum test
// instead (review 1 S5): the cheapest coarse candidate beyond AIM_UNIQUE_REACH coarse px of the best (W_FIRST, W_SECOND). Every cost is zero-mean (the candidate's mean difference B - A taken
// out first, in a pass of its own), as the coarse search's; the unmoved alternative of the trust test keeps plain ones.
#include "PushHudAim.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint> coarseA : register(t2);
Texture2D<uint> coarseB : register(t3);
RWByteAddressBuffer state : register(u0);
RWByteAddressBuffer search : register(u1);    // the coarse groups' best (PushHudAimSearch)
RWByteAddressBuffer fine : register(u2);      // per candidate (storeCost)

groupshared uint gValid[256], gCost[256], gShare[256];
groupshared int gDx[256], gDy[256];
groupshared uint gTotal[9], gGood[9], gSum[9];
groupshared int gDiff[9];
groupshared int gCentre[2];
groupshared uint gGo, gSecond, gSecondIdx, gFirst;

void reduce256(uint tid) {
    [unroll] for (uint s = 128u; s > 0u; s >>= 1) {
        if (tid < s) {
            Cost x, y;
            x.valid = gValid[tid]; x.cost = gCost[tid]; x.share = gShare[tid]; x.dx = gDx[tid]; x.dy = gDy[tid];
            y.valid = gValid[tid + s]; y.cost = gCost[tid + s]; y.share = gShare[tid + s]; y.dx = gDx[tid + s]; y.dy = gDy[tid + s];
            const Cost r = better(x, y);
            gValid[tid] = r.valid; gCost[tid] = r.cost; gShare[tid] = r.share; gDx[tid] = r.dx; gDy[tid] = r.dy;
        }
        GroupMemoryBarrierWithGroupSync();
    }
}

// The zero-mean coarse sums of the 8 neighbours of (cx, cy) (+-1 coarse px), 32 threads each, into gTotal / gGood /
// gSum / gDiff [0..7] (zeroed before): first their mean differences, then the zero-mean sums.
void neighbourSums(int cx, int cy, uint tid) {
    const uint j8 = tid / 32u, sub = tid % 32u;
    const int nb8 = int(j8) < 4 ? int(j8) : int(j8) + 1;   // 0..8 without the centre (4)
    const int ndx = cx + nb8 % 3 - 1, ndy = cy + nb8 / 3 - 1;
    [loop] for (int phase = 0; phase < 2; ++phase) {
        const int c = AIM_REGION / 2, side = 2 * kRingOuter;
        const int mean = phase == 0 ? 0 : meanCode(gDiff[j8], gGood[j8]);
        uint total = 0u, good = 0u, sum = 0u;
        int diff = 0;
        for (int i = int(sub); i < side * side; i += 32) {
            const int x = i % side - kRingOuter, y = i / side - kRingOuter;
            const int r4 = (2 * x + 1) * (2 * x + 1) + (2 * y + 1) * (2 * y + 1);
            if (r4 < 4 * kRingInner * kRingInner || r4 > 4 * kRingOuter * kRingOuter) continue;
            total += 1u;
            const int2 a = int2(c + x, c + y), b = a + int2(ndx, ndy);
            if (b.x < 0 || b.y < 0 || b.x >= AIM_REGION || b.y >= AIM_REGION) continue;
            const uint va = coarseA[a], vb = coarseB[b];
            if (va == AIM_INVALID || vb == AIM_INVALID) continue;
            const int d = int(vb) - int(va);
            good += 1u; diff += d; sum += uint(abs(d - mean));
        }
        if (phase == 0) { InterlockedAdd(gTotal[j8], total); InterlockedAdd(gGood[j8], good); InterlockedAdd(gDiff[j8], diff); }
        else InterlockedAdd(gSum[j8], sum);
        GroupMemoryBarrierWithGroupSync();
    }
}

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x, k = gid.x;
    const uint pair = state.Load(S_PAIR * 4u);
    const bool active = (pair & 3u) != 0u && (flags & 1u) != 0u && (flags & 2u) == 0u;
    {   // every thread: one coarse group's best (AIM_SEARCH_GROUPS <= 256)
        Cost c = invalidCost();
        if (active && tid < AIM_SEARCH_GROUPS) c = loadCost(search, tid);
        gValid[tid] = c.valid; gCost[tid] = c.cost; gShare[tid] = c.share; gDx[tid] = c.dx; gDy[tid] = c.dy;
    }
    if (tid < 9u) { gTotal[tid] = 0u; gGood[tid] = 0u; gSum[tid] = 0u; gDiff[tid] = 0; }
    if (tid == 0u) { gSecond = 0xffffffffu; gSecondIdx = 0xffffffffu; gFirst = 0u; }
    GroupMemoryBarrierWithGroupSync();
    reduce256(tid);
    const uint coarseValid = gValid[0];
    const int bx = gDx[0], by = gDy[0];
    if (!active || coarseValid == 0u) {
        if (tid == 0u) storeCost(fine, k, invalidCost());
        return;   // uniform across the group
    }
    // The 8 neighbours of the coarse best, 32 threads each: first their mean differences, then the zero-mean sums.
    neighbourSums(bx, by, tid);
    if (tid == 0u) {
        Cost best;
        best.valid = coarseValid; best.cost = gCost[0]; best.share = gShare[0]; best.dx = bx; best.dy = by;
        [loop] for (uint j = 0u; j < 8u; ++j) {
            const int nb = int(j) < 4 ? int(j) : int(j) + 1;
            best = better(best, costOf(gSum[j], gGood[j], gTotal[j], bx + nb % 3 - 1, by + nb / 3 - 1));
        }
        gCentre[0] = AIM_COARSE * best.dx; gCentre[1] = AIM_COARSE * best.dy;
        gFirst = best.cost;
        gTotal[8] = 0u; gGood[8] = 0u; gSum[8] = 0u; gDiff[8] = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (k == AIM_FINE_SECOND) {   // the unique-minimum test (uniform; PushHudAimReference::estimate)
        // The cheapest grid candidate beyond AIM_UNIQUE_REACH coarse px of the grid's best, the first in the search's order
        // among equal costs, then refined by +-1 coarse px like the best (W_FIRST = the refined best).
        uint local = 0xffffffffu;
        for (uint j = tid; j < AIM_COARSE_SIDE * AIM_COARSE_SIDE; j += 256u) {
            const uint c = search.Load(AIM_COSTS + j * 4u);
            const int jx = -AIM_SEARCH + 2 * int(j % AIM_COARSE_SIDE), jy = -AIM_SEARCH + 2 * int(j / AIM_COARSE_SIDE);
            if (c != 0xffffffffu && max(abs(jx - bx), abs(jy - by)) > AIM_UNIQUE_REACH) local = min(local, c);
        }
        InterlockedMin(gSecond, local);
        GroupMemoryBarrierWithGroupSync();
        uint first = 0xffffffffu;
        for (uint j2 = tid; j2 < AIM_COARSE_SIDE * AIM_COARSE_SIDE; j2 += 256u) {
            const uint c = search.Load(AIM_COSTS + j2 * 4u);
            const int jx = -AIM_SEARCH + 2 * int(j2 % AIM_COARSE_SIDE), jy = -AIM_SEARCH + 2 * int(j2 / AIM_COARSE_SIDE);
            if (c == gSecond && c != 0xffffffffu && max(abs(jx - bx), abs(jy - by)) > AIM_UNIQUE_REACH) first = min(first, j2);
        }
        InterlockedMin(gSecondIdx, first);
        if (tid < 8u) { gTotal[tid] = 0u; gGood[tid] = 0u; gSum[tid] = 0u; gDiff[tid] = 0; }
        GroupMemoryBarrierWithGroupSync();
        uint second = gSecond;
        if (second != 0xffffffffu) {   // uniform
            const int sx = -AIM_SEARCH + 2 * int(gSecondIdx % AIM_COARSE_SIDE), sy = -AIM_SEARCH + 2 * int(gSecondIdx / AIM_COARSE_SIDE);
            neighbourSums(sx, sy, tid);
            [loop] for (uint j3 = 0u; j3 < 8u; ++j3) {
                const int nb = int(j3) < 4 ? int(j3) : int(j3) + 1;
                const Cost c = costOf(gSum[j3], gGood[j3], gTotal[j3], sx + nb % 3 - 1, sy + nb / 3 - 1);
                if (c.valid != 0u) second = min(second, c.cost);
            }
        }
        if (tid == 0u) { state.Store(W_FIRST * 4u, gFirst); state.Store(W_SECOND * 4u, second); }
        return;
    }
    // This group's candidate over the full-resolution annulus.
    const int fx = k == AIM_FINE_STILL ? 0 : gCentre[0] + int(k % AIM_FINE_SIDE) - AIM_REFINE;
    const int fy = k == AIM_FINE_STILL ? 0 : gCentre[1] + int(k / AIM_FINE_SIDE) - AIM_REFINE;
    const int2 centre = int2(int(width / 2u), int(height / 2u));
    const int side = kFineOuter + 1;   // grid points -72, -70, ..., 72: 73 per row
    // The unmoved alternative (k == AIM_FINE_STILL) keeps plain absolute differences: the picture left as it was, level
    // included (PushHudAimReference::estimate).
    [loop] for (int phase = 0; phase < 2; ++phase) {
        const int mean = (phase == 0 || k == AIM_FINE_STILL) ? 0 : meanCode(gDiff[8], gGood[8]);
        uint total = 0u, good = 0u, sum = 0u;
        int diff = 0;
        for (int i = int(tid); i < side * side; i += 256) {
            const int x = 2 * (i % side) - kFineOuter, y = 2 * (i / side) - kFineOuter;
            const int r2 = x * x + y * y;
            if (r2 < kFineInner * kFineInner || r2 > kFineOuter * kFineOuter) continue;
            total += 1u;
            const int2 a = centre + int2(x, y), b = a + int2(fx, fy);
            if (!insidePicture(a) || !insidePicture(b)) continue;
            const int d = int(lumaOf(bTex[b])) - int(lumaOf(aTex[a]));
            good += 1u; diff += d; sum += uint(abs(d - mean));
        }
        if (phase == 0) { InterlockedAdd(gTotal[8], total); InterlockedAdd(gGood[8], good); InterlockedAdd(gDiff[8], diff); }
        else InterlockedAdd(gSum[8], sum);
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid == 0u) {
        storeCost(fine, k, costOf(gSum[8], gGood[8], gTotal[8], fx, fy));
        // The candidate's mean difference B - A (the unmoved one keeps plain differences: 0), the level the join test takes
        // out (PushHudAimReference::fineCost mean; re-check 1 N1).
        fine.Store(AIM_FINE_MEANS + k * 4u, asuint(k == AIM_FINE_STILL ? 0 : meanCode(gDiff[8], gGood[8])));
    }
}
