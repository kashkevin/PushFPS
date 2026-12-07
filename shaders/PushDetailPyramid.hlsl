// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 stream "motion", Detail restore (pipeline/PushDetail.h pushDetailPyramid): the luma pyramid of one of the
// generator's pictures. y4 = mean of 4 x 4 pixels (coordinates clamped into the picture), y16 = mean of 4 x 4 of those.
// One group = 16 x 16 values of y4 (64 x 64 px) and the 4 x 4 values of y16 they make.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;     // bytes per row of the picture
    uint tenBit;    // 1: R10G10B10A2 codes, 0: R8G8B8A8
    uint w4;
    uint h4;
    uint w16;
    uint h16;
    uint base4;     // byte offset of y4 in the output (one uint per value)
    uint base16;    // byte offset of y16
};

ByteAddressBuffer picture : register(t0);
RWByteAddressBuffer pyramid : register(u0);

groupshared uint gsY4[256];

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

[numthreads(16, 16, 1)]
void main(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID)
{
    const uint x4 = group.x * 16 + local.x, y4 = group.y * 16 + local.y;
    const uint slot = local.y * 16 + local.x;
    gsY4[slot] = 0;
    if (x4 < w4 && y4 < h4) {
        int sum = 0;
        for (uint j = 0; j < 4; ++j) {
            const uint sy = min(y4 * 4 + j, height - 1);
            for (uint i = 0; i < 4; ++i) {
                const uint sx = min(x4 * 4 + i, width - 1);
                sum += luma(picture.Load(sy * pitch + sx * 4));
            }
        }
        const uint value = uint((sum + 8) >> 4);
        gsY4[slot] = value;
        pyramid.Store(base4 + (y4 * w4 + x4) * 4, value);
    }
    GroupMemoryBarrierWithGroupSync();
    if (local.x < 4 && local.y < 4) {
        const uint x16 = group.x * 4 + local.x, y16 = group.y * 4 + local.y;
        if (x16 < w16 && y16 < h16) {
            uint sum = 0;
            for (uint j = 0; j < 4; ++j) {
                // Clamped into the picture's y4, which is always inside this group's block (pipeline/PushDetail.h).
                const uint ly = min(y16 * 4 + j, h4 - 1) - group.y * 16;
                for (uint i = 0; i < 4; ++i) {
                    const uint lx = min(x16 * 4 + i, w4 - 1) - group.x * 16;
                    sum += gsY4[ly * 16 + lx];
                }
            }
            pyramid.Store(base16 + (y16 * w16 + x16) * 4, (sum + 8) >> 4);
        }
    }
}
