// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS HUD Guard, fast path (stream "s13-hud"; pipeline/PushHudFastPass.h; rule and CPU reference:
// pipeline/PushHudGuard.h kept / planInForce). One thread per 16 x 16 tile, after PushHudArgs decided this plan's
// restriction: the guard's two tile lists (R32_UINT textures tilesX wide; entry i at (i % tilesX, i / tilesX)).
//   guard list   every tile with anything to compose; bit 31 = the tile is NOT kept for the pre-clean in this plan
//                ("restore only": PushHudApply then acts on the protect and ring bits alone, as nothing was rebuilt)
//   clean list   the kept tiles with anything to rebuild
// So a tile is rebuilt only if the same plan also composes it with its clean bits, for every plan (review 1 MUST 2).
Texture2D<uint> tileTex : register(t0);
RWTexture2D<uint> cleanList : register(u0);
RWTexture2D<uint> guardList : register(u1);
RWByteAddressBuffer counts : register(u2);
cbuffer Constants : register(b0) {
    uint tilesX, tilesY, centreTiles, pad0;
    uint pad1, pad2, pad3, pad4;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= tilesX || id.y >= tilesY) return;
    const uint f = tileTex[id.xy];
    if ((f & 1u) == 0) return;
    // pushHudGuardCentreTile: the tile lies in the centre square of centreTiles tiles.
    const bool centre = abs(2 * int(id.x) + 1 - int(tilesX)) <= int(centreTiles) && abs(2 * int(id.y) + 1 - int(tilesY)) <= int(centreTiles);
    const bool kept = counts.Load(16) == 0 || centre;
    const uint tile = id.y * tilesX + id.x;
    uint k;
    counts.InterlockedAdd(8, 1u, k);
    guardList[uint2(k % tilesX, k / tilesX)] = tile | (kept ? 0u : 0x80000000u);
    if (kept && (f & 2u) != 0) {
        uint j;
        counts.InterlockedAdd(4, 1u, j);
        cleanList[uint2(j % tilesX, j / tilesX)] = tile;
    }
}
