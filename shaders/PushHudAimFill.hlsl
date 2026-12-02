// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill, the region and the fill of B's input (stream "s14-xhair"; CPU reference: pipeline/PushHudAim.h
// estimate (trust), region, fill). One group over the 128 x 128 px aim window:
//   the motion: the best full-resolution candidate, trusted with texture and when it explains the annulus clearly
//   better than no motion (or is at most 2 px);
//   the region: the seed; every pixel HUD Guard composes (plan: protected or zone) with a seed pixel within closeReach px
//   left, right, above and below; every pixel within reach px of the seed that does not move with the background
//   (|B(x) - A(x - d)| above mismatchCodes, trusted d, A(x - d) outside A's region); grown by margin px near the aim
//   point. Written back into this slot's region texture (the next pair reads it as A's), with the ring around it;
//   the local check of a trusted d: at least half of the ring must match A's input moved by d (after the brightness
//   plane), else the region is built again without d and filled smoothly (record bit 8);
//   the fill: from A's input along d (inside the window A's refilled input, kept from the frame before; outside it A),
//   its brightness matched by a plane fitted over the ring (least squares per channel, the slopes damped as in the
//   reference's ringOffset); without A's input from A where that place is outside A's region (B's when A's is not
//   known); else smoothly
//   from B's pixels outside the region (16 directions, weights 1 / distance). Nothing outside the region is written.
#include "PushHudAim.hlsli"

Texture2D<float4> aTex : register(t0);
Texture2D<float4> bTex : register(t1);
Texture2D<uint2> planTex : register(t2);       // HUD Guard's plan (x: kPushHudPlan* bits)
Texture2D<uint> regionATex : register(t3);     // A's region (read when flags & 4)
Texture2D<float4> windowATex : register(t4);   // A's input in the window, as the generator holds it (read when flags & 8)
RWTexture2D<uint> regionTex : register(u0);    // this slot: the seed in, the region out
RWTexture2D<float4> outTex : register(u1);     // the generator's input copy of B
RWByteAddressBuffer state : register(u2);
RWByteAddressBuffer fine : register(u3);

groupshared uint gValid[64], gCost[64], gShare[64];
groupshared int gDx[64], gDy[64];
groupshared uint gSeed[AIM_WORDS], gComp[AIM_WORDS], gHoleA[AIM_WORDS], gRow[AIM_WORDS], gCore[AIM_WORDS], gHole[AIM_WORDS];
groupshared uint gMark[AIM_WORDS];   // the mark's own: the seed and the composed pixels it encloses (kCore)
groupshared uint gTexSum, gTexN, gFilled, gMoved, gRegion;
// The ring's sums for the brightness plane (window x, y - 64; d = B - A's sample per channel): n, u, v, uu, uv, vv, then
// per channel d, u d, v d. Bounded for int: |u d| <= 64 x 1023 over at most 16384 samples.
groupshared int gPlane[15];
groupshared int gMotion[3];      // dx, dy, trusted
groupshared float gOffset[12];   // mean r g b, slope x r g b, slope y r g b, centre u, v, valid
groupshared uint gCheck[2];      // the local check: ring samples, of them matching
groupshared uint gRedo;          // the local check failed: the region again without d

#define BITAT(plane, x, y) ((x) >= 0 && (y) >= 0 && (x) < int(AIM_WINDOW) && (y) < int(AIM_WINDOW) && \
                            ((plane[uint((y) * int(AIM_WINDOW) + (x)) >> 5] >> (uint((y) * int(AIM_WINDOW) + (x)) & 31u)) & 1u) != 0u)

