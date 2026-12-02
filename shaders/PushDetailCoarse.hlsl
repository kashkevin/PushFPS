// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore: the pair's motion field (pipeline/PushDetail.h pushDetailCoarse /
// pushDetailCommonMotion / pushDetailSmooth), bit for bit. One vector per 64 x 64 px tile, B(x + v) = A(x).
//   stage 0  clear the field's header (one group)
//   stage 1  per tile (one group of 64): the best 1/16-size candidate without the charge -> the histograms of the common motion
//   stage 2  one thread: the common motion = the lower middle of the histograms
//   stage 3  per tile: the best 1/16-size candidate charged for its distance from the common motion, refined at 1/4 size
//            (+-refineRange), the parabola's quarter-pixel step -> the tile's vector in whole pixels
//   stage 4  per tile (one thread): the component-wise median of the valid vectors of its 3 x 3 neighbourhood
// Field layout (bytes): 0 histogram x [32], 128 histogram y [32], 256 count, 260 common x, 264 common y, 268 common valid;
// 512 + 16 t: the tile's vector (x, y, valid); 512 + 16 tiles + 16 t: the smoothed vector.
cbuffer Constants : register(b0)
{
    uint w4;
    uint h4;
    uint w16;
    uint h16;
    uint gx;            // tiles per row
    uint gy;
    uint base4;         // byte offset of y4 in both pyramid buffers
    uint base16;        // byte offset of y16
    uint coarseRange;   // 1/16-size pixels
    uint refineRange;   // 1/4-size pixels
    uint minValidPermille;
    uint coarsePenalty;
    uint stage;
};

ByteAddressBuffer pyramidA : register(t0);
ByteAddressBuffer pyramidB : register(t1);
RWByteAddressBuffer field : register(u0);

static const uint kNoKey = 0xFFFFFFFFu;
static const uint kOutside = 0xFFFFFFFFu;
static const uint kVectors = 512;

groupshared uint gsA[576];        // A's window (8 x 8 at 1/16, 24 x 24 at 1/4)
groupshared uint gsB[1024];       // B's region (up to 32 x 32)
groupshared uint gsKeys[64];      // the refine stage's keys by candidate
groupshared uint gsBest;

uint keyOf(uint cost, uint count, uint index)
{
    const uint mean = min((cost << 8) / max(count, 1u), (1u << 19) - 1u);
    return (mean << 12) | (index & 4095u);
}

