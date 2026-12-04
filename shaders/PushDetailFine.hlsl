// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailFineTile), bit for bit: per generated frame
// and 64 x 64 px tile the whole-pixel shifts of A and of B that match the generated frame G itself. Samples: the mean
// luma of 2 x 2 pixels every 4 px (16 x 16 per tile); candidates: the prediction (t v for A, -(1 - t) v for B, v the
// smoothed field) +-fineRange, each charged finePenalty per px of distance; a best match on the edge of the range keeps
// the prediction. B's is searched only where the frame takes detail from B. One group of 64 per tile.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;      // bytes per row of the three pictures
    uint tenBit;
    uint gx;
    uint gy;
    uint frameIndex;     // the generated frame's index (1 .. multiplier - 1)
    uint multiplier;
    uint fineRange;
    uint minValidPermille;
    uint finePenalty;
};

ByteAddressBuffer pictureA : register(t0);
ByteAddressBuffer pictureB : register(t1);
ByteAddressBuffer generated : register(t2);
RWByteAddressBuffer field : register(u0);

static const uint kNoKey = 0xFFFFFFFFu;
static const uint kOutside = 0xFFFFFFFFu;
static const uint kVectors = 512;

groupshared uint gsG[256];        // G's samples (2 x 2 mean luma) or kOutside
groupshared uint gsL[4900];       // the source's luma over the region every candidate reads (up to 70 x 70) or kOutside
groupshared uint gsBest;
groupshared uint gsArea;

int luma(uint w)
{
    int3 c;
    if (tenBit != 0) {
        c = int3(int(w & 1023u), int((w >> 10) & 1023u), int((w >> 20) & 1023u));
    } else {
        const uint3 e = uint3(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u);
        c = int3((e << 2) | (e >> 6));
    }
    return (54 * c.x + 183 * c.y + 19 * c.z + 128) >> 8;
}
int floorDiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
int roundDiv(int a, int b) { return floorDiv(2 * a + b, 2 * b); }

// One source: the best candidate's key around center c (all threads take part, also when `active` is false: then nothing
// is read and no key found, as for a source whose share of the frame is 0).
uint search(bool useA, bool active, int x0, int y0, int2 c, uint local)
{
    const int r = int(fineRange), side = 2 * r + 1, rw = 62 + 2 * r;
    const int rx0 = x0 + 1 - c.x - r, ry0 = y0 + 1 - c.y - r;
    if (local == 0) gsBest = kNoKey;
    [loop] for (uint k = local; active && k < uint(rw * rw); k += 64) {
        const int x = rx0 + int(k) % rw, y = ry0 + int(k) / rw;
        uint value = kOutside;
        if (x >= 0 && y >= 0 && x < int(width) && y < int(height)) {
            const uint at = uint(y) * pitch + uint(x) * 4;
            value = uint(luma(useA ? pictureA.Load(at) : pictureB.Load(at)));
        }
        gsL[k] = value;
    }
    GroupMemoryBarrierWithGroupSync();
    if (active && local < uint(side * side)) {
        const int i = int(local) % side - r, j = int(local) / side - r;
        uint cost = 0, count = 0;
        [loop] for (uint s = 0; s < 256; ++s) {
            const uint g = gsG[s];
            if (g != kOutside) {
                // Region coordinates of the sample's top-left source pixel: (4 si - i + r, 4 sj - j + r).
                const int lx = 4 * int(s % 16) - i + r, ly = 4 * int(s / 16) - j + r;
                const uint q00 = gsL[uint(ly * rw + lx)], q10 = gsL[uint(ly * rw + lx + 1)];
                const uint q01 = gsL[uint((ly + 1) * rw + lx)], q11 = gsL[uint((ly + 1) * rw + lx + 1)];
                if (q00 != kOutside && q10 != kOutside && q01 != kOutside && q11 != kOutside) {
                    const int q = int((q00 + q10 + q01 + q11 + 2) >> 2);
                    cost += uint(abs(int(g) - q));
                    ++count;
                }
            }
        }
        const uint area = gsArea;
        if (area != 0 && count != 0 && count * 1000u >= area * minValidPermille) {
            const uint distance = uint(abs(i) + abs(j));
            const uint mean = min((cost << 8) / count + distance * finePenalty, (1u << 19) - 1u);
            InterlockedMin(gsBest, (mean << 12) | (local & 4095u));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    return gsBest;
}

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const uint local = thread.x, tiles = gx * gy, t = group.x;
    if (t >= tiles) return;
    const uint smoothAt = kVectors + tiles * 16 + t * 16, shiftAt = kVectors + tiles * 32 + t * 32;
    const bool valid = field.Load(smoothAt + 8) != 0 && multiplier >= 2 && frameIndex != 0 && frameIndex < multiplier;
    if (!valid) {
        if (local < 8) field.Store(shiftAt + local * 4, 0u);
        return;
    }
    const int vx = int(field.Load(smoothAt)), vy = int(field.Load(smoothAt + 4));
    const int m = int(multiplier), k = int(frameIndex);
    const int2 ca = int2(roundDiv(k * vx, m), roundDiv(k * vy, m));
    const int2 cb = int2(-roundDiv((m - k) * vx, m), -roundDiv((m - k) * vy, m));
    const int x0 = int(t % gx) * 64, y0 = int(t / gx) * 64;
    if (local == 0) gsArea = 0;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = local; s < 256; s += 64) {
        const int x = x0 + 4 * int(s % 16) + 1, y = y0 + 4 * int(s / 16) + 1;
        uint value = kOutside;
        if (x + 1 < int(width) && y + 1 < int(height)) {
            const int sum = luma(generated.Load(uint(y) * pitch + uint(x) * 4)) + luma(generated.Load(uint(y) * pitch + uint(x + 1) * 4)) +
                            luma(generated.Load(uint(y + 1) * pitch + uint(x) * 4)) + luma(generated.Load(uint(y + 1) * pitch + uint(x + 1) * 4));
            value = uint((sum + 2) >> 2);
            InterlockedAdd(gsArea, 1u);
        }
        gsG[s] = value;
    }
    GroupMemoryBarrierWithGroupSync();
    const int r = int(fineRange), side = 2 * r + 1;
    // B's shift only where the frame takes detail from B (its share, pipeline/PushDetail.h pushDetailWeightB); A's always
    // (the pair's gate is read where A's moved point lands).
    const bool wantB = clamp((768 * k - 256 * m) / m, 0, 256) > 0;
    const uint bestA = search(true, true, x0, y0, ca, local);
    GroupMemoryBarrierWithGroupSync();   // gsBest and gsL are rewritten for B
    const uint bestB = search(false, wantB, x0, y0, cb, local);
    if (local != 0) return;
    int ia = int(bestA & 4095u) % side - r, ja = int(bestA & 4095u) / side - r;
    if (abs(ia) == r || abs(ja) == r) { ia = 0; ja = 0; }
    int ib = int(bestB & 4095u) % side - r, jb = int(bestB & 4095u) / side - r;
    if (abs(ib) == r || abs(jb) == r) { ib = 0; jb = 0; }
    const bool okA = bestA != kNoKey, okB = bestB != kNoKey;
    field.Store(shiftAt, okA ? uint(ca.x + ia) : 0u);
    field.Store(shiftAt + 4, okA ? uint(ca.y + ja) : 0u);
    field.Store(shiftAt + 8, okA ? 1u : 0u);
    field.Store(shiftAt + 12, okB ? uint(cb.x + ib) : 0u);
    field.Store(shiftAt + 16, okB ? uint(cb.y + jb) : 0u);
    field.Store(shiftAt + 20, okB ? 1u : 0u);
}