float3 unitOf(float4 v) { return float3(codesOf(v)) / channelScale(); }
bool inWindow(int2 p) { const int2 w = p - int2(int(winX), int(winY)); return w.x >= 0 && w.y >= 0 && w.x < int(AIM_WINDOW) && w.y < int(AIM_WINDOW); }
// The fill's sample of A: A's input inside the window when it is known (flags & 8), else A.
float4 sourceA(int2 p) { return ((flags & 8u) != 0u && inWindow(p)) ? windowATex[p - int2(int(winX), int(winY))] : aTex[p]; }
// A's input known there, or the place is outside A's region (B's when A's is not known).
bool usable(int2 p) {
    if ((flags & 8u) != 0u && inWindow(p)) return true;
    const int2 w = p - int2(int(winX), int(winY));
    return !BITAT(gHoleA, w.x, w.y);
}

// The plane's luma at window pixel (x, y), in luma codes (10-bit scale; PushHudAimReference::planeLuma).
float planeLumaAt(int x, int y) {
    const float du = float(x - 64) - gOffset[9], dv = float(y - 64) - gOffset[10];
    const float3 c = float3(gOffset[0], gOffset[1], gOffset[2]) + float3(gOffset[3], gOffset[4], gOffset[5]) * du + float3(gOffset[6], gOffset[7], gOffset[8]) * dv;
    if (tenBit != 0u) return 0.2627f * c.x + 0.678f * c.y + 0.0593f * c.z;
    return (0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z) * (1023.0f / 255.0f);
}

// The hole from gCore (grown by the margin near the aim point), its ring, this slot's region texture and its count
// (gRegion); with planeSamples also the brightness plane's sums (gPlane: B(x) - A(x - d) over the ring, A's input where
// known, else sources in neither region). Called by every thread; `active` false: only the barriers run (they are never
// in a branch).
void buildRegion(uint tid, int2 d, bool planeSamples, bool active) {
    const int2 win = int2(int(winX), int(winY));
    if (active && tid < 15u) gPlane[tid] = 0;
    // The margin near the aim point (round, kMargin px).
    [unroll] for (uint h4 = 0u; h4 < 2u; ++h4) {
        if (!active) break;
        const uint w = tid + h4 * 256u;
        uint hole = gCore[w];
        for (uint b = 0u; b < 32u; ++b) {
            const uint i = w * 32u + b;
            const int x = int(i % AIM_WINDOW), y = int(i / AIM_WINDOW);
            if ((hole >> b) & 1u) continue;
            if (abs(x - int(AIM_WINDOW / 2u)) > kMarginReach || abs(y - int(AIM_WINDOW / 2u)) > kMarginReach) continue;
            bool grown = false;
            [loop] for (int dy = -kMargin; dy <= kMargin && !grown; ++dy)
                [loop] for (int dx = -kMargin; dx <= kMargin && !grown; ++dx)
                    if (dx * dx + dy * dy <= kMargin * kMargin + kMargin) grown = BITAT(gCore, x + dx, y + dy);
            if (grown) hole |= 1u << b;
        }
        gHole[w] = hole;
    }
    GroupMemoryBarrierWithGroupSync();
    // The ring: the hole grown by 3 px (square), first along the rows.
    [unroll] for (uint h5 = 0u; h5 < 2u; ++h5) {
        if (!active) break;
        const uint w = tid + h5 * 256u;
        uint row = 0u;
        for (uint b = 0u; b < 32u; ++b) {
            const uint i = w * 32u + b;
            const int x = int(i % AIM_WINDOW), y = int(i / AIM_WINDOW);
            bool hit = false;
            [loop] for (int k = -3; k <= 3 && !hit; ++k) hit = BITAT(gHole, x + k, y);
            if (hit) row |= 1u << b;
        }
        gRow[w] = row;
    }
    GroupMemoryBarrierWithGroupSync();
    uint regionCount = 0u;
    int plane[15] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (uint i = tid; i < AIM_PIXELS && active; i += 256u) {
        const int x = int(i % AIM_WINDOW), y = int(i / AIM_WINDOW);
        const bool hole = BITAT(gHole, x, y);
        bool ring = false;
        if (!hole) [loop] for (int k = -3; k <= 3 && !ring; ++k) ring = BITAT(gRow, x, y + k);
        regionTex[uint2(x, y)] = (hole ? kHole : 0u) | (ring ? kRing : 0u) | (BITAT(gSeed, x, y) ? kSeed : 0u) | (BITAT(gMark, x, y) ? kCore : 0u);
        regionCount += hole ? 1u : 0u;
        if (ring && planeSamples) {
            const int2 p = win + int2(x, y), q = p - d;
            const bool known = (flags & 8u) != 0u && inWindow(q);
            if (insidePicture(p) && insidePicture(q) && (known || (!BITAT(gHoleA, q.x - win.x, q.y - win.y) && !BITAT(gHole, q.x - win.x, q.y - win.y)))) {
                const int3 diff = int3(codesOf(bTex[p])) - int3(codesOf(sourceA(q)));
                const int u = x - 64, v = y - 64;
                plane[0] += 1; plane[1] += u; plane[2] += v; plane[3] += u * u; plane[4] += u * v; plane[5] += v * v;
                plane[6] += diff.x; plane[7] += diff.y; plane[8] += diff.z;
                plane[9] += u * diff.x; plane[10] += u * diff.y; plane[11] += u * diff.z;
                plane[12] += v * diff.x; plane[13] += v * diff.y; plane[14] += v * diff.z;
            }
        }
    }
    if (active) InterlockedAdd(gRegion, regionCount);
    if (plane[0] > 0) { [unroll] for (uint k = 0u; k < 15u; ++k) InterlockedAdd(gPlane[k], plane[k]); }
    GroupMemoryBarrierWithGroupSync();
}

