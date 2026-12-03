// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-turn" (pipeline/PushTurnAssist.h pushTurnResolveSource): a generated frame G' of an assisted pair (made
// from A and the aligned B') put back where the picture really is at its time t = index / multiplier:
//   G(p) = G'(p - share), share = d x index / multiplier (whole pixels: d is a multiple of 12);
//   where that lies outside G' (the strip that entered the screen since A): B(p + d - share); in a diagonal move a
//   corner of that strip has no such place in B on one axis: that axis is taken unshifted. Always a real pixel of B,
//   never a clamped (repeated) edge pixel.
// It runs after the plain copy of the generator's output into the frame's texture (VfgBackend::copyOutput) and is
// predicated on the pair's "assisted" word: a pair that is not assisted keeps the plain copy and this pass is skipped
// (were it to run, d = 0 would give the same words).
// Words are unpacked and stored through the UNORM view: exact for 8-bit and 10-bit values.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;       // bytes per row of both buffers
    uint tenBit;      // 1: R10G10B10A2, 0: R8G8B8A8
    uint parity;      // this pair's header
    uint index;       // FrameIndex, 1 .. multiplier - 1
    uint multiplier;
    uint unused;
};

ByteAddressBuffer generatedFrame : register(t0);   // G'
ByteAddressBuffer currentFrame : register(t1);     // B
ByteAddressBuffer state : register(t2);
RWTexture2D<float4> output : register(u0);

float4 unpackWord(uint word)
{
    if (tenBit != 0)
        return float4(float(word & 1023u) / 1023.0, float((word >> 10) & 1023u) / 1023.0,
                      float((word >> 20) & 1023u) / 1023.0, float(word >> 30) / 3.0);
    return float4(float(word & 255u) / 255.0, float((word >> 8) & 255u) / 255.0,
                  float((word >> 16) & 255u) / 255.0, float(word >> 24) / 255.0);
}

// PushTurnAssist.h pushTurnShare: rounded half away from zero (exact for multiples of 12 at 2X, 3X, 4X).
int shareOf(int d)
{
    const int n = d * int(index), m = int(multiplier);
    return n >= 0 ? (n + m / 2) / m : -((-n + m / 2) / m);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    const uint header = parity * 64 * 4;
    const int2 d = int2(int(state.Load(header)), int(state.Load(header + 4)));
    const bool assisted = state.Load(header + 8) != 0 && multiplier != 0;
    uint word = 0;
    if (assisted) {
        const int2 share = int2(shareOf(d.x), shareOf(d.y));
        const int2 from = int2(id.xy) - share;
        if (from.x >= 0 && from.y >= 0 && from.x < int(width) && from.y < int(height)) {
            word = generatedFrame.Load(uint(from.y) * pitch + uint(from.x) * 4);
        } else {
            int2 realAt = int2(id.xy) + d - share;
            if (realAt.x < 0 || realAt.x >= int(width))
                realAt.x = int(id.x);
            if (realAt.y < 0 || realAt.y >= int(height))
                realAt.y = int(id.y);
            word = currentFrame.Load(uint(realAt.y) * pitch + uint(realAt.x) * 4);
        }
    } else {
        word = generatedFrame.Load(id.y * pitch + id.x * 4);
    }
    output[id.xy] = unpackWord(word);
}
