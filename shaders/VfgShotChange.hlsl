// SPDX-License-Identifier: GPL-3.0-only
// Shot-change test for one VFG input pair (VfgBackend). It replaces the SDK's
// AutomaticShotChangeDetection, which synchronised the CPU with every Run and
// was evaluated again for every subframe of the same pair.
//
// Same measures and thresholds as core::SceneCadenceAnalyzer on the CPU path:
// 64x36 luma samples, 256-bin histogram distance (L1 / 2) and normalised SAD;
// a flash (large SAD, near-identical histogram) is not a cut. The samples come
// from the encoded A/B buffers VFG itself reads, so every source kind (capture,
// software and hardware decode, streaming) is covered without a CPU readback.
//
// flags[parity] (64-bit, offset parity*8) = 1 when the pair crosses a cut; the
// subframe copies of that pair are predicated on it and show B instead.
//
// Stream "s14-present" (T8, core/SceneFlash.h, the same rule and constants as the
// CPU's core::SceneFlashTracker): with sceneFlags bit 0 a cut-like pair whose B
// returns to the picture from just before a cut-like change one or two pictures
// earlier is the end of a flash, not a cut. The shader keeps its own ring of the
// last pictures' samples in the results buffer (layout below); bit 1 says this
// picture directly follows the previous one given (else the run starts over).
// Without bit 0 it runs exactly as before (no ring, no extra measure).

cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;      // bytes per row of both buffers
    uint tenBit;     // 1: R10G10B10A2, 0: R8G8B8A8
    uint parity;
    uint compare;    // 0 when the pair has no valid A (reset): never a cut
    float cutSad;    // SceneCadenceAnalyzer::Config::sceneCutSadThreshold
    float cutHistogram;
    float replacementSad;
    float replacementHistogram;
    float flashSad;
    float flashHistogram;
    uint sceneFlags;        // bit 0: the flash rule; bit 1: this picture directly follows the previous one given
    float returnRatio;      // SceneFlashConfig
    float structureRankSad;
    float flatSpread;
};

ByteAddressBuffer previousFrame : register(t0);
ByteAddressBuffer currentFrame : register(t1);
RWByteAddressBuffer flags : register(u0);

static const uint kColumns = 64;
static const uint kRows = 36;
static const uint kSamples = kColumns * kRows;
static const uint kWords = kSamples / 4;
// Results buffer (VfgBackend / TestVfgBackend kShotChangeBytes): 0 the flag per parity (8 bytes each, read by the
// predicated copies); 16 + 16 x parity: sad, histogram, compare, flash-end length (diagnostics); 48 running cut count;
// 52 running flash-end count; 56 pictures given with the rule on (ring position); 64 + 8 x slot: the ring's facts per
// picture (cut-like change into it, consecutive pictures ending at it); 256 + 2304 x slot: the ring's samples, 4 per word.
static const uint kCount = 48;
static const uint kFlashEnds = 52;
static const uint kSeen = 56;
static const uint kRingFacts = 64;
static const uint kRingSamples = 256;
static const uint kRingSlots = 4;

groupshared uint histogramPrevious[256];
groupshared uint histogramCurrent[256];
groupshared uint histogramX1[256];   // the picture before A (from the ring)
groupshared uint histogramX2[256];   // the picture before that
groupshared uint rankPrevious[256];  // 2 x mid-rank of a value in its own picture (core::sceneRanks)
groupshared uint rankX1[256];
groupshared uint rankX2[256];
groupshared uint sadSum;
groupshared uint histogramL1;
groupshared uint sadX1;
groupshared uint sadX2;
groupshared uint histogramL1X1;
groupshared uint histogramL1X2;
groupshared uint rankSadX1Previous;
groupshared uint rankSadX2X1;
groupshared uint rankSadX2Previous;

