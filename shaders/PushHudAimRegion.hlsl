// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the region (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h region /
// pushHudAimRegionBits and ringOffset). 64 groups of 256 threads, one pixel of the aim window each
// (PushHudAimBits.hlsli): the hole (the core grown by kMargin px within kMarginReach px of the aim point; every group
// builds the whole plane, group 0 counts it), its 3-px ring, this slot's region texture (the next pair reads it as A's;
// kZone where HUD Guard's plan holds the mark's zone); with a trusted d, the brightness plane's sums over the ring:
// B(x) - A(x - d) per channel, from A's refilled input inside A's own hole, else only from sources in neither region
// (review 1 M1); and the mark's core across the pair (review 1 S3, PushHudAimReference::coreAgreement): the pixels of
// the core in both regions and how many of them A and B agree on (within markDriftCodes where both have kZone, else
// moveCodes), for the fill pass's verdict.
#define AIM_GS_PLANES 3u   // 0 core, 1 A's region, 2 hole
#include "PushHudAimBits.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<float4> windowATex : register(t2);   // A's input in the window, as the generator holds it (read when flags & 8)
RWTexture2D<uint> regionTex : register(u0);    // this slot
RWByteAddressBuffer state : register(u1);
RWByteAddressBuffer planes : register(u2);

groupshared uint gOwn[40];   // the group's words of the seed (0-7), the mark (8-15), the zone (16-23), A's core (24-31), A's zone (32-39)
groupshared uint gRing[8];
groupshared uint gCount, gCoreN, gCoreOk;
groupshared int gPlane[15];

// Review 1 M1: A's input is a clean source only inside A's own refilled hole (slot 1, with A's input known: flags 8);
// elsewhere A's pixel counts only outside both regions (B's hole, slot 2, stands in for A's mark).
bool refilledSource(int2 p) {
    return (flags & 8u) != 0u && inWindow(p) && bitAt(1u, p.x - int(winX), p.y - int(winY)) != 0u;
}
float4 sourceA(int2 p) {
    if (refilledSource(p)) return windowATex[p - int2(int(winX), int(winY))];
    return aTex[p];
}

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    if ((state.Load(S_PAIR * 4u) & 2u) == 0u) return;   // no seed (uniform)
    const bool trusted = state.Load(W_TRUST * 4u) != 0u;
    const int2 d = int2(asint(state.Load(S_DX * 4u)), asint(state.Load(S_DY * 4u)));
    [unroll] for (uint h = 0u; h < 2u; ++h) {
        const uint w = tid + h * 256u;
        gBits[w] = planes.Load((PL_CORE * AIM_WORDS + w) * 4u);
        gBits[AIM_WORDS + w] = planes.Load((PL_HOLEA * AIM_WORDS + w) * 4u);
    }
    if (tid < 40u) {
        const uint s = tid / 8u;
        const uint plane = s == 0u ? PL_SEED : s == 1u ? PL_MARK : s == 2u ? PL_ZONE : s == 3u ? PL_COREA : PL_ZONEA;
        gOwn[tid] = planes.Load((plane * AIM_WORDS + gid.x * 8u + tid % 8u) * 4u);
    }
    if (tid < 15u) gPlane[tid] = 0;
    if (tid == 0u) { gCount = 0u; gCoreN = 0u; gCoreOk = 0u; }
    GroupMemoryBarrierWithGroupSync();
    uint n = 0u;
    [unroll] for (uint h2 = 0u; h2 < 2u; ++h2) {
        const uint w = tid + h2 * 256u;
        const uint hole = holeWord(0u, int(w / 4u), int(w % 4u));
        gBits[2u * AIM_WORDS + w] = hole;
        n += countbits(hole);
    }
    InterlockedAdd(gCount, n);
    GroupMemoryBarrierWithGroupSync();
    if (tid < 8u) {
        const uint w = gid.x * 8u + tid;
        gRing[tid] = ringWord(2u, int(w / 4u), int(w % 4u));
        planes.Store((PL_HOLE * AIM_WORDS + w) * 4u, gBits[2u * AIM_WORDS + w]);
    }
    if (tid == 0u && gid.x == 0u) state.Store(S_REGION * 4u, gCount);
    GroupMemoryBarrierWithGroupSync();
    const int2 q = groupPixel(gid.x, tid);
    const uint lw = localWord(tid), bitPos = uint(q.x) & 31u;
    const bool hole = bitAt(2u, q.x, q.y) != 0u, ring = ((gRing[lw] >> bitPos) & 1u) != 0u;
    const bool seed = ((gOwn[lw] >> bitPos) & 1u) != 0u, mark = ((gOwn[8u + lw] >> bitPos) & 1u) != 0u;
    const bool zone = ((gOwn[16u + lw] >> bitPos) & 1u) != 0u, coreA = ((gOwn[24u + lw] >> bitPos) & 1u) != 0u;
    const bool zoneA = ((gOwn[32u + lw] >> bitPos) & 1u) != 0u;
    regionTex[uint2(q)] = (hole ? kHole : 0u) | (ring ? kRing : 0u) | (seed ? kSeed : 0u) | (mark ? kCore : 0u) | (zone ? kZone : 0u);
    {   // the mark's core across the pair (A's core plane is clear when A's region is not the frame before's)
        const int2 p = int2(int(winX), int(winY)) + q;
        if (mark && coreA && insidePicture(p)) {
            InterlockedAdd(gCoreN, 1u);
            if (agree(aTex[p], bTex[p], (zone && zoneA) ? kMarkDriftCodes : kMoveCodes)) InterlockedAdd(gCoreOk, 1u);
        }
    }
    if (trusted && ring) {
        const int2 win = int2(int(winX), int(winY));
        const int2 p = win + q, s = p - d;
        const bool clearSrc = bitAt(1u, s.x - win.x, s.y - win.y) == 0u && bitAt(2u, s.x - win.x, s.y - win.y) == 0u;
        if (insidePicture(p) && insidePicture(s) && (refilledSource(s) || clearSrc)) {
            const int3 diff = int3(codesOf(bTex[p])) - int3(codesOf(sourceA(s)));
            const int u = q.x - 64, v = q.y - 64;
            InterlockedAdd(gPlane[0], 1); InterlockedAdd(gPlane[1], u); InterlockedAdd(gPlane[2], v);
            InterlockedAdd(gPlane[3], u * u); InterlockedAdd(gPlane[4], u * v); InterlockedAdd(gPlane[5], v * v);
            InterlockedAdd(gPlane[6], diff.x); InterlockedAdd(gPlane[7], diff.y); InterlockedAdd(gPlane[8], diff.z);
            InterlockedAdd(gPlane[9], u * diff.x); InterlockedAdd(gPlane[10], u * diff.y); InterlockedAdd(gPlane[11], u * diff.z);
            InterlockedAdd(gPlane[12], v * diff.x); InterlockedAdd(gPlane[13], v * diff.y); InterlockedAdd(gPlane[14], v * diff.z);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid < 15u && gPlane[tid] != 0) state.InterlockedAdd((W_PLANE + tid) * 4u, asuint(gPlane[tid]));
    if (tid == 15u && gCoreN > 0u) { state.InterlockedAdd(W_COREN * 4u, gCoreN); state.InterlockedAdd(W_COREOK * 4u, gCoreOk); }
}
