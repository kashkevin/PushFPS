// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Stream "s13-turn" (30 Nov 2026): "Turn assist" = dominant-motion pre-compensation around NVIDIA's video frame
// generation. Pure rules and the CPU reference the GPU passes (shaders/PushTurnEstimate.hlsl, PushTurnAlign.hlsl,
// PushTurnResolve.hlsl, pipeline/PushTurnAssistPass.h) are checked against on WARP; no D3D12 here.
//
// Why (research S13_TURN.md): a flow-based interpolator has a range of motion it follows; beyond it the usual result is
// a blend of the two real frames (a double image). A camera turn moves the whole background by one large, nearly common
// shift d per real frame (192-384 px at 3840 for a pan of 5-10 % of the width). The assist takes that common shift out
// of the generator's hands:
//   1. estimate d between the real frames A and B on the GPU (integral projections in 8 bands per axis, a vote);
//   2. hand the generator A and B' with B'(x) = B(x + d) (the background stands still in that pair; only residual motion
//      is left: parallax, objects, the perspective stretch of a rotation), the strip B does not have filled from A;
//   3. put each generated frame G' back: G(x) = G'(x - t d) at time t = index / multiplier, the strip that entered the
//      screen from B: G(x) = B(x + (1 - t) d).
// d is a whole number of pixels and a multiple of 12 (so t d is whole at 2X, 3X and 4X): nothing is resampled, nothing is
// softened; the remainder of the true shift (at most 6 px plus the estimate's error) stays in the pair as residual.
//
// What it cannot do: a rotation is not a translation (the edges of a wide view move up to twice as far as the centre):
// one d removes most of the motion in the middle and part of it at the edges. Things that stand still ON THE SCREEN in a
// turn (a third-person character, a weapon, the HUD) move by d in the aligned pair: the generator now has to follow
// THEM. HUD marks are handled by HUD Guard's pre-clean (they are removed before the shift and restored after); a
// character is not. Whether NVIDIA's generator is better on the aligned pair is unknown until it runs on a real card.
//
// The estimate, per axis (x: column sums in 8 horizontal bands; y: row sums in 8 vertical bands):
//   projection P[band][bin] = mean 8-bit luma of the band's samples in that bin, x 16 (integer);
//   g[bin] = P[bin + 1] - P[bin - 1]; a bin whose P and both neighbours' P are unchanged between A and B (within
//   stillTolerance) is STILL (a HUD panel, a letterbox bar) and left out;
//   cost(s) = mean |gA[i] - gB[i + s]| over the bins both pictures have and neither is still, s in -range..range;
//   a band votes for its best s when it has texture and the best is not at the end of the range;
//   the axis has a shift when at least `agree` of the 8 bands lie within `tolerance` bins of the median vote: the mean
//   of their sub-bin (parabola) positions. A zoom, a roll, a cut or a flat picture gives scattered votes: no shift.
// The pair is assisted when an axis has a shift and the larger of |dx|, |dy| is at least onShift (offShift once
// engaged: no flapping at the threshold). Everything else leaves the pair exactly as it is without the assist.
//
// Addendum 1 (the owner's five cases; each pair is judged on its own, nothing of a pair's motion is carried on):
//   two motions   when at least `rival` other bands agree with each other on a DIFFERENT shift (a second layer above or
//                 below: parallax, a large object moving its own way), or at least `rival` of the agreeing bands of an
//                 axis that has a shift are two-peaked themselves (another shift alone explains a quarter of the band: a
//                 second layer beside the first), the pair is not assisted: one shift would be right for one layer and
//                 wrong for the other;
//   still content when more than maxStillPermille of the column bins hold structure that did not move at all (a cockpit,
//                 a large weapon, a HUD that covers much of the picture), the pair is not assisted: that content would
//                 have to travel d in the aligned pair;
//   boundaries    the strip that entered the screen comes from the real frame B at its shifted place; where that place
//                 is outside B on one axis (a corner in a diagonal move: picture that is in neither real frame) that axis
//                 is taken unshifted: always a real pixel of B, never a repeated edge pixel.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace veyra::pipeline {