// Integer luma weights of the CPU sampler (packedIngressLuma): 8-bit
// (54R+183G+19B+128)>>8, 10-bit min(255,(54R+183G+19B+512)>>10).
uint lumaAt(ByteAddressBuffer frame, uint x, uint y)
{
    const uint word = frame.Load(y * pitch + x * 4);
    if (tenBit != 0) {
        const uint r = word & 1023u, g = (word >> 10) & 1023u, b = (word >> 20) & 1023u;
        return min(255u, (54u * r + 183u * g + 19u * b + 512u) >> 10);
    }
    const uint r = word & 255u, g = (word >> 8) & 255u, b = (word >> 16) & 255u;
    return (54u * r + 183u * g + 19u * b + 128u) >> 8;
}
uint ringSample(uint slot, uint i)
{
    const uint word = flags.Load(kRingSamples + slot * kSamples + (i & ~3u));
    return (word >> ((i & 3u) * 8u)) & 255u;
}
uint pointX(uint i) { return (i % kColumns) * width / kColumns; }
uint pointY(uint i) { return (i / kColumns) * height / kRows; }
uint difference(uint a, uint b) { return a > b ? a - b : b - a; }
bool cutLikeOf(float sad, float histogram)
{
    if (sad > flashSad && histogram < flashHistogram) return false;
    return (sad > cutSad && histogram > cutHistogram) || (sad > replacementSad && histogram > replacementHistogram);
}
// SceneFlash rule 3: B returns to X.
bool returnsTo(float sadX, float histogramX, float sadAB, float histogramAB)
{
    return !cutLikeOf(sadX, histogramX) && sadX <= returnRatio * sadAB && histogramX <= returnRatio * histogramAB;
}
// Standard deviation / 255 of a picture from its histogram (core::sceneSpread).
float spreadOf(uint which)
{
    float sum = 0;
    for (uint v = 0; v < 256; ++v) sum += float(v) * float(which == 0 ? histogramPrevious[v] : histogramX1[v]);
    const float mean = sum / float(kSamples);
    float squares = 0;
    for (uint u = 0; u < 256; ++u) {
        const float d = float(u) - mean;
        squares += d * d * float(which == 0 ? histogramPrevious[u] : histogramX1[u]);
    }
    return sqrt(max(0.0, squares / float(kSamples))) / 255.0;
}