// One search level for this group's tile: window [x0, x1) x [y0, y1) of A (clipped), candidates center + [-r, r]^2.
// The keys go to gsBest (and to gsKeys when keep). Returns nothing; all threads take part.
void searchLevel(uint aBase, uint bBase, int w, int h, int x0, int y0, int x1, int y1, int cx, int cy, int r, bool keep,
                 bool charge, int chargeX, int chargeY, uint local)
{
    x0 = max(x0, 0); y0 = max(y0, 0); x1 = min(x1, w); y1 = min(y1, h);
    const int ww = x1 - x0, wh = y1 - y0;
    const bool any = ww > 0 && wh > 0;
    // B's region: the window moved by every candidate.
    const int rx0 = x0 + cx - r, ry0 = y0 + cy - r, rw = max(ww, 0) + 2 * r, rh = max(wh, 0) + 2 * r;
    if (local == 0) gsBest = kNoKey;
    if (any) {
        for (uint k = local; k < uint(ww * wh); k += 64) {
            const int x = x0 + int(k) % ww, y = y0 + int(k) / ww;
            gsA[k] = pyramidA.Load(aBase + uint(y * w + x) * 4);
        }
        for (uint k2 = local; k2 < uint(rw * rh); k2 += 64) {
            const int x = rx0 + int(k2) % rw, y = ry0 + int(k2) / rw;
            const bool inside = x >= 0 && y >= 0 && x < w && y < h;
            uint value = kOutside;
            if (inside) value = pyramidB.Load(bBase + uint(y * w + x) * 4);
            gsB[k2] = value;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const uint side = uint(2 * r + 1), candidates = side * side;
    for (uint c = local; c < candidates; c += 64) {
        const int dx = cx + int(c % side) - r, dy = cy + int(c / side) - r;
        uint cost = 0, count = 0;
        if (any) {
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const uint b = gsB[uint((y + dy - ry0) * rw + (x + dx - rx0))];
                    if (b != kOutside) {
                        const int d = int(gsA[uint((y - y0) * ww + (x - x0))]) - int(b);
                        cost += uint(abs(d));
                        ++count;
                    }
                }
        }
        const uint area = uint(max(ww, 0) * max(wh, 0));
        uint key = kNoKey;
        if (any && count * 1000u >= area * minValidPermille) {
            key = keyOf(cost, count, c);
            if (charge) {
                const uint distance = uint(abs(dx - chargeX) + abs(dy - chargeY));
                const uint mean = min((key >> 12) + distance * coarsePenalty, (1u << 19) - 1u);
                key = (mean << 12) | (key & 4095u);
            }
        }
        if (keep) gsKeys[c] = key;
        InterlockedMin(gsBest, key);
    }
    GroupMemoryBarrierWithGroupSync();
}

int parabola(uint before, uint best, uint after)
{
    if (before == kNoKey || after == kNoKey) return 0;
    const int cm = int(before >> 12), c0 = int(best >> 12), cp = int(after >> 12);
    const int den = 2 * (cm - 2 * c0 + cp);
    if (den <= 0) return 0;
    const int num = 8 * (cm - cp) + den, d2 = 2 * den;
    const int q = num >= 0 ? num / d2 : -((-num + d2 - 1) / d2);   // floor
    return clamp(q, -2, 2);
}

void sortSmall(inout int v[9], uint n)
{
    for (uint k = 1; k < n; ++k) {
        const int value = v[k];
        bool placed = false;
        for (int m = int(k) - 1; m >= 0; --m) {
            if (!placed) {
                if (v[m] > value) {
                    v[m + 1] = v[m];
                } else {
                    v[m + 1] = value;
                    placed = true;
                }
            }
        }
        if (!placed) v[0] = value;
    }
}

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint3 id : SV_DispatchThreadID)
{
    const uint local = thread.x;
    const uint tiles = gx * gy;
    if (stage == 0) {
        for (uint k = local; k < 128; k += 64) field.Store(k * 4, 0u);
        return;
    }
    const int r16 = int(coarseRange), side16 = 2 * r16 + 1;
    if (stage == 1 || stage == 3) {
        const uint t = group.x;
        if (t >= tiles) return;
        const int tx = int(t % gx), ty = int(t / gx);
        const int cx16 = tx * 4, cy16 = ty * 4;
        const bool charge = stage == 3 && field.Load(268) != 0;
        const int commonX = int(field.Load(260)), commonY = int(field.Load(264));
        searchLevel(base16, base16, int(w16), int(h16), cx16 - 2, cy16 - 2, cx16 + 6, cy16 + 6, 0, 0, r16, false, charge, commonX, commonY, local);
        const uint best = gsBest;
        if (stage == 1) {
            if (local == 0 && best != kNoKey) {
                const int bx = int(best & 4095u) % side16, by = int(best & 4095u) / side16;
                field.InterlockedAdd(uint(bx) * 4, 1u);
                field.InterlockedAdd(128 + uint(by) * 4, 1u);
                field.InterlockedAdd(256, 1u);
            }
            return;
        }
        const uint vectorAt = kVectors + t * 16;
        if (best == kNoKey) {
            if (local == 0) { field.Store(vectorAt, 0u); field.Store(vectorAt + 4, 0u); field.Store(vectorAt + 8, 0u); }
            return;
        }
        const int d16x = int(best & 4095u) % side16 - r16, d16y = int(best & 4095u) / side16 - r16;
        GroupMemoryBarrierWithGroupSync();   // gsBest is read by every thread before the next level rewrites it
        const int r4 = int(refineRange), side4 = 2 * r4 + 1;
        const int cx4 = tx * 16, cy4 = ty * 16;
        searchLevel(base4, base4, int(w4), int(h4), cx4 - 4, cy4 - 4, cx4 + 20, cy4 + 20, 4 * d16x, 4 * d16y, r4, true, false, 0, 0, local);
        if (local != 0) return;
        const uint best4 = gsBest;
        int vx = 16 * d16x, vy = 16 * d16y;
        if (best4 != kNoKey) {
            const int bi = int(best4 & 4095u) % side4 - r4, bj = int(best4 & 4095u) / side4 - r4;
            // HLSL evaluates both sides of ?: : every index is formed in range first.
            uint left = kNoKey, right = kNoKey, up = kNoKey, down = kNoKey;
            if (bi > -r4) left = gsKeys[uint((bj + r4) * side4 + (bi - 1 + r4))];
            if (bi < r4) right = gsKeys[uint((bj + r4) * side4 + (bi + 1 + r4))];
            if (bj > -r4) up = gsKeys[uint((bj - 1 + r4) * side4 + (bi + r4))];
            if (bj < r4) down = gsKeys[uint((bj + 1 + r4) * side4 + (bi + r4))];
            vx = 4 * (4 * d16x + bi) + parabola(left, best4, right);
            vy = 4 * (4 * d16y + bj) + parabola(up, best4, down);
        }
        field.Store(vectorAt, uint(vx)); field.Store(vectorAt + 4, uint(vy)); field.Store(vectorAt + 8, 1u);
        return;
    }
    if (stage == 2) {
        if (id.x != 0) return;
        const uint n = field.Load(256);
        if (n == 0) { field.Store(268, 0u); return; }
        const uint k = (n - 1) / 2;
        int cxv = 0, cyv = 0;
        uint seenX = 0, seenY = 0;
        bool foundX = false, foundY = false;
        for (int v = 0; v < side16; ++v) {
            seenX += field.Load(uint(v) * 4);
            seenY += field.Load(128 + uint(v) * 4);
            if (!foundX && seenX > k) { cxv = v - r16; foundX = true; }
            if (!foundY && seenY > k) { cyv = v - r16; foundY = true; }
        }
        field.Store(260, uint(cxv)); field.Store(264, uint(cyv)); field.Store(268, 1u);
        return;
    }
    // stage 4: the 3 x 3 median of the valid vectors (lower middle of an even count)
    const uint t = id.x;
    if (t >= tiles) return;
    const int tx = int(t % gx), ty = int(t / gx);
    int xs[9], ys[9];
    uint n = 0;
    for (int k = 0; k < 9; ++k) { xs[k] = 0; ys[k] = 0; }
    for (int j = -1; j <= 1; ++j)
        for (int i = -1; i <= 1; ++i) {
            const int x = tx + i, y = ty + j;
            const bool inside = x >= 0 && y >= 0 && x < int(gx) && y < int(gy);
            if (inside) {
                const uint at = kVectors + uint(y * int(gx) + x) * 16;
                if (field.Load(at + 8) != 0) { xs[n] = int(field.Load(at)); ys[n] = int(field.Load(at + 4)); ++n; }
            }
        }
    const uint outAt = kVectors + tiles * 16 + t * 16;
    if (n == 0) { field.Store(outAt, 0u); field.Store(outAt + 4, 0u); field.Store(outAt + 8, 0u); return; }
    sortSmall(xs, n); sortSmall(ys, n);
    field.Store(outAt, uint(xs[(n - 1) / 2])); field.Store(outAt + 4, uint(ys[(n - 1) / 2])); field.Store(outAt + 8, 1u);
}