inline constexpr std::uint32_t kPushTurnBands = 8;            // per axis
inline constexpr std::uint32_t kPushTurnMaxBins = 512;        // per band (480 used at 3840)
inline constexpr std::uint32_t kPushTurnMaxShifts = 160;      // 2 x range + 1 (145 used at 3840)
inline constexpr std::int32_t kPushTurnQuantum = 12;          // d is a multiple of this: t d is whole at 2X, 3X, 4X
// Layout of the GPU buffer (32-bit words): two headers (one per input parity), one shared word, then the projections,
// the derived gradients and the cost curves. The shaders use the same numbers.
inline constexpr std::uint32_t kPushTurnHeaderWords = 64;
inline constexpr std::uint32_t kPushTurnEngagedWord = 128;
inline constexpr std::uint32_t kPushTurnProjectionBase = 256;                                        // [parity][axis][band][bin]
inline constexpr std::uint32_t kPushTurnProjectionWords = 2 * 2 * kPushTurnBands * kPushTurnMaxBins;
inline constexpr std::uint32_t kPushTurnDerivedBase = kPushTurnProjectionBase + kPushTurnProjectionWords;   // [A or B][axis][band][bin]
inline constexpr std::uint32_t kPushTurnDerivedWords = 2 * 2 * kPushTurnBands * kPushTurnMaxBins;
inline constexpr std::uint32_t kPushTurnCostBase = kPushTurnDerivedBase + kPushTurnDerivedWords;     // [cost or energy][axis][band][shift]
inline constexpr std::uint32_t kPushTurnCostWords = 2 * 2 * kPushTurnBands * kPushTurnMaxShifts;
inline constexpr std::uint32_t kPushTurnBufferWords = kPushTurnCostBase + kPushTurnCostWords;
// Header words (per parity).
enum PushTurnHeader : std::uint32_t {
    kPushTurnDx = 0, kPushTurnDy = 1, kPushTurnAssisted = 2, kPushTurnReason = 3, kPushTurnAgreeX = 4, kPushTurnAgreeY = 5,
    kPushTurnQualityX = 6, kPushTurnQualityY = 7, kPushTurnRawDx = 8, kPushTurnRawDy = 9, kPushTurnPairs = 10, kPushTurnStillPermille = 11,
    kPushTurnHeaderUsed = 12,
    // Not read back: a 64-bit predicate (1 when the pair is assisted, else 0) the frame's put-back pass is predicated on,
    // so a pair that is not assisted keeps the plain copy of the generator's output and pays nothing more.
    kPushTurnPredicate = 12
};
// Why a pair was not assisted (header word kPushTurnReason; 0 = assisted). The shader writes the same numbers.
enum class PushTurnReason : std::uint32_t { Assisted = 0, NoPrevious = 1, NoCommonShift = 2, SmallShift = 3, StillPicture = 4, TwoMotions = 5, StillContent = 6 };
inline constexpr std::uint32_t kPushTurnReasons = 7;
inline const char* pushTurnReasonName(PushTurnReason r) {
    switch (r) {
    case PushTurnReason::Assisted: return "assisted";
    case PushTurnReason::NoPrevious: return "no-previous-frame";
    case PushTurnReason::NoCommonShift: return "no-common-shift";
    case PushTurnReason::SmallShift: return "small-shift";
    case PushTurnReason::StillPicture: return "still-picture";
    case PushTurnReason::TwoMotions: return "two-motions";
    case PushTurnReason::StillContent: return "still-content";
    }
    return "unknown";
}

