// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Package 19 stream "motion": "Detail restore" on the GPU (rules and CPU reference: pipeline/PushDetail.h; research and
// offline results on his crops: S14_MOTION.md). Works on NVIDIA VFG's own buffers (pitch-linear 32-bit words):
//   preparePair  per pair, in the list that copies the pair's first generated frame back (EnhanceGraph::restoreDetail
//                says why there). ONCE per real frame (B; the next pair reuses it as A while its input buffer still holds
//                that frame, see captured): its luma pyramid (PushDetailPyramid.hlsl) and its detail layer
//                (PushDetailLayer.hlsl: high-pass and low-pass luma, pixels near a protected one marked as no source):
//                B's 16-bit LP luma plane AND its two words per pixel here, from ONE blur (Package 20 stream "gpu":
//                Package 19 made the words with a second whole-picture blur in the list of the pair's first generated
//                frame that takes detail from B, the second one at 3X; wordsWithPair(false) restores that order).
//                ONCE per pair: the motion field A -> B (PushDetailCoarse.hlsl, five small dispatches), each tile's vector
//                refined at full size on the layers (PushDetailRefine.hlsl) and the pair's gate (PushDetailGate.hlsl),
//                which every generated frame of the pair reads (a region is restored in all of them or in none);
//   apply        per generated frame, in the list that copies that frame back, before the copy: the shifts that match
//                the generated frame (PushDetailFine.hlsl) and one fused pass (PushDetailTransfer.hlsl: the gate moved
//                with the picture, the check against G, the transfer of the nearer real frame's layer) from the
//                generator's output buffer into output(); the caller then copies output() into the frame's texture in
//                place of the generator's buffer (VfgBackend::copyOutput's source).
// Everything stays in D3D12 state COMMON between lists; no CPU read-back, no wait. The graph creates the pass the first
// time Detail restore is on and keeps it; while it is off nothing is recorded (EnhanceGraph::setDetailRestore).
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/pipeline/PushDetail.h"
#include <cstdint>
#include <d3d12.h>
#include <string>
#include <wrl/client.h>

