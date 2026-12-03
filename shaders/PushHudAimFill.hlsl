// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the fill of B's input (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h regionChecked,
// fill). 64 groups of 256 threads, one pixel of the aim window each (PushHudAimBits.hlsli):
//   the local check's verdict from the check pass's counts: with fewer than half of the ring's samples matching, d is
//   dropped for this pair (record bit 8) and the region is built again from the mark alone (seed and the composed pixels
//   it encloses; every group builds the hole, group 0 counts it), this slot's region texture written again;
//   the fill: from A's input along d (inside the window A's refilled input, kept from the frame before; outside it A),
//   its brightness matched by the plane fitted over the ring (the same sums as the check's), where that place is usable
//   (A's input known there, or outside A's region; B's region when A's is not known); else smoothly from B's pixels
//   outside the region (16 directions, weights 1 / distance). Nothing outside the region is written.
#define AIM_GS_PLANES 3u   // 0 the mark (when the region is built again), 1 the hole, 2 A's region (or the hole)
#include "PushHudAimBits.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<float4> windowATex : register(t2);   // A's input in the window, as the generator holds it (read when flags & 8)
RWTexture2D<uint> regionTex : register(u0);    // this slot (written again when d is dropped)
RWTexture2D<float4> outTex : register(u1);     // the generator's input copy of B
RWByteAddressBuffer state : register(u2);
RWByteAddressBuffer planes : register(u3);

groupshared uint gSeedOwn[8];   // the group's seed words (when the region is built again)
groupshared uint gRing[8];
groupshared uint gCount, gFilled, gMoved;

static const int2 kDirs[16] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1), int2(1, -1), int2(-1, 1),
                               int2(2, 1), int2(-2, -1), int2(2, -1), int2(-2, 1), int2(1, 2), int2(-1, -2), int2(1, -2), int2(-1, 2)};

float3 unitOf(float4 v) { return float3(codesOf(v)) / channelScale(); }
float4 sourceA(int2 p) {
    if ((flags & 8u) != 0u && inWindow(p)) return windowATex[p - int2(int(winX), int(winY))];
    return aTex[p];
}
// A's input known there, or the place is outside A's region (B's when A's is not known).
bool usable(int2 p) {
    if ((flags & 8u) != 0u && inWindow(p)) return true;
    return bitAt(2u, p.x - int(winX), p.y - int(winY)) == 0u;
}

