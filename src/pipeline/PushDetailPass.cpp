// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#include "veyra/pipeline/PushDetailPass.h"
#include "veyra/Log.h"
#include <algorithm>
#include <array>
#include <format>
#include <utility>
#include <vector>

namespace veyra::pipeline {
namespace {
// The shaders' cbuffers.
constexpr UINT kPyramidConstants = 10, kLayerConstants = 10, kCoarseConstants = 13, kRefineConstants = 8, kGateConstants = 8, kFineConstants = 11,
               kTransferConstants = 14;
constexpr uint32_t kHeaderBytes = 512;   // the field's header (PushDetailCoarse.hlsl)
void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    if (from == to || !resource) return;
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
ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* device, UINT64 bytes) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ComPtr<ID3D12Resource> r;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
    return r;
}
}  // namespace

std::string PushDetailPass::describe() const {
    return std::format("detail restore {}x{} format={} tiles={}x{} blurRadius={} gate={}..{} veto={}..{} coarseRange={} refineRange={} fineRange={} "
                       "coarsePenalty={} finePenalty={} protectHalf={}",
                       width_, height_, unsigned(format_), geometry_.gx, geometry_.gy, params_.blurRadius, params_.gateLow, params_.gateHigh,
                       params_.vetoLow, params_.vetoHigh, params_.coarseRange, params_.refineRange, params_.fineRange, params_.coarsePenalty,
                       params_.finePenalty, params_.protectHalf);
}

// b0 constants, then root SRVs t0.., then a root UAV u0, then (layer and transfer) a table {t<rootSrvs>: the plan texture}.
bool PushDetailPass::makePipeline(ID3D12Device* device, const char* shader, UINT constants, UINT rootSrvs, bool tableSrv,
                                  ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pso) {
    std::vector<uint8_t> cs;
    if (!loadShaderBytes(shader, cs)) return false;
    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; range.NumDescriptors = 1; range.BaseShaderRegister = rootSrvs;
    range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
    std::array<D3D12_ROOT_PARAMETER1, 9> parameters{};
    UINT count = 0;
    parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[count].Constants.Num32BitValues = constants; ++count;
    for (UINT i = 0; i < rootSrvs; ++i) {
        parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[count].Descriptor.ShaderRegister = i; ++count;
    }
    parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; parameters[count].Descriptor.ShaderRegister = 0; ++count;
    if (tableSrv) {
        parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[count].DescriptorTable.NumDescriptorRanges = 1; parameters[count].DescriptorTable.pDescriptorRanges = &range; ++count;
    }
    for (UINT i = 0; i < count; ++i) parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{}; desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc.Desc_1_1.NumParameters = count; desc.Desc_1_1.pParameters = parameters.data();
    ComPtr<ID3DBlob> blob, error;
    if (FAILED(D3D12SerializeVersionedRootSignature(&desc, &blob, &error)) ||
        FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) {
        log::error("detail-restore", std::format("root signature for {} not created", shader));
        return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{}; pd.pRootSignature = root.Get(); pd.CS = {cs.data(), cs.size()};
    if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)))) {
        log::error("detail-restore", std::format("pipeline for {} not created", shader));
        return false;
    }
    return true;
}

// A real frame's pyramid and layer buffers in `slot` (0 / 1: the generator's input buffers, 2: the aligned copy, made the
// first time Turn assist aligns a pair).
bool PushDetailPass::ensureSlot(unsigned slot, bool ahead) {
    if (slot > 2 || !device_ || slotFailed_[slot]) return false;
    if (pyramids_[slot] && layers_[slot]) return true;
    pyramids_[slot] = makeBuffer(device_, pyramidBytes_);
    layers_[slot] = makeBuffer(device_, layerBytes_);
    if (!pyramids_[slot] || !layers_[slot]) {
        pyramids_[slot].Reset(); layers_[slot].Reset();
        slotFailed_[slot] = true;   // not tried again with this pass (an aligned pair then goes through the plain copy)
        log::error("detail-restore", std::format("the buffers of a real frame (slot {}, {} bytes) were not created", slot, pyramidBytes_ + layerBytes_));
        return false;
    }
    pyramids_[slot]->SetName(L"PushFPS detail restore pyramid");
    layers_[slot]->SetName(L"PushFPS detail restore layer");
    memoryBytes_ += pyramidBytes_ + layerBytes_;
    if (slot == 2) log::info("detail-restore", std::format("the aligned frame's pyramid and layer created ({}) memory={} bytes",
                                                           ahead ? "with the pass, before play reaches it" : "first pair Turn assist aligned", memoryBytes_));
    return true;
}

