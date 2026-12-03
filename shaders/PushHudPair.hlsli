// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Shared by PushHudApply, PushHudCleanSparse and PushHudVote (stream "s13-hud"): what the pair at hand says about a
// pixel, from the two real frames alone (pipeline/PushHudGuard.h pairChange / pairMarkStill / pairZoneAlive /
// pairRingAlive). The includer declares aTex, bTex, planTex and the constants width, height, outputMode, hold, and
//   PushHudVote (defines PUSH_HUD_VOTE_PASS):  ring, voteMille, cap8
//   the two sparse passes:                     voteTex, reach, minCore, grow, winXY, winWH
// Review 1 SHOULD 4 (a): the mark test of a core pixel (up to 18 picture loads) is made ONCE per pair, by PushHudVote
// over the mark window (a fixed 256 x 256 px at most), into voteTex (0 not core, 1 core that fails, 2 core that
// passes); a zone pixel's vote then reads at most (2 reach + 1)^2 words of that small texture. The same decision as
// before, with a cost that has a ceiling set by the window, not by what the picture holds.
float3 perceptual(float3 v) { return outputMode == 1 ? sqrt(max(v, 0) / 2.5) : v; }
float luma(float3 v) {
    return outputMode == 2 ? 0.2627 * v.r + 0.6780 * v.g + 0.0593 * v.b : 0.2126 * v.r + 0.7152 * v.g + 0.0722 * v.b;
}
float quantize(float c) { return floor(saturate(c) * 255.0 + 0.5) / 255.0; }
uint code8(float v) { return uint(floor(saturate(v) * 255.0 + 0.5)); }
// The luma change A -> B of a pixel (edges clamped), rounded to 1/255 as HUD Guard's change texture holds it.
float pairChange(int2 q) {
    q = clamp(q, int2(0, 0), int2(width - 1, height - 1));
    return quantize(abs(luma(perceptual(bTex[q].rgb)) - luma(perceptual(aTex[q].rgb))));
}
#ifdef PUSH_HUD_VOTE_PASS
static const int2 kPairRing[8] = {int2(4, 0), int2(-4, 0), int2(0, 4), int2(0, -4), int2(3, 3), int2(-3, -3), int2(3, -3), int2(-3, 3)};
bool pairMarkStill(int2 q) {
    const float c = pairChange(q);
    if (c <= hold) return true;
    uint s8 = 0;
    [unroll] for (int r = 0; r < 8; ++r) s8 += code8(pairChange(q + kPairRing[r] * int(ring) / 4));
    const uint c8 = code8(c);
    return c8 * 8000u <= voteMille * s8 && c8 <= cap8;
}
#else
// The mark is there in this pair: at least 60 % of its core pixels within `reach` pass the mark test (the core lies
// inside the mark window by definition, so a pixel outside it never counts).
bool pairZoneAlive(int2 p) {
    const int2 win0 = int2(winXY & 0xffffu, winXY >> 16), winSize = int2(winWH & 0xffffu, winWH >> 16);
    uint n = 0, good = 0;
    [loop] for (int dy = -int(reach); dy <= int(reach); ++dy)
        [loop] for (int dx = -int(reach); dx <= int(reach); ++dx) {
            const int2 q = p + int2(dx, dy) - win0;
            if (q.x < 0 || q.y < 0 || q.x >= winSize.x || q.y >= winSize.y) continue;
            const uint v = voteTex[q];
            if (v == 0) continue;
            ++n;
            if (v == 2) ++good;
        }
    return n >= minCore && good * 5u >= n * 3u;
}
// A cleaned pixel within `grow` px holds still in the pair.
bool pairRingAlive(int2 p) {
    [loop] for (int dy = -int(grow); dy <= int(grow); ++dy)
        [loop] for (int dx = -int(grow); dx <= int(grow); ++dx) {
            const int2 q = p + int2(dx, dy);
            if (q.x < 0 || q.y < 0 || q.x >= int(width) || q.y >= int(height)) continue;
            if ((planTex[q].x & 16u) != 0 && pairChange(q) <= hold) return true;
        }
    return false;
}
#endif
