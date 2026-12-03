// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailPixel), bit for bit: the one pass per
// generated frame G. Per pixel: the pair's gate read where A's moved point lands (x - sA), the check of each used source
// against G itself (the largest LP luma difference over 3 x 3 between G and the source moved by its tile's shift, vetoLow
// .. vetoHigh codes), and G' = G + a (HP source - HP G) from the real frames' layers (made once per real frame) with the
// nearer real frame's share. Never into a protected pixel (the centre box; Live HUD Lock / HUD Guard's plan), nor from
// one (each layer leaves out what its frame's plan protected; A's moved point is checked against this pair's). One group =
// 16 x 16 pixels inside one 64 x 64 tile: G's region (apron R + 1) is blurred in group-shared memory for its LP at the
// 18 x 18 points the 3 x 3 check reads; each used source's LP luma comes from its layer over the same 18 x 18 points.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;          // bytes per row of G and of the output
    uint tenBit;
    uint gx;             // tiles per row
    uint tiles;
    uint frameIndex;
    uint multiplier;
    uint radius;         // 2..6
    int vetoLow;
    int vetoHigh;
    int protectHalf;
    uint hasMask;        // 1: the plan texture holds HUD pixels (x: HUD Guard's bits, y: Live HUD Lock's weight)
    uint gateStride;     // words per row of the pair's gate
};

ByteAddressBuffer generated : register(t0);
ByteAddressBuffer layerA : register(t1);
ByteAddressBuffer layerB : register(t2);
ByteAddressBuffer field : register(t3);
ByteAddressBuffer gate : register(t4);
Texture2D<uint2> plan : register(t5);
RWByteAddressBuffer output : register(u0);

static const uint kVectors = 512;
static const int kMaxSide = 30;    // 16 + 2 (6 + 1)

groupshared uint gsW[kMaxSide * kMaxSide];      // G's region, clamped into the picture
groupshared int gsRowC[3 * kMaxSide * 18];      // rows of the blur, x 16, at the 18 columns -1..16
groupshared int gsLumG[18 * 18];                // G's LP luma (x 16) at the 18 x 18 points
groupshared uint gsSrcA[18 * 18];               // A's layer word 1 at the moved points (its LP luma and usability), or 0x80000000
groupshared uint gsSrcB[18 * 18];
groupshared int gsK[13];
groupshared uint gsAny;                         // some pixel of the group has an open gate

int3 channels(uint w)
{
    if (tenBit != 0) return int3(int(w & 1023u), int((w >> 10) & 1023u), int((w >> 20) & 1023u));
    const uint3 e = uint3(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u);
    return int3((e << 2) | (e >> 6));
}
int binomial(int r, int i)
{
    int c = 1;
    for (int k = 0; k < i; ++k) c = c * (2 * r - k) / (k + 1);
    return c;
}
bool isProtected(int2 u)
{
    bool p = false;
    if (hasMask != 0) {
        const uint2 m = plan.Load(int3(u, 0));
        p = (m.x | m.y) != 0;
    }
    if (protectHalf > 0) {
        const int cx = int(width / 2), cy = int(height / 2);
        p = p || (u.x >= cx - protectHalf && u.x < cx + protectHalf && u.y >= cy - protectHalf && u.y < cy + protectHalf);
    }
    return p;
}
int hpOf(uint w0, uint w1, uint c)
{
    const uint bits = c == 0 ? (w0 & 0xFFFFu) : (c == 1 ? (w0 >> 16) : (w1 & 0xFFFFu));
    return int(bits) - ((bits & 0x8000u) != 0 ? 65536 : 0);
}
int vetoOf(int diff16)
{
    const int lo = vetoLow * 16, hi = vetoHigh * 16;
    if (diff16 <= lo) return 256;
    if (diff16 >= hi) return 0;
    return ((hi - diff16) * 256) / (hi - lo);
}
// The check of one source at this pixel: the largest difference over 3 x 3 (G's LP luma at the point clamped into the
// picture, the source's at the moved point); -1 when a moved point is outside or not usable.
int worstOf(bool useA, uint2 thread, int2 p)
{
    int worst = 0;
    for (int k = 0; k < 9; ++k) {
        const uint s = useA ? gsSrcA[(thread.y + uint(k / 3)) * 18 + thread.x + uint(k % 3)] : gsSrcB[(thread.y + uint(k / 3)) * 18 + thread.x + uint(k % 3)];
        if ((s & 0x80000000u) != 0) return -1;
        const int2 q = clamp(p + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), int2(int(width) - 1, int(height) - 1));
        const int2 g = q - p + int2(1, 1) + int2(int(thread.x), int(thread.y));   // its point on the 18 x 18 grid
        worst = max(worst, abs(gsLumG[g.y * 18 + g.x] - int((s >> 16) & 0x3FFFu)));
    }
    return worst;
}

