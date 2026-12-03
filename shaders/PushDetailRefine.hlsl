// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailRefineField), bit for bit: each tile's
// smoothed vector refined at full size, +-2 px, against the two layers' LP luma, on the samples (every 4th pixel of the
// tile) that every candidate can compare; charged finePenalty per px of distance. Written over the smoothed vector (one
// group of 64 per tile reads its own vector first).
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint gx;
    uint tiles;
    uint minValidPermille;
    uint finePenalty;
    uint lumaStride;     // words per row of the layers' 16-bit planes
};

ByteAddressBuffer lumaA : register(t0);   // the layers' 16-bit planes (PushDetailLayer.hlsl): LP luma x 16 | 0x8000 no source
ByteAddressBuffer lumaB : register(t1);
RWByteAddressBuffer field : register(u0);

static const uint kVectors = 512;
static const uint kNoKey = 0xFFFFFFFFu;

groupshared int gsA[256];           // A's LP luma per sample, -1: no sample (A not usable or outside)
groupshared uint gsCost[25 * 4];    // per candidate, four partial sums (64 threads: 16 per candidate group)
groupshared uint gsCount;
groupshared uint gsArea;
groupshared uint gsBest;

uint lumaWord(ByteAddressBuffer plane, int x, int y) { return (plane.Load((uint(y) * lumaStride + uint(x) / 2) * 4) >> (16 * (uint(x) & 1u))) & 0xFFFFu; }
bool usable(uint v) { return (v & 0x8000u) == 0; }
int lumaOf(uint v) { return int(v & 0x3FFFu); }

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const uint local = thread.x, t = group.x;
    if (t >= tiles) return;
    const uint at = kVectors + tiles * 16 + t * 16;
    const bool valid = field.Load(at + 8) != 0;
    if (!valid) return;
    const int vx = int(field.Load(at)), vy = int(field.Load(at + 4));
    const int x0 = int(t % gx) * 64, y0 = int(t / gx) * 64;
    if (local == 0) { gsCount = 0; gsArea = 0; gsBest = kNoKey; }
    for (uint k = local; k < 100; k += 64) gsCost[k] = 0;
    GroupMemoryBarrierWithGroupSync();
    // the samples: A usable, and B usable at all 25 candidate points
    [loop] for (uint s = local; s < 256; s += 64) {
        const int x = x0 + 4 * int(s % 16) + 1, y = y0 + 4 * int(s / 16) + 1;
        int value = -1;
        if (x < int(width) && y < int(height)) {
            const uint a1 = lumaWord(lumaA, x, y);
            if (usable(a1)) {
                InterlockedAdd(gsArea, 1u);
                bool all = true;
                [loop] for (int c = 0; c < 25 && all; ++c) {
                    const int bx = x + vx + c % 5 - 2, by = y + vy + c / 5 - 2;
                    all = bx >= 0 && by >= 0 && bx < int(width) && by < int(height);
                    if (all) all = usable(lumaWord(lumaB, bx, by));
                }
                if (all) { value = lumaOf(a1); InterlockedAdd(gsCount, 1u); }
            }
        }
        gsA[s] = value;
    }
    GroupMemoryBarrierWithGroupSync();
    // 64 threads: candidate c = local % 25 for local < 50 (two halves of the samples), 50..63 idle
    if (local < 50) {
        const uint c = local % 25, part = local / 25;
        uint cost = 0;
        [loop] for (uint s = part * 128; s < part * 128 + 128; ++s) {
            const int a = gsA[s];
            if (a < 0) continue;
            const int x = x0 + 4 * int(s % 16) + 1, y = y0 + 4 * int(s / 16) + 1;
            const int bx = x + vx + int(c % 5) - 2, by = y + vy + int(c / 5) - 2;
            cost += uint(abs(a - lumaOf(lumaWord(lumaB, bx, by))));
        }
        gsCost[c * 4 + part] = cost;
    }
    GroupMemoryBarrierWithGroupSync();
    if (local < 25) {
        const uint count = gsCount, area = gsArea;
        if (area != 0 && count != 0 && count * 1000u >= area * minValidPermille) {
            const uint cost = gsCost[local * 4] + gsCost[local * 4 + 1];
            const uint distance = uint(abs(int(local % 5) - 2) + abs(int(local / 5) - 2));
            const uint mean = min((cost << 4) / count + distance * finePenalty, (1u << 19) - 1u);
            InterlockedMin(gsBest, (mean << 12) | local);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (local == 0 && gsBest != kNoKey) {
        const uint c = gsBest & 4095u;
        field.Store(at, uint(vx + int(c % 5) - 2));
        field.Store(at + 4, uint(vy + int(c / 5) - 2));
    }
}
