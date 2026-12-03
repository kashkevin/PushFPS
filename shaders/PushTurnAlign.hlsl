// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-turn" (pipeline/PushTurnAssist.h pushTurnAlignSource): the generator's second input for an assisted pair.
// B'(p) = B(p + d) where B has that pixel (the background then stands where it stands in A), A(p) elsewhere (a strip
// along one or two sides in which the pair is still). d from this pair's header in `state` (whole pixels); a pair that
// is not assisted has d = 0: B' is an exact copy of B. Words are moved unchanged: no filter, no conversion.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;     // bytes per row of the three picture buffers
    uint parity;    // this pair's header
};

ByteAddressBuffer previousFrame : register(t0);   // A
ByteAddressBuffer currentFrame : register(t1);    // B
ByteAddressBuffer state : register(t2);
RWByteAddressBuffer aligned : register(u0);       // B'

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height)
        return;
    const uint header = parity * 64 * 4;
    const int2 d = int2(int(state.Load(header)), int(state.Load(header + 4)));
    const bool assisted = state.Load(header + 8) != 0;
    const uint here = id.y * pitch + id.x * 4;
    uint word = currentFrame.Load(here);
    if (assisted) {
        const int2 from = int2(id.xy) + d;
        if (from.x >= 0 && from.y >= 0 && from.x < int(width) && from.y < int(height))
            word = currentFrame.Load(uint(from.y) * pitch + uint(from.x) * 4);
        else
            word = previousFrame.Load(here);
    }
    aligned.Store(here, word);
}
