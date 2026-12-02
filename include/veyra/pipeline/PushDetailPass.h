// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Package 19 stream "motion": "Detail restore" on the GPU (rules and CPU reference: pipeline/PushDetail.h; research and
// offline results on his crops: S14_MOTION.md). Works on NVIDIA VFG's own buffers (pitch-linear 32-bit words):
//   preparePair  per pair, in the list that copies the pair's first generated frame back (EnhanceGraph::restoreDetail
//                says why there): the luma pyramid of B (PushDetailPyramid.hlsl; A's was made when it was the previous
//                pair's B and is reused while its input buffer still holds that frame, see captured) and the motion field
//                A -> B (PushDetailCoarse.hlsl, five small dispatches), used by every generated frame of the pair;
//   apply        per generated frame, in the list that copies that frame back, before the copy: the shifts that match the
//                generated frame (PushDetailFine.hlsl) and the transfer of the nearer real frame's detail layer
//                (PushDetailTransfer.hlsl) from the generator's output buffer into output(); the caller then copies
//                output() into the frame's texture in place of the generator's buffer (VfgBackend::copyOutput's source).
// The high-pass layers are not stored: the transfer blurs G, A and B in group-shared memory from one read of each (a
// stored high-pass would cost more memory traffic than the 32-bit frame it comes from, and the gate needs the same
// pixels' low-pass luma anyway). Everything stays in D3D12 state COMMON between lists; no CPU read-back, no wait.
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
    // A new real frame went into the generator's input buffer `parity` (VfgBackend::capture): a pyramid made from what
    // that buffer held before is no longer A's.
    void captured(unsigned parity);
    // a = the generator's input buffer 1 - parity, b = its input buffer `parity` or, for a pair Turn assist aligned
    // (bAligned), its aligned copy; all in COMMON. Returns false when nothing was recorded (the pair's frames then go
    // through the plain copy).
    bool preparePair(ID3D12GraphicsCommandList* list, ID3D12Resource* a, ID3D12Resource* b, unsigned parity, bool bAligned);
    uint64_t pyramidsMade() const { return pyramidsMade_; }   // pyramids computed (a pair whose A was reused makes one)
    // The generated frame `index` of `multiplier`: generated = the generator's output buffer (COMMON). plan: HUD Guard /
    // Live HUD Lock's plan texture (R8G8_UINT, the working size, in NON_PIXEL_SHADER_RESOURCE) or null. False: nothing
    // recorded (copy the generator's buffer as usual).
    bool apply(ID3D12GraphicsCommandList* list, ID3D12Resource* a, ID3D12Resource* b, ID3D12Resource* generated, unsigned index, unsigned multiplier,
               ID3D12Resource* plan);
    // The restored frame (the generator's layout), valid after apply() in the same list, in COMMON.
    ID3D12Resource* output() const { return output_.Get(); }
    bool pairReady() const { return pairReady_; }
    void pairNotOffered() { pairReady_ = false; }
    uint64_t pairs() const { return pairs_; }
    uint64_t frames() const { return frames_; }
    const PushDetailParams& params() const { return params_; }
    std::string describe() const;
    // TEST ONLY (tests/integration/PushGpuTests.cpp): preparePair records the pyramids and the field's stages up to this
    // one (-1: the pyramids only) and then ends as usual (every resource back in COMMON); below 4 the pair is not ready.
    int testStopAfter = 4;

private:
    bool makePipeline(ID3D12Device* device, const char* shader, UINT constants, UINT rootSrvs, bool tableSrv, ComPtr<ID3D12RootSignature>& root,
                      ComPtr<ID3D12PipelineState>& pso);
    ID3D12Device* device_ = nullptr;
    uint32_t width_ = 0, height_ = 0, rowPitch_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    PushDetailParams params_{};
    PushDetailGeometry geometry_{};
    ComPtr<ID3D12RootSignature> pyramidRoot_, coarseRoot_, fineRoot_, transferRoot_;
    ComPtr<ID3D12PipelineState> pyramidPso_, coarsePso_, finePso_, transferPso_;
    // Pyramids: [0] / [1] of the generator's input buffers 0 / 1 (valid while pyramidSerial_ == bufferSerial_ of that
    // buffer), [2] of the aligned copy of an assisted pair's B.
    ComPtr<ID3D12Resource> pyramids_[3], field_, output_, dummyPlan_;
    uint64_t serial_ = 0, bufferSerial_[2] = {}, pyramidSerial_[2] = {}, pyramidsMade_ = 0;
    bool makePyramid(ID3D12GraphicsCommandList* list, ID3D12Resource* source, unsigned index);
    ComPtr<ID3D12DescriptorHeap> heap_;
    ID3D12Resource* planViewOf_ = nullptr;   // the plan texture the heap's slot 0 describes (slot 1: the dummy)
    UINT increment_ = 0;
    uint32_t base16_ = 0;                    // byte offset of y16 in a pyramid buffer (y4 at 0)
    bool pairReady_ = false;
    uint64_t pairs_ = 0, frames_ = 0;
};

}  // namespace veyra::pipeline
