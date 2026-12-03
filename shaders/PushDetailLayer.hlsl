// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailLayer), bit for bit: a real frame's detail
// layer, made ONCE when the frame arrives (as B; the next pair reuses it as A). Per pixel two words: high-pass red |
// green << 16 (x 16, signed 16 bit: 16 c - LP16), high-pass blue | LP luma << 16 (x 16) | 1 << 31 when the pixel is no
// source (its blur window leaves the picture or touches a protected pixel: the centre box or Live HUD Lock / HUD Guard's
// plan). Behind the layer (at byte lumaBase) the same LP luma and "no source" bit once more, 16 bits per pixel (two pixels
// to a word, lumaStride words per row): the pair's gate and the refinement read only those, a quarter of the traffic.
// `parts` says which to write: B's plane is needed before the pair's first generated frame, its two words only by the
// first generated frame that takes detail from B (at 3X the second one), so they are made there, off the first frame's path.
// One group = 16 x 16 pixels; the region with an apron of R goes through group-shared memory.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;          // bytes per row of the picture
    uint tenBit;
    uint radius;         // 2..6
    int protectHalf;
    uint hasMask;        // 1: the plan texture holds HUD pixels (x: HUD Guard's bits, y: Live HUD Lock's weight)
    uint lumaBase;       // bytes: where the 16-bit plane starts (width x height x 8)
    uint lumaStride;     // words per row of the 16-bit plane
    uint parts;          // 1: the 16-bit plane, 2: the two words per pixel, 3: both (the same values either way)
};

ByteAddressBuffer picture : register(t0);
Texture2D<uint2> plan : register(t1);
RWByteAddressBuffer layer : register(u0);

static const int kMaxSide = 28;    // 16 + 2 x 6

groupshared uint gsW[kMaxSide * kMaxSide];      // the region's words (clamped into the picture)
groupshared uint gsP[kMaxSide * kMaxSide];      // 1: protected (only inside the picture)
groupshared uint gsNear[kMaxSide * 16];         // rows: a protected pixel within R along x (the 16 centre columns)
groupshared int gsRowC[3 * kMaxSide * 16];      // rows of the blur, x 16 (the 16 centre columns)
groupshared int gsK[13];
groupshared uint gsL[256];                      // the 16-bit value of each pixel of the group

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

[numthreads(16, 16, 1)]
void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
    const int R = int(clamp(radius, 2u, 6u)), S = 16 + 2 * R, half = 1 << (2 * R - 1);
    const uint local = thread.y * 16 + thread.x;
    const int ox = int(group.x) * 16, oy = int(group.y) * 16;
    if (local < 13) gsK[local] = int(local) <= 2 * R ? binomial(R, int(local)) : 0;
    [loop] for (uint e = local; e < uint(S * S); e += 256) {
        const int2 q = int2(ox - R + int(e) % S, oy - R + int(e) / S);
        const bool inside = q.x >= 0 && q.y >= 0 && q.x < int(width) && q.y < int(height);
        const int2 c = clamp(q, int2(0, 0), int2(int(width) - 1, int(height) - 1));
        gsW[e] = picture.Load(uint(c.y) * pitch + uint(c.x) * 4);
        gsP[e] = inside && isProtected(q) ? 1u : 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    // rows: the blur's colour and "a protected pixel within R" at the 16 centre columns of every region row
    [loop] for (uint e2 = local; e2 < uint(S * 16); e2 += 256) {
        const int ly = int(e2) / 16, lx = R + int(e2) % 16;
        int3 sum = int3(0, 0, 0);
        uint nearP = 0;
        for (int i = -R; i <= R; ++i) {
            const uint at = uint(ly * S + lx + i);
            sum += gsK[i + R] * channels(gsW[at]);
            nearP |= gsP[at];
        }
        const int3 row = (16 * sum + half) >> (2 * R);
        gsRowC[e2] = row.x; gsRowC[S * 16 + int(e2)] = row.y; gsRowC[2 * S * 16 + int(e2)] = row.z;
        gsNear[e2] = nearP;
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 p = int2(ox + int(thread.x), oy + int(thread.y));
    const bool inPicture = p.x < int(width) && p.y < int(height);
    uint value = 0x8000u;
    if (inPicture) {
        int3 col = int3(0, 0, 0);
        uint nearP = 0;
        for (int j = -R; j <= R; ++j) {
            const int at = (R + int(thread.y) + j) * 16 + int(thread.x);
            col += gsK[j + R] * int3(gsRowC[at], gsRowC[S * 16 + at], gsRowC[2 * S * 16 + at]);
            nearP |= gsNear[at];
        }
        const int3 lp = (col + half) >> (2 * R);
        const int3 c = channels(gsW[uint((R + int(thread.y)) * S + R + int(thread.x))]);
        const int3 hp = 16 * c - lp;
        const int lumaLp = (54 * lp.x + 183 * lp.y + 19 * lp.z + 128) >> 8;
        const bool inside = p.x >= R && p.y >= R && p.x + R < int(width) && p.y + R < int(height);
        const bool valid = inside && nearP == 0;
        const uint w0 = (uint(hp.x) & 0xFFFFu) | (uint(hp.y) << 16);
        const uint w1 = (uint(hp.z) & 0xFFFFu) | (uint(lumaLp) << 16) | (valid ? 0u : 0x80000000u);
        if ((parts & 2u) != 0) layer.Store2((uint(p.y) * width + uint(p.x)) * 8, uint2(w0, w1));
        value = uint(lumaLp) | (valid ? 0u : 0x8000u);
    }
    gsL[local] = value;
    GroupMemoryBarrierWithGroupSync();
    // two pixels to a word (the group's x origin is even, so a pair never spans two groups)
    if ((parts & 1u) != 0 && inPicture && (thread.x & 1u) == 0) {
        const uint word = gsL[local] | (p.x + 1 < int(width) ? gsL[local + 1] << 16 : 0u);
        layer.Store(lumaBase + (uint(p.y) * lumaStride + uint(p.x) / 2) * 4, word);
    }
}
