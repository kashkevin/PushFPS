// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-turn" (pipeline/PushTurnAssist.h is the reference: the same integers, the same order of operations):
// the dominant shift d of the background between the real frames A (previous) and B (current), B(x + d) = A(x), from
// integral projections in 8 bands per axis. Four stages, one dispatch each, results in `state`:
//   0 project  one picture's projections (B every pair; A only when its slot is not from the previous pair)
//   1 derive   per bin: the gradient of A's and B's projection and whether the bin is still
//   2 match    per band and shift: the mean gradient difference and the mean gradient size over the compared bins
//   3 decide   the vote, the thresholds, the header of this pair (dx, dy, assisted, why not). Package 20 stream "gpu":
//              one group of 64 threads: the still-structure count and each band's vote in parallel (each band by one
//              thread, in Package 19's order of operations), the bands' votes gathered and the decision made by thread 0
//              in band order, so every header word is the one-thread decision's; compare bit 2 = Package 19's one thread
//              (restoring part VEYRA_TEST_RP_LEGACY_TURN_DECIDE). Package 19's one thread walked about 6 000 bins and up
//              to 3 000 costs alone, one load after another: most of the estimate's time on his card (gpu_vfgCapture
//              0.54-0.65 ms with Turn assist, 0.08 without).
// HLSL evaluates both sides of && and ?: (no short circuit): every index below is valid on both sides.
// Inputs: A and B as VFG's pitch-linear input buffers (R8G8B8A8_UNORM or R10G10B10A2_UNORM words). No read-back: the
// later passes (PushTurnAlign, PushTurnResolve) read the header from the buffer.
cbuffer Constants : register(b0)
{
    uint width;
    uint height;
    uint pitch;          // bytes per row of both buffers
    uint tenBit;         // 1: R10G10B10A2, 0: R8G8B8A8
    uint parity;         // B's input slot: its projections and this pair's header
    uint stage;
    uint source;         // stage 0: 0 = A into slot 1 - parity, 1 = B into slot parity
    uint compare;        // bit 0 = 0: the pair has no valid A (reset): never assisted; bit 1: engaged starts cleared; bit 2: decide on one thread (Package 19)
    uint cell;
    uint taps;
    uint step;
    uint binsX;
    uint binsY;
    uint rangeX;
    uint rangeY;
    uint minBinsX;
    uint minBinsY;
    uint stillTolerance;
    uint minEnergy;
    uint agree;
    uint tolerance;
    int onShift;
    int offShift;
    float minQuality;
    uint rival;             // other bands agreeing on a different shift: two motions, not assisted
    uint maxStillPermille;  // structured still column bins above this: still content, not assisted
    float peakShare;        // a band is two-peaked when another dip of its curve lies this share below the mean cost
};

ByteAddressBuffer previousFrame : register(t0);   // A
ByteAddressBuffer currentFrame : register(t1);    // B
RWByteAddressBuffer state : register(u0);

// PushTurnAssist.h: kPushTurn*.
static const uint kBands = 8;
static const uint kMaxBins = 512;
static const uint kMaxShifts = 160;
static const uint kHeaderWords = 64;
static const uint kEngagedWord = 128;
static const uint kProjectionBase = 256;
static const uint kDerivedBase = kProjectionBase + 2 * 2 * kBands * kMaxBins;
static const uint kCostBase = kDerivedBase + 2 * 2 * kBands * kMaxBins;
static const uint kEnergyBase = kCostBase + 2 * kBands * kMaxShifts;
static const int kQuantum = 12;

// Integer luma as VfgShotChange.hlsl: 8-bit (54R+183G+19B+128)>>8, 10-bit min(255,(54R+183G+19B+512)>>10).
uint lumaOf(uint word)
{
    if (tenBit != 0) {
        const uint r = word & 1023u, g = (word >> 10) & 1023u, b = (word >> 20) & 1023u;
        return min(255u, (54u * r + 183u * g + 19u * b + 512u) >> 10);
    }
    const uint r8 = word & 255u, g8 = (word >> 8) & 255u, b8 = (word >> 16) & 255u;
    return (54u * r8 + 183u * g8 + 19u * b8 + 128u) >> 8;
}

uint lumaAt(uint x, uint y)
{
    const uint offset = y * pitch + x * 4;
    if (source != 0)
        return lumaOf(currentFrame.Load(offset));
    return lumaOf(previousFrame.Load(offset));
}