[numthreads(256, 1, 1)]
void main(uint index : SV_GroupIndex)
{
    const bool rule = (sceneFlags & 1u) != 0;
    const bool measure = compare != 0 || rule;
    const uint seen = rule ? flags.Load(kSeen) : 0u;
    const uint slotB = seen % kRingSlots, slotA = (seen + 3u) % kRingSlots;
    const uint slotX1 = (seen + 2u) % kRingSlots, slotX2 = (seen + 1u) % kRingSlots;
    histogramPrevious[index] = 0;
    histogramCurrent[index] = 0;
    histogramX1[index] = 0;
    histogramX2[index] = 0;
    if (index == 0) {
        sadSum = 0;
        histogramL1 = 0;
        sadX1 = 0;
        sadX2 = 0;
        histogramL1X1 = 0;
        histogramL1X2 = 0;
        rankSadX1Previous = 0;
        rankSadX2X1 = 0;
        rankSadX2Previous = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (measure) {
        for (uint w = index; w < kWords; w += 256) {
            uint packed = 0;
            for (uint j = 0; j < 4; ++j) {
                const uint i = w * 4 + j;
                const uint a = lumaAt(previousFrame, pointX(i), pointY(i));
                const uint b = lumaAt(currentFrame, pointX(i), pointY(i));
                InterlockedAdd(histogramPrevious[a], 1);
                InterlockedAdd(histogramCurrent[b], 1);
                InterlockedAdd(sadSum, difference(a, b));
                if (rule) {
                    packed |= b << (j * 8u);
                    const uint x1 = ringSample(slotX1, i), x2 = ringSample(slotX2, i);
                    InterlockedAdd(histogramX1[x1], 1);
                    InterlockedAdd(histogramX2[x2], 1);
                    InterlockedAdd(sadX1, difference(x1, b));
                    InterlockedAdd(sadX2, difference(x2, b));
                }
            }
            if (rule) flags.Store(kRingSamples + slotB * kSamples + w * 4u, packed);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    const uint p = histogramPrevious[index], c = histogramCurrent[index];
    InterlockedAdd(histogramL1, difference(p, c));
    if (rule) {
        InterlockedAdd(histogramL1X1, difference(histogramX1[index], c));
        InterlockedAdd(histogramL1X2, difference(histogramX2[index], c));
        uint belowPrevious = 0, belowX1 = 0, belowX2 = 0;
        for (uint u = 0; u < index; ++u) {
            belowPrevious += histogramPrevious[u];
            belowX1 += histogramX1[u];
            belowX2 += histogramX2[u];
        }
        rankPrevious[index] = 2u * belowPrevious + p;
        rankX1[index] = 2u * belowX1 + histogramX1[index];
        rankX2[index] = 2u * belowX2 + histogramX2[index];
    }
    GroupMemoryBarrierWithGroupSync();
    if (rule) {
        for (uint i = index; i < kSamples; i += 256) {
            const uint ra = rankPrevious[lumaAt(previousFrame, pointX(i), pointY(i))];
            const uint r1 = rankX1[ringSample(slotX1, i)], r2 = rankX2[ringSample(slotX2, i)];
            InterlockedAdd(rankSadX1Previous, difference(r1, ra));
            InterlockedAdd(rankSadX2X1, difference(r2, r1));
            InterlockedAdd(rankSadX2Previous, difference(r2, ra));
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (index == 0) {
        const float n = float(kSamples);
        const float sad = float(sadSum) / (255.0 * n);
        const float histogram = float(histogramL1) / (2.0 * n);
        const bool cutLike = measure && cutLikeOf(sad, histogram);
        uint flashEnd = 0;
        uint chainB = 1;
        if (rule) {
            const uint2 factsA = flags.Load2(kRingFacts + slotA * 8u);    // (cut-like into A, consecutive run ending at A)
            const uint2 factsX1 = flags.Load2(kRingFacts + slotX1 * 8u);
            chainB = (sceneFlags & 2u) != 0 && seen > 0 ? factsA.y + 1u : 1u;
            if (cutLike && compare != 0) {
                const float rankScale = 2.0 * n * n;
                const float spreadA = spreadOf(0), spreadX1 = spreadOf(1);
                const bool keepsA1 = float(rankSadX1Previous) / rankScale <= structureRankSad || spreadA <= flatSpread;
                const bool keepsA2 = float(rankSadX2Previous) / rankScale <= structureRankSad || spreadA <= flatSpread;
                const bool keepsX12 = float(rankSadX2X1) / rankScale <= structureRankSad || spreadX1 <= flatSpread;
                if (chainB >= 3 && factsA.x != 0 &&
                    returnsTo(float(sadX1) / (255.0 * n), float(histogramL1X1) / (2.0 * n), sad, histogram) && keepsA1)
                    flashEnd = 1;
                else if (chainB >= 4 && factsX1.x != 0 &&
                         returnsTo(float(sadX2) / (255.0 * n), float(histogramL1X2) / (2.0 * n), sad, histogram) && keepsX12 && keepsA2)
                    flashEnd = 2;
            }
            flags.Store2(kRingFacts + slotB * 8u, uint2(cutLike ? 1u : 0u, chainB));
            flags.Store(kSeen, seen + 1u);
        }
        const bool cut = compare != 0 && cutLike && flashEnd == 0;
        flags.Store2(parity * 8, uint2(cut ? 1u : 0u, 0u));
        // Diagnostics for tests: last scores per parity, the flash end's length and the running counts.
        flags.Store4(16 + parity * 16, uint4(asuint(sad), asuint(histogram), compare, flashEnd));
        if (cut) {
            uint previousCount;
            flags.InterlockedAdd(kCount, 1, previousCount);
        }
        if (flashEnd != 0) {
            uint previousEnds;
            flags.InterlockedAdd(kFlashEnds, 1, previousEnds);
        }
    }
}
