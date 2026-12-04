// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the local check of a trusted d (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// regionChecked / localCheck). 64 groups of 256 threads, one pixel of the aim window each (PushHudAimBits.hlsli): of the
// ring's samples (the plane's samples) those that match A's input moved by d after the brightness plane, within
// kMismatchCodes luma codes; the fill pass drops d when fewer than half of them match. Nothing without a trusted d; with
// fewer ring samples than the plane needs nothing is counted (the fill pass then drops d too).
#define AIM_GS_PLANES 2u   // 0 hole, 1 A's region
#include "PushHudAimBits.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<float4> windowATex : register(t2);   // A's input in the window (read when flags & 8)
RWByteAddressBuffer state : register(u0);
RWByteAddressBuffer planes : register(u1);

groupshared uint gRing[8];
groupshared uint gN, gOk;

// Review 1 M1: A's input only inside A's own refilled hole (slot 1, flags 8); elsewhere A's pixel outside both regions.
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
    if ((state.Load(S_PAIR * 4u) & 2u) == 0u || state.Load(W_TRUST * 4u) == 0u) return;   // uniform
    const int2 d = int2(asint(state.Load(S_DX * 4u)), asint(state.Load(S_DY * 4u)));
    [unroll] for (uint h = 0u; h < 2u; ++h) {
        const uint w = tid + h * 256u;
        gBits[w] = planes.Load((PL_HOLE * AIM_WORDS + w) * 4u);
        gBits[AIM_WORDS + w] = planes.Load((PL_HOLEA * AIM_WORDS + w) * 4u);
    }
    if (tid == 0u) { fitPlane(state); gN = 0u; gOk = 0u; }
    GroupMemoryBarrierWithGroupSync();
    if (gOffset[11] <= 0.0f) return;   // too few ring samples for the plane (uniform)
    if (tid < 8u) { const uint w = gid.x * 8u + tid; gRing[tid] = ringWord(0u, int(w / 4u), int(w % 4u)); }
    GroupMemoryBarrierWithGroupSync();
    const int2 q = groupPixel(gid.x, tid);
    if (((gRing[localWord(tid)] >> (uint(q.x) & 31u)) & 1u) != 0u) {
        const int2 win = int2(int(winX), int(winY));
        const int2 p = win + q, s = p - d;
        const bool clearSrc = bitAt(1u, s.x - win.x, s.y - win.y) == 0u && bitAt(0u, s.x - win.x, s.y - win.y) == 0u;
        if (insidePicture(p) && insidePicture(s) && (refilledSource(s) || clearSrc)) {
            const float diff = float(int(lumaOf(bTex[p])) - int(lumaOf(sourceA(s))));
            InterlockedAdd(gN, 1u);
            if (abs(diff - planeLumaAt(q.x, q.y)) <= float(kMismatchCodes)) InterlockedAdd(gOk, 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u && gN > 0u) { state.InterlockedAdd(W_CHECKN * 4u, gN); state.InterlockedAdd(W_CHECKOK * 4u, gOk); }
}