struct PushTurnParams {
    std::uint32_t rangePercent = 15;     // search range, percent of the bins of the axis
    std::uint32_t stillTolerance = 16;   // projection units (16 = one 8-bit luma code)
    std::uint32_t minEnergy = 6;         // mean |gA| + |gB| over the compared bins, projection units: texture
    std::uint32_t agree = 5;             // bands of 8 that must agree
    std::uint32_t tolerance = 2;         // bins around the median vote
    float minQuality = 0.2f;             // 1 - cost / energy of a band's best shift
    std::uint32_t rival = 2;             // other bands agreeing on a different shift: two motions, not assisted
    float peakShare = 0.25f;             // a band is two-peaked when another dip of its curve lies this share below the mean cost
    std::uint32_t maxStillPermille = 120;   // of the column bins: structure that did not move (still content), not assisted
    float onShiftShare = 0.0125f;        // of the width: 48 px at 3840
    float offShiftShare = 0.0090f;       // 36 px at 3840
};

struct PushTurnGeometry {
    std::uint32_t width = 0, height = 0;
    std::uint32_t cell = 1;              // px per bin
    std::uint32_t taps = 1;              // samples across a bin
    std::uint32_t step = 1;              // px between sampled lines
    std::uint32_t bins[2]{};             // x, y
    std::uint32_t range[2]{};            // shifts searched each way, in bins
    std::uint32_t minBins[2]{};          // compared bins a cost needs
    std::int32_t onShift = kPushTurnQuantum, offShift = kPushTurnQuantum;   // px
    bool valid() const { return bins[0] >= 32 && bins[1] >= 32 && range[0] >= 2 && range[1] >= 2; }
};

inline std::int32_t pushTurnQuantise(float px) {
    const float steps = std::floor(std::fabs(px) / float(kPushTurnQuantum) + 0.5f);
    const std::int32_t v = std::int32_t(steps) * kPushTurnQuantum;
    return px < 0.0f ? -v : v;
}

inline PushTurnGeometry pushTurnGeometry(std::uint32_t width, std::uint32_t height, const PushTurnParams& p = {}) {
    PushTurnGeometry g;
    g.width = width; g.height = height;
    if (!width || !height) return g;
    g.cell = std::max<std::uint32_t>(1, (std::max(width, height) + 479) / 480);
    g.taps = std::min<std::uint32_t>(4, g.cell);
    g.step = std::max<std::uint32_t>(1, g.cell / 2);
    g.bins[0] = std::min(kPushTurnMaxBins, width / g.cell);
    g.bins[1] = std::min(kPushTurnMaxBins, height / g.cell);
    for (int a = 0; a < 2; ++a) {
        g.range[a] = std::min<std::uint32_t>((kPushTurnMaxShifts - 1) / 2, g.bins[a] * p.rangePercent / 100);
        g.minBins[a] = std::max<std::uint32_t>(8, g.bins[a] / 5);
    }
    g.onShift = std::max(kPushTurnQuantum, pushTurnQuantise(float(width) * p.onShiftShare));
    g.offShift = std::clamp(pushTurnQuantise(float(width) * p.offShiftShare), kPushTurnQuantum, g.onShift);
    return g;
}

// Offset of sample `tap` inside a bin, and the first sampled line of a band [from, to).
inline std::uint32_t pushTurnTapOffset(const PushTurnGeometry& g, std::uint32_t tap) { return g.cell * (2 * tap + 1) / (2 * g.taps); }
inline std::uint32_t pushTurnBandFrom(std::uint32_t extent, std::uint32_t band) { return extent * band / kPushTurnBands; }

// One picture's projections: [axis][band][bin].
struct PushTurnProjection {
    std::array<std::array<std::array<std::uint32_t, kPushTurnMaxBins>, kPushTurnBands>, 2> p{};
};