namespace veyra::pipeline {

class PushDetailPass {
public:
    // rowPitch: bytes per row of the generator's buffers (VfgBackend::inputRowPitch); format R10G10B10A2 or R8G8B8A8.
    bool initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t rowPitch, const PushDetailParams& params);
    // A new real frame went into the generator's input buffer `parity` (VfgBackend::capture): what was made from what that
    // buffer held before (pyramid, layer) is no longer A's.
    void captured(unsigned parity);
    // Forget every real frame's pyramid and layer (Detail restore switched on again: the next pair makes both).
    void forget();
    // a = the generator's input buffer 1 - parity, b = its input buffer `parity` or, for a pair Turn assist aligned
    // (bAligned), its aligned copy; all in COMMON. plan: HUD Guard / Live HUD Lock's plan texture (R8G8_UINT, the working
    // size, in NON_PIXEL_SHADER_RESOURCE) or null: a real frame's layer made here takes nothing from near its pixels.
    // Returns false when nothing usable was recorded (the pair's frames then go through the plain copy).
    bool preparePair(ID3D12GraphicsCommandList* list, ID3D12Resource* a, ID3D12Resource* b, unsigned parity, bool bAligned, ID3D12Resource* plan);
    uint64_t framesMade() const { return framesMade_; }   // real frames whose pyramid and 16-bit plane were made (a pair whose A was reused makes one)
    uint64_t wordsMade() const { return wordsMade_; }     // layers whose two words per pixel were made (B's: with the pair, or as Package 19 below)
    // Package 20 stream "gpu" (restoring part VEYRA_TEST_RP_LEGACY_DETAIL_WORDS, PushLegacy.h): true (the default) makes
    // B's two words per pixel in preparePair, with its 16-bit plane from the same blur (the shader computes both from one
    // blur either way, so every word is the same); false: Package 19's order, the plane there and the words again from a
    // second blur with the pair's first generated frame that takes detail from B. Saves one whole-picture layer pass per
    // pair (in front of the second generated frame at 3X) for about 8 bytes per pixel more written before the first one.
    void wordsWithPair(bool on) { wordsWithPair_ = on; }
    bool wordsWithPair() const { return wordsWithPair_; }
    // Package 20 stream "gpu", round 2 (restoring part VEYRA_TEST_RP_LEGACY_DETAIL_FUSE, PushLegacy.h): true (the default)
    // makes the pair's field in three dispatches instead of six: the coarse search's stage 2 inside stage 3 (each group finds
    // the common motion itself), stage 4 inside the refinement (each group smooths its own tile's vector), and stage 0 (the
    // header's clearing) only when the previous pair's refinement did not clear it. Every vector, and so every output word,
    // is the same (tests: the GPU against the CPU reference, and the field word for word against the six dispatches); three
    // full UAV barriers and three nearly empty dispatches fewer in front of the first generated frame. false: Package 19.
    void fuseField(bool on) { fuseField_ = on; headerClean_ = false; }
    bool fuseField() const { return fuseField_; }
    // Package 20 stream "gpu", round 2 (restoring part VEYRA_TEST_RP_LEGACY_DETAIL_AHEAD): after a pair whose B was Turn
    // assist's aligned copy, the plain B (the generator's input buffer `parity`, the next pair's A) has no pyramid or
    // layer, so the next pair made both in front of its first generated frame (Package 19). prepareAhead makes them in a
    // list after the pair, with `plan` = the plan the next pair will read; preparePair reuses them only when its own plan
    // is that plan (else it makes A again, as Package 19), so every output word is the same. needsAhead: false when the
    // buffer's frame already has both. aheadMade / aheadDropped: made, and made but not used for that reason.
    bool needsAhead(unsigned parity) const;
    bool prepareAhead(ID3D12GraphicsCommandList* list, ID3D12Resource* b, unsigned parity, ID3D12Resource* plan);
    uint64_t aheadMade() const { return aheadMade_; }
    uint64_t aheadDropped() const { return aheadDropped_; }
    // TEST ONLY: the field buffer (header, vectors, smoothed vectors, shifts; PushDetailCoarse.hlsl), in COMMON between lists.
    ID3D12Resource* testField() const { return field_.Get(); }
    // Package 20 stream "gpu": the aligned frame's pyramid and layer (slot 2, made the first time Turn assist aligns a pair)
    // made now instead, so that no buffer is created in the middle of play (EnhanceGraph makes the pass beside the engine).
    // False when they could not be made: as when that fails at the first aligned pair, an aligned pair then goes through the
    // plain copy (ensureSlot does not try again with this pass).
    bool prepareAligned() { return ensureSlot(2, true); }
    // Package 20 round 3 (review 1 D3): the same for a pass that already runs when Turn assist is switched on: the buffers
    // made on another thread (makeAlignedSlot reads only what initialize fixed), taken on the engine thread
    // (adoptAlignedSlot: false when they were not made; the first aligned pair then makes them, as before).
    struct AlignedSlot { ComPtr<ID3D12Resource> pyramid, layer; };
    bool hasAlignedSlot() const { return pyramids_[2] && layers_[2]; }
    AlignedSlot makeAlignedSlot() const;
    bool adoptAlignedSlot(AlignedSlot&& slot);
    // The generated frame `index` of `multiplier`: generated = the generator's output buffer (COMMON). plan as above (no
    // detail goes into a protected pixel). False: nothing recorded (copy the generator's buffer as usual).
    bool apply(ID3D12GraphicsCommandList* list, ID3D12Resource* a, ID3D12Resource* b, ID3D12Resource* generated, unsigned index, unsigned multiplier,
               ID3D12Resource* plan);
    // The restored frame (the generator's layout), valid after apply() in the same list, in COMMON.
    ID3D12Resource* output() const { return output_.Get(); }
    bool pairReady() const { return pairReady_; }
    void pairNotOffered() { pairReady_ = false; }
    uint64_t pairs() const { return pairs_; }
    uint64_t frames() const { return frames_; }
    uint64_t memoryBytes() const { return memoryBytes_; }
    const PushDetailParams& params() const { return params_; }
    std::string describe() const;
    // TEST ONLY (tests/integration/PushGpuTests.cpp): preparePair records the real frames' pyramids and layers and then
    // the pair's stages up to this one (-1: none; 0..4 the field, 5 the refinement, 6 the gate) and ends as usual (every
    // resource back in COMMON); below 6 the pair is not ready. With fuseField, stage 2 runs with 3 and stage 4 with 5.
    static constexpr int kLastStage = 6;
    int testStopAfter = kLastStage;

private:
    bool makePipeline(ID3D12Device* device, const char* shader, UINT constants, UINT rootSrvs, bool tableSrv, ComPtr<ID3D12RootSignature>& root,
                      ComPtr<ID3D12PipelineState>& pso);
    void makePyramid(ID3D12GraphicsCommandList* list, ID3D12Resource* source, unsigned slot);
    void makeLayer(ID3D12GraphicsCommandList* list, ID3D12Resource* source, unsigned slot, ID3D12Resource* plan, uint32_t parts);
    bool ensureSlot(unsigned slot, bool ahead = false);
    void bindPlan(ID3D12GraphicsCommandList* list, UINT rootIndex, ID3D12Resource* plan);
    ID3D12Device* device_ = nullptr;
    uint32_t width_ = 0, height_ = 0, rowPitch_ = 0, gateStride_ = 0, lumaBase_ = 0, lumaStride_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    PushDetailParams params_{};
    PushDetailGeometry geometry_{};
    ComPtr<ID3D12RootSignature> pyramidRoot_, layerRoot_, coarseRoot_, refineRoot_, gateRoot_, fineRoot_, transferRoot_;
    ComPtr<ID3D12PipelineState> pyramidPso_, layerPso_, coarsePso_, refinePso_, gatePso_, finePso_, transferPso_;
    // Per real frame: [0] / [1] of the generator's input buffers 0 / 1 (valid while madeSerial_ == bufferSerial_ of that
    // buffer), [2] of the aligned copy of an assisted pair's B (made the first time Turn assist aligns a pair).
    ComPtr<ID3D12Resource> pyramids_[3], layers_[3], field_, gate_, output_, dummyPlan_;
    uint64_t serial_ = 0, bufferSerial_[2] = {}, madeSerial_[2] = {}, hpSerial_[2] = {}, framesMade_ = 0, wordsMade_ = 0;
    bool bWordsReady_ = false;               // this pair's B has its two words (made by preparePair, or by apply in Package 19's order)
    bool wordsWithPair_ = true;              // see wordsWithPair()
    bool fuseField_ = true;                  // see fuseField()
    bool headerClean_ = false;               // the field's header was cleared by the last recorded refinement (fuseField)
    uint64_t aheadSerial_[2] = {};           // prepareAhead: the buffer's frame (bufferSerial_) it made the layer of, and with which plan
    ID3D12Resource* aheadPlan_[2] = {};
    uint64_t aheadMade_ = 0, aheadDropped_ = 0;
    ID3D12Resource* pairPlan_ = nullptr;     // the plan B's plane was made with (its words use the same)
    uint64_t pyramidBytes_ = 0, layerBytes_ = 0, memoryBytes_ = 0;
    bool slotFailed_[3] = {};
    unsigned pairA_ = 0, pairB_ = 1;         // the slots of the prepared pair
    ComPtr<ID3D12DescriptorHeap> heap_;
    ID3D12Resource* planViewOf_ = nullptr;   // the plan texture the heap's slot 0 describes (slot 1: the dummy)
    UINT increment_ = 0;
    uint32_t base16_ = 0;                    // byte offset of y16 in a pyramid buffer (y4 at 0)
    bool pairReady_ = false;
    uint64_t pairs_ = 0, frames_ = 0;
};

}  // namespace veyra::pipeline
