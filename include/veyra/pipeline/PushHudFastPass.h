#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Live HUD Lock + HUD Guard, the fast path (stream "s13-hud", 30 Nov 2026; research S13_HUD.md).
//
// Measured on the owner's card (Package 17 log): the lock and the guard put about 2.7 ms of GPU work in front of the
// first generated frame of every pair - a whole-picture copy, three whole-picture learning passes, a whole-picture
// pre-clean whose cost grows with the protected area, the lock's learning pass, and per generated frame a
// whole-picture pass, a whole-picture copy back and another whole-picture pass - and the schedule adds their spread.
//
// The fast path keeps the rules and moves the work:
//   1. Learning (the private copy of the real frame, PushHudLock::update, PushHudGuardPass::update) is recorded in a
//      list of its own AFTER the pair's generated frames. Nothing shown waits for it.
//   2. That list ends with the plan (PushHudPlan.hlsl): per pixel what the NEXT pair's passes do (HUD Guard's bits,
//      the lock's weight), and the list of 16 x 16 tiles that hold anything at all.
//   3. In front of the generated frames only sparse passes remain, one thread group per listed tile
//      (ExecuteIndirect): the pre-clean (after one copy of the real frame into the generator's input copy) and, per
//      generated frame, the lock's and the guard's compose, which read and write the frame in place. The pre-clean,
//      the pass whose cost grew with the protected area, has a budget of cleaned pixels (PushHudGuard.h
//      kPushHudGuardCleanBudget; a rule of the plan, decided from the plan's own count: no list is ever cut): above
//      it only the centre square is pre-cleaned. The composes visit every listed tile (at worst every tile of the
//      picture once, one plan load per pixel).
//   4. The plan is one real frame old. So every pixel is checked against the pair at hand before it is used: the lock
//      writes a pixel only if it did not change between A and B (its own threshold), the guard only if it holds still
//      (PushHudGuard.h composesPrior / cleansPrior). A HUD element that appears, disappears or moves, or a cut, can
//      therefore never leave an old patch in a generated frame; protection of a new element starts one real frame later.
// Package 17's order (EnhanceGraph: VEYRA_TEST_RP_LEGACY_HUD_FAST or _PACKAGE17 = 1) stays in the code unchanged.
//
// PushHudTimer: GPU timestamps per pass, for the lock and the guard separately, in both orders; `critical` marks the
// passes the first generated frame waits for (their sum is criticalPathMs in the [hud-guard] line).
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/pipeline/PushHudGuard.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