[numthreads(256, 1, 1)]
void main(uint3 gtid : SV_GroupThreadID) {
    const uint tid = gtid.x;
    const uint pair = state.Load(S_PAIR * 4u);
    if ((pair & 2u) == 0u) return;   // no seed: nothing to do (uniform)
    const bool searched = (flags & 1u) != 0u && (flags & 2u) == 0u;
    if (tid < 64u) {
        Cost c = invalidCost();
        if (searched && tid < AIM_FINE_SIDE * AIM_FINE_SIDE) c = loadCost(fine, tid);
        gValid[tid] = c.valid; gCost[tid] = c.cost; gShare[tid] = c.share; gDx[tid] = c.dx; gDy[tid] = c.dy;
    }
    if (tid == 0u) { gTexSum = 0u; gTexN = 0u; gFilled = 0u; gMoved = 0u; gRegion = 0u; }
    // The window's bit planes: the seed, what HUD Guard composes, A's region. Two words (64 px) per thread.
    const int2 win = int2(int(winX), int(winY));
    [unroll] for (uint h = 0u; h < 2u; ++h) {
        const uint w = tid + h * 256u;
        uint s = 0u, c = 0u, a = 0u;
        for (uint b = 0u; b < 32u; ++b) {
            const uint i = w * 32u + b;
            const uint2 q = uint2(i % AIM_WINDOW, i / AIM_WINDOW);
            const int2 p = win + int2(q);
            if ((regionTex[q] & kSeed) != 0u) s |= 1u << b;
            if (insidePicture(p) && (planTex[p].x & (1u | 8u)) != 0u) c |= 1u << b;
            if ((flags & 4u) != 0u && (regionATex[q] & kHole) != 0u) a |= 1u << b;
        }
        gSeed[w] = s; gComp[w] = c; gHoleA[w] = a;
    }
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint r = 32u; r > 0u; r >>= 1) {
        if (tid < r) {
            Cost x, y;
            x.valid = gValid[tid]; x.cost = gCost[tid]; x.share = gShare[tid]; x.dx = gDx[tid]; x.dy = gDy[tid];
            y.valid = gValid[tid + r]; y.cost = gCost[tid + r]; y.share = gShare[tid + r]; y.dx = gDx[tid + r]; y.dy = gDy[tid + r];
            const Cost m = better(x, y);
            gValid[tid] = m.valid; gCost[tid] = m.cost; gShare[tid] = m.share; gDx[tid] = m.dx; gDy[tid] = m.dy;
        }
        GroupMemoryBarrierWithGroupSync();
    }
    const bool found = gValid[0] != 0u;
    if (found) {   // A's texture over the full-resolution annulus
        const int2 centre = int2(int(width / 2u), int(height / 2u));
        const int side = kFineOuter + 1;
        uint s = 0u, n = 0u;
        for (int i = int(tid); i < side * side; i += 256) {
            const int x = 2 * (i % side) - kFineOuter, y = 2 * (i / side) - kFineOuter;
            const int r2 = x * x + y * y;
            const int2 a = centre + int2(x, y);
            if (r2 < kFineInner * kFineInner || r2 > kFineOuter * kFineOuter || !insidePicture(a) || !insidePicture(a + int2(1, 1))) continue;
            const uint c0 = lumaOf(aTex[a]), c1 = lumaOf(aTex[a + int2(1, 0)]), c2 = lumaOf(aTex[a + int2(0, 1)]);
            s += (c0 > c1 ? c0 - c1 : c1 - c0) + (c0 > c2 ? c0 - c2 : c2 - c0);
            n += 1u;
        }
        InterlockedAdd(gTexSum, s); InterlockedAdd(gTexN, n);
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        const uint tex = (found && gTexN > 0u) ? gTexSum / gTexN : 0u;
        const Cost still = loadCost(fine, AIM_FINE_STILL);
        bool trusted = found && tex >= kMinTexture;
        if (trusted && max(abs(gDx[0]), abs(gDy[0])) > 2) trusted = still.valid != 0u && 5u * gCost[0] <= 4u * still.cost;
        gMotion[0] = found ? gDx[0] : 0; gMotion[1] = found ? gDy[0] : 0; gMotion[2] = trusted ? 1 : 0;
        state.Store(S_DX * 4u, asuint(gMotion[0])); state.Store(S_DY * 4u, asuint(gMotion[1]));
        state.Store(S_TEXTURE * 4u, tex); state.Store(S_SHARE * 4u, found ? gShare[0] : 0u);
        state.Store(S_PAIR * 4u, (pair & ~4u) | (trusted ? 4u : 0u));
    }
    GroupMemoryBarrierWithGroupSync();
    const int2 d = int2(gMotion[0], gMotion[1]);
    const bool trusted = gMotion[2] != 0;
    // The enclosed pixels, and the seed grown along the rows by reach (the first half of the "near the seed" test).
    [unroll] for (uint h2 = 0u; h2 < 2u; ++h2) {
        const uint w = tid + h2 * 256u;
        uint enclosed = 0u, row = 0u;
        for (uint b = 0u; b < 32u; ++b) {
            const uint i = w * 32u + b;
            const int x = int(i % AIM_WINDOW), y = int(i / AIM_WINDOW);
            bool rowNear = false;
            [loop] for (int k = -kReach; k <= kReach && !rowNear; ++k) rowNear = BITAT(gSeed, x + k, y);
            if (rowNear) row |= 1u << b;
            if (BITAT(gSeed, x, y) || !BITAT(gComp, x, y)) continue;
            bool l = false, r = false, u = false, dn = false;
            [loop] for (int k2 = 1; k2 <= kCloseReach && !(l && r && u && dn); ++k2) {
                l = l || BITAT(gSeed, x - k2, y); r = r || BITAT(gSeed, x + k2, y); u = u || BITAT(gSeed, x, y - k2); dn = dn || BITAT(gSeed, x, y + k2);
            }
            if (l && r && u && dn) enclosed |= 1u << b;
        }
        gRow[w] = row; gCore[w] = gSeed[w] | enclosed; gMark[w] = gSeed[w] | enclosed;
    }
    GroupMemoryBarrierWithGroupSync();
    // The pixels near the seed that do not move with the background.
    if (trusted) {
        [unroll] for (uint h3 = 0u; h3 < 2u; ++h3) {
            const uint w = tid + h3 * 256u;
            uint joined = 0u;
            for (uint b = 0u; b < 32u; ++b) {
                const uint i = w * 32u + b;
                const int x = int(i % AIM_WINDOW), y = int(i / AIM_WINDOW);
                if (BITAT(gSeed, x, y)) continue;
                bool nearSeed = false;
                [loop] for (int k = -kReach; k <= kReach && !nearSeed; ++k) nearSeed = BITAT(gRow, x, y + k);
                if (!nearSeed) continue;
                const int2 p = win + int2(x, y), s = p - d;
                if (!insidePicture(p) || !insidePicture(s) || BITAT(gHoleA, s.x - win.x, s.y - win.y)) continue;
                const uint cb = lumaOf(bTex[p]), ca = lumaOf(aTex[s]);
                if ((cb > ca ? cb - ca : ca - cb) > kMismatchCodes) joined |= 1u << b;
            }
            gCore[w] |= joined;
        }
    }
    GroupMemoryBarrierWithGroupSync();
    // The region from gCore (with the trusted d's joined pixels), the brightness plane over its ring, then the local check
    // of d; when it fails, the region again from the mark's own pixels alone and no moved fill.
    buildRegion(tid, d, trusted, true);
    if (tid == 0u) {   // the plane (pipeline/PushHudAim.h ringOffset: the same formulas, in this order)
        const bool valid = gPlane[0] >= 8;
        const float fn = float(max(gPlane[0], 1)), mx = float(gPlane[1]) / fn, my = float(gPlane[2]) / fn;
        const float cxx = float(gPlane[3]) - float(gPlane[1]) * mx + 4.0f * fn, cyy = float(gPlane[5]) - float(gPlane[2]) * my + 4.0f * fn;
        const float cxy = float(gPlane[4]) - float(gPlane[1]) * my;
        const float det = cxx * cyy - cxy * cxy;
        [unroll] for (uint c = 0u; c < 3u; ++c) {
            const float mean = float(gPlane[6 + c]) / fn;
            const float bx = float(gPlane[9 + c]) - float(gPlane[1]) * mean, by = float(gPlane[12 + c]) - float(gPlane[2]) * mean;
            gOffset[c] = valid ? mean : 0.0f;
            gOffset[3 + c] = (valid && det > 0.0f) ? (cyy * bx - cxy * by) / det : 0.0f;
            gOffset[6 + c] = (valid && det > 0.0f) ? (cxx * by - cxy * bx) / det : 0.0f;
        }
        gOffset[9] = mx; gOffset[10] = my; gOffset[11] = valid ? 1.0f : 0.0f;
        gCheck[0] = 0u; gCheck[1] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    if (trusted && gOffset[11] > 0.0f) {   // the local check (PushHudAimReference::regionChecked / localCheck); uniform
        uint n = 0u, ok = 0u;
        for (uint i = tid; i < AIM_PIXELS; i += 256u) {
            const int x = int(i % AIM_WINDOW), y = int(i / AIM_WINDOW);
            if (BITAT(gHole, x, y)) continue;
            bool ring = false;
            [loop] for (int k = -3; k <= 3 && !ring; ++k) ring = BITAT(gRow, x, y + k);
            if (!ring) continue;
            const int2 p = win + int2(x, y), q = p - d;
            const bool known = (flags & 8u) != 0u && inWindow(q);
            if (!insidePicture(p) || !insidePicture(q) || !(known || (!BITAT(gHoleA, q.x - win.x, q.y - win.y) && !BITAT(gHole, q.x - win.x, q.y - win.y)))) continue;
            const float diff = float(int(lumaOf(bTex[p])) - int(lumaOf(sourceA(q))));
            n += 1u;
            ok += abs(diff - planeLumaAt(x, y)) <= float(kMismatchCodes) ? 1u : 0u;
        }
        InterlockedAdd(gCheck[0], n); InterlockedAdd(gCheck[1], ok);
    }
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) {
        gRedo = 0u;
        if (trusted && !(gCheck[0] > 0u && 2u * gCheck[1] >= gCheck[0])) {
            gRedo = 1u; gMotion[2] = 0; gRegion = 0u;
            state.Store(S_PAIR * 4u, (state.Load(S_PAIR * 4u) & ~4u) | 8u);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const bool redo = gRedo != 0u;
    if (redo) { gCore[tid] = gMark[tid]; gCore[tid + 256u] = gMark[tid + 256u]; }
    GroupMemoryBarrierWithGroupSync();
    buildRegion(tid, d, false, redo);
    // A's region not known (not the frame before's): B's stands for it in the fill (the mark sits at the same place).
    if ((flags & 4u) == 0u) { gHoleA[tid] = gHole[tid]; gHoleA[tid + 256u] = gHole[tid + 256u]; }
    GroupMemoryBarrierWithGroupSync();
    const bool moveFill = gMotion[2] != 0 && gOffset[11] > 0.0f;
    const float maxCode = channelScale();
    const int2 dirs[16] = {int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, -1), int2(1, -1), int2(-1, 1),
                           int2(2, 1), int2(-2, -1), int2(2, -1), int2(-2, 1), int2(1, 2), int2(-1, -2), int2(1, -2), int2(-1, 2)};
    uint filled = 0u, moved = 0u;
    for (uint i2 = tid; i2 < AIM_PIXELS; i2 += 256u) {
        const int x = int(i2 % AIM_WINDOW), y = int(i2 / AIM_WINDOW);
        if (!BITAT(gHole, x, y)) continue;
        const int2 p = win + int2(x, y);
        if (!insidePicture(p)) continue;
        float3 c = float3(0.0f, 0.0f, 0.0f);
        float alpha = 0.0f;
        bool done = false;
        if (moveFill) {
            const int2 s = p - d;
            if (insidePicture(s) && usable(s)) {
                const float4 av = sourceA(s);
                const float du = float(x - 64) - gOffset[9], dv = float(y - 64) - gOffset[10];
                const float3 off = float3(gOffset[0], gOffset[1], gOffset[2]) + float3(gOffset[3], gOffset[4], gOffset[5]) * du + float3(gOffset[6], gOffset[7], gOffset[8]) * dv;
                const float3 q = clamp(floor(float3(codesOf(av)) + off + 0.5f), 0.0f, maxCode);
                c = q / maxCode; alpha = av.a; done = true; moved += 1u;
            }
        }
        if (!done) {
            float3 sum = float3(0.0f, 0.0f, 0.0f);
            float wsum = 0.0f;
            [loop] for (uint k = 0u; k < 16u; ++k) {
                const int2 dir = dirs[k];
                const float len = sqrt(float(dir.x * dir.x + dir.y * dir.y));
                [loop] for (uint r = 1u; r <= kFillReach; ++r) {
                    const int2 q = p + dir * int(r);
                    if (!insidePicture(q)) break;
                    if (BITAT(gHole, q.x - win.x, q.y - win.y)) continue;
                    const float wgt = 1.0f / (len * float(r));
                    sum += wgt * unitOf(bTex[q]);
                    wsum += wgt;
                    break;
                }
            }
            if (wsum > 0.0f) {
                const float3 u = sum / wsum;
                c = float3(quantize(u.r), quantize(u.g), quantize(u.b)); alpha = bTex[p].a; done = true;
            }
        }
        if (!done) continue;
        outTex[p] = float4(c, alpha);
        filled += 1u;
    }
    InterlockedAdd(gFilled, filled); InterlockedAdd(gMoved, moved);
    GroupMemoryBarrierWithGroupSync();
    if (tid == 0u) { state.Store(S_FILLED * 4u, gFilled); state.Store(S_MOVED * 4u, gMoved); state.Store(S_REGION * 4u, gRegion); }
}
