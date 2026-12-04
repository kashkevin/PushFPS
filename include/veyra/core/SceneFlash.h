#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Stream "s14-present" (T8, Package 19): the end of a flash is not a scene cut. Pure; no Windows, no GPU.
//
// The cut test sees one pair of pictures. A flash (an explosion, a muzzle flash, a white-out, a black frame) changes the
// picture as much as a cut does, so it counted as a cut twice: into the flash and out of it. Every cut makes the pair's
// generated frames copies (that pair runs at the game's 30 FPS) and resets the history (frame generation, Live HUD Lock,
// HUD Guard, anti-aliasing). The owner's extended session (2 Dec 2026) had 93 cuts in 4 h, some on consecutive frames.
// This rule removes the second one: a cut-like change whose picture RETURNS to the picture from just before a cut-like
// change one or two frames earlier is the end of a flash. Nothing looks ahead, so the change INTO a flash is still a cut
// (deciding it would need the next frame, i.e. a frame of added delay).
//
// core::SceneCadenceAnalyzer applies it to the CPU's 64 x 36 luma sample; shaders/VfgShotChange.hlsl applies the same
// rule, measures and constants to the generator's own A/B pair (it keeps its own ring of samples): an end of a flash the
// CPU let through is not made copies by the GPU pair test, and sources without a CPU sample get the same rule.
//
// Measures on the 64 x 36 luma sample (8-bit values) of a picture, N = 2304 points:
//   sad        mean |a - b| / 255
//   histogram  L1 distance of the 256-bin histograms / (2 N): 0 the same values, 1 disjoint
//   rankSad    mean |R_a(a_i) - R_b(b_i)|, R = the mid-rank of a value among its own picture's values (0..1). A brightness
//              change that keeps the order of the values (gain, offset, gamma, a tint) leaves it at 0; for unrelated
//              pictures it is about 1/3. In integers: R = 2 below(v) + at(v), the sum is divided by 2 N N.
//   spread     standard deviation / 255 (a flat picture: a white-out or a black frame)
// B is the END OF A FLASH of k = 1 or 2 pictures when, with A the picture before B and X the picture before the k pictures:
//   1. A -> B is cut-like (the existing test, SceneCadenceAnalyzer::Config's thresholds);
//   2. the change into the first of the k pictures was cut-like (the flash began with a cut);
//   3. B returns to X: X -> B is not cut-like, sad(X, B) <= 0.5 sad(A, B) and histogram(X, B) <= 0.5 histogram(A, B);
//   4. each of the k pictures keeps X's structure (rankSad <= 0.10) or is flat (spread <= 0.03): one or two frames of an
//      unrelated picture stay two cuts (generated frames between unrelated pictures would be a morph);
//   5. X .. B are consecutive pictures: none skipped between them, no history break.
// A strobe that alternates every frame between the same scene lit and unlit is then one cut followed by ends of flashes
// (each picture returns to the one two frames before): generated frames fade between the two, as they do inside a game's
// own frame generation, which is reset only when the camera cuts. States that last longer than two frames (the owner's
// 07:21 burst: 30 and 9-14 frames) are not flashes by this rule and stay cuts.
//
// Restored to Package 18 (every cut-like change is a cut) by VEYRA_TEST_RP_LEGACY_SCENE_FLASH=1 or the Package 18 master
// (include/veyra/engine/PushLegacy.h). It is not used with temporal noise reduction or "Lower delay" on: their history
// across a flash is reset as before (EnhanceGraph).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace veyra::core {

// The cut-like test's thresholds: core::SceneCadenceAnalyzer::Config's defaults (the analyzer passes its own).
struct SceneCutThresholds {
    double cutSad = 0.3;
    double cutHistogram = 0.5;
    double replacementSad = 0.08;
    double replacementHistogram = 0.9;
    double flashSad = 0.5;           // high SAD, near-identical histogram: Package 17's "flash", never a cut
    double flashHistogram = 0.1;
};

