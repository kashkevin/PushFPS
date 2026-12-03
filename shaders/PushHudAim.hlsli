// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS aim refill (stream "s14-xhair"; pipeline/PushHudAimPass.h; CPU reference and every rule: pipeline/PushHudAim.h).
// What the refill's passes share: the constants (one layout for every pass), the rules' fixed values (the defaults of
// PushHudAimParams: keep them in step), the bits, the record's words, luma codes and the search's comparator.
cbuffer Constants : register(b0) {
    uint width, height, winX, winY;      // the picture; the aim window's origin (centre - 64)
    uint tenBit, parity, frameNo, flags; // flags: 1 A's coarse image is the frame before's, 2 reset pair (no motion), 4 A's region
                                         // is the frame before's (else unknown)
    float pad0, pad1, t, pad2;           // t of a generated frame
    uint index, pad3, pad4, pad5;        // generated frame index (1..) for the counters
};

#define AIM_WINDOW 128u
#define AIM_PIXELS 16384u
#define AIM_WORDS 512u           // the window as a bit plane: 32 px per word, 4 words per row
#define AIM_REGION 192
#define AIM_COARSE 4
#define AIM_INVALID 0xffffu
#define AIM_SEARCH 80
#define AIM_COARSE_SIDE 81u
#define AIM_REFINE 3
#define AIM_FINE_SIDE 7u
#define AIM_SEARCH_GROUPS 206u   // ceil(81 * 81 / 32): 32 candidates per group of the coarse search, 8 threads each
#define AIM_SEARCH_LANES 8u
#define AIM_FINE_STILL 49u       // the fine buffer's slot for the unmoved candidate (the trust test)
#define AIM_FINE_SECOND 50u      // the fine pass's group for the unique-minimum test (review 1 S5)
#define AIM_COSTS 5120u          // byte offset in the search buffer: every coarse candidate's cost (0xffffffff invalid)
#define AIM_UNIQUE_REACH 4       // kPushHudAimUniqueReach: the second best lies beyond +-4 coarse px of the best
#define AIM_FINE_MEANS 1280u     // byte offset in the fine buffer: each candidate's mean difference B - A (int, luma codes;
                                 // the level the join test takes out, re-check 1 N1)

// PushHudAimParams defaults.
static const int kCloseReach = 16, kReach = 8, kMargin = 2, kMarginReach = 40;
static const uint kMismatchCodes = 24u, kMoveCodes = 24u, kMarkDriftCodes = 64u;
static const int kRingInner = 10, kRingOuter = 18, kFineInner = 40, kFineOuter = 72;
static const uint kMinValidMille = 500u, kMinTexture = 4u, kFillReach = 48u, kCoreMin = 8u;

// Region bits (pushHudAimRegionBits). kZone: HUD Guard's plan holds the mark's soft-edge zone or core there (its
// kPushHudPlanZone | kPushHudPlanMarkCore); the restore's markDriftCodes act only where both frames have it (review 1 S2).
static const uint kHole = 1u, kCore = 2u, kRing = 4u, kSeed = 8u, kZone = 16u;
static const uint kPlanZone = 8u | 32u;

// The record's words (byte offsets = word x 4; the read-back copies all 64). find() copies zeros over all of them before
// the seed pass.
#define S_PAIR 4u         // 2 B has a seed (the passes run) | 4 d trusted | 8 the local check refused d | 16 the mark's core
                          // was lost across the pair: the refill not applied, this slot's region cleared (review 1 S3) |
                          // 32 the coarse minimum was not unique (a periodic or flat surround: d not trusted; review 1 S5)
#define S_SEED 5u         // seed pixels (HUD Guard rebuilt them)
#define S_DX 6u
#define S_DY 7u
#define S_TEXTURE 8u
#define S_SHARE 9u
#define S_FILLED 10u      // region pixels written in B's input
#define S_MOVED 11u       // ... of them from A along d
#define S_FRAME 12u       // the frame number of this record
#define S_REGION 13u      // region pixels (seed, enclosed, joined, margin)
#define S_RESTORED 16u    // per generated index 1..4: pixels restored
// Words the split passes hand on to each other (every group of a pass adds its part; read by the next pass).
#define W_TEXSUM 20u      // A's texture over the full-resolution annulus: the sum and the samples (seed pass)
#define W_TEXN 21u
#define W_TRUST 22u       // the trust test's verdict, before the local check (core pass, group 0)
#define W_PLANE 24u       // 15 words: the ring's sums for the brightness plane (region pass)
#define W_CHECKN 40u      // the local check: ring samples, of them matching (check pass)
#define W_CHECKOK 41u
#define W_COREN 42u       // the mark's core in both regions: pixels, of them where A and B agree (region pass; review 1 S3)
#define W_COREOK 43u
#define W_FIRST 44u       // the unique-minimum test: the coarse best's cost and the best beyond AIM_UNIQUE_REACH of it
#define W_SECOND 45u      // (0xffffffff: none) (fine pass, group AIM_FINE_SECOND; review 1 S5)

