// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailPairGate), bit for bit: the pair's gate in
// A's space, made ONCE per pair and read by every generated frame of the pair. At x: the largest difference over 3 x 3
// between A's LP luma and B's at the point moved by its tile's (refined) vector, opening at gateLow codes and closed at
// gateHigh; then the smallest over 3 x 3 (chance agreements close) and the mean over 3 x 3 (soft edges). One byte per
// pixel, four to a word, rows of gateStride words. One group = 16 x 16 pixels; the differences over an apron of 3.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint gx;
    uint tiles;
    int gateLow;
    int gateHigh;
    uint gateStride;     // words per row of the gate
    uint lumaStride;     // words per row of the layers' 16-bit planes
};

ByteAddressBuffer lumaA : register(t0);   // the layers' 16-bit planes (PushDetailLayer.hlsl): LP luma x 16 | 0x8000 no source
ByteAddressBuffer lumaB : register(t1);
ByteAddressBuffer field : register(t2);
RWByteAddressBuffer gate : register(u0);

static const uint kVectors = 512;

uint lumaAt(ByteAddressBuffer plane, int x, int y) { return (plane.Load((uint(y) * lumaStride + uint(x) / 2) * 4) >> (16 * (uint(x) & 1u))) & 0xFFFFu; }

groupshared int gsD[22 * 22];      // the difference at each region point, -1: no comparison
groupshared int gsRaw[20 * 20];    // the ramp of the worst over 3 x 3
groupshared int gsEro[18 * 18];    // the smallest over 3 x 3
groupshared uint gsOut[256];

[numthreads(16, 16, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const uint local = thread.y * 16 + thread.x;
    const int ox = int(group.x) * 16, oy = int(group.y) * 16;
    const int W = int(width), H = int(height);
    // 1. the difference at every point of the region (apron 3)
    [loop] for (uint e = local; e < 22 * 22; e += 256) {
        const int2 q = int2(ox - 3 + int(e) % 22, oy - 3 + int(e) / 22);
        int d = -1;
        if (q.x >= 0 && q.y >= 0 && q.x < W && q.y < H) {
            const uint t = uint(q.y / 64) * gx + uint(q.x / 64);
            const uint at = kVectors + tiles * 16 + t * 16;
            if (field.Load(at + 8) != 0) {
                const int bx = q.x + int(field.Load(at)), by = q.y + int(field.Load(at + 4));
                if (bx >= 0 && by >= 0 && bx < W && by < H) {
                    const uint a1 = lumaAt(lumaA, q.x, q.y), b1 = lumaAt(lumaB, bx, by);
                    if ((a1 & 0x8000u) == 0 && (b1 & 0x8000u) == 0) d = abs(int(a1 & 0x3FFFu) - int(b1 & 0x3FFFu));
                }
            }
        }
        gsD[e] = d;
    }
    GroupMemoryBarrierWithGroupSync();
    // 2. the ramp of the worst over 3 x 3 (0 when one of the nine has no comparison; outside the picture: 0)
    const int lo = gateLow * 16, hi = gateHigh * 16;
    [loop] for (uint e2 = local; e2 < 20 * 20; e2 += 256) {
        const int rx = int(e2) % 20, ry = int(e2) / 20;
        const int2 q = int2(ox - 2 + rx, oy - 2 + ry);
        int raw = 0;
        if (q.x >= 0 && q.y >= 0 && q.x < W && q.y < H) {
            int worst = 0;
            bool ok = true;
            for (int k = 0; k < 9; ++k) {
                const int d = gsD[(ry + k / 3) * 22 + rx + k % 3];
                ok = ok && d >= 0;
                worst = max(worst, d);
            }
            if (ok) raw = worst <= lo ? 255 : (worst >= hi ? 0 : ((hi - worst) * 255) / (hi - lo));
        }
        gsRaw[e2] = raw;
    }
    GroupMemoryBarrierWithGroupSync();
    // 3. the smallest over 3 x 3 (outside the picture counts as 0)
    [loop] for (uint e3 = local; e3 < 18 * 18; e3 += 256) {
        const int rx = int(e3) % 18, ry = int(e3) / 18;
        const int2 q = int2(ox - 1 + rx, oy - 1 + ry);
        int m = 0;
        if (q.x >= 0 && q.y >= 0 && q.x < W && q.y < H) {
            m = 255;
            for (int k = 0; k < 9; ++k) m = min(m, gsRaw[(ry + k / 3) * 20 + rx + k % 3]);
        }
        gsEro[e3] = m;
    }
    GroupMemoryBarrierWithGroupSync();
    // 4. the mean over 3 x 3, then four bytes to a word
    {
        int sum = 0;
        for (int k = 0; k < 9; ++k) sum += gsEro[(int(thread.y) + k / 3) * 18 + int(thread.x) + k % 3];
        gsOut[local] = uint((sum + 4) / 9);
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 p = int2(ox + int(thread.x), oy + int(thread.y));
    if ((thread.x & 3u) != 0 || p.x >= W || p.y >= H) return;
    uint word = 0;
    for (uint b = 0; b < 4; ++b) {
        if (p.x + int(b) < W) word |= gsOut[local + b] << (8 * b);
    }
    gate.Store(uint(p.y) * gateStride * 4 + uint(p.x), word);
}
