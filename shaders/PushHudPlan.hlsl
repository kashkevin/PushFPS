// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS Live HUD Lock + HUD Guard, fast path (stream "s13-hud"; pipeline/PushHudFastPass.h, rules and CPU reference:
// pipeline/PushHudGuard.h buildPlan). Recorded AFTER a pair's generated frames (nothing shown waits for it): what the
// NEXT pair's sparse passes do per pixel, and which 16 x 16 tiles they have to visit at all.
//   plan.x  kPushHudPlan* bits of HUD Guard (0 while the guard is off)
//   plan.y  Live HUD Lock's weight (PushHudLockCompose's still x edge, 1..255; 0 = not locked)
// One thread group = one tile: a tile with locked pixels goes into the lock list (R32_UINT texture tilesX wide; entry i
// at (i % tilesX, i / tilesX) = the tile's index). What the tile holds for the guard goes into tileTex (bit 0 anything
// to compose, bit 1 anything to rebuild): the guard's two lists are made from it by PushHudList AFTER the restriction
// of this plan has been decided from this plan's own count of cleaned pixels (review 1 MUST 2), never here and never by
// cutting a list.
Texture2D<uint> maskTex : register(t0);      // HUD Guard mask (bit 0 protected, bit 1 cleaned)
Texture2D<uint> stateTex : register(t1);     // HUD Guard state word
Texture2D<uint> accTex : register(t2);       // the mark rule's running means (window-sized)
Texture2D<float2> lockTex : register(t3);    // Live HUD Lock state (stillness, held contrast)
RWTexture2D<uint2> planTex : register(u0);
RWTexture2D<uint> lockList : register(u1);
RWTexture2D<uint> tileTex : register(u2);
RWByteAddressBuffer counts : register(u3);   // [0] lock tiles, [12] cleaned pixels, [20] tiles with a pixel of the mark's zone, [24] tiles with anything to rebuild (see PushHudArgs)
cbuffer Constants : register(b0) {
    uint width, height, tilesX, flags;       // flags: 1 guard, 2 mark rule, 4 lock
    uint grow, reach, soft, outputMode;
    uint winX, winY, winW, winH;
    uint shareMille, minEvidence, pad0, tilesY;
};
groupshared uint gLock, gClean, gGuard, gZone, gCore;
bool inPicture(int2 q) { return q.x >= 0 && q.y >= 0 && q.x < int(width) && q.y < int(height); }
bool inWindow(int2 q) { return q.x >= int(winX) && q.x < int(winX + winW) && q.y >= int(winY) && q.y < int(winY + winH); }
// The mark's core: cleaned now, or protected and thin within the last recentFrames (bits 22..27 recent, 12..15 thin).
bool isCore(int2 q) {
    if (!inPicture(q) || !inWindow(q)) return false;
    if ((maskTex[q] & 2u) != 0) return true;
    const uint w = stateTex[q];
    return ((w >> 22) & 63u) > 0 && ((w >> 12) & 15u) >= 1;
}
bool attenuated(int2 q) {
    const uint acc = accTex[q - int2(winX, winY)];
    return (acc >> 16) >= minEvidence && (acc & 0xffffu) * 1000u <= shareMille * (acc >> 16);
}
float stillOf(float2 s) { return smoothstep(0.80, 0.95, s.x); }
float edgeOf(float2 s) {
    const float edge = outputMode == 1 ? 0.03 : 0.04;
    return smoothstep(edge, edge * 2.5, s.y);
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
    if (gi == 0) { gLock = 0; gClean = 0; gGuard = 0; gZone = 0; gCore = 0; }
    GroupMemoryBarrierWithGroupSync();
    if (id.x < width && id.y < height) {
        const int2 p = int2(id.xy);
        uint f = 0, w8 = 0;
        if ((flags & 1u) != 0) {
            const uint m = maskTex[p];
            bool anyProtected = false, anyCleaned = false;
            [loop] for (int gy = -int(grow); gy <= int(grow); ++gy)
                [loop] for (int gx = -int(grow); gx <= int(grow); ++gx) {
                    const int2 q = p + int2(gx, gy);
                    if (!inPicture(q)) continue;
                    const uint mq = maskTex[q];
                    anyProtected = anyProtected || (mq & 1u) != 0;
                    anyCleaned = anyCleaned || (mq & 2u) != 0;
                }
            if ((m & 1u) != 0) f |= 1u;
            else if (anyProtected) f |= 2u;
            if (anyCleaned) f |= 4u;
            if ((m & 2u) != 0) f |= 16u;
            if ((flags & 2u) != 0 && inWindow(p)) {
                if (isCore(p)) f |= 32u | 8u;
                else {
                    // The soft rim: within `soft` px of a pixel outside the core that has been changing less than its
                    // surround, and within reach + soft of the core.
                    bool rim = false;
                    [loop] for (int sy = -int(soft); sy <= int(soft) && !rim; ++sy)
                        [loop] for (int sx = -int(soft); sx <= int(soft) && !rim; ++sx) {
                            const int2 q = p + int2(sx, sy);
                            if (!inPicture(q) || !inWindow(q)) continue;
                            rim = !isCore(q) && (maskTex[q] & 1u) == 0 && attenuated(q);
                        }
                    if (rim) {
                        const int r = int(reach + soft);
                        bool nearCore = false;
                        [loop] for (int ry = -r; ry <= r && !nearCore; ++ry)
                            [loop] for (int rx = -r; rx <= r && !nearCore; ++rx) nearCore = isCore(p + int2(rx, ry));
                        if (nearCore) f |= 8u;
                    }
                }
            }
        }
        if ((flags & 4u) != 0) {
            const float still = stillOf(lockTex[p]);
            if (still > 0) {
                float edge = 0;
                [unroll] for (int y = -1; y <= 1; ++y)
                    [unroll] for (int x = -1; x <= 1; ++x) {
                        const float2 q = lockTex[clamp(p + int2(x, y), int2(0, 0), int2(width - 1, height - 1))];
                        edge = max(edge, edgeOf(q) * stillOf(q));
                    }
                const float w = still * edge;
                if (w > 0) w8 = max(1u, uint(floor(saturate(w) * 255.0 + 0.5)));
            }
        }
        planTex[p] = uint2(f, w8);
        if (w8 != 0) InterlockedOr(gLock, 1u);
        if ((f & (1u | 2u | 8u)) != 0) InterlockedOr(gGuard, 1u);
        if ((f & (4u | 8u)) != 0) InterlockedOr(gClean, 1u);
        if ((f & 8u) != 0) InterlockedOr(gZone, 1u);
        if ((f & 16u) != 0) InterlockedAdd(gCore, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0) {
        const uint tile = gid.y * tilesX + gid.x;
        if (gLock != 0) { uint i; counts.InterlockedAdd(0, 1u, i); lockList[uint2(i % tilesX, i / tilesX)] = tile; }
        tileTex[gid.xy] = (gGuard != 0 ? 1u : 0u) | (gClean != 0 ? 2u : 0u);
        if (gCore != 0) { uint c; counts.InterlockedAdd(12, gCore, c); }
        if (gClean != 0) { uint j; counts.InterlockedAdd(24, 1u, j); }
        if (gZone != 0) { uint k; counts.InterlockedAdd(20, 1u, k); }
    }
}
