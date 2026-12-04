// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#include "veyra/pipeline/PushTurnAssistPass.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <format>
#include <string_view>

namespace veyra::pipeline {
namespace {
// The state buffer between an estimate and the next: read by the align / put-back passes and as the put-back's predicate.
const D3D12_RESOURCE_STATES kStateRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PREDICATION;
constexpr UINT kEstimateConstants = 27, kAlignConstants = 4, kResolveConstants = 8;   // the shaders' cbuffers
void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &b);
}
void uavBarrierOf(ID3D12GraphicsCommandList* list, ID3D12Resource* resource) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = resource;
    list->ResourceBarrier(1, &b);
}
ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE heap, bool uav, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};hp.Type = heap;
    D3D12_RESOURCE_DESC bd{};bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;bd.Width = bytes;bd.Height = 1;bd.DepthOrArraySize = 1;bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> r;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
    return r;
}
int64_t steadyMsNow() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

std::string PushTurnAssistPass::describe() const {
    return std::format("turn assist {}x{} format={} cell={} bins={}x{} range={}x{} bands={} agree={} tolerance={} stillTolerance={} minEnergy={} "
                       "minQuality={:.2f} rival={} maxStillPermille={} onShiftPx={} offShiftPx={} quantumPx={}",
                       width_, height_, unsigned(format_), geometry_.cell, geometry_.bins[0], geometry_.bins[1], geometry_.range[0], geometry_.range[1],
                       kPushTurnBands, params_.agree, params_.tolerance, params_.stillTolerance, params_.minEnergy, params_.minQuality, params_.rival,
                       params_.maxStillPermille, geometry_.onShift, geometry_.offShift, kPushTurnQuantum);
}

// b0 constants, then root SRVs t0.., then either a root UAV u0 (raw buffer) or a table {u0} (a texture).
bool PushTurnAssistPass::makePipeline(ID3D12Device* device, const char* shader, UINT constants, UINT rootSrvs, bool rootUav, bool tableUav,
                                  ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso) {
    std::vector<uint8_t> cs;
    if (!loadShaderBytes(shader, cs)) return false;
    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; range.NumDescriptors = 1; range.BaseShaderRegister = 0;
    range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
    std::array<D3D12_ROOT_PARAMETER1, 6> parameters{};
    UINT count = 0;
    parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[count].Constants.Num32BitValues = constants; ++count;
    for (UINT i = 0; i < rootSrvs; ++i) {
        parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[count].Descriptor.ShaderRegister = i; ++count;
    }
    if (rootUav) { parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; parameters[count].Descriptor.ShaderRegister = 0; ++count; }
    if (tableUav) {
        parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[count].DescriptorTable.NumDescriptorRanges = 1; parameters[count].DescriptorTable.pDescriptorRanges = &range; ++count;
    }
    for (UINT i = 0; i < count; ++i) parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{}; desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = count; desc.Desc_1_1.pParameters = parameters.data();
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
        log::error("turn-assist", std::format("root signature for {} not created", shader));
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = root.Get(); pd.CS = {cs.data(), cs.size()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        log::error("turn-assist", std::format("pipeline for {} not created", shader));
        return false;
    }
    return true;
}

bool PushTurnAssistPass::initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t rowPitch, PushTurnParams rules) {
    if (!device || !width || !height || rowPitch < width * 4 || (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM)) return false;
    width_ = width; height_ = height; format_ = format; rowPitch_ = rowPitch; params_ = rules;
    geometry_ = pushTurnGeometry(width, height, params_);
    if (!geometry_.valid()) { log::warn("turn-assist", std::format("picture {}x{} too small for the estimate", width, height)); return false; }
    state_ = makeBuffer(device, bufferBytes(), D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON);
    readback_ = makeBuffer(device, UINT64(kHeaderBytes) * kReadbackSlots, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!state_ || !readback_) return false;
    stateNow_ = D3D12_RESOURCE_STATE_COMMON;
    state_->SetName(L"PushFPS turn assist state"); readback_->SetName(L"PushFPS turn assist readback");
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = kMaxGenerated; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) return false;
    increment_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!makePipeline(device, "PushTurnEstimate.dxil", kEstimateConstants, 2, true, false, estimateRoot_, estimatePso_) ||
        !makePipeline(device, "PushTurnAlign.dxil", kAlignConstants, 3, true, false, alignRoot_, alignPso_) ||
        !makePipeline(device, "PushTurnResolve.dxil", kResolveConstants, 3, false, true, resolveRoot_, resolvePso_)) return false;
    log::info("turn-assist", std::format("created {} stateBytes={}", describe(), bufferBytes()));
    return true;
}

