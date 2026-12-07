#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// The aim refill on the GPU (stream "s14-xhair", 2 Dec 2026; rules and CPU reference: pipeline/PushHudAim.h): a better
// fill of what HUD Guard's pre-clean rebuilt in the 128 x 128 px aim window and of the mark pixels around it (its white
// core, a ring, a black outline, an anti-aliased edge), so that B's input to the generator holds none of them. Proven
// on synthetic replicas only (unit tests and WARP: no crosshair pixel in B's input, in steady pairs and after an
// unseeded A); A's input is refilled only when A's own pair ran the refill, so after a turn from rest A's remnant still
// reaches the generator (simulated on the owner's crops: copies 21 -> 0 in steady pairs, 21 -> 11 with A's recorded
// input). HUD Guard's rules and the soft-edge rule are not changed. OFF BY DEFAULT in Package 19 (re-check 1 N1): created
// only with the test line VEYRA_TEST_RP_HUD_REFILL=1 (pushHudAimEnabled, EnhanceGraph::initHudLock). Runs with HUD Guard's fast path, in a pair whose input HUD Guard pre-cleaned, on R10G10B10A2 (HDR10)
// and R8G8B8A8 (SDR) frames. VEYRA_TEST_RP_LEGACY_HUD_REFILL = 1 (or PACKAGE18 = 1, or an older master) restores
// Package 18: nothing of it is created.
//
// Where its passes sit (EnhanceGraph):
//   base list, HUD block, right after HUD Guard's sparse pre-clean, before the evidence copies and VFG's input copy:
//     find()     the record zeroed (a copy), the seed and the window's bit planes (64 groups), B's coarse image (192 x 192
//                coarse px), and only with a seed the coarse search (206 groups, 8 threads per candidate) and the
//                full-resolution candidates (51 groups: 49 candidates, the unmoved one, the unique-minimum test)
//                                                                                              -> [hud-guard] aimFindMs
//     fill()     only with a seed: the trust test and the region's core, the region, the local check of d, B's refill
//                in the generator's input copy (4 passes of 64 groups, one pixel per thread) -> aimFillMs
//   composeHud, per generated frame, BEFORE Live HUD Lock's and HUD Guard's composes:
//     restore()  the region's pixels where A and B agree (64 groups)                         -> aimRestore1/2/3Ms
//   learnHud (after the generated frames): record()  the 256-byte record for the counters and the evidence flags.
// Only find, fill and restore 1 are in front of the first generated frame (criticalPathMs). No pass has a thread walk
// the whole window (the first version's single-group fill was the latency risk named in the stream's report): the
// per-pixel passes keep the window's bit planes in a buffer and in groupshared memory, one pixel per thread.
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/pipeline/PushHudAim.h"
#include <array>
#include <cstdint>
#include <string>

