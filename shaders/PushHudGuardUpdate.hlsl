// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS HUD Guard, step 2 (pipeline/PushHudGuard.h, pushHudGuardStep and PushHudGuardReference::update): per pixel
// the state word (R32_UINT: run 8 bits | nearby 4 | thin 4 | edge 4 | held 2 | recent 6), from this frame's change and
// contrast, the moving pixels within `reach` px along 4 axes, the share of moving pixels in the 5 x 5 tiles around, and
// the pixel's mask bit of the previous frame. The axis scan runs only when one of the 3 x 3 tiles around the pixel's own
// moved (tiles are 16 px, reach <= 16: the early-out never changes the result).
Texture2D<float2> changeTex : register(t0);
Texture2D<uint> tileTex : register(t1);
Texture2D<uint> maskTex : register(t2);   // the previous frame's mask (bit 0 protected)
RWTexture2D<uint> stateTex : register(u0);
// Stream "s13-hud", the mark rule (pushHudGuardAccumulate / pushHudGuardAttenuated): the running means of own and
// surround change of the centre window's pixels (window-sized, own change in the low 16 bits). Untouched while markOn = 0.
RWTexture2D<uint> accTex : register(u1);
cbuffer Constants : register(b0) {
    uint width, height, reset, tilesX;
    uint tilesY, reach, shareMille, holdFrames;
    float still, hold, move, edge;
    uint recentFrames, markOn, winX, winY;
    uint winW, winH, ring, strongMille;
    uint cap8, minSurround, minEvidence, clearMeans;   // clearMeans: the rule was just switched on, its means start from zero
};
uint code8(float v) { return uint(floor(saturate(v) * 255.0 + 0.5)); }
static const int2 kRing[8] = {int2(4, 0), int2(-4, 0), int2(0, 4), int2(0, -4), int2(3, 3), int2(-3, -3), int2(3, -3), int2(-3, 3)};
bool movingAt(int2 q) {
    if (q.x < 0 || q.y < 0 || q.x >= int(width) || q.y >= int(height)) return false;
    return changeTex[q].x > move;
}
bool surroundMoving(int2 t) {
    uint moved = 0, pixels = 0;
    [unroll] for (int dy = -2; dy <= 2; ++dy)
        [unroll] for (int dx = -2; dx <= 2; ++dx) {
            const int2 q = t + int2(dx, dy);
            if (q.x < 0 || q.y < 0 || q.x >= int(tilesX) || q.y >= int(tilesY)) continue;
            moved += tileTex[q];
            pixels += min(16u, width - uint(q.x) * 16u) * min(16u, height - uint(q.y) * 16u);
        }
    return pixels > 0 && moved * 1000u >= shareMille * pixels;
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID) {
    if (id.x >= width || id.y >= height) return;
    // Review 1 SHOULD 4 (b): the running means are cleared at every reset, whether or not the rule is on, and when the
    // rule is switched on (they were not kept up while it was off).
    const bool inWin = id.x >= winX && id.x < winX + winW && id.y >= winY && id.y < winY + winH;
    const bool inWindow = markOn != 0 && inWin;
    if (reset != 0) {
        stateTex[id.xy] = 0;
        if (inWin) accTex[id.xy - uint2(winX, winY)] = 0;
        return;
    }
    bool relative = false;
    if (inWindow) {
        const uint c8 = code8(changeTex[id.xy].x);
        uint s8 = 0;
        [unroll] for (int ringIndex = 0; ringIndex < 8; ++ringIndex)
            s8 += code8(changeTex[clamp(int2(id.xy) + kRing[ringIndex] * int(ring) / 4, int2(0, 0), int2(width - 1, height - 1))].x);
        uint acc = clearMeans != 0 ? 0u : accTex[id.xy - uint2(winX, winY)];
        if (clearMeans != 0) accTex[id.xy - uint2(winX, winY)] = 0u;
        if (s8 >= minSurround) {
            uint own = acc & 0xffffu, around = acc >> 16;
            own = own - (own >> 3) + min(c8, 255u);
            around = around - (around >> 3) + (min(s8, 2040u) >> 3);
            acc = own | (around << 16);
            accTex[id.xy - uint2(winX, winY)] = acc;
        }
        relative = c8 <= cap8 && (acc >> 16) >= minEvidence && (acc & 0xffffu) * 1000u <= strongMille * (acc >> 16);
    }
    const uint w = stateTex[id.xy];
    uint run = w & 255u, nearby = (w >> 8) & 15u, thin = (w >> 12) & 15u, edges = (w >> 16) & 15u, held = (w >> 20) & 3u, recent = (w >> 22) & 63u;
    const bool was = (maskTex[id.xy] & 1u) != 0;
    const float2 ck = changeTex[id.xy];
    if (!was && recent > 0) --recent;
    if (ck.x <= still || relative) {
        run = min(run + 1u, 255u);
        held = 0;
    } else if (was && ck.x <= hold && held < holdFrames) {
        ++held;
    } else {
        const uint r = was ? min(recentFrames, 63u) : recent;
        stateTex[id.xy] = r > 0 ? ((nearby << 8) | (thin << 12) | (edges << 16) | (r << 22)) : 0u;
        return;
    }
    bool nearMoving = false, thinMoving = false;
    bool anyTile = false;
    [unroll] for (int ty = -1; ty <= 1; ++ty)
        [unroll] for (int tx = -1; tx <= 1; ++tx) {
            const int2 t = int2(gid.xy) + int2(tx, ty);
            if (t.x >= 0 && t.y >= 0 && t.x < int(tilesX) && t.y < int(tilesY) && tileTex[t] > 0) anyTile = true;
        }
    if (anyTile) {
        const int2 axes[4] = {int2(1, 0), int2(0, 1), int2(1, 1), int2(1, -1)};
        [unroll] for (int a = 0; a < 4; ++a) {
            bool plus = false, minus = false;
            [loop] for (uint k = 1; k <= reach && !plus; ++k) plus = movingAt(int2(id.xy) + axes[a] * int(k));
            [loop] for (uint k2 = 1; k2 <= reach && !minus; ++k2) minus = movingAt(int2(id.xy) - axes[a] * int(k2));
            nearMoving = nearMoving || plus || minus;
            thinMoving = thinMoving || (plus && minus);
        }
        if (nearMoving && !surroundMoving(int2(gid.xy))) { nearMoving = false; thinMoving = false; }
    }
    if (nearMoving) nearby = min(nearby + 1u, 15u);
    if (thinMoving) thin = min(thin + 1u, 15u);
    if (ck.y >= edge) edges = min(edges + 1u, 15u);
    else if (edges > 0) --edges;
    stateTex[id.xy] = run | (nearby << 8) | (thin << 12) | (edges << 16) | (held << 20) | (recent << 22);
}