uint projectionWord(uint slot, uint axis, uint band, uint bin)
{
    return kProjectionBase + slot * (2 * kBands * kMaxBins) + axis * (kBands * kMaxBins) + band * kMaxBins + bin;
}

uint derivedWord(uint which, uint axis, uint band, uint bin)
{
    return kDerivedBase + which * (2 * kBands * kMaxBins) + axis * (kBands * kMaxBins) + band * kMaxBins + bin;
}

uint loadWord(uint word)
{
    return state.Load(word * 4);
}

void storeWord(uint word, uint value)
{
    state.Store(word * 4, value);
}

void project(uint thread)
{
    uint axis = 0, band = 0, bin = 0;
    if (thread < kBands * binsX) {
        band = thread / binsX;
        bin = thread % binsX;
    } else {
        const uint rest = thread - kBands * binsX;
        if (rest >= kBands * binsY)
            return;
        axis = 1;
        band = rest / binsY;
        bin = rest % binsY;
    }
    const uint along = axis == 0 ? height : width;   // the direction the sums run in
    const uint from = along * band / kBands, to = along * (band + 1) / kBands;
    uint sum = 0, count = 0;
    [loop] for (uint row = from + step / 2; row < to; row += step) {
        [loop] for (uint tap = 0; tap < taps; ++tap) {
            const uint across = bin * cell + cell * (2 * tap + 1) / (2 * taps);
            // One load at the chosen place (a ?: of two loads would also read the transposed place, outside the picture).
            const uint2 at = axis == 0 ? uint2(across, row) : uint2(row, across);
            sum += lumaAt(at.x, at.y);
            ++count;
        }
    }
    const uint slot = source != 0 ? parity : 1 - parity;
    storeWord(projectionWord(slot, axis, band, bin), count != 0 ? (sum * 16 + count / 2) / count : 0);
}

bool unchanged(uint axis, uint band, uint bin)
{
    const uint a = loadWord(projectionWord(1 - parity, axis, band, bin));
    const uint b = loadWord(projectionWord(parity, axis, band, bin));
    const uint d = a > b ? a - b : b - a;
    return d <= stillTolerance;
}

void derive(uint thread)
{
    const uint axis = thread / (kBands * kMaxBins);
    const uint band = (thread / kMaxBins) % kBands;
    const uint bin = thread % kMaxBins;
    const uint bins = axis == 0 ? binsX : binsY;
    if (axis > 1 || bin < 1 || bin + 1 >= bins)
        return;
    const int ga = int(loadWord(projectionWord(1 - parity, axis, band, bin + 1))) - int(loadWord(projectionWord(1 - parity, axis, band, bin - 1)));
    const int gb = int(loadWord(projectionWord(parity, axis, band, bin + 1))) - int(loadWord(projectionWord(parity, axis, band, bin - 1)));
    const bool still = unchanged(axis, band, bin - 1) && unchanged(axis, band, bin) && unchanged(axis, band, bin + 1);
    const uint flag = still ? 0x10000u : 0u;
    storeWord(derivedWord(0, axis, band, bin), (uint(ga + 32768) & 0xFFFFu) | flag);
    storeWord(derivedWord(1, axis, band, bin), (uint(gb + 32768) & 0xFFFFu) | flag);
}

void match(uint thread)
{
    const uint axis = thread / (kBands * kMaxShifts);
    const uint band = (thread / kMaxShifts) % kBands;
    const uint index = thread % kMaxShifts;
    const uint range = axis == 0 ? rangeX : rangeY;
    const uint bins = axis == 0 ? binsX : binsY;
    const uint minBins = axis == 0 ? minBinsX : minBinsY;
    if (axis > 1 || index > 2 * range)
        return;
    const int shift = int(index) - int(range);
    const int last = int(bins) - 2;
    uint sum = 0, energy = 0, count = 0;
    [loop] for (int i = 1; i <= last; ++i) {
        const int j = i + shift;
        if (j < 1 || j > last)
            continue;
        const uint a = loadWord(derivedWord(0, axis, band, uint(i)));
        const uint b = loadWord(derivedWord(1, axis, band, uint(j)));
        // The still flag is the same in both copies: bin i from A's word, bin j from B's.
        if (((a | b) & 0x10000u) != 0)
            continue;
        const int ga = int(a & 0xFFFFu) - 32768, gb = int(b & 0xFFFFu) - 32768;
        sum += uint(abs(ga - gb));
        energy += uint(abs(ga) + abs(gb));
        ++count;
    }
    const bool enough = count >= minBins;
    const uint word = axis * (kBands * kMaxShifts) + band * kMaxShifts + index;
    storeWord(kCostBase + word, asuint(enough ? float(sum) / float(count) : 1e30f));
    storeWord(kEnergyBase + word, asuint(enough ? float(energy) / float(count) : 0.0f));
}