PushDetailPass::AlignedSlot PushDetailPass::makeAlignedSlot() const {
    AlignedSlot slot;
    if (!device_ || !pyramidBytes_ || !layerBytes_) return slot;
    slot.pyramid = makeBuffer(device_, pyramidBytes_);
    slot.layer = makeBuffer(device_, layerBytes_);
    if (!slot.pyramid || !slot.layer) slot = {};
    return slot;
}

bool PushDetailPass::adoptAlignedSlot(AlignedSlot&& slot) {
    if (hasAlignedSlot()) return true;
    if (!slot.pyramid || !slot.layer || slotFailed_[2]) return false;
    pyramids_[2] = std::move(slot.pyramid);
    layers_[2] = std::move(slot.layer);
    pyramids_[2]->SetName(L"PushFPS detail restore pyramid");
    layers_[2]->SetName(L"PushFPS detail restore layer");
    memoryBytes_ += pyramidBytes_ + layerBytes_;
    log::info("detail-restore", std::format("the aligned frame's pyramid and layer created (made beside the engine with Turn assist's passes, switched on "
                                            "while running) memory={} bytes", memoryBytes_));
    return true;
}

bool PushDetailPass::initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t rowPitch, const PushDetailParams& params) {
    if (!device || !width || !height || rowPitch < width * 4 || (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM)) return false;
    // The shaders' groupshared arrays fit these ranges (PushDetailCoarse.hlsl: 32 x 32 and 30 x 30 regions; PushDetailFine:
    // 70 x 70; PushDetailLayer / PushDetailTransfer: radius 6); the layer's 16-bit high-pass and 14-bit luma hold 10-bit
    // codes x 16.
    if (params.coarseRange < 1 || params.coarseRange > 12 || params.refineRange < 1 || params.refineRange > 3 || params.fineRange < 1 ||
        params.fineRange > 4 || params.blurRadius < 2 || params.blurRadius > 6 || params.gateHigh <= params.gateLow || params.vetoHigh <= params.vetoLow)
        return false;
    device_ = device; width_ = width; height_ = height; rowPitch_ = rowPitch; format_ = format; params_ = params;
    geometry_ = pushDetailGeometry(width, height);
    if (!geometry_.valid()) return false;
    base16_ = geometry_.w4 * geometry_.h4 * 4;
    pyramidBytes_ = UINT64(base16_) + UINT64(geometry_.w16) * geometry_.h16 * 4;
    // A layer: two words per pixel, then the 16-bit plane of LP luma | "no source" (two pixels to a word) that the gate and
    // the refinement read.
    lumaBase_ = width * height * 8;
    lumaStride_ = (width + 1) / 2;
    layerBytes_ = UINT64(lumaBase_) + UINT64(lumaStride_) * 4 * height;
    gateStride_ = (width + 3) / 4;
    const UINT64 tiles = UINT64(geometry_.gx) * geometry_.gy;
    memoryBytes_ = 0;
    if (!ensureSlot(0) || !ensureSlot(1)) return false;
    forget();
    serial_ = 0; bufferSerial_[0] = bufferSerial_[1] = 0;
    field_ = makeBuffer(device, kHeaderBytes + tiles * 64);
    gate_ = makeBuffer(device, UINT64(gateStride_) * 4 * height);
    output_ = makeBuffer(device, UINT64(rowPitch) * height);
    dummyPlan_ = makeTexture(device, 1, 1, DXGI_FORMAT_R8G8_UINT, false);
    if (!field_ || !gate_ || !output_ || !dummyPlan_) return false;
    field_->SetName(L"PushFPS detail restore field"); gate_->SetName(L"PushFPS detail restore gate"); output_->SetName(L"PushFPS detail restore output");
    memoryBytes_ += kHeaderBytes + tiles * 64 + UINT64(gateStride_) * 4 * height + UINT64(rowPitch) * height;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 2; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) return false;
    increment_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8_UINT; srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = heap_->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += SIZE_T(increment_);
        device->CreateShaderResourceView(dummyPlan_.Get(), &srv, handle);
    }
    if (!makePipeline(device, "PushDetailPyramid.dxil", kPyramidConstants, 1, false, pyramidRoot_, pyramidPso_) ||
        !makePipeline(device, "PushDetailLayer.dxil", kLayerConstants, 1, true, layerRoot_, layerPso_) ||
        !makePipeline(device, "PushDetailCoarse.dxil", kCoarseConstants, 2, false, coarseRoot_, coarsePso_) ||
        !makePipeline(device, "PushDetailRefine.dxil", kRefineConstants, 2, false, refineRoot_, refinePso_) ||
        !makePipeline(device, "PushDetailGate.dxil", kGateConstants, 3, false, gateRoot_, gatePso_) ||
        !makePipeline(device, "PushDetailFine.dxil", kFineConstants, 3, false, fineRoot_, finePso_) ||
        !makePipeline(device, "PushDetailTransfer.dxil", kTransferConstants, 5, true, transferRoot_, transferPso_)) return false;
    log::info("detail-restore", std::format("created {} memory={} bytes (the aligned frame's {} more with Turn assist)", describe(), memoryBytes_,
                                            pyramidBytes_ + layerBytes_));
    return true;
}