// The window's bit planes in the planes buffer (AIM_WORDS words each; PushHudAimBits.hlsli says the layout).
#define PL_SEED 0u        // HUD Guard rebuilt the pixel in B's input (seed pass)
#define PL_COMP 1u        // HUD Guard's plan composes it (protected or zone) (seed pass)
#define PL_HOLEA 2u       // in A's region (seed pass; 0 when A's region is not the frame before's)
#define PL_CORE 3u        // seed, the composed pixels it encloses, the joined pixels (core pass)
#define PL_MARK 4u        // seed and the composed pixels it encloses (core pass)
#define PL_HOLE 5u        // the region's hole before the local check (region pass)
#define PL_ZONE 6u        // HUD Guard's plan holds the mark's zone or core in B (seed pass; kZone)
#define PL_COREA 7u       // A's region holds the mark's core (seed pass; 0 when A's region is not the frame before's)
#define PL_ZONEA 8u       // A's region has kZone (seed pass; the same)
#define AIM_GROUP_ROWS 2u // the per-pixel passes: 64 groups of 256 threads, group g holds rows 2g and 2g + 1
#define AIM_GROUPS 64u

float channelScale() { return tenBit != 0u ? 1023.0f : 255.0f; }
// The channel codes of a texel as the CPU sees the word.
uint3 codesOf(float4 v) { return uint3(saturate(v.rgb) * channelScale() + 0.5f); }
uint lumaOfCodes(uint3 q) {
    if (tenBit != 0u) return (q.r * 2627u + q.g * 6780u + q.b * 593u + 5000u) / 10000u;
    const uint y8 = (q.r * 2126u + q.g * 7152u + q.b * 722u + 5000u) / 10000u;
    return (y8 * 1023u + 127u) / 255u;
}
uint lumaOf(float4 v) { return lumaOfCodes(codesOf(v)); }
// pushHudAimUnique: strictly, so equal zero costs (a periodic surround matched exactly) are not unique.
bool uniqueMinimum(uint first, uint second) { return second == 0xffffffffu || 10u * first < 9u * second; }
// A unit value as pushHudGuardPack rounds it, back as the exact unit value of that code.
float quantize(float v) { const float s = channelScale(); return floor(saturate(v) * s + 0.5f) / s; }
float4 quantize4(float3 c, float a) { return float4(quantize(c.r), quantize(c.g), quantize(c.b), a); }

bool insidePicture(int2 p) { return p.x >= 0 && p.y >= 0 && p.x < int(width) && p.y < int(height); }

// Every channel of two texels within `codes` (10-bit codes; 8-bit: / 4).
bool agree(float4 x, float4 y, uint codes) {
    const uint3 a = codesOf(x), b = codesOf(y);
    const uint limit = tenBit != 0u ? codes : codes / 4u;
    const uint3 d = uint3(a.x > b.x ? a.x - b.x : b.x - a.x, a.y > b.y ? a.y - b.y : b.y - a.y, a.z > b.z ? a.z - b.z : b.z - a.z);
    return d.x <= limit && d.y <= limit && d.z <= limit;
}
// The colour channels of two texels differ (as the words do).
bool differs(float4 x, float4 y) { const uint3 a = codesOf(x), b = codesOf(y); return a.x != b.x || a.y != b.y || a.z != b.z; }

// A motion candidate (pushHudAimCostOf / pushHudAimBetter).
struct Cost { uint valid; uint cost; uint share; int dx; int dy; };
// The mean of `valid` differences summing to `diff`, rounded half away from zero (pushHudAimMeanCode).
int meanCode(int diff, uint valid) {
    if (valid == 0u) return 0;
    const int n = int(valid);
    return diff >= 0 ? (diff + n / 2) / n : -((-diff + n / 2) / n);
}
Cost costOf(uint sum, uint valid, uint total, int dx, int dy) {
    Cost r;
    r.dx = dx; r.dy = dy;
    r.valid = (total > 0u && valid > 0u && valid * 1000u >= kMinValidMille * total) ? 1u : 0u;
    r.cost = r.valid != 0u ? sum * 64u / valid : 0u;
    r.share = r.valid != 0u ? valid * 1000u / total : 0u;
    return r;
}
Cost invalidCost() { Cost r; r.valid = 0u; r.cost = 0u; r.share = 0u; r.dx = 0; r.dy = 0; return r; }
// (if/else only: HLSL's conditional operator takes no structs.)
Cost better(Cost x, Cost y) {
    if (y.valid == 0u) return x;
    if (x.valid == 0u) return y;
    bool takeY;
    const int mx = abs(x.dx) + abs(x.dy), my = abs(y.dx) + abs(y.dy);
    if (y.cost != x.cost) takeY = y.cost < x.cost;
    else if (mx != my) takeY = my < mx;
    else if (y.dy != x.dy) takeY = y.dy < x.dy;
    else takeY = y.dx < x.dx;
    if (takeY) return y;
    return x;
}
// Five words per candidate in a raw buffer.
void storeCost(RWByteAddressBuffer buf, uint slot, Cost c) {
    buf.Store(slot * 20u, c.valid); buf.Store(slot * 20u + 4u, c.cost); buf.Store(slot * 20u + 8u, c.share);
    buf.Store(slot * 20u + 12u, asuint(c.dx)); buf.Store(slot * 20u + 16u, asuint(c.dy));
}
Cost loadCost(RWByteAddressBuffer buf, uint slot) {
    Cost c;
    c.valid = buf.Load(slot * 20u); c.cost = buf.Load(slot * 20u + 4u); c.share = buf.Load(slot * 20u + 8u);
    c.dx = asint(buf.Load(slot * 20u + 12u)); c.dy = asint(buf.Load(slot * 20u + 16u));
    return c;
}