[numthreads(16, 16, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const int R = int(clamp(radius, 2u, 6u)), Ap = R + 1, S = 16 + 2 * Ap, half = 1 << (2 * R - 1);
    const uint local = thread.y * 16 + thread.x;
    const int ox = int(group.x) * 16, oy = int(group.y) * 16;
    const int W = int(width), H = int(height);
    const uint t = uint(oy / 64) * gx + uint(ox / 64);
    const uint shiftAt = kVectors + tiles * 32 + t * 32;
    const int2 sA = int2(int(field.Load(shiftAt)), int(field.Load(shiftAt + 4)));
    const int2 sB = int2(int(field.Load(shiftAt + 12)), int(field.Load(shiftAt + 16)));
    const bool validA = field.Load(shiftAt + 8) != 0, validB = field.Load(shiftAt + 20) != 0;
    const int wB = clamp((768 * int(frameIndex) - 256 * int(multiplier)) / int(max(multiplier, 1u)), 0, 256), wA = 256 - wB;
    // The pair's gate at this pixel (moved with the picture); a group where it is closed everywhere copies G and does
    // nothing else (the same words as the full pass gives there).
    const int2 p = int2(ox + int(thread.x), oy + int(thread.y));
    const bool inPicture = p.x < W && p.y < H;
    int gt = 0;
    if (inPicture && validA && !isProtected(p)) {
        const int2 gp = p - sA;
        if (gp.x >= 0 && gp.y >= 0 && gp.x < W && gp.y < H) gt = int((gate.Load(uint(gp.y) * gateStride * 4 + uint(gp.x & ~3)) >> (8 * uint(gp.x & 3))) & 255u);
    }
    if (local == 0) gsAny = 0;
    GroupMemoryBarrierWithGroupSync();
    if (gt > 0) InterlockedOr(gsAny, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (gsAny == 0) {
        if (inPicture) output.Store(uint(p.y) * pitch + uint(p.x) * 4, generated.Load(uint(p.y) * pitch + uint(p.x) * 4));
        return;
    }
    if (local < 13) gsK[local] = int(local) <= 2 * R ? binomial(R, int(local)) : 0;
    // G's region and the two sources' layer words at the 18 x 18 moved points
    [loop] for (uint e = local; e < uint(S * S); e += 256) {
        const int2 q = clamp(int2(ox - Ap + int(e) % S, oy - Ap + int(e) / S), int2(0, 0), int2(W - 1, H - 1));
        gsW[e] = generated.Load(uint(q.y) * pitch + uint(q.x) * 4);
    }
    [loop] for (uint e1 = local; e1 < 18 * 18; e1 += 256) {
        const int2 q = int2(ox - 1 + int(e1) % 18, oy - 1 + int(e1) / 18);
        uint a = 0x80000000u, b = 0x80000000u;
        const int2 ua = q - sA, ub = q - sB;
        if (validA && wA > 0 && ua.x >= 0 && ua.y >= 0 && ua.x < W && ua.y < H) a = layerA.Load((uint(ua.y) * width + uint(ua.x)) * 8 + 4);
        if (validB && wB > 0 && ub.x >= 0 && ub.y >= 0 && ub.x < W && ub.y < H) b = layerB.Load((uint(ub.y) * width + uint(ub.x)) * 8 + 4);
        gsSrcA[e1] = a;
        gsSrcB[e1] = b;
    }
    GroupMemoryBarrierWithGroupSync();
    // rows of G's blur at the 18 columns -1..16
    [loop] for (uint e2 = local; e2 < uint(S * 18); e2 += 256) {
        const int ly = int(e2) / 18, lx = Ap - 1 + int(e2) % 18;
        int3 sum = int3(0, 0, 0);
        for (int i = -R; i <= R; ++i) sum += gsK[i + R] * channels(gsW[uint(ly * S + lx + i)]);
        const int3 row = (16 * sum + half) >> (2 * R);
        gsRowC[e2] = row.x; gsRowC[S * 18 + int(e2)] = row.y; gsRowC[2 * S * 18 + int(e2)] = row.z;
    }
    GroupMemoryBarrierWithGroupSync();
    // columns: G's LP luma at the 18 x 18 points
    [loop] for (uint e3 = local; e3 < 18 * 18; e3 += 256) {
        const int py = int(e3) / 18, px = int(e3) % 18;
        int3 col = int3(0, 0, 0);
        for (int j = -R; j <= R; ++j) {
            const int at = (Ap - 1 + py + j) * 18 + px;
            col += gsK[j + R] * int3(gsRowC[at], gsRowC[S * 18 + at], gsRowC[2 * S * 18 + at]);
        }
        const int3 lp = (col + half) >> (2 * R);
        gsLumG[e3] = (54 * lp.x + 183 * lp.y + 19 * lp.z + 128) >> 8;
    }
    GroupMemoryBarrierWithGroupSync();
    if (!inPicture) return;
    const uint g0 = gsW[uint((Ap + int(thread.y)) * S + Ap + int(thread.x))];
    uint result = g0;
    if (gt > 0) {
        int a = 0, b = 0;
        // Review 1 S2 (c): A's layer was made with the plan of A's own pair, so A's moved point is checked against this
        // pair's plan too (B's layer is made with it). Outside the picture the moved points are no source anyway.
        if (validA && wA > 0 && !isProtected(p - sA)) {
            const int worst = worstOf(true, thread.xy, p);
            if (worst >= 0) a = (gt * vetoOf(worst) * wA) / 65280;
        }
        if (validB && wB > 0) {
            const int worst = worstOf(false, thread.xy, p);
            if (worst >= 0) b = (gt * vetoOf(worst) * wB) / 65280;
        }
        if (a + b != 0) {
            // G's own LP colour at this pixel (the column over the centre column of the rows)
            int3 col = int3(0, 0, 0);
            for (int j = -R; j <= R; ++j) {
                const int at = (Ap + int(thread.y) + j) * 18 + int(thread.x) + 1;
                col += gsK[j + R] * int3(gsRowC[at], gsRowC[S * 18 + at], gsRowC[2 * S * 18 + at]);
            }
            const int3 lpG = (col + half) >> (2 * R);
            const int3 cg = channels(g0);
            const int3 hpG = 16 * cg - lpG;
            int3 hpA = int3(0, 0, 0), hpB = int3(0, 0, 0);
            if (a > 0) {
                const uint at = (uint(p.y - sA.y) * width + uint(p.x - sA.x)) * 8;
                const uint2 w = layerA.Load2(at);
                hpA = int3(hpOf(w.x, w.y, 0), hpOf(w.x, w.y, 1), hpOf(w.x, w.y, 2));
            }
            if (b > 0) {
                const uint at = (uint(p.y - sB.y) * width + uint(p.x - sB.x)) * 8;
                const uint2 w = layerB.Load2(at);
                hpB = int3(hpOf(w.x, w.y, 0), hpOf(w.x, w.y, 1), hpOf(w.x, w.y, 2));
            }
            const int3 d = a * hpA + b * hpB - (a + b) * hpG;
            const int3 v = clamp(cg + ((d + 2048) >> 12), int3(0, 0, 0), int3(1023, 1023, 1023));
            if (tenBit != 0) {
                result = (g0 & 0xC0000000u) | uint(v.x) | (uint(v.y) << 10) | (uint(v.z) << 20);
            } else {
                const uint3 code = uint3((v * 255 + 511) / 1023);
                result = (g0 & 0xFF000000u) | code.x | (code.y << 8) | (code.z << 16);
            }
        }
    }
    output.Store(uint(p.y) * pitch + uint(p.x) * 4, result);
}
