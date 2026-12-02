// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailPixel), bit for bit: per pixel of the
// generated frame G, the detail layer (picture minus its binomial blur of radius R) of the nearer real frame moved by its
// tile's shift replaces G's own, where the blurred lumas of G and of that moved frame agree over the 3 x 3 around the
// pixel (gateLow..gateHigh codes). Never from or into a protected pixel (the centre box; Live HUD Lock / HUD Guard's plan).
// One group = 16 x 16 pixels; its region (with an apron of R + 1) of G, A moved and B moved goes through groupshared one
// picture after the other: rows of the blur, then columns.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;          // bytes per row (G, A, B and the output)
    uint tenBit;
    uint gx;             // tiles per row
    uint tiles;
    uint frameIndex;
    uint multiplier;
    uint radius;         // 2..6
    int gateLow;
    int gateHigh;
    int protectHalf;
    uint hasMask;        // 1: the plan texture holds HUD pixels (x: HUD Guard's bits, y: Live HUD Lock's weight)
};

ByteAddressBuffer generated : register(t0);
ByteAddressBuffer pictureA : register(t1);
ByteAddressBuffer pictureB : register(t2);
ByteAddressBuffer field : register(t3);
Texture2D<uint2> plan : register(t4);
RWByteAddressBuffer output : register(u0);

static const uint kVectors = 512;
static const int kMaxSide = 30;    // 16 + 2 (6 + 1)

groupshared uint gsW[kMaxSide * kMaxSide];
groupshared uint gsV[kMaxSide * kMaxSide];
groupshared int gsY[kMaxSide * kMaxSide];   // luma of gsW
groupshared int gsRowL[kMaxSide * 18];
groupshared int gsRowC[3 * kMaxSide * 16];
groupshared int gsLum[3 * 18 * 18];
groupshared int gsK[13];   // the binomial weights of the radius (no local array: WARP mishandled one, gpu-quick #86)

int3 channels(uint w)
{
    if (tenBit != 0) return int3(int(w & 1023u), int((w >> 10) & 1023u), int((w >> 20) & 1023u));
    const uint3 e = uint3(w & 255u, (w >> 8) & 255u, (w >> 16) & 255u);
    return int3((e << 2) | (e >> 6));
}
int luma(uint w)
{
    const int3 c = channels(w);
    return (54 * c.x + 183 * c.y + 19 * c.z + 128) >> 8;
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
        const uint2 m = plan.Load(int3(u, 0));   // a texture: outside reads are 0
        p = (m.x | m.y) != 0;
    }
    if (protectHalf > 0) {
        const int cx = int(width / 2), cy = int(height / 2);
        p = p || (u.x >= cx - protectHalf && u.x < cx + protectHalf && u.y >= cy - protectHalf && u.y < cy + protectHalf);
    }
    return p;
}
int gateOf(int diff256)
{
    const int lo = gateLow * 256, hi = gateHigh * 256;
    if (diff256 <= lo) return 256;
    if (diff256 >= hi) return 0;
    return ((hi - diff256) * 256) / (hi - lo);
}

// One picture through group-shared memory (k: 0 = G, 1 = A moved by s, 2 = B moved by s): its region, the blurred rows,
// the blurred columns. Returns this thread's blurred colour, own = its word; the 18 x 18 blurred lumas go to gsLum[k].
// Called three times with a constant k (no group barrier inside a loop: WARP and some drivers handle that badly).
int3 blurPicture(int k, int2 s, bool sValid, int R, int Ap, int S, int half, int ox, int oy, uint local, uint2 thread, out uint own)
{
    // 1. the region of this picture (G clamped into the picture; a source moved by its shift, missing outside or protected)
    for (uint e = local; e < uint(S * S); e += 256) {
        const int2 q = int2(ox - Ap + int(e) % S, oy - Ap + int(e) / S);
        uint word = 0, ok = 0;
        if (k == 0) {
            const int2 c = clamp(q, int2(0, 0), int2(int(width) - 1, int(height) - 1));
            word = generated.Load(uint(c.y) * pitch + uint(c.x) * 4);
            ok = 1;
        } else {
            const int2 u = q - s;
            const bool inside = sValid && u.x >= 0 && u.y >= 0 && u.x < int(width) && u.y < int(height);
            if (inside) {
                if (!isProtected(u)) {
                    const uint at = uint(u.y) * pitch + uint(u.x) * 4;
                    word = k == 1 ? pictureA.Load(at) : pictureB.Load(at);
                    ok = 1;
                }
            }
        }
        gsW[e] = word;
        gsV[e] = ok;
        gsY[e] = luma(word);
    }
    GroupMemoryBarrierWithGroupSync();
    // 2. rows: luma at the 18 columns of the 3 x 3 gate's reach, colour at the 16 centre columns
    for (uint e2 = local; e2 < uint(S * 18); e2 += 256) {
        const int ly = int(e2) / 18, lx = Ap - 1 + int(e2) % 18;
        int sum = 0;
        bool ok = true;
        for (int i = -R; i <= R; ++i) {
            const uint at = uint(ly * S + lx + i);
            ok = ok && gsV[at] != 0;
            sum += gsK[i + R] * gsY[at];
        }
        gsRowL[e2] = ok ? (16 * sum + half) >> (2 * R) : -1;
    }
    for (uint e3 = local; e3 < uint(S * 16); e3 += 256) {
        const int ly = int(e3) / 16, lx = Ap + int(e3) % 16;
        int3 sum = int3(0, 0, 0);
        for (int i = -R; i <= R; ++i) sum += gsK[i + R] * channels(gsW[uint(ly * S + lx + i)]);
        const int3 row = (16 * sum + half) >> (2 * R);
        gsRowC[e3] = row.x; gsRowC[S * 16 + int(e3)] = row.y; gsRowC[2 * S * 16 + int(e3)] = row.z;
    }
    GroupMemoryBarrierWithGroupSync();
    // 3. columns: luma at the 18 x 18 positions, colour at this thread's pixel
    for (uint e4 = local; e4 < 18 * 18; e4 += 256) {
        const int py = int(e4) / 18, px = int(e4) % 18;
        int sum = 0;
        bool ok = true;
        for (int j = -R; j <= R; ++j) {
            const int row = gsRowL[(Ap - 1 + py + j) * 18 + px];
            ok = ok && row >= 0;
            sum += gsK[j + R] * row;
        }
        gsLum[k * 324 + int(e4)] = ok ? (16 * sum + half) >> (2 * R) : -1;
    }
    int3 col = int3(0, 0, 0);
    for (int j = -R; j <= R; ++j) {
        const int at = (Ap + int(thread.y) + j) * 16 + int(thread.x);
        col += gsK[j + R] * int3(gsRowC[at], gsRowC[S * 16 + at], gsRowC[2 * S * 16 + at]);
    }
    own = gsW[uint((Ap + int(thread.y)) * S + Ap + int(thread.x))];
    GroupMemoryBarrierWithGroupSync();
    return (16 * col + half) >> (2 * R);
}

