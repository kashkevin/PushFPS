#pragma once

// Scene/Cadence analyzer  detects hard cuts, flash frames, duplicate frames,
// and cadence changes using histogram + SAD + PTS sequence analysis.
// Feeds ResetCoordinator with the appropriate ResetReason.
#include <cstdint>
#include <array>
#include <vector>

#include "veyra/core/ResetCoordinator.h"
#include "veyra/core/SceneFlash.h"

namespace veyra::core {

struct SceneAnalysisResult {
    bool isSceneCut = false;       // reset candidate; also includes abrupt exposure transitions
    bool isFlash = false;          // bright flash (not a cut)
    bool isDuplicate = false;      // duplicate of previous frame
    bool isCadenceBreak = false;   // PTS irregularity
    double histogramDistance = 0.0; // Chi-square or L1 distance
    double sadScore = 0.0;        // Sum of Absolute Differences (normalized)
    double ptsDeltaUs = 0.0;      // PTS difference from previous frame
    uint64_t frameId = 0;
    // Stream "s14-present" (T8, core/SceneFlash.h), only with the luma sample given: a cut-like change that is the end of a
    // flash of flashLength (1-2) pictures (isSceneCut is then false), and the evidence measured for every cut-like change
    // (-1 when not measured).
    bool isFlashEnd = false;
    unsigned flashLength = 0;
    double rankSad = -1, spreadBefore = -1, spreadAfter = -1;
    double returnSad = -1, returnHistogram = -1, flashRankSad = -1;
};

class SceneCadenceAnalyzer {
public:
    // Configure thresholds.
    struct Config {
        double sceneCutHistogramThreshold = 0.5;  // L1 distance for hard cut
        double sceneCutSadThreshold = 0.3;        // normalized SAD for hard cut
        // Similar average brightness does not imply temporal continuity. Require
        // nearly disjoint histograms before accepting the lower SAD threshold.
        double replacementHistogramThreshold = 0.9;
        double replacementSadThreshold = 0.08;
        double flashHistogramThreshold = 0.1;     // flash: high SAD, low hist distance
        double flashSadThreshold = 0.5;           // flash: SAD above this
        double duplicateSadThreshold = 0.001;     // near-zero SAD = duplicate
        double duplicatePtsWindowUs = 1000;       // PTS delta < 1ms = duplicate
        double cadenceBreakPtsJitterUs = 5000;    // PTS jitter beyond this = break
    };

    // Two constructors instead of a "= {}" default argument: g++ rejects a nested class's default member initializers
    // in a default argument of the enclosing class (the analyser's tests also build with g++ on Linux since Package 19).
    SceneCadenceAnalyzer() : SceneCadenceAnalyzer(Config{}) {}
    explicit SceneCadenceAnalyzer(const Config& config)
        : config_(config), flash_(SceneCutThresholds{config.sceneCutSadThreshold, config.sceneCutHistogramThreshold,
                                                     config.replacementSadThreshold, config.replacementHistogramThreshold,
                                                     config.flashSadThreshold, config.flashHistogramThreshold}) {}

    // Analyze one frame against the previous frame's histogram and SAD.
    // `histogram` is a 256-bin luma histogram (normalized to [0,1]).
    // `sad` is the normalized SAD score in [0,1].
    // `ptsUs` is this frame's PTS.
    // `sourceStep` is how many source frames advanced since the previous
    // analysed frame (>1 when the player skipped or the capture mailbox
    // dropped frames). The cadence check uses the per-source-frame interval,
    // so a gap the player created itself is not reported as a source break.
    // `luma` (stream "s14-present"): the 64 x 36 luma sample the histogram
    // and SAD came from; with it the analyzer keeps the last pictures for the
    // flash rule (core/SceneFlash.h) and measures its evidence.
    SceneAnalysisResult analyze(uint64_t frameId,
                                const std::vector<double>& histogram,
                                double sad,
                                uint64_t ptsUs,
                                uint64_t sourceStep = 1,
                                const std::vector<uint8_t>* luma = nullptr);

    // Reset baseline (called on seek/source switch/etc).
    void reset() { hasBaseline_ = false; prevHistogram_.clear(); cadenceCount_ = cadencePosition_ = 0; flash_.reset(); }
    // The flash rule may turn a cut-like change into the end of a flash (off by default: Package 18's decisions; the
    // pictures are kept either way, so switching it on judges the next change at once).
    void setFlashRule(bool on) { flashRule_ = on; }
    uint64_t flashEndCount() const { return flashEndCount_; }

    const SceneAnalysisResult& lastResult() const { return lastResult_; }
    uint64_t sceneCutCount() const { return sceneCutCount_; }
    uint64_t flashCount() const { return flashCount_; }
    uint64_t duplicateCount() const { return duplicateCount_; }

private:
    Config config_;
    bool hasBaseline_ = false;
    std::vector<double> prevHistogram_;
    uint64_t prevPtsUs_ = 0;
    uint64_t sceneCutCount_ = 0;
    uint64_t flashCount_ = 0;
    uint64_t duplicateCount_ = 0;
    SceneAnalysisResult lastResult_;
    // A single short driver timestamp must not establish the next frame's
    // expected cadence. Fixed storage, no buffering or source retiming.
    std::array<double, 5> cadenceIntervals_{};
    unsigned cadenceCount_ = 0, cadencePosition_ = 0;
    SceneFlashTracker flash_;
    bool flashRule_ = false;
    uint64_t flashEndCount_ = 0;

    double histogramDistance(const std::vector<double>& a, const std::vector<double>& b) const;
};

} // namespace veyra::core