void PushDetailPass::captured(unsigned parity) {
    if (parity < 2) bufferSerial_[parity] = ++serial_;
}
void PushDetailPass::forget() {
    madeSerial_[0] = madeSerial_[1] = hpSerial_[0] = hpSerial_[1] = 0;
    aheadSerial_[0] = aheadSerial_[1] = 0;
    pairReady_ = false;
    headerClean_ = false;   // Package 20: the next pair clears the field's header itself (one dispatch of one group)
}

// The plan's view (slot 0), made once per plan texture (it lives as long as the graph, as this pass does); slot 1 is the
// dummy for "no plan".
void PushDetailPass::bindPlan(ID3D12GraphicsCommandList* list, UINT rootIndex, ID3D12Resource* plan) {
    if (plan && plan != planViewOf_) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8_UINT; srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; srv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(plan, &srv, heap_->GetCPUDescriptorHandleForHeapStart());
        planViewOf_ = plan;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE table = heap_->GetGPUDescriptorHandleForHeapStart();
    if (!plan) table.ptr += UINT64(increment_);
    list->SetComputeRootDescriptorTable(rootIndex, table);
}

// A real frame's luma pyramid (y4 then y16) into `slot`; source and pyramid in COMMON before and after.
void PushDetailPass::makePyramid(ID3D12GraphicsCommandList* list, ID3D12Resource* source, unsigned slot) {
    const auto& g = geometry_;
    auto* pyramid = pyramids_[slot].Get();
    barrier(list, source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, pyramid, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(pyramidRoot_.Get());
    list->SetPipelineState(pyramidPso_.Get());
    const std::array<uint32_t, kPyramidConstants> pc = {width_, height_, rowPitch_, format_ == DXGI_FORMAT_R10G10B10A2_UNORM ? 1u : 0u,
                                                        g.w4, g.h4, g.w16, g.h16, 0u, base16_};
    list->SetComputeRoot32BitConstants(0, kPyramidConstants, pc.data(), 0);
    list->SetComputeRootShaderResourceView(1, source->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(2, pyramid->GetGPUVirtualAddress());
    list->Dispatch((g.w4 + 15) / 16, (g.h4 + 15) / 16, 1);
    uavBarrierOf(list, pyramid);
    barrier(list, pyramid, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    ++framesMade_;
}

// A real frame's detail layer into `slot`: parts 1 = the 16-bit LP luma plane (the gate and the refinement read it),
// 2 = the two words per pixel (high-pass and LP luma: the transfer reads them), 3 = both from one blur. Source and layer
// in COMMON before and after.
void PushDetailPass::makeLayer(ID3D12GraphicsCommandList* list, ID3D12Resource* source, unsigned slot, ID3D12Resource* plan, uint32_t parts) {
    auto* layer = layers_[slot].Get();
    const uint32_t tenBit = format_ == DXGI_FORMAT_R10G10B10A2_UNORM ? 1u : 0u;
    barrier(list, source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, layer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(layerRoot_.Get());
    list->SetPipelineState(layerPso_.Get());
    const std::array<uint32_t, kLayerConstants> lc = {width_, height_, rowPitch_, tenBit, uint32_t(params_.blurRadius), uint32_t(params_.protectHalf),
                                                      plan ? 1u : 0u, lumaBase_, lumaStride_, parts};
    list->SetComputeRoot32BitConstants(0, kLayerConstants, lc.data(), 0);
    list->SetComputeRootShaderResourceView(1, source->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(2, layer->GetGPUVirtualAddress());
    bindPlan(list, 3, plan);
    list->Dispatch((width_ + 15) / 16, (height_ + 15) / 16, 1);
    uavBarrierOf(list, layer);
    barrier(list, layer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, source, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (parts & 2u) ++wordsMade_;
}

bool PushDetailPass::preparePair(ID3D12GraphicsCommandList* list, ID3D12Resource* a, ID3D12Resource* b, unsigned parity, bool bAligned,
                                 ID3D12Resource* plan) {
    pairReady_ = false;
    if (!list || !a || !b || parity > 1 || !pyramidPso_ || !layerPso_ || !coarsePso_ || !refinePso_ || !gatePso_) return false;
    const auto& g = geometry_;
    const unsigned ia = 1 - parity, ib = bAligned ? 2u : parity;
    if (bAligned && !ensureSlot(2)) return false;
    // A: made when it was the previous pair's B, unless its buffer took a new frame since (or nothing was made for it).
    // Its two words were made by the previous pair's first frame that took detail from B; if that frame never ran, both
    // parts are made again here from one blur with this plan, so that A's plane and words agree.
    bool aPlane = madeSerial_[ia] != 0 && madeSerial_[ia] == bufferSerial_[ia];
    bool aWords = hpSerial_[ia] != 0 && hpSerial_[ia] == bufferSerial_[ia];
    // Package 20 (prepareAhead): A's layer made after the previous pair is used only with the plan it was made with.
    if (aheadSerial_[ia] != 0 && aheadSerial_[ia] == bufferSerial_[ia] && aheadPlan_[ia] != plan) {
        aPlane = aWords = false;
        ++aheadDropped_;
    }
    aheadSerial_[ia] = 0;
    if (!aPlane) makePyramid(list, a, ia);
    if (!aPlane || !aWords) {
        makeLayer(list, a, ia, plan, 3u);
        madeSerial_[ia] = hpSerial_[ia] = bufferSerial_[ia];
    }
    // B: its pyramid and plane now (the field and the gate need them). Package 20 stream "gpu": its two words from the same
    // blur (one layer pass per real frame); Package 19's order (wordsWithPair false) made them with a second blur with the
    // first generated frame that takes detail from B (apply), off the first frame's path at 3X.
    makePyramid(list, b, ib);
    makeLayer(list, b, ib, plan, wordsWithPair_ ? 3u : 1u);
    if (!bAligned) madeSerial_[parity] = bufferSerial_[parity];
    bWordsReady_ = wordsWithPair_;
    if (wordsWithPair_ && !bAligned) hpSerial_[parity] = bufferSerial_[parity];
    pairPlan_ = plan;
    pairA_ = ia; pairB_ = ib;
    if (testStopAfter < 0) return false;   // TEST ONLY
    auto* pyramidA = pyramids_[ia].Get();
    auto* pyramidB = pyramids_[ib].Get();
    auto* layerA = layers_[ia].Get();
    auto* layerB = layers_[ib].Get();
    auto* field = field_.Get();
    // 1. the motion field from the pyramids (five small dispatches), into the field's smoothed slot
    barrier(list, pyramidA, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, pyramidB, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, field, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(coarseRoot_.Get());
    list->SetPipelineState(coarsePso_.Get());
    list->SetComputeRootShaderResourceView(1, pyramidA->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, pyramidB->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(3, field->GetGPUVirtualAddress());
    const uint32_t tiles = g.gx * g.gy;
    std::array<uint32_t, kCoarseConstants> cc = {g.w4, g.h4, g.w16, g.h16, g.gx, g.gy, 0u, base16_, uint32_t(params_.coarseRange),
                                                 uint32_t(params_.refineRange), params_.minValidPermille, params_.coarsePenalty, 0u};
    // The dispatches: {stage constant, groups, the TEST-ONLY stop it belongs to}. Package 20 stream "gpu" (fuseField): stage
    // 0 only when the header is not known to be clear, stages 2 and 3 as one (stage 5 in the shader), stage 4 with the
    // refinement below. Package 19 (restoring part DetailFuse20): five dispatches.
    struct Step { uint32_t stage, groups; int stop; };
    std::array<Step, 5> steps{};
    uint32_t count = 0;
    if (fuseField_) {
        if (!headerClean_) steps[count++] = {0u, 1u, 0};
        steps[count++] = {1u, tiles, 1};
        steps[count++] = {5u, tiles, 3};
    } else {
        steps = {{{0u, 1u, 0}, {1u, tiles, 1}, {2u, 1u, 2}, {3u, tiles, 3}, {4u, (tiles + 63) / 64, 4}}};
        count = 5;
    }
    headerClean_ = false;   // stage 1 counts into it from here on
    for (uint32_t i = 0; i < count; ++i) {
        if (steps[i].stop > testStopAfter) break;   // TEST ONLY
        cc[12] = steps[i].stage;
        list->SetComputeRoot32BitConstants(0, kCoarseConstants, cc.data(), 0);
        list->Dispatch(steps[i].groups, 1, 1);
        uavBarrierOf(list, field);
    }
    barrier(list, pyramidA, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, pyramidB, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, layerA, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, layerB, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    // 2. each tile's vector refined at full size on the two layers (in place)
    if (testStopAfter >= 5) {
        list->SetComputeRootSignature(refineRoot_.Get());
        list->SetPipelineState(refinePso_.Get());
        const std::array<uint32_t, kRefineConstants> rc = {width_, height_, g.gx, tiles, params_.minValidPermille, params_.finePenalty, lumaStride_,
                                                           fuseField_ ? 1u : 0u};
        list->SetComputeRoot32BitConstants(0, kRefineConstants, rc.data(), 0);
        list->SetComputeRootShaderResourceView(1, layerA->GetGPUVirtualAddress() + lumaBase_);
        list->SetComputeRootShaderResourceView(2, layerB->GetGPUVirtualAddress() + lumaBase_);
        list->SetComputeRootUnorderedAccessView(3, field->GetGPUVirtualAddress());
        list->Dispatch(tiles, 1, 1);
        uavBarrierOf(list, field);
        headerClean_ = fuseField_;   // its group 0 cleared the header for the next pair (it runs in this list, before any later pair's)
    }
    // 3. the pair's gate in A's space
    if (testStopAfter >= 6) {
        barrier(list, field, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barrier(list, gate_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->SetComputeRootSignature(gateRoot_.Get());
        list->SetPipelineState(gatePso_.Get());
        const std::array<uint32_t, kGateConstants> gc = {width_, height_, g.gx, tiles, uint32_t(params_.gateLow), uint32_t(params_.gateHigh), gateStride_,
                                                         lumaStride_};
        list->SetComputeRoot32BitConstants(0, kGateConstants, gc.data(), 0);
        list->SetComputeRootShaderResourceView(1, layerA->GetGPUVirtualAddress() + lumaBase_);
        list->SetComputeRootShaderResourceView(2, layerB->GetGPUVirtualAddress() + lumaBase_);
        list->SetComputeRootShaderResourceView(3, field->GetGPUVirtualAddress());
        list->SetComputeRootUnorderedAccessView(4, gate_->GetGPUVirtualAddress());
        list->Dispatch((width_ + 15) / 16, (height_ + 15) / 16, 1);
        uavBarrierOf(list, gate_.Get());
        barrier(list, gate_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        barrier(list, field, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    } else {
        barrier(list, field, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    }
    barrier(list, layerA, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, layerB, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (testStopAfter < kLastStage) return false;   // TEST ONLY
    pairReady_ = true;
    ++pairs_;
    return true;
}

bool PushDetailPass::needsAhead(unsigned parity) const {
    if (parity > 1) return false;
    return !(madeSerial_[parity] != 0 && madeSerial_[parity] == bufferSerial_[parity] && hpSerial_[parity] == bufferSerial_[parity]);
}

bool PushDetailPass::prepareAhead(ID3D12GraphicsCommandList* list, ID3D12Resource* b, unsigned parity, ID3D12Resource* plan) {
    if (!list || !b || parity > 1 || !pyramidPso_ || !layerPso_ || !needsAhead(parity)) return false;
    makePyramid(list, b, parity);
    makeLayer(list, b, parity, plan, 3u);
    madeSerial_[parity] = hpSerial_[parity] = aheadSerial_[parity] = bufferSerial_[parity];
    aheadPlan_[parity] = plan;
    ++aheadMade_;
    return true;
}

bool PushDetailPass::apply(ID3D12GraphicsCommandList* list, ID3D12Resource* a, ID3D12Resource* b, ID3D12Resource* generated, unsigned index,
                           unsigned multiplier, ID3D12Resource* plan) {
    if (!pairReady_ || !list || !a || !b || !generated || !finePso_ || !transferPso_ || multiplier < 2 || index == 0 || index >= multiplier) return false;
    const auto& g = geometry_;
    const uint32_t tiles = g.gx * g.gy;
    const uint32_t tenBit = format_ == DXGI_FORMAT_R10G10B10A2_UNORM ? 1u : 0u;
    auto* field = field_.Get();
    auto* layerA = layers_[pairA_].Get();
    auto* layerB = layers_[pairB_].Get();
    // 0. Package 19's order only (wordsWithPair false): B's words, made by the pair's first frame that takes detail from B
    // (with the plan B's plane was made with). By default preparePair made them with the plane (bWordsReady_ is set).
    if (pushDetailWeightB(index, multiplier) > 0 && !bWordsReady_) {
        makeLayer(list, b, pairB_, pairPlan_, 2u);
        bWordsReady_ = true;
        if (pairB_ < 2 && madeSerial_[pairB_] == bufferSerial_[pairB_]) hpSerial_[pairB_] = bufferSerial_[pairB_];
    }
    // 1. this frame's shifts: where A (and B, where the frame takes detail from it) match the generated frame itself
    barrier(list, a, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, generated, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, field, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetComputeRootSignature(fineRoot_.Get());
    list->SetPipelineState(finePso_.Get());
    const std::array<uint32_t, kFineConstants> fc = {width_, height_, rowPitch_, tenBit, g.gx, g.gy, index, multiplier, uint32_t(params_.fineRange),
                                                     params_.minValidPermille, params_.finePenalty};
    list->SetComputeRoot32BitConstants(0, kFineConstants, fc.data(), 0);
    list->SetComputeRootShaderResourceView(1, a->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, b->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, generated->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(4, field->GetGPUVirtualAddress());
    list->Dispatch(tiles, 1, 1);
    uavBarrierOf(list, field);
    barrier(list, field, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    // 2. one fused pass: the pair's gate moved with the picture, the check against G, the nearer real frame's layer
    barrier(list, layerA, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, layerB, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, gate_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    barrier(list, output_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {heap_.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(transferRoot_.Get());
    list->SetPipelineState(transferPso_.Get());
    const std::array<uint32_t, kTransferConstants> tc = {width_, height_, rowPitch_, tenBit, g.gx, tiles, index, multiplier,
                                                         uint32_t(params_.blurRadius), uint32_t(params_.vetoLow), uint32_t(params_.vetoHigh),
                                                         uint32_t(params_.protectHalf), plan ? 1u : 0u, gateStride_};
    list->SetComputeRoot32BitConstants(0, kTransferConstants, tc.data(), 0);
    list->SetComputeRootShaderResourceView(1, generated->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(2, layerA->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(3, layerB->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(4, field->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(5, gate_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(6, output_->GetGPUVirtualAddress());
    bindPlan(list, 7, plan);
    list->Dispatch((width_ + 15) / 16, (height_ + 15) / 16, 1);
    uavBarrierOf(list, output_.Get());
    barrier(list, output_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, gate_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, layerB, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, layerA, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, field, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    barrier(list, generated, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    ++frames_;
    return true;
}

}  // namespace veyra::pipeline