[numthreads(256, 1, 1)]
void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    const uint pair = state.Load(S_PAIR * 4u);
    if ((pair & 2u) == 0u) return;   // no seed (uniform)
    const bool trusted = state.Load(W_TRUST * 4u) != 0u;
    const uint checkN = state.Load(W_CHECKN * 4u), checkOk = state.Load(W_CHECKOK * 4u);
    const bool redo = trusted && !(checkN > 0u && 2u * checkOk >= checkN);
    const int2 d = int2(asint(state.Load(S_DX * 4u)), asint(state.Load(S_DY * 4u)));
    if (tid == 0u) { fitPlane(state); gCount = 0u; gFilled = 0u; gMoved = 0u; }
    [unroll] for (uint h = 0u; h < 2u; ++h) {
        const uint w = tid + h * 256u;
        if (redo) gBits[w] = planes.Load((PL_MARK * AIM_WORDS + w) * 4u);
        else gBits[AIM_WORDS + w] = planes.Load((PL_HOLE * AIM_WORDS + w) * 4u);
        if ((flags & 4u) != 0u) gBits[2u * AIM_WORDS + w] = planes.Load((PL_HOLEA * AIM_WORDS + w) * 4u);
    }
    if (tid < 8u) gSeedOwn[tid] = planes.Load((PL_SEED * AIM_WORDS + gid.x * 8u + tid) * 4u);
    GroupMemoryBarrierWithGroupSync();
    if (redo) {   // the region again from the mark alone (uniform)
        uint n = 0u;
        [unroll] for (uint h2 = 0u; h2 < 2u; ++h2) {
            const uint w = tid + h2 * 256u;
            const uint hole = holeWord(0u, int(w / 4u), int(w % 4u));
            gBits[AIM_WORDS + w] = hole;
            n += countbits(hole);
        }
        InterlockedAdd(gCount, n);
    }
    GroupMemoryBarrierWithGroupSync();
    // A's region not known (not the frame before's): B's stands for it in the fill (the mark sits at the same place).
    if ((flags & 4u) == 0u) {
        [unroll] for (uint h3 = 0u; h3 < 2u; ++h3) gBits[2u * AIM_WORDS + tid + h3 * 256u] = gBits[AIM_WORDS + tid + h3 * 256u];
    }
    if (redo && tid < 8u) { const uint w = gid.x * 8u + tid; gRing[tid] = ringWord(1u, int(w / 4u), int(w % 4u)); }
    if (redo && tid == 0u && gid.x == 0u) {
        state.Store(S_REGION * 4u, gCount);
        state.Store(S_PAIR * 4u, (pair & ~4u) | 8u);
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 q = groupPixel(gid.x, tid);
    const uint lw = localWord(tid), bitPos = uint(q.x) & 31u;
    const bool hole = bitAt(1u, q.x, q.y) != 0u;
    if (redo) {
        const bool ring = ((gRing[lw] >> bitPos) & 1u) != 0u, seed = ((gSeedOwn[lw] >> bitPos) & 1u) != 0u, mark = bitAt(0u, q.x, q.y) != 0u;
        regionTex[uint2(q)] = (hole ? kHole : 0u) | (ring ? kRing : 0u) | (seed ? kSeed : 0u) | (mark ? kCore : 0u);
    }
    const bool moveFill = trusted && !redo && gOffset[11] > 0.0f;
    const int2 win = int2(int(winX), int(winY));
    const int2 p = win + q;
    uint filled = 0u, moved = 0u;
    if (hole && insidePicture(p)) {
        const float maxCode = channelScale();
        float3 c = float3(0.0f, 0.0f, 0.0f);
        float alpha = 0.0f;
        bool done = false;
        if (moveFill) {
            const int2 s = p - d;
            if (insidePicture(s) && usable(s)) {
                const float4 av = sourceA(s);
                const float3 lifted = clamp(floor(float3(codesOf(av)) + planeAt(q.x, q.y) + 0.5f), 0.0f, maxCode);
                c = lifted / maxCode; alpha = av.a; done = true; moved = 1u;
            }
        }
        if (!done) {
            float3 sum = float3(0.0f, 0.0f, 0.0f);
            float wsum = 0.0f;
            [loop] for (uint k = 0u; k < 16u; ++k) {
                const int2 dir = kDirs[k];
                const float len = sqrt(float(dir.x * dir.x + dir.y * dir.y));
                [loop] for (uint r = 1u; r <= kFillReach; ++r) {
                    const int2 t2 = p + dir * int(r);
                    if (!insidePicture(t2)) break;
                    if (bitAt(1u, t2.x - win.x, t2.y - win.y) != 0u) continue;
                    const float wgt = 1.0f / (len * float(r));
                    sum += wgt * unitOf(bTex[t2]);
                    wsum += wgt;
                    break;
                }
            }
            if (wsum > 0.0f) {
                const float3 u = sum / wsum;
                c = float3(quantize(u.r), quantize(u.g), quantize(u.b)); alpha = bTex[p].a; done = true;
            }
        }
        if (done) { outTex[p] = float4(c, alpha); filled = 1u; }
    }
    if (filled != 0u) InterlockedAdd(gFilled, 1u);
    if (moved != 0u) InterlockedAdd(gMoved, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        if (gFilled > 0u) state.InterlockedAdd(S_FILLED * 4u, gFilled);
        if (gMoved > 0u) state.InterlockedAdd(S_MOVED * 4u, gMoved);
    }
}