struct Axis
{
    bool found;
    bool rival;
    bool twoPeaked;
    uint agreeing;
    uint stillBands;
    uint stillPermille;
    float shiftPx;
    float quality;
};

Axis vote(uint axis)
{
    Axis result;
    result.found = false;
    result.rival = false;
    result.twoPeaked = false;
    result.agreeing = 0;
    result.stillBands = 0;
    result.stillPermille = 0;
    result.shiftPx = 0.0;
    result.quality = 0.0;
    const int range = int(axis == 0 ? rangeX : rangeY);
    const uint bins = axis == 0 ? binsX : binsY;
    uint stillStructured = 0;
    int shifts[kBands];
    float positions[kBands];
    float qualities[kBands];
    bool valid[kBands];
    bool twoPeaked[kBands];
    int sorted[kBands];
    uint validCount = 0;
    uint band = 0;
    [loop] for (band = 0; band < kBands; ++band) {
        shifts[band] = 0;
        positions[band] = 0.0;
        qualities[band] = 0.0;
        valid[band] = false;
        twoPeaked[band] = false;
        sorted[band] = 0;
    }
    [loop] for (band = 0; band < kBands; ++band) {
        const uint base = axis * (kBands * kMaxShifts) + band * kMaxShifts;
        // Bins that did not change and carry structure (PushTurnAssist.h stillStructured).
        [loop] for (uint bin = 1; bin + 1 < bins; ++bin) {
            const uint word = loadWord(derivedWord(0, axis, band, bin));
            const int gradient = int(word & 0xFFFFu) - 32768;
            if ((word & 0x10000u) != 0 && uint(abs(gradient)) >= 2 * minEnergy)
                ++stillStructured;
        }
        int best = 0;
        float bestCost = asfloat(loadWord(kCostBase + base + uint(range)));
        [loop] for (int s = -range; s <= range; ++s) {
            const float c = asfloat(loadWord(kCostBase + base + uint(s + range)));
            if (c < bestCost || (c == bestCost && abs(s) < abs(best))) {
                bestCost = c;
                best = s;
            }
        }
        shifts[band] = best;
        positions[band] = float(best);
        qualities[band] = 0.0;
        valid[band] = false;
        if (bestCost >= 1e29f) {
            ++result.stillBands;
            continue;
        }
        const float energy = asfloat(loadWord(kEnergyBase + base + uint(best + range)));
        const float quality = energy > 0.0 ? 1.0 - bestCost / energy : 0.0;
        qualities[band] = quality;
        valid[band] = energy >= float(minEnergy) && abs(best) < range && quality >= minQuality;
        if (!valid[band])
            continue;
        // Two-peaked (PushTurnAssist.h): the best other dip of the curve lies at least peakShare below the mean cost.
        float costSum = 0.0, second = 1e30f;
        uint counted = 0;
        [loop] for (int t = -range; t <= range; ++t) {
            const float c = asfloat(loadWord(kCostBase + base + uint(t + range)));
            if (c >= 1e29f)
                continue;
            costSum += c;
            ++counted;
            if (abs(t - best) <= int(tolerance) || t < -range + 2 || t > range - 2 || c >= second)
                continue;
            // Inside the range by the test above: the four neighbours exist.
            const float c1 = asfloat(loadWord(kCostBase + base + uint(t + range - 1)));
            const float c2 = asfloat(loadWord(kCostBase + base + uint(t + range - 2)));
            const float c3 = asfloat(loadWord(kCostBase + base + uint(t + range + 1)));
            const float c4 = asfloat(loadWord(kCostBase + base + uint(t + range + 2)));
            if (c < c1 && c < c2 && c <= c3 && c <= c4)
                second = c;
        }
        float typical = 0.0;
        if (counted != 0)
            typical = costSum / float(counted);
        twoPeaked[band] = second < 1e29f && second <= typical * (1.0 - peakShare);
        const float before = asfloat(loadWord(kCostBase + base + uint(best + range - 1)));
        const float after = asfloat(loadWord(kCostBase + base + uint(best + range + 1)));
        if (before < 1e29f && after < 1e29f) {
            const float bend = before - 2.0 * bestCost + after;
            if (bend > 0.0)
                positions[band] = float(best) + clamp(0.5 * (before - after) / bend, -0.5, 0.5);
        }
        // Insertion sort of the valid votes (sorted[at - 1] is read only inside the test at > 0).
        uint at = validCount;
        ++validCount;
        bool placed = false;
        [loop] while (at > 0 && !placed) {
            if (sorted[at - 1] > best) {
                sorted[at] = sorted[at - 1];
                --at;
            } else {
                placed = true;
            }
        }
        sorted[at] = best;
    }
    result.stillPermille = bins != 0 ? stillStructured * 1000u / (kBands * bins) : 0u;
    if (validCount < agree)
        return result;
    const int median = sorted[validCount / 2];
    float position = 0.0, quality = 0.0;
    uint twoPeakedBands = 0;
    [loop] for (band = 0; band < kBands; ++band) {
        if (!valid[band] || abs(shifts[band] - median) > int(tolerance))
            continue;
        position += positions[band];
        quality += qualities[band];
        ++result.agreeing;
        if (twoPeaked[band])
            ++twoPeakedBands;
    }
    if (result.agreeing < agree)
        return result;
    result.twoPeaked = twoPeakedBands >= rival;
    // A second group: among the bands outside the winning group, `rival` or more within `tolerance` of each other.
    [loop] for (uint i = 0; i < kBands; ++i) {
        if (!valid[i] || abs(shifts[i] - median) <= int(tolerance))
            continue;
        uint group = 0;
        [loop] for (uint j = 0; j < kBands; ++j) {
            if (valid[j] && abs(shifts[j] - median) > int(tolerance) && abs(shifts[j] - shifts[i]) <= int(tolerance))
                ++group;
        }
        if (group >= rival)
            result.rival = true;
    }
    result.found = true;
    result.shiftPx = position / float(result.agreeing) * float(cell);
    result.quality = quality / float(result.agreeing);
    return result;
}

