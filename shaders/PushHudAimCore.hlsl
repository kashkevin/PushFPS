// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the trust test and the region's core (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// estimate (trust) and region). 64 groups of 256 threads, one pixel of the aim window each (PushHudAimBits.hlsli):
//   every group: the best full-resolution candidate (the same in every group), trusted with texture (the seed pass's
//   sums), when it explains the annulus clearly better than no motion (or is at most 2 px) and when the coarse minimum
//   is unique (the fine pass's W_FIRST / W_SECOND; review 1 S5); group 0 writes it to the record (S_DX, S_DY,
//   S_TEXTURE, S_SHARE, the trusted bit, bit 32 when the minimum was not unique, W_TRUST);
//   per pixel of the group: the composed pixels the seed encloses (a seed pixel within kCloseReach px left, right, above
//   and below) and, with a trusted d, the pixels within kReach px of the seed (square) that do not move with the
//   background (|B(x) - A(x - d) - level| above kMismatchCodes, level = the best candidate's mean change B - A at d,
//   re-check 1 N1; A(x - d) outside A's region): the group's words of the mark
//   (seed + enclosed) and of the core (mark + those) planes.
#define AIM_GS_PLANES 3u   // 0 seed, 1 composed, 2 A's region (as the planes buffer's first three)
#include "PushHudAimBits.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
RWByteAddressBuffer state : register(u0);
RWByteAddressBuffer planes : register(u1);
RWByteAddressBuffer fine : register(u2);

groupshared uint gValid[64], gCost[64], gShare[64];
groupshared int gDx[64], gDy[64], gMean[64];
groupshared int gMotion[4];   // dx, dy, trusted, level
groupshared uint gEncl[8], gNear[8], gJoin[8];

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    const uint pair = state.Load(S_PAIR * 4u);
    if ((pair & 2u) == 0u) return;   // no seed: nothing to do (uniform)
    const bool searched = (flags & 1u) != 0u && (flags & 2u) == 0u;
    if (tid < 64u) {
        Cost c = invalidCost();
        int mean = 0;
        if (searched && tid < AIM_FINE_SIDE * AIM_FINE_SIDE) { c = loadCost(fine, tid); mean = asint(fine.Load(AIM_FINE_MEANS + tid * 4u)); }
        gValid[tid] = c.valid; gCost[tid] = c.cost; gShare[tid] = c.share; gDx[tid] = c.dx; gDy[tid] = c.dy; gMean[tid] = mean;
    }
    if (tid < 8u) gJoin[tid] = 0u;
    // The seed, composed and A's region planes, every word (the enclosure looks kCloseReach rows away).
    [unroll] for (uint h = 0u; h < 6u; ++h) gBits[tid + h * 256u] = planes.Load((tid + h * 256u) * 4u);
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r = 32u; r > 0u; r >>= 1) {
        if (tid < r) {
            Cost x, y;
            x.valid = gValid[tid]; x.cost = gCost[tid]; x.share = gShare[tid]; x.dx = gDx[tid]; x.dy = gDy[tid];
            y.valid = gValid[tid + r]; y.cost = gCost[tid + r]; y.share = gShare[tid + r]; y.dx = gDx[tid + r]; y.dy = gDy[tid + r];
            const Cost m = better(x, y);
            const bool tookY = m.valid == y.valid && m.cost == y.cost && m.dx == y.dx && m.dy == y.dy;   // (x, y differ in d)
            gMean[tid] = tookY ? gMean[tid + r] : gMean[tid];
            gValid[tid] = m.valid; gCost[tid] = m.cost; gShare[tid] = m.share; gDx[tid] = m.dx; gDy[tid] = m.dy;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid == 0u) {
        const bool found = gValid[0] != 0u;
        const uint texN = state.Load(W_TEXN * 4u);
        const uint tex = (found && texN > 0u) ? state.Load(W_TEXSUM * 4u) / texN : 0u;
        const Cost still = loadCost(fine, AIM_FINE_STILL);
        bool trusted = found && tex >= kMinTexture;
        if (trusted && max(abs(gDx[0]), abs(gDy[0])) > 2) trusted = still.valid != 0u && 5u * gCost[0] <= 4u * still.cost;
        const bool unique = uniqueMinimum(state.Load(W_FIRST * 4u), state.Load(W_SECOND * 4u));
        trusted = trusted && unique;
        gMotion[0] = found ? gDx[0] : 0; gMotion[1] = found ? gDy[0] : 0; gMotion[2] = trusted ? 1 : 0; gMotion[3] = found ? gMean[0] : 0;
        if (gid.x == 0u) {
            state.Store(S_DX * 4u, asuint(gMotion[0])); state.Store(S_DY * 4u, asuint(gMotion[1]));
            state.Store(S_TEXTURE * 4u, tex); state.Store(S_SHARE * 4u, found ? gShare[0] : 0u);
            state.Store(S_PAIR * 4u, (pair & ~(4u | 32u)) | (trusted ? 4u : 0u) | ((found && !unique) ? 32u : 0u));
            state.Store(W_TRUST * 4u, trusted ? 1u : 0u);
        }
    }
    // The group's 8 words: the composed pixels the seed encloses (threads 0-7), the seed's surroundings (8-15).
    if (tid < 16u) {
        const uint w = gid.x * 8u + tid % 8u;
        const int y = int(w / 4u), cb = int(w % 4u);
        if (tid < 8u) {
            const uint l = spanRow(0u, y, cb, -kCloseReach, -1), rt = spanRow(0u, y, cb, 1, kCloseReach);
            uint up = 0u, dn = 0u;
            for (int k = 1; k <= kCloseReach; ++k) { up |= planeWord(0u, y - k, cb); dn |= planeWord(0u, y + k, cb); }
            gEncl[tid] = ~planeWord(0u, y, cb) & planeWord(1u, y, cb) & l & rt & up & dn;
        } else {
            uint around = 0u;
            for (int dy = -kReach; dy <= kReach; ++dy) around |= spanRow(0u, y + dy, cb, -kReach, kReach);
            gNear[tid - 8u] = around;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    // This pixel: joined when d is trusted, it is near the seed (not in it) and does not move with the background.
    const int2 d = int2(gMotion[0], gMotion[1]);
    const int2 q = groupPixel(gid.x, tid);
    const uint lw = localWord(tid), bitPos = uint(q.x) & 31u;
    if (gMotion[2] != 0 && ((gNear[lw] >> bitPos) & 1u) != 0u && bitAt(0u, q.x, q.y) == 0u) {
        const int2 win = int2(int(winX), int(winY));
        const int2 p = win + q, s = p - d;
        if (insidePicture(p) && insidePicture(s) && bitAt(2u, s.x - win.x, s.y - win.y) == 0u) {
            const uint lumaB = lumaOf(bTex[p]), lumaA = lumaOf(aTex[s]);
            if (abs(int(lumaB) - int(lumaA) - gMotion[3]) > int(kMismatchCodes)) InterlockedOr(gJoin[lw], 1u << bitPos);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid < 8u) {
        const uint w = gid.x * 8u + tid;
        const uint mark = gBits[w] | gEncl[tid];   // the seed (slot 0) and what it encloses
        planes.Store((PL_MARK * AIM_WORDS + w) * 4u, mark);
        planes.Store((PL_CORE * AIM_WORDS + w) * 4u, mark | gJoin[tid]);
    }
}