// luma(x, y) -> 0..255 (the integer luma of VfgShotChange.hlsl). The GPU pass computes exactly this.
template <class Luma> inline void pushTurnProject(const PushTurnGeometry& g, Luma&& luma, PushTurnProjection& out) {
    for (std::uint32_t axis = 0; axis < 2; ++axis) {
        const std::uint32_t along = axis == 0 ? g.height : g.width;   // the direction the sums run in
        for (std::uint32_t band = 0; band < kPushTurnBands; ++band) {
            const std::uint32_t from = pushTurnBandFrom(along, band), to = pushTurnBandFrom(along, band + 1);
            for (std::uint32_t bin = 0; bin < g.bins[axis]; ++bin) {
                std::uint32_t sum = 0, count = 0;
                for (std::uint32_t line = from + g.step / 2; line < to; line += g.step)
                    for (std::uint32_t tap = 0; tap < g.taps; ++tap) {
                        const std::uint32_t across = bin * g.cell + pushTurnTapOffset(g, tap);
                        sum += axis == 0 ? std::uint32_t(luma(across, line)) : std::uint32_t(luma(line, across));
                        ++count;
                    }
                out.p[axis][band][bin] = count ? (sum * 16 + count / 2) / count : 0;
            }
        }
    }
}

struct PushTurnBandVote {
    std::int32_t shift = 0;      // bins
    float position = 0.0f;       // bins, with the parabola's sub-bin part
    float quality = 0.0f;        // 1 - cost / energy
    bool valid = false;
    bool still = false;          // too few bins changed to compare anything: a still band
    std::uint32_t stillStructured = 0;   // bins that did not change and carry structure (|gradient| >= 2 x minEnergy)
    bool twoPeaked = false;      // another shift (beyond the tolerance) fits nearly as well: two layers side by side
};
struct PushTurnAxis {
    bool found = false;
    std::uint32_t agree = 0;
    std::uint32_t stillBands = 0;
    bool rival = false;              // a second group of bands agrees on another shift
    bool twoPeaked = false;          // `rival` or more of the agreeing bands have a second dip of their own
    std::uint32_t stillPermille = 0; // structured still bins of the axis, per mille of its bins
    float shiftPx = 0.0f;        // before the quantum
    float quality = 0.0f;        // mean of the agreeing bands
    std::array<PushTurnBandVote, kPushTurnBands> bands{};
};
struct PushTurnResult {
    std::int32_t dx = 0, dy = 0;         // px, multiples of kPushTurnQuantum: B(x + d) = A(x) for the background
    bool assisted = false;
    PushTurnReason reason = PushTurnReason::NoPrevious;
    PushTurnAxis axis[2];
};

namespace push_turn_detail {
inline std::int32_t gradient(const std::array<std::uint32_t, kPushTurnMaxBins>& p, std::uint32_t i) {
    return std::int32_t(p[i + 1]) - std::int32_t(p[i - 1]);
}
inline bool unchanged(const std::array<std::uint32_t, kPushTurnMaxBins>& a, const std::array<std::uint32_t, kPushTurnMaxBins>& b,
                      std::uint32_t i, std::uint32_t tolerance) {
    const std::uint32_t d = a[i] > b[i] ? a[i] - b[i] : b[i] - a[i];
    return d <= tolerance;
}
}  // namespace push_turn_detail