// Package 20 stream "gpu": the parallel decision. Per axis the count of still structured bins (an integer: the order of the
// additions does not matter); per band (slot = axis * 8 + band) what vote() works out for that band, by one thread in
// vote()'s order of operations.
groupshared uint gsStill[2];
groupshared int gsBandShift[2 * kBands];
groupshared float gsBandPosition[2 * kBands];
groupshared float gsBandQuality[2 * kBands];
groupshared uint gsBandFlags[2 * kBands];   // 1 valid, 2 two-peaked, 4 no cost below 1e29 (a still band)

void stillCount(uint local)
{
    [loop] for (uint axis = 0; axis < 2; ++axis) {
        const uint bins = axis == 0 ? binsX : binsY;
        const uint n = bins > 2 ? bins - 2 : 0;   // vote(): bin = 1 .. bins - 2
        uint count = 0;
        [loop] for (uint k = local; k < kBands * n; k += 64) {
            const uint word = loadWord(derivedWord(0, axis, k / n, 1 + k % n));
            const int gradient = int(word & 0xFFFFu) - 32768;
            if ((word & 0x10000u) != 0 && uint(abs(gradient)) >= 2 * minEnergy)
                ++count;
        }
        if (count != 0)
            InterlockedAdd(gsStill[axis], count);
    }
}

