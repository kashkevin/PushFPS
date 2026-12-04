#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// "Turn assist" on the GPU (stream "s13-turn"; rules and CPU reference: pipeline/PushTurnAssist.h; research and limits:
// S13_TURN.md). Around NVIDIA's video frame generation only (VfgBackend), opt-in, off by default.
//   prepare (each offered pair, the real frame's base list, right after VfgBackend::capture): the estimate of the
//           dominant shift d between the pair's input buffers A and B (4 small dispatches, results in a buffer, NO
//           read-back on the path) and the aligned copy B' of B the generator reads as its second input.
//   write   (each generated frame; VfgBackend::copyOutput calls it right AFTER its plain copy): the generator's output
//           put back by the frame's share of d into the frame's texture, the entered strip from B. Its dispatch is
//           predicated on the pair's "assisted" word in the buffer: for a pair that is not assisted the GPU skips it and
//           the frame is the plain copy, exactly as without the assist.
// For a pair that is not assisted B' is a plain buffer copy of B (the GPU skips the aligned pass by the same predicate).
// Nothing here waits; the header of each pair is copied to a read-back ring and read some frames later for the
// [turn-assist] line (one per 10 s).
// Cost on the path to the first generated frame, every pair while the switch is on: the estimate + one buffer copy of
// B in the base list (shown in gpu_vfgCapture, the stage that holds them). An ASSISTED pair instead of that copy: one
// compute pass over the picture (B'), and one more per generated frame after its copy (inside gpu_fg1 / gpu_fg2). What that is in milliseconds on a real card is
// not known until it runs on one (on WARP the pass costs about 10 ms a frame at 640 x 360: e2e-quick 46521986746).
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/pipeline/PushTurnAssist.h"
#include "veyra/pipeline/VfgBackend.h"
#include <array>
#include <cstdint>
#include <string>
#include <utility>

namespace veyra::pipeline {

class PushTurnAssistPass final : public VfgOutputWriter {
public:
    static constexpr unsigned kMaxGenerated = 32;
    // rowPitch: bytes per row of the generator's buffers (VfgBackend::inputRowPitch).
    bool initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t rowPitch, PushTurnParams rules = {});
    // The generated-frame textures by VfgBackend output slot (UAV-capable, the working format).
    void createViews(ID3D12Device* device, ID3D12Resource* const* generated, unsigned generatedCount);
    // Review 1 M1: true when every write() of a prepared pair can be recorded: the put-back pipeline exists and every one
    // of `textures` (the generated-frame textures by output slot) has its view. The graph offers a pair only then, so a
    // pair is assisted in its input AND its put-back, or in neither.
    bool covers(ID3D12Resource* const* textures, unsigned count) const;
    // previous / current: the pair's input buffers A and B (in COMMON, B already written in this list); aligned: the
    // buffer the generator reads as its second input (in COMMON). comparePrevious false: the pair has no valid A.
    // Refuses (records nothing) unless the put-back can be recorded (views created, pipeline present).
    bool prepare(ID3D12GraphicsCommandList* list, unsigned parity, ID3D12Resource* previous, ID3D12Resource* current, ID3D12Resource* aligned,
                 bool comparePrevious);
    // The generated frame the next write() is for.
    void setFrame(unsigned index, unsigned multiplier) { index_ = index; multiplier_ = multiplier; }
    // Package 19 T7: true when write() for this output slot can be recorded now (the conditions write() checks, after
    // this pair's prepare()). The graph asks before the pair's first generator run and generates the pair without
    // Turn assist when any of its slots cannot be written.
    bool canWrite(unsigned slot) const;
    // VfgOutputWriter: texture in COPY_DEST (left so) and already holding the plain copy; generated / current readable
    // as shader resources. Leaves the list without predication. A refusal is logged once and counted (refused());
    // VfgBackend::copyOutput then returns false and the graph shows the real frame B for that frame (Package 19 T7;
    // frame generation stays on).
    bool write(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, unsigned slot, ID3D12Resource* generated, ID3D12Resource* current) override;
    // A pair the graph did not offer although B was copied into input slot `parity` (why: a fixed name such as "reset",
    // "lower-delay"): counted for the line; that slot's projections are no longer of the frame in it, and (review 1 S3)
    // the next prepared pair is judged by the higher threshold again (the GPU's engaged word is cleared by it).
    void notOffered(unsigned parity, const char* why);
    // Only the projections of input slot `parity` are no longer of the frame in it (tests that rewrite a buffer).
    void staleProjections(unsigned parity) { if (parity < 2) projected_[parity] = false; }
    // The fence value that completes the list holding the last prepare().
    void submitted(uint64_t fence);
    // Reads completed headers (no wait) and logs the [turn-assist] line at most every 10 s. gpuCaptureMs: the VfgCapture
    // stage of the newest timed frame (< 0 unknown), which holds the estimate and the aligned copy.
    void report(uint64_t completedFence, double gpuCaptureMs);
    // CPU counters (no read-back): pairs prepared, frames written; and the read-back's count of assisted pairs.
    uint64_t prepared() const { return preparedTotal_; }
    uint64_t written() const { return writtenTotal_; }
    uint64_t assisted() const { return assistedTotal_; }
    uint64_t refused() const { return refusedTotal_; }
    // TEST ONLY (VEYRA_TEST_TURN_FORCE_REFUSE): the next write() refuses as if its conditions did not hold.
    void refuseNextWrite() { refuseNext_ = true; }
    // Package 20 stream "gpu": the estimate's last stage (the vote and the decision) runs on the 64 threads of its group, the
    // bands' votes in parallel, every header word as before; true restores Package 19's single thread (restoring part
    // VEYRA_TEST_RP_LEGACY_TURN_DECIDE, PushLegacy.h; the WARP test compares the two word for word).
    void serialDecide(bool on) { serialDecide_ = on; }
    bool serialDecide() const { return serialDecide_; }
    const PushTurnGeometry& geometry() const { return geometry_; }
    const PushTurnParams& params() const { return params_; }
    ID3D12Resource* state() const { return state_.Get(); }
    // The newest header read back (tests and the line).
    const std::array<uint32_t, kPushTurnHeaderUsed>& lastHeader() const { return lastHeader_; }
    std::string describe() const;
    static uint64_t bufferBytes() { return uint64_t(kPushTurnBufferWords) * 4; }

private:
    bool makePipeline(ID3D12Device* device, const char* shader, UINT constants, UINT rootSrvs, bool rootUav, bool tableUav,
                  ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso);
    void stateTo(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES next);

