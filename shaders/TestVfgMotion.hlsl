// SPDX-License-Identifier: GPL-3.0-only
// TEST ONLY (TestVfgBackend with VEYRA_TEST_FAKE_VFG_MOTION_LIMIT=N, and the WARP test of "Turn assist"): a stand-in
// generator with a HARD MOTION LIMIT. For each pixel it looks for the horizontal shift s in -limit..limit under which A
// and B agree around that pixel (3 x 3 luma, |A(a + k) - B(a + s + k)| <= tolerance each on average), a = x - round(t s):
//   found      the generated pixel is A's own word at a (true motion, exact for a translated picture);
//   not found  the per-channel blend of A and B at the pixel itself (TestVfgBlend's cross-fade: a double image).
// It shows the MECHANISM of the assist (large motion out of range -> ghost; the same pair aligned -> in range -> sharp).
// It is not NVIDIA's model and says nothing about how that model behaves.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;        // bytes per row of all three buffers
    uint tenBit;       // 1: R10G10B10A2, 0: R8G8B8A8
    uint numerator;    // FrameIndex
    uint denominator;  // FrameMultiplier (>= 2)
    uint limit;        // pixels the stand-in can follow
    uint tolerance;    // mean absolute luma difference (8-bit codes) that still counts as the same picture
};

ByteAddressBuffer frameA : register(t0);
ByteAddressBuffer frameB : register(t1);
RWByteAddressBuffer output : register(u0);

uint wordAt(ByteAddressBuffer frame, int x, int y)
{
    const int cx = clamp(x, 0, int(width) - 1), cy = clamp(y, 0, int(height) - 1);
    return frame.Load(uint(cy) * pitch + uint(cx) * 4);
}

uint lumaOf(uint word)
{
    if (tenBit != 0) {
        const uint r = word & 1023u, g = (word >> 10) & 1023u, b = (word >> 20) & 1023u;
        return min(255u, (54u * r + 183u * g + 19u * b + 512u) >> 10);
    }
    const uint r8 = word & 255u, g8 = (word >> 8) & 255u, b8 = (word >> 16) & 255u;
    return (54u * r8 + 183u * g8 + 19u * b8 + 128u) >> 8;
}

uint mixChannel(uint a, uint b)
{
    return (a * (denominator - numerator) + b * numerator + denominator / 2) / denominator;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    const int x = int(id.x), y = int(id.y);
    const int range = int(limit);
    int best = 0;
    uint bestCost = 0xFFFFFFFFu;
    int bestFrom = x;
    [loop] for (int s = -range; s <= range; ++s) {
        const int n = s * int(numerator), m = int(denominator);
        const int part = n >= 0 ? (n + m / 2) / m : -((-n + m / 2) / m);
        const int a = x - part;
        if (a < 0 || a >= int(width) || a + s < 0 || a + s >= int(width))
            continue;
        uint cost = 0;
        for (int ky = -1; ky <= 1; ++ky)
            for (int kx = -1; kx <= 1; ++kx) {
                const uint la = lumaOf(wordAt(frameA, a + kx, y + ky));
                const uint lb = lumaOf(wordAt(frameB, a + s + kx, y + ky));
                cost += la > lb ? la - lb : lb - la;
            }
        if (cost < bestCost || (cost == bestCost && abs(s) < abs(best))) {
            bestCost = cost;
            best = s;
            bestFrom = a;
        }
    }
    const uint offset = id.y * pitch + id.x * 4;
    if (bestCost <= 9u * tolerance) {
        output.Store(offset, wordAt(frameA, bestFrom, y));
        return;
    }
    const uint a = frameA.Load(offset);
    const uint b = frameB.Load(offset);
    uint word = 0;
    if (tenBit != 0) {
        word = mixChannel(a & 1023u, b & 1023u)
             | (mixChannel((a >> 10) & 1023u, (b >> 10) & 1023u) << 10)
             | (mixChannel((a >> 20) & 1023u, (b >> 20) & 1023u) << 20)
             | (mixChannel(a >> 30, b >> 30) << 30);
    } else {
        word = mixChannel(a & 255u, b & 255u)
             | (mixChannel((a >> 8) & 255u, (b >> 8) & 255u) << 8)
             | (mixChannel((a >> 16) & 255u, (b >> 16) & 255u) << 16)
             | (mixChannel(a >> 24, b >> 24) << 24);
    }
    output.Store(offset, word);
}