void bandVote(uint axis, uint band, uint slot)
{
    const int range = int(axis == 0 ? rangeX : rangeY);
    const uint base = axis * (kBands * kMaxShifts) + band * kMaxShifts;
    int best = 0;
    float bestCost = asfloat(loadWord(kCostBase + base + uint(range)));
    [loop] for (int s = -range; s <= range; ++s) {
        const float c = asfloat(loadWord(kCostBase + base + uint(s + range)));
        if (c < bestCost || (c == bestCost && abs(s) < abs(best))) {
            bestCost = c;
            best = s;
        }
    }
    float position = float(best), quality = 0.0;
    uint flags = 0;
    if (bestCost >= 1e29f) {
        flags = 4;
    } else {
        const float energy = asfloat(loadWord(kEnergyBase + base + uint(best + range)));
        quality = energy > 0.0 ? 1.0 - bestCost / energy : 0.0;
        if (energy >= float(minEnergy) && abs(best) < range && quality >= minQuality) {
            flags = 1;
            float costSum = 0.0, second = 1e30f;
            uint counted = 0;
            [loop] for (int t = -range; t <= range; ++t) {
                const float c = asfloat(loadWord(kCostBase + base + uint(t + range)));
                if (c >= 1e29f)
                    continue;
                costSum += c;
                ++counted;
                if (abs(t - best) <= int(tolerance) || t < -range + 2 || t > range - 2 || c >= second)
                    continue;
                const float c1 = asfloat(loadWord(kCostBase + base + uint(t + range - 1)));
                const float c2 = asfloat(loadWord(kCostBase + base + uint(t + range - 2)));
                const float c3 = asfloat(loadWord(kCostBase + base + uint(t + range + 1)));
                const float c4 = asfloat(loadWord(kCostBase + base + uint(t + range + 2)));
                if (c < c1 && c < c2 && c <= c3 && c <= c4)
                    second = c;
            }
            float typical = 0.0;
            if (counted != 0)
                typical = costSum / float(counted);
            if (second < 1e29f && second <= typical * (1.0 - peakShare))
                flags |= 2;
            const float before = asfloat(loadWord(kCostBase + base + uint(best + range - 1)));
            const float after = asfloat(loadWord(kCostBase + base + uint(best + range + 1)));
            if (before < 1e29f && after < 1e29f) {
                const float bend = before - 2.0 * bestCost + after;
                if (bend > 0.0)
                    position = float(best) + clamp(0.5 * (before - after) / bend, -0.5, 0.5);
            }
        }
    }
    gsBandShift[slot] = best;
    gsBandPosition[slot] = position;
    gsBandQuality[slot] = quality;
    gsBandFlags[slot] = flags;
}

// vote() from the bands' votes (thread 0, bands in order: the same sums in the same order).
Axis gather(uint axis)
{
    Axis result;
    result.found = false;
    result.rival = false;
    result.twoPeaked = false;
    result.agreeing = 0;
    result.stillBands = 0;
    result.stillPermille = 0;
    result.shiftPx = 0.0;
    result.quality = 0.0;
    const uint bins = axis == 0 ? binsX : binsY;
    int shifts[kBands];
    float positions[kBands];
    float qualities[kBands];
    bool valid[kBands];
    bool twoPeaked[kBands];
    int sorted[kBands];
    uint validCount = 0;
    uint band = 0;
    [loop] for (band = 0; band < kBands; ++band) {
        const uint slot = axis * kBands + band;
        const uint flags = gsBandFlags[slot];
        shifts[band] = gsBandShift[slot];
        positions[band] = gsBandPosition[slot];
        qualities[band] = gsBandQuality[slot];
        valid[band] = (flags & 1u) != 0;
        twoPeaked[band] = (flags & 2u) != 0;
        sorted[band] = 0;
    }
    [loop] for (band = 0; band < kBands; ++band) {
        if ((gsBandFlags[axis * kBands + band] & 4u) != 0) {
            ++result.stillBands;
            continue;
        }
        if (!valid[band])
            continue;
        const int best = shifts[band];
        uint at = validCount;
        ++validCount;
        bool placed = false;
        [loop] while (at > 0 && !placed) {
            if (sorted[at - 1] > best) {
                sorted[at] = sorted[at - 1];
                --at;
            } else {
                placed = true;
            }
        }
        sorted[at] = best;
    }
    result.stillPermille = bins != 0 ? gsStill[axis] * 1000u / (kBands * bins) : 0u;
    if (validCount < agree)
        return result;
    const int median = sorted[validCount / 2];
    float position = 0.0, quality = 0.0;
    uint twoPeakedBands = 0;
    [loop] for (band = 0; band < kBands; ++band) {
        if (!valid[band] || abs(shifts[band] - median) > int(tolerance))
            continue;
        position += positions[band];
        quality += qualities[band];
        ++result.agreeing;
        if (twoPeaked[band])
            ++twoPeakedBands;
    }
    if (result.agreeing < agree)
        return result;
    result.twoPeaked = twoPeakedBands >= rival;
    [loop] for (uint i = 0; i < kBands; ++i) {
        if (!valid[i] || abs(shifts[i] - median) <= int(tolerance))
            continue;
        uint group = 0;
        [loop] for (uint j = 0; j < kBands; ++j) {
            if (valid[j] && abs(shifts[j] - median) > int(tolerance) && abs(shifts[j] - shifts[i]) <= int(tolerance))
                ++group;
        }
        if (group >= rival)
            result.rival = true;
    }
    result.found = true;
    result.shiftPx = position / float(result.agreeing) * float(cell);
    result.quality = quality / float(result.agreeing);
    return result;
}