namespace veyra::pipeline {

class PushHudAimPass {
public:
    static constexpr UINT kConstants = 16;
    static constexpr unsigned kMaxGenerated = 32;
    enum Source : unsigned { Video = 0, Private = 1, kSources = 2 };   // where B is read from (as PushHudFast::Source)
    static bool formatSupported(DXGI_FORMAT format) { return format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM; }
    static constexpr uint32_t kMinSide = 192;   // the full-resolution annulus (72 px) and its candidates around the centre
    bool initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format);
    struct Views {
        ID3D12Resource* real[2]{};      // the private copies of the real frames, by parity (A always)
        ID3D12Resource* video[2]{};     // the graph's own real-frame textures, by parity
        ID3D12Resource* cleaned = nullptr;   // the generator's input copy of B (HUD Guard's cleaned texture)
        ID3D12Resource* plan = nullptr;      // HUD Guard's plan (PushHudFast::planTexture(), R8G8_UINT)
        ID3D12Resource* const* generated = nullptr;
        unsigned generatedCount = 0;
    };
    void createViews(ID3D12Device* device, DescriptorStager& stager, const Views& views);
    bool ready() const { return viewsReady_; }
    // Once per real frame (whether the passes run or not): numbers the frames, so a gap ends what the next pair may read.
    void beginFrame() { ++frame_; pairReady_ = found_ = recorded_ = false; }
    uint32_t frameNumber() const { return frame_; }
    // Base list, after HUD Guard's pre-clean of this pair. reset: no A of the same shot (no motion is searched).
    bool find(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source, bool reset);
    bool fill(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source);
    bool pairReady() const { return pairReady_; }
    // Generated slot `slot` at time t (= index / multiplier) of the pair real[1 - parity] -> B.
    bool restore(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned slot, unsigned parity, Source source, float t, unsigned index);
    // learnHud's list: the record of this frame into a read-back slot (none free: not counted).
    bool record(ID3D12GraphicsCommandList* list, StateTracker& tracker);
    void submittedRecord(uint64_t fence);
    // Every finished record, in order (no wait): the counters and the per-frame results.
    void collect(uint64_t completedFence);
    struct Result {
        uint32_t frame = 0;
        bool seed = false, trusted = false, checkFailed = false;   // checkFailed: the local check around the region refused d
        bool coreLost = false;   // the mark's core did not agree across the pair: nothing refilled or restored (review 1 S3)
        bool ambiguous = false;  // the motion search's minimum was not unique (periodic or flat surround): d not trusted (S5)
        int dx = 0, dy = 0;
        uint32_t seedPx = 0, regionPx = 0, filled = 0, moved = 0, restored = 0;
    };
    bool result(uint32_t frame, Result& out) const;
    struct Window { uint32_t frames = 0, seeded = 0, trusted = 0, ambiguous = 0, checkFailed = 0, coreLost = 0; uint64_t seedPx = 0, regionPx = 0, filled = 0, moved = 0, restored = 0; };
    Window take() { const Window w = counters_; counters_ = {}; return w; }
    // " aimFrames=.. aimSeeded=.. aimTrusted=.. aimAmbiguous=.. aimCheckFailed=.. aimCoreLost=.. aimSeedPx=.. aimRegionPx=.. aimFilledPx=..
    // aimMovedPx=.. aimRestoredPx=.."
    static std::string describe(const Window& w);

private:
    static constexpr unsigned kRecordSlots = 4;
    // The record (64 words: PushHudAim.hlsli S_* and the split passes' W_* words), the coarse groups' best (206 x 20
    // bytes) and every coarse candidate's cost (6561 words at AIM_COSTS = 5120 bytes: the unique-minimum test), the
    // candidates (51 x 20 bytes, then each candidate's mean difference at AIM_FINE_MEANS = 1280 bytes: the level the join
    // test takes out), the window's nine bit planes (PL_*, 512 words each).
    static constexpr UINT kStateBytes = 256, kSearchBytes = 256 * 20 + 6592 * 4, kFineBytes = 64 * 20 + 64 * 4, kPlanesBytes = 9 * 512 * 4;
    static constexpr UINT kSearchGroups = (kPushHudAimCoarseSide * kPushHudAimCoarseSide + 31) / 32, kPixelGroups = 64;
    // Descriptor sets: seed { t0 B, t1 cleaned, t2 plan, t3 region[1 - p], t4 A, u0 region[p], u1 state, u2 planes } per
    // (parity, source); coarse { t0 B, u0 coarse[p] } per (parity, source); search { t0 coarse A, t1 coarse B, u0 state,
    // u1 search } per parity; fine { t0 A, t1 B, t2 coarse A, t3 coarse B, u0 state, u1 search, u2 fine } per (parity,
    // source); core { t0 A, t1 B, u0 state, u1 planes, u2 fine }, region { t0 A, t1 B, t2 window[1 - p], u0 region[p],
    // u1 state, u2 planes }, check { t0 A, t1 B, t2 window[1 - p], u0 state, u1 planes }, fill { t0 A, t1 B, t2 window[1 - p],
    // u0 region[p], u1 cleaned, u2 state, u3 planes } per (parity, source); restore { t0 A, t1 B, t2 region[1 - p], t3
    // region[p], u0 generated, u1 state } per (slot, parity, source).
    static constexpr UINT kSeedStride = 8, kCoarseStride = 2, kSearchStride = 4, kFineStride = 7, kCoreStride = 5, kRegionStride = 6,
                          kCheckStride = 5, kFillStride = 7, kRestoreStride = 6;
    void constants(float* c, unsigned parity, uint32_t flags, float t, unsigned index) const;
    ID3D12Resource* bOf(unsigned parity, Source source) const { return source == Private ? views_.real[parity] : views_.video[parity]; }

    bool ready_ = false, viewsReady_ = false;
    uint32_t width_ = 0, height_ = 0, winX_ = 0, winY_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    bool tenBit_ = false;
    Views views_{};
    std::array<ID3D12Resource*, kMaxGenerated> generated_{};
    unsigned generatedCount_ = 0;
    ComputePass seed_pass_, coarse_pass_, search_pass_, fine_pass_, core_pass_, region_pass_, check_pass_, fill_pass_, restore_pass_;
    // window_: the generator's input of each slot in the aim window, kept after the refill (the next pair's fill takes A's
    // samples from it: the scenery it moves is the scenery the generator holds for A). zeros_: an upload buffer of zeros,
    // copied over the record before the seed pass (its groups add to it).
    ComPtr<ID3D12Resource> region_[2], coarse_[2], window_[2], state_, search_, fine_, planes_, zeros_, readback_;
    uint32_t frame_ = 0, flagsNow_ = 0;
    std::array<uint32_t, 2> coarseFrame_{}, regionFrame_{}, windowFrame_{};
    bool found_ = false, pairReady_ = false, recorded_ = false;
    unsigned nextSlot_ = 0, pendingSlot_ = kRecordSlots;
    std::array<uint64_t, kRecordSlots> slotFence_{};
    std::array<uint32_t, kRecordSlots> slotFrame_{};
    std::array<bool, kRecordSlots> slotBusy_{};
    std::array<Result, 8> results_{};
    Window counters_{};
};

}  // namespace veyra::pipeline