// The analyzer's cut decision for one pair of pictures (without its duplicate test, which needs a PTS and SAD < 0.001).
inline bool sceneCutLike(double sad, double histogram, const SceneCutThresholds& t) {
    if (sad > t.flashSad && histogram < t.flashHistogram) return false;
    return (sad > t.cutSad && histogram > t.cutHistogram) || (sad > t.replacementSad && histogram > t.replacementHistogram);
}

struct SceneFlashConfig {
    double returnRatio = 0.5;          // rule 3
    double structureRankSad = 0.10;    // rule 4
    double flatSpread = 0.03;          // rule 4
    static constexpr unsigned kMaxLength = 2;   // pictures of a flash (rule 2..5)
};

// One picture's luma sample and its histogram (counts).
struct SceneLuma {
    std::vector<std::uint8_t> value;
    std::array<std::uint32_t, 256> count{};
    void set(const std::vector<std::uint8_t>& sample) {
        value = sample;
        count.fill(0);
        for (const auto v : value) ++count[v];
    }
    std::size_t size() const { return value.size(); }
};

inline double sceneSad(const SceneLuma& a, const SceneLuma& b) {
    if (a.size() != b.size() || a.value.empty()) return 1.0;
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += std::uint64_t(a.value[i] > b.value[i] ? a.value[i] - b.value[i] : b.value[i] - a.value[i]);
    return double(sum) / (255.0 * double(a.size()));
}
inline double sceneHistogramDistance(const SceneLuma& a, const SceneLuma& b) {
    if (a.size() != b.size() || a.value.empty()) return 1.0;
    std::uint64_t l1 = 0;
    for (std::size_t v = 0; v < 256; ++v) l1 += a.count[v] > b.count[v] ? a.count[v] - b.count[v] : b.count[v] - a.count[v];
    return double(l1) / (2.0 * double(a.size()));
}
// Twice the mid-rank of every value: 2 x (values below) + (values equal).
inline std::array<std::uint32_t, 256> sceneRanks(const SceneLuma& a) {
    std::array<std::uint32_t, 256> rank{};
    std::uint32_t below = 0;
    for (std::size_t v = 0; v < 256; ++v) { rank[v] = 2u * below + a.count[v]; below += a.count[v]; }
    return rank;
}
inline double sceneRankSad(const SceneLuma& a, const SceneLuma& b) {
    if (a.size() != b.size() || a.value.empty()) return 1.0;
    const auto ra = sceneRanks(a), rb = sceneRanks(b);
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const std::uint32_t x = ra[a.value[i]], y = rb[b.value[i]];
        sum += x > y ? x - y : y - x;
    }
    const double n = double(a.size());
    return double(sum) / (2.0 * n * n);
}
inline double sceneSpread(const SceneLuma& a) {
    if (a.value.empty()) return 0.0;
    std::uint64_t sum = 0, squares = 0;
    for (std::size_t v = 0; v < 256; ++v) { sum += std::uint64_t(v) * a.count[v]; squares += std::uint64_t(v) * v * a.count[v]; }
    const double n = double(a.size()), mean = double(sum) / n;
    return std::sqrt(std::max(0.0, double(squares) / n - mean * mean)) / 255.0;
}

// What the rule saw for the change into one picture.
struct SceneFlashVerdict {
    bool cutLike = false;           // the existing test (rule 1), as given
    bool flashEnd = false;          // the change is the end of a flash: not a cut
    unsigned length = 0;            // pictures of that flash (1 or 2)
    // Evidence for every cut-like change (-1 when not measured): the structure kept between A and B, both pictures'
    // spread (a brightness-only change keeps rankSad small: the owner's longer bursts can be judged from these).
    double rankSad = -1, spreadBefore = -1, spreadAfter = -1;
    // For an end of a flash: the return's measures and the largest rankSad of the flash's pictures against X.
    double returnSad = -1, returnHistogram = -1, flashRankSad = -1;
};