int quantise(float px)
{
    const int v = int(floor(abs(px) / float(kQuantum) + 0.5)) * kQuantum;
    return px < 0.0 ? -v : v;
}

void decide(bool gathered)
{
    const uint header = parity * kHeaderWords;
    const uint pairs = loadWord(header + 10) + 1;
    int dx = 0, dy = 0;
    uint assisted = 0, reason = 1;   // PushTurnReason::NoPrevious
    uint agreeX = 0, agreeY = 0;
    float qualityX = 0.0, qualityY = 0.0, rawX = 0.0, rawY = 0.0;
    uint stillPermille = 0;
    // compare bit 1: a pair was not offered since the last decision (reset, cut, record-only, Lower delay): the higher
    // threshold applies again (review 1 S3).
    bool engaged = (compare & 2u) == 0 && loadWord(kEngagedWord) != 0;
    if ((compare & 1u) == 0) {
        engaged = false;
    } else {
        Axis x = (Axis)0, y = (Axis)0;
        if (gathered) {
            x = gather(0);
            y = gather(1);
        } else {
            x = vote(0);
            y = vote(1);
        }
        agreeX = x.agreeing;
        agreeY = y.agreeing;
        qualityX = x.quality;
        qualityY = y.quality;
        rawX = x.shiftPx;
        rawY = y.shiftPx;
        stillPermille = x.stillPermille;
        if (!x.found && !y.found) {
            engaged = false;
            reason = (x.stillBands + y.stillBands) * 4 >= 2 * kBands * 3 ? 4u : 2u;   // StillPicture : NoCommonShift
        } else {
            const int qx = x.found ? quantise(x.shiftPx) : 0;
            const int qy = y.found ? quantise(y.shiftPx) : 0;
            const int size = max(abs(qx), abs(qy));
            if (x.rival || y.rival || (x.twoPeaked && qx != 0) || (y.twoPeaked && qy != 0)) {
                engaged = false;
                reason = 5;   // TwoMotions
            } else if (x.stillPermille > maxStillPermille) {
                engaged = false;
                reason = 6;   // StillContent
            } else if (size < (engaged ? offShift : onShift)) {
                engaged = false;
                reason = 3;   // SmallShift
            } else {
                engaged = true;
                dx = qx;
                dy = qy;
                assisted = 1;
                reason = 0;
            }
        }
    }
    storeWord(header + 0, uint(dx));
    storeWord(header + 1, uint(dy));
    storeWord(header + 2, assisted);
    storeWord(header + 3, reason);
    storeWord(header + 4, agreeX);
    storeWord(header + 5, agreeY);
    storeWord(header + 6, asuint(qualityX));
    storeWord(header + 7, asuint(qualityY));
    storeWord(header + 8, uint(int(round(rawX * 16.0))));
    storeWord(header + 9, uint(int(round(rawY * 16.0))));
    storeWord(header + 10, pairs);
    storeWord(header + 11, stillPermille);
    // The 64-bit predicate of the put-back pass (PushTurnAssist.h kPushTurnPredicate): 1 when assisted.
    storeWord(header + 12, assisted);
    storeWord(header + 13, 0);
    storeWord(kEngagedWord, engaged ? 1u : 0u);
}

// Stage 3 is one group of 64 threads (PushTurnAssistPass dispatches it so): every branch below the stage test is uniform.
void decideParallel(uint local)
{
    if (local < 2)
        gsStill[local] = 0;
    GroupMemoryBarrierWithGroupSync();
    if ((compare & 1u) != 0) {
        stillCount(local);
        if (local < 2 * kBands)
            bandVote(local / kBands, local % kBands, local);
    }
    GroupMemoryBarrierWithGroupSync();
    if (local == 0)
        decide(true);
}

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (stage == 0)
        project(id.x);
    else if (stage == 1)
        derive(id.x);
    else if (stage == 2)
        match(id.x);
    else if ((compare & 4u) != 0) {
        if (id.x == 0)
            decide(false);   // Package 19: one thread
    } else
        decideParallel(id.x);
}