// One band of one axis: the cost curve (1e30 where too few bins compare) and its vote.
inline PushTurnBandVote pushTurnBand(const std::array<std::uint32_t, kPushTurnMaxBins>& a, const std::array<std::uint32_t, kPushTurnMaxBins>& b,
                                     std::uint32_t bins, std::uint32_t range, std::uint32_t minBins, const PushTurnParams& p,
                                     std::array<float, kPushTurnMaxShifts>* costsOut = nullptr) {
    using namespace push_turn_detail;
    PushTurnBandVote vote;
    if (bins < 4 || range == 0 || 2 * range + 1 > kPushTurnMaxShifts) return vote;
    std::array<std::int32_t, kPushTurnMaxBins> ga{}, gb{};
    std::array<bool, kPushTurnMaxBins> still{};
    for (std::uint32_t i = 1; i + 1 < bins; ++i) {
        ga[i] = gradient(a, i); gb[i] = gradient(b, i);
        still[i] = unchanged(a, b, i - 1, p.stillTolerance) && unchanged(a, b, i, p.stillTolerance) && unchanged(a, b, i + 1, p.stillTolerance);
        if (still[i] && std::uint32_t(std::abs(ga[i])) >= 2 * p.minEnergy) ++vote.stillStructured;
    }
    std::array<float, kPushTurnMaxShifts> costs{};
    std::array<float, kPushTurnMaxShifts> energies{};
    const std::int32_t r = std::int32_t(range), last = std::int32_t(bins) - 2;
    for (std::int32_t s = -r; s <= r; ++s) {
        std::uint32_t sum = 0, energy = 0, count = 0;
        for (std::int32_t i = 1; i <= last; ++i) {
            const std::int32_t j = i + s;
            if (j < 1 || j > last || still[size_t(i)] || still[size_t(j)]) continue;
            sum += std::uint32_t(std::abs(ga[size_t(i)] - gb[size_t(j)]));
            energy += std::uint32_t(std::abs(ga[size_t(i)]) + std::abs(gb[size_t(j)]));
            ++count;
        }
        costs[size_t(s + r)] = count >= minBins ? float(sum) / float(count) : 1e30f;
        energies[size_t(s + r)] = count >= minBins ? float(energy) / float(count) : 0.0f;
    }
    if (costsOut) *costsOut = costs;
    std::int32_t best = 0;
    float bestCost = costs[size_t(r)];
    for (std::int32_t s = -r; s <= r; ++s) {
        const float c = costs[size_t(s + r)];
        if (c < bestCost || (c == bestCost && std::abs(s) < std::abs(best))) { bestCost = c; best = s; }
    }
    vote.shift = best; vote.position = float(best);
    if (bestCost >= 1e29f) { vote.still = true; return vote; }
    const float energy = energies[size_t(best + r)];
    vote.quality = energy > 0.0f ? 1.0f - bestCost / energy : 0.0f;
    vote.valid = energy >= float(p.minEnergy) && std::abs(best) < r && vote.quality >= p.minQuality;
    if (vote.valid) {
        // Two-peaked: the best OTHER dip of the curve (a shift more than `tolerance` bins away that is lower than its two
        // neighbours on each side: not the slope of the best one's own basin) lies at least peakShare below the mean cost
        // of all shifts: that shift alone explains that share of the band (ripples of a single moving picture are a few
        // percent deep; a second layer over a quarter of the band is a quarter deep).
        float sum = 0.0f, second = 1e30f;
        std::uint32_t counted = 0;
        for (std::int32_t s = -r; s <= r; ++s) {
            const float c = costs[size_t(s + r)];
            if (c >= 1e29f) continue;
            sum += c; ++counted;
            if (std::abs(s - best) <= std::int32_t(p.tolerance) || s < -r + 2 || s > r - 2 || c >= second) continue;
            if (c < costs[size_t(s + r - 1)] && c < costs[size_t(s + r - 2)] && c <= costs[size_t(s + r + 1)] && c <= costs[size_t(s + r + 2)]) second = c;
        }
        const float typical = counted ? sum / float(counted) : 0.0f;
        vote.twoPeaked = second < 1e29f && second <= typical * (1.0f - p.peakShare);
        const float before = costs[size_t(best + r - 1)], after = costs[size_t(best + r + 1)];
        if (before < 1e29f && after < 1e29f) {
            const float bend = before - 2.0f * bestCost + after;
            if (bend > 0.0f) vote.position = float(best) + std::clamp(0.5f * (before - after) / bend, -0.5f, 0.5f);
        }
    }
    return vote;
}