// The gate (0..256) of source k (1 = A, 2 = B) at this thread's pixel: the largest difference of the blurred lumas of G
// and of the source over the 3 x 3 around it; 0 when one of them is missing.
int sourceGate(int k, uint2 thread)
{
    int worst = 0;
    bool ok = true;
    [loop] for (int n = 0; n < 9; ++n) {
        const int at = (int(thread.y) + n / 3) * 18 + int(thread.x) + n % 3;
        const int lg = gsLum[at], ls = gsLum[k * 324 + at];
        ok = ok && ls >= 0;
        worst = max(worst, abs(lg - ls));
    }
    return ok ? gateOf(worst) : 0;
}

[numthreads(16, 16, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const int R = int(clamp(radius, 2u, 6u)), Ap = R + 1, S = 16 + 2 * Ap, half = 1 << (2 * R - 1);
    const uint local = thread.y * 16 + thread.x;
    const int ox = int(group.x) * 16, oy = int(group.y) * 16;
    const uint t = uint(oy / 64) * gx + uint(ox / 64);
    const uint shiftAt = kVectors + tiles * 32 + t * 32;
    const int2 shiftA = int2(int(field.Load(shiftAt)), int(field.Load(shiftAt + 4)));
    const int2 shiftB = int2(int(field.Load(shiftAt + 12)), int(field.Load(shiftAt + 16)));
    const bool validA = field.Load(shiftAt + 8) != 0, validB = field.Load(shiftAt + 20) != 0;
    if (local < 13) gsK[local] = int(local) <= 2 * R ? binomial(R, int(local)) : 0;
    GroupMemoryBarrierWithGroupSync();
    uint ownG, ownA, ownB;
    const int3 lpG = blurPicture(0, int2(0, 0), true, R, Ap, S, half, ox, oy, local, thread.xy, ownG);
    const int3 lpA = blurPicture(1, shiftA, validA, R, Ap, S, half, ox, oy, local, thread.xy, ownA);
    const int3 lpB = blurPicture(2, shiftB, validB, R, Ap, S, half, ox, oy, local, thread.xy, ownB);
    const int2 p = int2(ox + int(thread.x), oy + int(thread.y));
    if (p.x >= int(width) || p.y >= int(height)) return;
    // 4. the gates, the weights, the detail layers
    const bool here = isProtected(p);
    const int gA = here ? 0 : sourceGate(1, thread.xy), gB = here ? 0 : sourceGate(2, thread.xy);
    const int wB = clamp((768 * int(frameIndex) - 256 * int(multiplier)) / int(max(multiplier, 1u)), 0, 256), wA = 256 - wB;
    const int a = (gA * (wA + ((wB * (256 - gB)) >> 8))) >> 8;
    const int b = (gB * (wB + ((wA * (256 - gA)) >> 8))) >> 8;
    const uint g0 = ownG;
    uint result = g0;
    if (a + b != 0) {
        const int3 cg = channels(g0), ca = channels(ownA), cb = channels(ownB);
        const int3 hpG = 256 * cg - lpG;
        const int3 hpA = a > 0 ? 256 * ca - lpA : int3(0, 0, 0);
        const int3 hpB = b > 0 ? 256 * cb - lpB : int3(0, 0, 0);
        const int3 d = a * hpA + b * hpB - (a + b) * hpG;
        const int3 v = clamp(cg + ((d + 32768) >> 16), int3(0, 0, 0), int3(1023, 1023, 1023));
        if (tenBit != 0) {
            result = (g0 & 0xC0000000u) | uint(v.x) | (uint(v.y) << 10) | (uint(v.z) << 20);
        } else {
            const uint3 code = uint3((v * 255 + 511) / 1023);
            result = (g0 & 0xFF000000u) | code.x | (code.y << 8) | (code.z << 16);
        }
    }
    output.Store(uint(p.y) * pitch + uint(p.x) * 4, result);
}