namespace veyra::pipeline {

class PushHudTimer {
public:
    enum Pass : unsigned {
        Copy,            // the private copy of the real frame
        GuardMask,       // HUD Guard's learning: change, state, mask
        GuardClean,      // the pre-clean of the generator's input (fast path: its copy included)
        LockUpdate,      // Live HUD Lock's learning
        Plan,            // fast path: the plan and the tile lists
        Compose1, Compose2, Compose3,                  // Live HUD Lock's compose on generated frame 1, 2, 3 (either order)
        GuardCompose1, GuardCompose2, GuardCompose3,   // HUD Guard's compose on generated frame 1, 2, 3 (either order)
        GuardVote,       // fast path, the soft-edge rule: the mark test of the pair, once, over the mark window
        // Evidence crops (PushEvidence.h), only in the one pair of a try: the copies of the real frame and of the generator's
        // input, and on generated frame 1 the copies before and after the composes (review 1 SHOULD 3 a).
        EvidenceReal, EvidenceRaw1, EvidenceShown1,
        // Stream "s14-xhair" (PushHudAimPass.h): the aim refill's find (seed, coarse image, search, candidates) and fill in
        // the real frame's list, its restore on generated frame 1, 2, 3, the copy of its record.
        AimFind, AimFill, AimRestore1, AimRestore2, AimRestore3, AimRecord,
        kPasses
    };
    static const char* name(unsigned pass);
    static Pass compose(unsigned generatedIndex, bool guardOwn) {   // generatedIndex 1..; beyond 3: counted with 3
        const unsigned i = generatedIndex < 1 ? 0u : generatedIndex > 3 ? 2u : generatedIndex - 1u;
        return Pass(unsigned(guardOwn ? GuardCompose1 : Compose1) + i);
    }
    static Pass aimRestore(unsigned generatedIndex) {
        const unsigned i = generatedIndex < 1 ? 0u : generatedIndex > 3 ? 2u : generatedIndex - 1u;
        return Pass(unsigned(AimRestore1) + i);
    }
    bool initialize(ID3D12Device* device, ID3D12CommandQueue* queue);
    // Lets go of the query heap and the read-back buffer (a graph without the lock, shutdown).
    void release() { heap_.Reset(); readback_.Reset(); slots_ = {}; active_ = -1; awaiting_ = -1; window_ = {}; frequency_ = 0; }
    // A new real frame, at the HUD stage of its own list. The frame before has had all its lists submitted by now: its
    // timestamps are resolved in THIS list (so no list is added for them, in either order), then a free slot is taken
    // for the new frame (none free: it is not timed).
    void frame(ID3D12GraphicsCommandList* list);
    // critical: the first generated frame waits for this pass (recorded in the real frame's list or in generated frame 1's).
    void mark(ID3D12GraphicsCommandList* list, Pass pass, bool end, bool critical = false);
    // The fence that completes the list frame() was called for.
    void submitted(uint64_t fence);
    struct Window {
        std::array<double, kPasses> sum{}, max{};
        std::array<uint32_t, kPasses> samples{};
        double criticalSum = 0, criticalMax = 0;
        uint32_t frames = 0;
    };
    // Reads every finished frame (no wait) into the window.
    void collect(uint64_t completedFence);
    Window take() { const Window w = window_; window_ = {}; return w; }
    // "copyMs=mean/max ... criticalPathMs=mean/max frames=n" (passes without a sample are left out).
    static std::string describe(const Window& w);

private:
    static constexpr unsigned kSlots = 4;
    struct Slot { uint32_t begun = 0, ended = 0, critical = 0; uint64_t fence = 0; bool recording = false; };
    int awaiting_ = -1;   // resolved in the list being recorded; its fence comes with submitted()
    ComPtr<ID3D12QueryHeap> heap_;
    ComPtr<ID3D12Resource> readback_;
    std::array<Slot, kSlots> slots_{};
    uint64_t frequency_ = 0;
    int active_ = -1;
    Window window_{};
};

class PushHudFast {
public:
    static constexpr UINT kConstants = 16;
    static constexpr unsigned kMaxGenerated = 32;
    // Where a pass reads the pair's second real frame B from.
    enum Source : unsigned { Video = 0, Private = 1, Held = 2, kSources = 3 };
    // The generated frame is read and written in place: needs typed loads of its format (every current card; checked).
    static bool supported(ID3D12Device* device, DXGI_FORMAT format);
    static uint64_t textureBytes(uint32_t width, uint32_t height) { return uint64_t(width) * height * 2u; }
    // guardParams: PushHudGuardPass::params() (as used for the output mode) or the defaults when there is no guard.
    bool initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, unsigned outputMode, const PushHudGuardParams& guardParams);
    struct Views {
        ID3D12Resource* lockState = nullptr;                                             // PushHudLock::state()
        ID3D12Resource* guardMask = nullptr, * guardState = nullptr, * guardAcc = nullptr;   // PushHudGuardPass (null: no guard)
        uint32_t winX = 0, winY = 0, winW = 0, winH = 0;                                 // the mark window (guardAcc's size)
        ID3D12Resource* real[2]{};        // the private copies of the real frames, by parity (A is always read from these)
        ID3D12Resource* video[2]{};       // the graph's own real-frame textures, by parity
        ID3D12Resource* held = nullptr;   // PushHudLock::predictedHeld() (may be null)
        ID3D12Resource* cleaned = nullptr;   // PushHudGuardPass::cleaned() (may be null: no pre-clean)
        ID3D12Resource* const* generated = nullptr;
        unsigned generatedCount = 0;
    };
    void createViews(ID3D12Device* device, DescriptorStager& stager, const Views& views);
    // After the lock's and the guard's update of a real frame: the plan and the tile lists of the next pair.
    bool plan(ID3D12GraphicsCommandList* list, StateTracker& tracker, bool guardOn);
    // The soft-edge rule's mark test of the pair real[1 - parity] -> B, once, before clean() and apply() of that pair
    // (nothing while the rule is off or no plan exists). B from `source` (Video or Private).
    bool vote(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source);
    bool planned() const { return planned_; }
    // The mark rule on or off, live (PushHudGuardParams::mark; preference pushHudGuardMark).
    // Review 2 NEW MUST 1: switched off while a plan with the mark's zone is in force, the next pair still votes and its
    // guard compose still restores the zone (flags 8 | 32), without rebuilding it in B: A's input had it rebuilt.
    void setMark(bool on) { restoreNext_ = !on && params_.mark && planned_; params_.mark = on; }
    bool restoresZone() const { return restoreNext_ || restorePair_; }
    // The generator's input of B: a copy of B (from `source`) with every pixel rebuilt whose element is still there in
    // the pair real[1 - parity] -> B. Left in COMMON in views.cleaned.
    bool clean(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source);
    // Generated slot `slot` at time t of the pair real[1 - parity] -> B (from `source`), one part at a time (each its
    // own tile list and dispatch, so each has its own GPU time): Lock = Live HUD Lock's pixels, Guard = HUD Guard's.
    // Held: a predicted frame (the lock's pixels from B, t = 1). cleanedPair: views.cleaned is this pair's generator input.
    enum class Part { Lock, Guard };
    bool apply(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned slot, unsigned parity, float t, Source source, Part part, bool cleanedPair);
    // The pre-clean's budget of cleaned pixels and the centre square kept beyond it (defaults: kPushHudGuardCleanBudget / CentreTiles).
    void setGuardBudget(uint32_t cleanedPixels, uint32_t centreTiles) { budget_ = cleanedPixels; centreTiles_ = centreTiles; }
    uint32_t centreTiles() const { return centreTiles_; }
    uint32_t guardBudget() const { return budget_; }
    void submitted(uint64_t fence);
    // The newest finished tile counts (no wait).
    void collect(uint64_t completedFence);
    // The newest finished plan: tiles with locked pixels (the lock's compose), tiles kept for the pre-clean, tiles with
    // anything for the guard to compose, the cleaned pixels (what the budget is compared with), the tiles with anything
    // to rebuild before the budget, whether the plan was restricted to the centre square, and the tiles that hold a
    // pixel of the mark's zone (the soft-edge rule).
    uint32_t lockTiles() const { return lockTiles_; }
    uint32_t cleanTiles() const { return cleanTiles_; }
    uint32_t guardTiles() const { return guardTiles_; }
    uint32_t cleanWanted() const { return cleanWanted_; }
    uint32_t cleanTilesAll() const { return cleanTilesAll_; }
    bool restricted() const { return restricted_; }
    uint32_t zoneTiles() const { return zoneTiles_; }
    uint64_t plans() const { return plans_; }   // plans whose counts were read
    uint32_t tiles() const { return tilesX_ * tilesY_; }
    ID3D12Resource* planTexture() const { return plan_.Get(); }
    uint64_t applies() const { return applies_; }
    uint64_t votes() const { return votes_; }
    uint64_t cleans() const { return cleans_; }

private:
    // The soft-edge rule's vote is read only while the rule is on AND a vote of the pair at hand was recorded: a plan
    // made while the rule was on keeps its zone bits after the rule is switched on / off, the vote texture does not follow.
    bool markReady() const { return params_.mark && votedPair_; }
    uint32_t windowXY() const { return views_.winX | (views_.winY << 16); }
    uint32_t windowWH() const { return std::min(views_.winW, voteW_) | (std::min(views_.winH, voteH_) << 16); }
    uint32_t width_ = 0, height_ = 0, tilesX_ = 0, tilesY_ = 0;
    unsigned outputMode_ = 0, generatedCount_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    PushHudGuardParams params_{};
    Views views_{};
    std::array<ID3D12Resource*, kMaxGenerated> generated_{};
    ComputePass plan_pass_, args_pass_, list_pass_, vote_pass_, apply_pass_, clean_pass_;
    ComPtr<ID3D12CommandSignature> signature_;
    ComPtr<ID3D12Resource> plan_, lockList_, cleanList_, guardList_, tileFlags_, vote_, args_, readback_, dummyMask_, dummyWord_;
    uint32_t voteW_ = 1, voteH_ = 1;
    uint32_t budget_ = kPushHudGuardCleanBudget, centreTiles_ = kPushHudGuardCentreTiles;
    bool hasGuard_ = false, planned_ = false, votedPair_ = false, restoreNext_ = false, restorePair_ = false;
    uint64_t votes_ = 0;
    static constexpr unsigned kReadbackSlots = 4;
    std::array<uint64_t, kReadbackSlots> slotFence_{};
    unsigned nextSlot_ = 0, pendingSlot_ = kReadbackSlots;
    uint64_t newestReadFence_ = 0, applies_ = 0, cleans_ = 0, plans_ = 0;
    uint32_t lockTiles_ = 0, cleanTiles_ = 0, guardTiles_ = 0, cleanWanted_ = 0, cleanTilesAll_ = 0, zoneTiles_ = 0;
    bool restricted_ = false;
};

}  // namespace veyra::pipeline