inline PushTurnAxis pushTurnAxis(const PushTurnProjection& a, const PushTurnProjection& b, const PushTurnGeometry& g, std::uint32_t axis,
                                 const PushTurnParams& p) {
    PushTurnAxis out;
    std::array<std::int32_t, kPushTurnBands> sorted{};
    std::uint32_t validCount = 0, stillStructured = 0;
    for (std::uint32_t band = 0; band < kPushTurnBands; ++band) {
        out.bands[band] = pushTurnBand(a.p[axis][band], b.p[axis][band], g.bins[axis], g.range[axis], g.minBins[axis], p);
        if (out.bands[band].still) ++out.stillBands;
        stillStructured += out.bands[band].stillStructured;
        if (out.bands[band].valid) {   // insertion sort of the valid votes
            std::uint32_t at = validCount++;
            while (at > 0 && sorted[at - 1] > out.bands[band].shift) { sorted[at] = sorted[at - 1]; --at; }
            sorted[at] = out.bands[band].shift;
        }
    }
    out.stillPermille = g.bins[axis] ? stillStructured * 1000u / (kPushTurnBands * g.bins[axis]) : 0u;
    if (validCount < p.agree) return out;
    const std::int32_t median = sorted[validCount / 2];
    float position = 0.0f, quality = 0.0f;
    std::uint32_t twoPeaked = 0;
    for (std::uint32_t band = 0; band < kPushTurnBands; ++band) {
        const auto& v = out.bands[band];
        if (!v.valid || std::abs(v.shift - median) > std::int32_t(p.tolerance)) continue;
        position += v.position; quality += v.quality; ++out.agree;
        if (v.twoPeaked) ++twoPeaked;
    }
    if (out.agree < p.agree) return out;
    out.twoPeaked = twoPeaked >= p.rival;
    // A second group: among the bands outside the winning group, `rival` or more within `tolerance` bins of each other.
    for (std::uint32_t i = 0; i < kPushTurnBands && !out.rival; ++i) {
        const auto& vi = out.bands[i];
        if (!vi.valid || std::abs(vi.shift - median) <= std::int32_t(p.tolerance)) continue;
        std::uint32_t group = 0;
        for (std::uint32_t j = 0; j < kPushTurnBands; ++j) {
            const auto& vj = out.bands[j];
            if (vj.valid && std::abs(vj.shift - median) > std::int32_t(p.tolerance) && std::abs(vj.shift - vi.shift) <= std::int32_t(p.tolerance)) ++group;
        }
        if (group >= p.rival) out.rival = true;
    }
    out.found = true;
    out.shiftPx = position / float(out.agree) * float(g.cell);
    out.quality = quality / float(out.agree);
    return out;
}

// The decision for one pair. `engaged`: the previous pair was assisted (the lower threshold applies); updated.
inline PushTurnResult pushTurnDecide(const PushTurnProjection& a, const PushTurnProjection& b, const PushTurnGeometry& g, bool comparePrevious,
                                     bool& engaged, const PushTurnParams& p = {}) {
    PushTurnResult out;
    if (!comparePrevious || !g.valid()) { engaged = false; out.reason = PushTurnReason::NoPrevious; return out; }
    out.axis[0] = pushTurnAxis(a, b, g, 0, p);
    out.axis[1] = pushTurnAxis(a, b, g, 1, p);
    if (!out.axis[0].found && !out.axis[1].found) {
        // Three quarters of the bands with nothing changed: the picture stands still (nothing to assist), not a failed vote.
        const bool still = (out.axis[0].stillBands + out.axis[1].stillBands) * 4 >= 2 * kPushTurnBands * 3;
        engaged = false; out.reason = still ? PushTurnReason::StillPicture : PushTurnReason::NoCommonShift; return out;
    }
    const std::int32_t dx = out.axis[0].found ? pushTurnQuantise(out.axis[0].shiftPx) : 0;
    const std::int32_t dy = out.axis[1].found ? pushTurnQuantise(out.axis[1].shiftPx) : 0;
    // A second group of bands counts on either axis; a band's own second dip only on an axis that has a shift (the
    // other axis of a plain pan is weak by nature: its bands lose picture sideways).
    if (out.axis[0].rival || out.axis[1].rival || (out.axis[0].twoPeaked && dx != 0) || (out.axis[1].twoPeaked && dy != 0)) {
        engaged = false; out.reason = PushTurnReason::TwoMotions; return out;
    }
    if (out.axis[0].stillPermille > p.maxStillPermille) { engaged = false; out.reason = PushTurnReason::StillContent; return out; }
    const std::int32_t size = std::max(std::abs(dx), std::abs(dy));
    if (size < (engaged ? g.offShift : g.onShift)) { engaged = false; out.reason = PushTurnReason::SmallShift; return out; }
    engaged = true;
    out.dx = dx; out.dy = dy; out.assisted = true; out.reason = PushTurnReason::Assisted;
    return out;
}