void PushTurnAssistPass::createViews(ID3D12Device* device, ID3D12Resource* const* generated, unsigned generatedCount) {
    generatedCount_ = std::min<unsigned>(generatedCount, kMaxGenerated);
    for (unsigned i = 0; i < kMaxGenerated; ++i) generated_[i] = i < generatedCount_ ? generated[i] : nullptr;
    if (!heap_) return;
    for (unsigned i = 0; i < generatedCount_; ++i) {
        if (!generated_[i]) continue;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(i) * increment_;
        makeUav(device, generated_[i], format_, handle);
    }
}

void PushTurnAssistPass::stateTo(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES next) {
    barrier(list, state_.Get(), stateNow_, next);
    stateNow_ = next;
}

bool PushTurnAssistPass::covers(ID3D12Resource* const* textures, unsigned count) const {
    if (!resolvePso_ || !heap_ || !textures || count == 0 || count > generatedCount_) return false;
    for (unsigned i = 0; i < count; ++i)
        if (!textures[i] || generated_[i] != textures[i]) return false;
    return true;
}

bool PushTurnAssistPass::prepare(ID3D12GraphicsCommandList* list, unsigned parity, ID3D12Resource* previous, ID3D12Resource* current,
                                 ID3D12Resource* aligned, bool comparePrevious) {
    if (!list || parity > 1 || !previous || !current || !aligned || !estimatePso_ || !alignPso_ || !state_) return false;
    // Review 1 M1: never align a pair whose frames could not be put back.
    if (!covers(generated_, generatedCount_)) return false;
    const auto& g = geometry_;
    // B is read by the passes and, for a pair that is not assisted, copied as it is (read states combine).
    const D3D12_RESOURCE_STATES currentRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier(list, previous, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, current, D3D12_RESOURCE_STATE_COMMON, currentRead);
    stateTo(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(estimateRoot_.Get());
    list->SetPipelineState(estimatePso_.Get());
    list->SetComputeRootShaderResourceView(1, previous->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, current->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3, state_->GetGPUVirtualAddress());
    std::array<uint32_t, kEstimateConstants> c = {
        width_, height_, rowPitch_, format_ == DXGI_FORMAT_R10G10B10A2_UNORM ? 1u : 0u,
        // compare: bit 0 = A is valid; bit 1 = a pair was not offered since the last one: start with engaged cleared;
        // bit 2 = the decision on one thread (Package 19; Package 20 stream "gpu" decides with the group's 64 threads).
        parity, 0u, 1u, (comparePrevious ? 1u : 0u) | (forgetEngaged_ ? 2u : 0u) | (serialDecide_ ? 4u : 0u),
        g.cell, g.taps, g.step, g.bins[0],
        g.bins[1], g.range[0], g.range[1], g.minBins[0],
        g.minBins[1], params_.stillTolerance, params_.minEnergy, params_.agree,
        params_.tolerance, uint32_t(g.onShift), uint32_t(g.offShift), std::bit_cast<uint32_t>(params_.minQuality),
        params_.rival, params_.maxStillPermille, std::bit_cast<uint32_t>(params_.peakShare)};
    const auto stage = [&](uint32_t which, uint32_t source, uint32_t threads) {
        c[5] = which; c[6] = source;
        list->SetComputeRoot32BitConstants(0, kEstimateConstants, c.data(), 0);
        list->Dispatch((threads + 63) / 64, 1, 1);
        uavBarrierOf(list, state_.Get());
    };
    const uint32_t projectThreads = kPushTurnBands * (g.bins[0] + g.bins[1]);
    // A's projections are in its slot from the previous pair unless that pair was not prepared (the first pair, or after
    // pairs the graph did not offer): then they are made here.
    if (comparePrevious && !projected_[1 - parity]) stage(0, 0, projectThreads);
    stage(0, 1, projectThreads);
    projected_[parity] = true;
    if (comparePrevious) {
        stage(1, 0, 2 * kPushTurnBands * kPushTurnMaxBins);
        stage(2, 0, 2 * kPushTurnBands * kPushTurnMaxShifts);
    }
    stage(3, 0, 1);
    // This pair's header into the read-back ring (read some frames later, never waited for).
    const unsigned slot = nextSlot_;
    nextSlot_ = (nextSlot_ + 1) % kReadbackSlots;
    stateTo(list, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback_.Get(), UINT64(slot) * kHeaderBytes, state_.Get(), UINT64(parity) * kPushTurnHeaderWords * 4, kHeaderBytes);
    slotFence_[slot] = 0; slotRead_[slot] = false; pendingSlot_ = slot;
    stateTo(list, kStateRead);
    // The generator's second input. The GPU picks one of two by this pair's predicate (no read-back):
    //   not assisted  a plain buffer copy of B (the cost of today's input copy once more, nothing per pixel);
    //   assisted      the aligned copy, one compute pass over the picture.
    const UINT64 predicate = UINT64(parity) * kPushTurnHeaderWords * 4 + UINT64(kPushTurnPredicate) * 4;
    barrier(list, aligned, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    list->SetPredication(state_.Get(), predicate, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);   // skipped when assisted
    list->CopyBufferRegion(aligned, 0, current, 0, UINT64(rowPitch_) * height_);
    barrier(list, aligned, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetPredication(state_.Get(), predicate, D3D12_PREDICATION_OP_EQUAL_ZERO);       // skipped unless assisted
    list->SetComputeRootSignature(alignRoot_.Get());
    list->SetPipelineState(alignPso_.Get());
    const std::array<uint32_t, kAlignConstants> ac = {width_, height_, rowPitch_, parity};
    list->SetComputeRoot32BitConstants(0, kAlignConstants, ac.data(), 0);
    list->SetComputeRootShaderResourceView(1, previous->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, current->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, state_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(4, aligned->GetGPUVirtualAddress());
    list->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    uavBarrierOf(list, aligned);
    barrier(list, aligned, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, current, currentRead, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, previous, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    forgetEngaged_ = false;
    ++preparedTotal_; ++preparedWindow_;
    return true;
}

bool PushTurnAssistPass::canWrite(unsigned slot) const {
    return slot < generatedCount_ && generated_[slot] && resolvePso_ && heap_ && stateNow_ == kStateRead;
}

bool PushTurnAssistPass::write(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, unsigned slot, ID3D12Resource* generated, ID3D12Resource* current) {
    const bool forced = refuseNext_;
    refuseNext_ = false;
    if (forced || !list || !texture || !generated || !current || !canWrite(slot) || generated_[slot] != texture) {
        // Package 19 T7: a refusal is handled (the frame shows B; the graph logs its own line with the counts and turns Turn
        // assist off after the third): a warning, not an error.
        if (refusedTotal_++ == 0)
            log::warn("turn-assist", std::format("put-back refused (slot={} views={} viewMatches={} state={}{}): this frame shows the real frame "
                                                  "instead of a frame in the aligned position; frame generation continues (logged once)",
                                                  slot, generatedCount_, slot < generatedCount_ && generated_[slot] == texture ? 1 : 0, unsigned(stateNow_),
                                                  forced ? " forced by VEYRA_TEST_TURN_FORCE_REFUSE" : ""));
        return false;
    }
    barrier(list, texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // Skipped by the GPU unless this pair's predicate is 1 (assisted): the texture then keeps the plain copy.
    list->SetPredication(state_.Get(), UINT64(slot % 2) * kPushTurnHeaderWords * 4 + UINT64(kPushTurnPredicate) * 4, D3D12_PREDICATION_OP_EQUAL_ZERO);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(resolveRoot_.Get());
    list->SetPipelineState(resolvePso_.Get());
    const std::array<uint32_t, kResolveConstants> c = {width_, height_, rowPitch_, format_ == DXGI_FORMAT_R10G10B10A2_UNORM ? 1u : 0u,
                                                       slot % 2, index_, multiplier_, 0u};
    list->SetComputeRoot32BitConstants(0, kResolveConstants, c.data(), 0);
    list->SetComputeRootShaderResourceView(1, generated->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, current->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, state_->GetGPUVirtualAddress());
    D3D12_GPU_DESCRIPTOR_HANDLE table = heap_->GetGPUDescriptorHandleForHeapStart();
    table.ptr += UINT64(slot) * increment_;
    list->SetComputeRootDescriptorTable(4, table);
    list->Dispatch((width_ + 7) / 8, (height_ + 7) / 8, 1);
    list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    uavBarrierOf(list, texture);
    barrier(list, texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    ++writtenTotal_; ++writtenWindow_;
    return true;
}

void PushTurnAssistPass::notOffered(unsigned parity, const char* why) {
    if (parity < 2) projected_[parity] = false;
    forgetEngaged_ = true;
    ++window_.declinedByRule;
    for (auto& entry : notOffered_) {
        if (entry.first && std::string_view(entry.first) == why) { ++entry.second; return; }
        if (!entry.first) { entry = {why, 1u}; return; }
    }
}

void PushTurnAssistPass::submitted(uint64_t fence) {
    if (pendingSlot_ < kReadbackSlots) slotFence_[pendingSlot_] = fence;
    pendingSlot_ = kReadbackSlots;
}

void PushTurnAssistPass::report(uint64_t completedFence, double gpuCaptureMs) {
    // Every completed header not read yet, oldest first (each pair is counted once).
    for (;;) {
        unsigned best = kReadbackSlots;
        for (unsigned i = 0; i < kReadbackSlots; ++i)
            if (slotFence_[i] && !slotRead_[i] && slotFence_[i] <= completedFence && (best == kReadbackSlots || slotFence_[i] < slotFence_[best])) best = i;
        if (best == kReadbackSlots) break;
        slotRead_[best] = true;
        void* data = nullptr;
        const D3D12_RANGE range{SIZE_T(best) * kHeaderBytes, SIZE_T(best + 1) * kHeaderBytes};
        if (SUCCEEDED(readback_->Map(0, &range, &data)) && data) {
            std::memcpy(lastHeader_.data(), static_cast<const uint8_t*>(data) + SIZE_T(best) * kHeaderBytes, kHeaderBytes);
            const D3D12_RANGE none{0, 0};
            readback_->Unmap(0, &none);
            window_.add(lastHeader_.data());
            if (lastHeader_[kPushTurnAssisted]) ++assistedTotal_;
        }
    }
    const int64_t now = steadyMsNow();
    if (lastReportMs_ && now - lastReportMs_ < 10000) return;
    const bool first = lastReportMs_ == 0;
    lastReportMs_ = now;
    if (!first) {
        std::string declined, rules;
        for (uint32_t r = 1; r < kPushTurnReasons; ++r)
            declined += std::format("{}{}:{}", declined.empty() ? "" : ",", pushTurnReasonName(PushTurnReason(r)), window_.declined[r]);
        for (const auto& entry : notOffered_)
            if (entry.first) rules += std::format("{}{}:{}", rules.empty() ? "" : ",", entry.first, entry.second);
        const uint32_t assistedPairs = window_.assisted;
        log::info("turn-assist", std::format(
            "state={} pairsPrepared={} pairsRead={} assisted={} assistedPct={:.1f} medianShiftPx={} maxShiftPx={} agreeMean={:.1f} qualityMean={:.2f} "
            "declined={} stillPermilleMax={} notOffered={}({}) framesWritten={} gpuVfgCaptureMs={} (window about 10 s; a pair is assisted when at least {} of 8 bands agree on one "
            "shift of the picture and it is at least {} px ({} px once engaged); shift = the larger of |dx|, |dy| in pixels of the working size, multiples of "
            "{}; agree = bands agreeing (of 8), quality = 1 - mismatch / texture of those bands; declined = the estimate's own reasons, per pair, nothing "
            "carried from the pair before: two-motions = a second group of bands agrees on another shift (parallax, a large object), still-content = "
            "structure that did not move covers too many columns; notOffered = pairs "
            "the graph kept from it; gpuVfgCaptureMs = the GPU stage that holds the copy into the generator's input, the cut test, this estimate and the "
            "aligned copy: compare gpu_vfgCapture in [fg-health] with the switch off; each generated frame of an assisted pair gets one more pass "
            "after its copy, inside gpu_fg1 / gpu_fg2; other pairs keep the plain copy (framesWritten counts recorded passes, skipped ones included))",
            preparedWindow_ ? (writtenWindow_ ? "executing" : "estimating-no-generated-frames") : "idle", preparedWindow_, window_.pairs, assistedPairs,
            window_.pairs ? 100.0 * double(assistedPairs) / double(window_.pairs) : 0.0, window_.medianSize(), window_.maxSize(),
            assistedPairs ? double(window_.agreeSum) / double(assistedPairs) : 0.0, assistedPairs ? window_.qualitySum / double(assistedPairs) : 0.0,
            declined, window_.stillPermilleMax, window_.declinedByRule, rules.empty() ? "none" : rules, writtenWindow_,
            gpuCaptureMs >= 0 ? std::format("{:.3f}", gpuCaptureMs) : std::string("-1"), params_.agree, geometry_.onShift, geometry_.offShift, kPushTurnQuantum));
    }
    window_.clear(); notOffered_ = {}; preparedWindow_ = writtenWindow_ = 0;
}

}  // namespace veyra::pipeline