// The last three pictures with the facts the rule needs. One per analyser (CPU) / per generator (GPU, its own ring).
class SceneFlashTracker {
public:
    explicit SceneFlashTracker(const SceneCutThresholds& cut = {}, const SceneFlashConfig& config = {}) : cut_(cut), config_(config) {}
    // One picture. cutLike: the existing test said cut-like for A -> this picture. consecutive: it directly follows the
    // previous picture given here (no picture skipped, no history break). on: the rule may turn a cut into an end of a
    // flash (off: only the ring is kept and the evidence measured, Package 18's decisions).
    SceneFlashVerdict observe(const std::vector<std::uint8_t>& sample, bool cutLike, bool consecutive, bool on) {
        SceneFlashVerdict verdict;
        verdict.cutLike = cutLike;
        Entry current;
        current.luma.set(sample);
        current.cutInto = cutLike;
        current.chain = consecutive && stored_ > 0 && ring_[0].luma.size() == current.luma.size() ? ring_[0].chain + 1 : 1;
        if (cutLike && stored_ > 0 && ring_[0].luma.size() == current.luma.size()) {
            verdict.rankSad = sceneRankSad(ring_[0].luma, current.luma);
            verdict.spreadBefore = sceneSpread(ring_[0].luma);
            verdict.spreadAfter = sceneSpread(current.luma);
        }
        if (cutLike && on) judge(current, verdict);
        if (verdict.flashEnd) ++flashEnds_;
        ring_[2] = std::move(ring_[1]);
        ring_[1] = std::move(ring_[0]);
        ring_[0] = std::move(current);
        stored_ = std::min<unsigned>(3, stored_ + 1);
        return verdict;
    }
    void reset() { for (auto& e : ring_) e = Entry{}; stored_ = 0; }
    std::uint64_t flashEnds() const { return flashEnds_; }
    const SceneCutThresholds& thresholds() const { return cut_; }
    const SceneFlashConfig& config() const { return config_; }

private:
    struct Entry { SceneLuma luma; bool cutInto = false; unsigned chain = 0; };
    // ring_[0] = A (the picture before the new one), ring_[1] = the one before A, ring_[2] = the one before that.
    void judge(const Entry& b, SceneFlashVerdict& verdict) const {
        const Entry& a = ring_[0];
        const double sadAB = sceneSad(a.luma, b.luma), histogramAB = sceneHistogramDistance(a.luma, b.luma);
        for (unsigned k = 1; k <= SceneFlashConfig::kMaxLength; ++k) {
            if (b.chain < k + 2) return;                 // rule 5: X .. B consecutive
            const Entry& x = ring_[k];
            if (!ring_[k - 1].cutInto) continue;         // rule 2: the flash began with a cut-like change
            if (x.luma.size() != b.luma.size()) continue;
            const double sadXB = sceneSad(x.luma, b.luma), histogramXB = sceneHistogramDistance(x.luma, b.luma);
            if (sceneCutLike(sadXB, histogramXB, cut_) || sadXB > config_.returnRatio * sadAB ||
                histogramXB > config_.returnRatio * histogramAB) continue;   // rule 3
            double worst = 0;
            bool keeps = true;
            for (unsigned j = 0; j < k && keeps; ++j) {   // rule 4: the flash's pictures ring_[0 .. k-1]
                const double rank = sceneRankSad(x.luma, ring_[j].luma);
                worst = std::max(worst, rank);
                keeps = rank <= config_.structureRankSad || sceneSpread(ring_[j].luma) <= config_.flatSpread;
            }
            if (!keeps) continue;
            verdict.flashEnd = true;
            verdict.length = k;
            verdict.returnSad = sadXB;
            verdict.returnHistogram = histogramXB;
            verdict.flashRankSad = worst;
            return;
        }
    }
    SceneCutThresholds cut_;
    SceneFlashConfig config_;
    std::array<Entry, 3> ring_{};
    unsigned stored_ = 0;
    std::uint64_t flashEnds_ = 0;
};

} // namespace veyra::core