// The part of d a generated frame at index / multiplier is moved back by (whole pixels; exact when d is a multiple of
// the quantum and the multiplier is 2, 3 or 4; rounded half away from zero otherwise).
inline std::int32_t pushTurnShare(std::int32_t d, std::uint32_t index, std::uint32_t multiplier) {
    if (!multiplier) return 0;
    const std::int32_t n = d * std::int32_t(index), m = std::int32_t(multiplier);
    return n >= 0 ? (n + m / 2) / m : -((-n + m / 2) / m);
}

// Where a pixel of the aligned input B' comes from: B at p + d, or A at p where B has no such pixel.
struct PushTurnSource { bool other = false; std::int32_t x = 0, y = 0; };
inline PushTurnSource pushTurnAlignSource(std::int32_t x, std::int32_t y, std::int32_t dx, std::int32_t dy, std::int32_t width, std::int32_t height) {
    const std::int32_t sx = x + dx, sy = y + dy;
    if (sx >= 0 && sy >= 0 && sx < width && sy < height) return {false, sx, sy};   // B
    return {true, x, y};                                                           // A
}
// Where a pixel of the finished generated frame comes from: the generator's frame G' at p - share, or, where that lies
// outside G' (the strip that entered the screen), the real frame B at p + d - share. In a diagonal move a corner of
// that strip has no such place in B on one axis (picture that is in neither real frame): that axis is taken unshifted.
// Always a real pixel of B at its own or its shifted place; never a clamped (repeated) edge pixel.
inline PushTurnSource pushTurnResolveSource(std::int32_t x, std::int32_t y, std::int32_t dx, std::int32_t dy, std::uint32_t index,
                                            std::uint32_t multiplier, std::int32_t width, std::int32_t height) {
    const std::int32_t shareX = pushTurnShare(dx, index, multiplier), shareY = pushTurnShare(dy, index, multiplier);
    const std::int32_t gx = x - shareX, gy = y - shareY;
    if (gx >= 0 && gy >= 0 && gx < width && gy < height) return {false, gx, gy};   // G'
    std::int32_t bx = x + dx - shareX, by = y + dy - shareY;
    if (bx < 0 || bx >= width) bx = x;
    if (by < 0 || by >= height) by = y;
    return {true, bx, by};   // B
}