    uint32_t width_ = 0, height_ = 0, rowPitch_ = 0;
    DXGI_FORMAT format_ = DXGI_FORMAT_UNKNOWN;
    PushTurnParams params_{};
    PushTurnGeometry geometry_{};
    ComPtr<ID3D12RootSignature> estimateRoot_, alignRoot_, resolveRoot_;
    ComPtr<ID3D12PipelineState> estimatePso_, alignPso_, resolvePso_;
    ComPtr<ID3D12DescriptorHeap> heap_;
    UINT increment_ = 0;
    ComPtr<ID3D12Resource> state_, readback_;
    D3D12_RESOURCE_STATES stateNow_ = D3D12_RESOURCE_STATE_COMMON;
    ID3D12Resource* generated_[kMaxGenerated]{};
    unsigned generatedCount_ = 0, index_ = 1, multiplier_ = 2;
    bool projected_[2]{};            // the slot holds the projections of the frame now in that input buffer
    bool forgetEngaged_ = false;     // a pair was not offered since the last prepare: the engaged word starts cleared
    uint64_t refusedTotal_ = 0;
    bool refuseNext_ = false;
    bool serialDecide_ = false;
    static constexpr unsigned kReadbackSlots = 8;
    static constexpr UINT kHeaderBytes = kPushTurnHeaderUsed * 4;
    std::array<uint64_t, kReadbackSlots> slotFence_{};
    std::array<bool, kReadbackSlots> slotRead_{};
    unsigned nextSlot_ = 0, pendingSlot_ = kReadbackSlots;
    std::array<uint32_t, kPushTurnHeaderUsed> lastHeader_{};
    PushTurnWindow window_;
    uint64_t preparedTotal_ = 0, writtenTotal_ = 0, assistedTotal_ = 0, preparedWindow_ = 0, writtenWindow_ = 0;
    std::array<std::pair<const char*, uint32_t>, 8> notOffered_{};   // Package 20: + "budget", "switched-off" (8 reasons)
    int64_t lastReportMs_ = 0;
};

}  // namespace veyra::pipeline