// The numbers of the [turn-assist] line over a window of pairs (CPU, off the frame path).
struct PushTurnWindow {
    std::uint32_t pairs = 0, assisted = 0;
    std::array<std::uint32_t, kPushTurnReasons> declined{};   // by PushTurnReason
    std::uint32_t declinedByRule = 0;          // pairs the graph did not offer (reset, Lower delay, record-only)
    std::vector<std::int32_t> sizes;           // max(|dx|, |dy|) of the assisted pairs
    double qualitySum = 0.0;
    std::uint32_t agreeSum = 0;
    std::uint32_t stillPermilleMax = 0;        // largest share of structured still column bins seen in the window
    void add(const std::uint32_t* header) {
        ++pairs;
        stillPermilleMax = std::max(stillPermilleMax, header[kPushTurnStillPermille]);
        const std::uint32_t reason = std::min<std::uint32_t>(header[kPushTurnReason], kPushTurnReasons - 1);
        if (header[kPushTurnAssisted]) {
            ++assisted;
            const std::int32_t dx = std::int32_t(header[kPushTurnDx]), dy = std::int32_t(header[kPushTurnDy]);
            sizes.push_back(std::max(std::abs(dx), std::abs(dy)));
            float qx = 0.0f, qy = 0.0f;
            static_assert(sizeof(float) == sizeof(std::uint32_t));
            std::uint32_t wx = header[kPushTurnQualityX], wy = header[kPushTurnQualityY];
            std::copy_n(reinterpret_cast<const unsigned char*>(&wx), sizeof(float), reinterpret_cast<unsigned char*>(&qx));
            std::copy_n(reinterpret_cast<const unsigned char*>(&wy), sizeof(float), reinterpret_cast<unsigned char*>(&qy));
            qualitySum += double(std::max(qx, qy));
            agreeSum += std::max(header[kPushTurnAgreeX], header[kPushTurnAgreeY]);
        } else ++declined[reason];
    }
    std::int32_t medianSize() {
        if (sizes.empty()) return 0;
        std::sort(sizes.begin(), sizes.end());
        return sizes[sizes.size() / 2];
    }
    std::int32_t maxSize() const { return sizes.empty() ? 0 : *std::max_element(sizes.begin(), sizes.end()); }
    void clear() { *this = PushTurnWindow{}; }
};

// Package 19 stream "motion", T7 (review S13_TURN_REVIEW2 S-A): what a refused put-back does. Frame generation stays
// on in every case.
//  - Before the pair's first generator run the graph asks whether every frame of the pair can be put back
//    (PushTurnAssistPass::canWrite). If not, the pair is generated exactly as without Turn assist (its plain input).
//  - A refusal after that run (not reachable by construction: it would need the pass's state to change inside one
//    pair) shows the real frame B for that frame and the pair's later frames, never a frame in the aligned position.
//  - After kPushTurnRefusalsToStop refusals of either kind in one process, Turn assist is off for the rest of the
//    session (pushTurnAssistSessionOff); the engine says so once.
inline constexpr unsigned kPushTurnRefusalsToStop = 3;
struct PushTurnRefusals {
    unsigned beforeRun = 0, afterRun = 0;
    unsigned total() const { return beforeRun + afterRun; }
    // Counts one refusal; true when Turn assist must now be off for the session.
    bool add(bool afterGeneratorRun) {
        (afterGeneratorRun ? afterRun : beforeRun) += 1;
        return total() >= kPushTurnRefusalsToStop;
    }
};
// The session switch (process-wide, like the session itself): set once, never cleared; the graph makes no Turn assist
// pass while it is set and stops offering pairs to one that exists.
inline std::atomic<bool>& pushTurnAssistSessionOff() {
    static std::atomic<bool> off{false};
    return off;
}
// The refusals counted towards it, process-wide too (review 1 S4: a rebuilt graph does not count from zero again). Only
// the engine thread, which runs every graph, counts.
inline PushTurnRefusals& pushTurnRefusalsInProcess() {
    static PushTurnRefusals refusals;
    return refusals;
}
// TEST ONLY (VEYRA_TEST_TURN_FORCE_REFUSE=N, read once per pass): which refusal the graph forces on the offered pair with
// this 1-based count. Every Nth offered pair is refused, alternately before (1) and after (2) its first generator run;
// 0 = none.
inline int pushTurnForcedRefusal(std::uint64_t offeredPair, unsigned every) {
    if (every == 0 || offeredPair == 0 || offeredPair % every != 0) return 0;
    return (offeredPair / every) % 2 == 1 ? 1 : 2;
}

}  // namespace veyra::pipeline
