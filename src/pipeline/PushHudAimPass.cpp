// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#include "veyra/pipeline/PushHudAimPass.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <format>

namespace veyra::pipeline {
namespace {
float bitsOf(uint32_t v) { return std::bit_cast<float>(v); }
ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* device, UINT64 bytes, D3D12_HEAP_TYPE heap, bool uav, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
    bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    ComPtr<ID3D12Resource> r;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
    return r;
}
void makeRawUav(ID3D12Device* device, ID3D12Resource* buffer, UINT words, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_R32_TYPELESS; uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uav.Buffer.NumElements = words; uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView(buffer, nullptr, &uav, handle);
}
constexpr UINT64 kRecordStride = 256;
}  // namespace

bool PushHudAimPass::initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format) {
    ready_ = viewsReady_ = false;
    if (!device || !formatSupported(format) || width < kMinSide || height < kMinSide) return false;
    width_ = width; height_ = height; format_ = format; tenBit_ = format == DXGI_FORMAT_R10G10B10A2_UNORM;
    winX_ = width_ / 2 - kPushHudAimWindow / 2; winY_ = height_ / 2 - kPushHudAimWindow / 2;
    for (auto& r : region_) r = makeTexture(device, kPushHudAimWindow, kPushHudAimWindow, DXGI_FORMAT_R8_UINT, true);
    for (auto& c : coarse_) c = makeTexture(device, kPushHudAimRegion, kPushHudAimRegion, DXGI_FORMAT_R16_UINT, true);
    for (auto& w : window_) w = makeTexture(device, kPushHudAimWindow, kPushHudAimWindow, format_, false);
    state_ = makeBuffer(device, kStateBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON);
    search_ = makeBuffer(device, kSearchBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON);
    fine_ = makeBuffer(device, kFineBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON);
    planes_ = makeBuffer(device, kPlanesBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON);
    zeros_ = makeBuffer(device, kStateBytes, D3D12_HEAP_TYPE_UPLOAD, false, D3D12_RESOURCE_STATE_GENERIC_READ);
    readback_ = makeBuffer(device, kRecordStride * kRecordSlots, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!region_[0] || !region_[1] || !coarse_[0] || !coarse_[1] || !window_[0] || !window_[1] || !state_ || !search_ || !fine_ || !planes_ || !zeros_ ||
        !readback_) return false;
    {
        void* zero = nullptr;
        if (FAILED(zeros_->Map(0, nullptr, &zero)) || !zero) return false;
        std::memset(zero, 0, kStateBytes);
        zeros_->Unmap(0, nullptr);
    }
    region_[0]->SetName(L"PushFPS aim refill region 0"); region_[1]->SetName(L"PushFPS aim refill region 1");
    coarse_[0]->SetName(L"PushFPS aim refill coarse 0"); coarse_[1]->SetName(L"PushFPS aim refill coarse 1");
    state_->SetName(L"PushFPS aim refill record");
    std::vector<uint8_t> cs;
    if (!seed_pass_.loadShader("PushHudAimSeed.dxil", cs) || !seed_pass_.create(device, cs, 2 * kSources * kSeedStride, 5, 3, kConstants)) return false;
    if (!coarse_pass_.loadShader("PushHudAimCoarse.dxil", cs) || !coarse_pass_.create(device, cs, 2 * kSources * kCoarseStride, 1, 1, kConstants)) return false;
    if (!search_pass_.loadShader("PushHudAimSearch.dxil", cs) || !search_pass_.create(device, cs, 2 * kSearchStride, 2, 2, kConstants)) return false;
    if (!fine_pass_.loadShader("PushHudAimFine.dxil", cs) || !fine_pass_.create(device, cs, 2 * kSources * kFineStride, 4, 3, kConstants)) return false;
    if (!core_pass_.loadShader("PushHudAimCore.dxil", cs) || !core_pass_.create(device, cs, 2 * kSources * kCoreStride, 2, 3, kConstants)) return false;
    if (!region_pass_.loadShader("PushHudAimRegion.dxil", cs) || !region_pass_.create(device, cs, 2 * kSources * kRegionStride, 3, 3, kConstants)) return false;
    if (!check_pass_.loadShader("PushHudAimCheck.dxil", cs) || !check_pass_.create(device, cs, 2 * kSources * kCheckStride, 3, 2, kConstants)) return false;
    if (!fill_pass_.loadShader("PushHudAimFill.dxil", cs) || !fill_pass_.create(device, cs, 2 * kSources * kFillStride, 3, 4, kConstants)) return false;
    if (!restore_pass_.loadShader("PushHudAimRestore.dxil", cs) || !restore_pass_.create(device, cs, kMaxGenerated * 2 * kSources * kRestoreStride, 4, 2, kConstants)) return false;
    ready_ = true;
    veyra::log::info("hud-guard", std::format("aim refill created {}x{} {} (stream s14-xhair: what HUD Guard rebuilt in the 128 x 128 px aim window, the "
                                              "mark pixels it encloses or that do not move with the background, are refilled with the scenery moved from "
                                              "the frame before, and restored where both real frames agree; VEYRA_TEST_RP_LEGACY_HUD_REFILL or _PACKAGE18 "
                                              "= 1 restores Package 18)", width_, height_, tenBit_ ? "hdr10" : "sdr"));
    return true;
}

void PushHudAimPass::createViews(ID3D12Device* device, DescriptorStager& stager, const Views& v) {
    views_ = v;
    generatedCount_ = std::min<unsigned>(v.generatedCount, kMaxGenerated);
    generated_ = {};
    for (unsigned i = 0; i < generatedCount_; ++i) generated_[i] = v.generated ? v.generated[i] : nullptr;
    views_.generated = generated_.data();
    viewsReady_ = ready_ && v.cleaned && v.plan && v.real[0] && v.real[1] && v.video[0] && v.video[1];
    if (!viewsReady_) return;
    for (unsigned parity = 0; parity < 2; ++parity) {
        ID3D12Resource* a = v.real[1 - parity];
        for (unsigned source = 0; source < kSources; ++source) {
            ID3D12Resource* b = bOf(parity, Source(source));
            const UINT set = parity * kSources + source;
            UINT base = set * kSeedStride;
            stager.stageSrv(b, nullptr, seed_pass_.heap.Get(), base);
            stager.stageSrv(v.cleaned, nullptr, seed_pass_.heap.Get(), base + 1);
            stager.stageSrv(v.plan, nullptr, seed_pass_.heap.Get(), base + 2);
            stager.stageSrv(region_[1 - parity].Get(), nullptr, seed_pass_.heap.Get(), base + 3);
            stager.stageSrv(a, nullptr, seed_pass_.heap.Get(), base + 4);
            makeUav(device, region_[parity].Get(), DXGI_FORMAT_R8_UINT, cpuHandleOf(seed_pass_, base + 5));
            makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(seed_pass_, base + 6));
            makeRawUav(device, planes_.Get(), kPlanesBytes / 4, cpuHandleOf(seed_pass_, base + 7));
            base = set * kCoarseStride;
            stager.stageSrv(b, nullptr, coarse_pass_.heap.Get(), base);
            makeUav(device, coarse_[parity].Get(), DXGI_FORMAT_R16_UINT, cpuHandleOf(coarse_pass_, base + 1));
            base = set * kFineStride;
            stager.stageSrv(a, nullptr, fine_pass_.heap.Get(), base);
            stager.stageSrv(b, nullptr, fine_pass_.heap.Get(), base + 1);
            stager.stageSrv(coarse_[1 - parity].Get(), nullptr, fine_pass_.heap.Get(), base + 2);
            stager.stageSrv(coarse_[parity].Get(), nullptr, fine_pass_.heap.Get(), base + 3);
            makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(fine_pass_, base + 4));
            makeRawUav(device, search_.Get(), kSearchBytes / 4, cpuHandleOf(fine_pass_, base + 5));
            makeRawUav(device, fine_.Get(), kFineBytes / 4, cpuHandleOf(fine_pass_, base + 6));
            base = set * kCoreStride;
            stager.stageSrv(a, nullptr, core_pass_.heap.Get(), base);
            stager.stageSrv(b, nullptr, core_pass_.heap.Get(), base + 1);
            makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(core_pass_, base + 2));
            makeRawUav(device, planes_.Get(), kPlanesBytes / 4, cpuHandleOf(core_pass_, base + 3));
            makeRawUav(device, fine_.Get(), kFineBytes / 4, cpuHandleOf(core_pass_, base + 4));
            base = set * kRegionStride;
            stager.stageSrv(a, nullptr, region_pass_.heap.Get(), base);
            stager.stageSrv(b, nullptr, region_pass_.heap.Get(), base + 1);
            stager.stageSrv(window_[1 - parity].Get(), nullptr, region_pass_.heap.Get(), base + 2);
            makeUav(device, region_[parity].Get(), DXGI_FORMAT_R8_UINT, cpuHandleOf(region_pass_, base + 3));
            makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(region_pass_, base + 4));
            makeRawUav(device, planes_.Get(), kPlanesBytes / 4, cpuHandleOf(region_pass_, base + 5));
            base = set * kCheckStride;
            stager.stageSrv(a, nullptr, check_pass_.heap.Get(), base);
            stager.stageSrv(b, nullptr, check_pass_.heap.Get(), base + 1);
            stager.stageSrv(window_[1 - parity].Get(), nullptr, check_pass_.heap.Get(), base + 2);
            makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(check_pass_, base + 3));
            makeRawUav(device, planes_.Get(), kPlanesBytes / 4, cpuHandleOf(check_pass_, base + 4));
            base = set * kFillStride;
            stager.stageSrv(a, nullptr, fill_pass_.heap.Get(), base);
            stager.stageSrv(b, nullptr, fill_pass_.heap.Get(), base + 1);
            stager.stageSrv(window_[1 - parity].Get(), nullptr, fill_pass_.heap.Get(), base + 2);
            makeUav(device, region_[parity].Get(), DXGI_FORMAT_R8_UINT, cpuHandleOf(fill_pass_, base + 3));
            makeUav(device, v.cleaned, format_, cpuHandleOf(fill_pass_, base + 4));
            makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(fill_pass_, base + 5));
            makeRawUav(device, planes_.Get(), kPlanesBytes / 4, cpuHandleOf(fill_pass_, base + 6));
            for (unsigned slot = 0; slot < generatedCount_; ++slot) {
                if (!generated_[slot]) continue;
                base = ((slot * 2 + parity) * kSources + source) * kRestoreStride;
                stager.stageSrv(a, nullptr, restore_pass_.heap.Get(), base);
                stager.stageSrv(b, nullptr, restore_pass_.heap.Get(), base + 1);
                stager.stageSrv(region_[1 - parity].Get(), nullptr, restore_pass_.heap.Get(), base + 2);
                stager.stageSrv(region_[parity].Get(), nullptr, restore_pass_.heap.Get(), base + 3);
                makeUav(device, generated_[slot], format_, cpuHandleOf(restore_pass_, base + 4));
                makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(restore_pass_, base + 5));
            }
        }
        const UINT base = parity * kSearchStride;
        stager.stageSrv(coarse_[1 - parity].Get(), nullptr, search_pass_.heap.Get(), base);
        stager.stageSrv(coarse_[parity].Get(), nullptr, search_pass_.heap.Get(), base + 1);
        makeRawUav(device, state_.Get(), kStateBytes / 4, cpuHandleOf(search_pass_, base + 2));
        makeRawUav(device, search_.Get(), kSearchBytes / 4, cpuHandleOf(search_pass_, base + 3));
    }
}

void PushHudAimPass::constants(float* c, unsigned parity, uint32_t flags, float t, unsigned index) const {
    c[0] = bitsOf(width_); c[1] = bitsOf(height_); c[2] = bitsOf(winX_); c[3] = bitsOf(winY_);
    c[4] = bitsOf(tenBit_ ? 1u : 0u); c[5] = bitsOf(parity); c[6] = bitsOf(frame_); c[7] = bitsOf(flags);
    c[10] = t; c[12] = bitsOf(index);
}

bool PushHudAimPass::find(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source, bool reset) {
    found_ = false;
    if (!viewsReady_ || !list || parity > 1 || source >= kSources) return false;
    ID3D12Resource* a = views_.real[1 - parity];
    ID3D12Resource* b = bOf(parity, source);
    const bool aCoarse = coarseFrame_[1 - parity] != 0 && coarseFrame_[1 - parity] + 1 == frame_;
    const bool aRegion = regionFrame_[1 - parity] != 0 && regionFrame_[1 - parity] + 1 == frame_;
    const bool aWindow = windowFrame_[1 - parity] != 0 && windowFrame_[1 - parity] + 1 == frame_;
    flagsNow_ = (aCoarse ? 1u : 0u) | (reset ? 2u : 0u) | (aRegion ? 4u : 0u) | (aWindow ? 8u : 0u);
    float c[kConstants]{};
    constants(c, parity, flagsNow_, 0.0f, 0);
    const UINT set = parity * kSources + unsigned(source);
    // A fresh record: the seed pass's groups add to it.
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(state_.Get(), 0, zeros_.Get(), 0, kStateBytes);
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (a != b) tracker.transition(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, views_.plan, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, region_[1 - parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, region_[parity].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, planes_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    seed_pass_.bind(list, c, gpuHandleOf(seed_pass_, set * kSeedStride).ptr, gpuHandleOf(seed_pass_, set * kSeedStride + 5).ptr);
    list->Dispatch(kPixelGroups, 1, 1);
    tracker.uavBarrier(list, state_.Get());
    tracker.uavBarrier(list, region_[parity].Get());
    tracker.uavBarrier(list, planes_.Get());
    tracker.transition(list, coarse_[parity].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    coarse_pass_.bind(list, c, gpuHandleOf(coarse_pass_, set * kCoarseStride).ptr, gpuHandleOf(coarse_pass_, set * kCoarseStride + 1).ptr);
    list->Dispatch((kPushHudAimRegion + 7) / 8, (kPushHudAimRegion + 7) / 8, 1);
    tracker.uavBarrier(list, coarse_[parity].Get());
    tracker.transition(list, coarse_[parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, coarse_[1 - parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    coarseFrame_[parity] = frame_;
    // The search and the candidates read the record: without a seed they end at once (their dispatch costs nothing more).
    tracker.transition(list, search_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    search_pass_.bind(list, c, gpuHandleOf(search_pass_, parity * kSearchStride).ptr, gpuHandleOf(search_pass_, parity * kSearchStride + 2).ptr);
    list->Dispatch(kSearchGroups, 1, 1);
    tracker.uavBarrier(list, search_.Get());
    tracker.transition(list, fine_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    fine_pass_.bind(list, c, gpuHandleOf(fine_pass_, set * kFineStride).ptr, gpuHandleOf(fine_pass_, set * kFineStride + 4).ptr);
    list->Dispatch(kPushHudAimFineSide * kPushHudAimFineSide + 2, 1, 1);   // + the unmoved candidate and the unique-minimum test
    tracker.uavBarrier(list, fine_.Get());
    found_ = true;
    return true;
}

bool PushHudAimPass::fill(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source) {
    if (!found_ || !list) return false;
    found_ = false;
    ID3D12Resource* a = views_.real[1 - parity];
    ID3D12Resource* b = bOf(parity, source);
    tracker.transition(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, window_[1 - parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, region_[parity].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, planes_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, fine_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float c[kConstants]{};
    constants(c, parity, flagsNow_, 0.0f, 0);
    const UINT set = parity * kSources + unsigned(source);
    // Four passes of 64 groups (one pixel per thread); without a seed each ends at once. Every pass reads what the one
    // before wrote in the record and the planes.
    core_pass_.bind(list, c, gpuHandleOf(core_pass_, set * kCoreStride).ptr, gpuHandleOf(core_pass_, set * kCoreStride + 2).ptr);
    list->Dispatch(kPixelGroups, 1, 1);
    tracker.uavBarrier(list, state_.Get());
    tracker.uavBarrier(list, planes_.Get());
    region_pass_.bind(list, c, gpuHandleOf(region_pass_, set * kRegionStride).ptr, gpuHandleOf(region_pass_, set * kRegionStride + 3).ptr);
    list->Dispatch(kPixelGroups, 1, 1);
    tracker.uavBarrier(list, state_.Get());
    tracker.uavBarrier(list, planes_.Get());
    tracker.uavBarrier(list, region_[parity].Get());
    check_pass_.bind(list, c, gpuHandleOf(check_pass_, set * kCheckStride).ptr, gpuHandleOf(check_pass_, set * kCheckStride + 3).ptr);
    list->Dispatch(kPixelGroups, 1, 1);
    tracker.uavBarrier(list, state_.Get());
    fill_pass_.bind(list, c, gpuHandleOf(fill_pass_, set * kFillStride).ptr, gpuHandleOf(fill_pass_, set * kFillStride + 3).ptr);
    list->Dispatch(kPixelGroups, 1, 1);
    tracker.uavBarrier(list, views_.cleaned);
    tracker.uavBarrier(list, region_[parity].Get());
    tracker.uavBarrier(list, state_.Get());
    // The generator's input of B in the window, kept for the next pair's fill.
    {
        tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_COPY_SOURCE);
        tracker.transition(list, window_[parity].Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = window_[parity].Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = 0;
        src.pResource = views_.cleaned; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
        const D3D12_BOX box{winX_, winY_, 0, winX_ + kPushHudAimWindow, winY_ + kPushHudAimWindow, 1};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        tracker.transition(list, window_[parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        windowFrame_[parity] = frame_;
    }
    // Buffers decay to COMMON at the end of the list: leave every one there, and the real frames as the HUD block does.
    tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, search_.Get(), D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, fine_.Get(), D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, planes_.Get(), D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, a, D3D12_RESOURCE_STATE_COMMON);
    regionFrame_[parity] = frame_;
    pairReady_ = true;
    return true;
}

bool PushHudAimPass::restore(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned slot, unsigned parity, Source source, float t, unsigned index) {
    if (!pairReady_ || !list || slot >= generatedCount_ || !generated_[slot] || parity > 1 || source >= kSources) return false;
    ID3D12Resource* a = views_.real[1 - parity];
    ID3D12Resource* b = bOf(parity, source);
    tracker.transition(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, region_[0].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, region_[1].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, generated_[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float c[kConstants]{};
    constants(c, parity, flagsNow_, std::clamp(t, 0.0f, 1.0f), index);
    const UINT base = ((slot * 2 + parity) * kSources + unsigned(source)) * kRestoreStride;
    restore_pass_.bind(list, c, gpuHandleOf(restore_pass_, base).ptr, gpuHandleOf(restore_pass_, base + 4).ptr);
    list->Dispatch(kPixelGroups, 1, 1);
    tracker.uavBarrier(list, generated_[slot]);
    tracker.uavBarrier(list, state_.Get());
    tracker.transition(list, generated_[slot], D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_COMMON);
    if (a != b) tracker.transition(list, a, D3D12_RESOURCE_STATE_COMMON);
    return true;
}

bool PushHudAimPass::record(ID3D12GraphicsCommandList* list, StateTracker& tracker) {
    if (!viewsReady_ || !list || recorded_ || !pairReady_) return false;
    const unsigned slot = nextSlot_;
    if (slotBusy_[slot]) return false;   // never wait: this frame is not counted
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback_.Get(), UINT64(slot) * kRecordStride, state_.Get(), 0, kStateBytes);
    tracker.transition(list, state_.Get(), D3D12_RESOURCE_STATE_COMMON);
    slotFrame_[slot] = frame_; slotBusy_[slot] = true; slotFence_[slot] = 0;
    pendingSlot_ = slot;
    nextSlot_ = (slot + 1) % kRecordSlots;
    recorded_ = true;
    return true;
}

void PushHudAimPass::submittedRecord(uint64_t fence) {
    if (pendingSlot_ < kRecordSlots) slotFence_[pendingSlot_] = fence;
    pendingSlot_ = kRecordSlots;
}

void PushHudAimPass::collect(uint64_t completedFence) {
    if (!ready_) return;
    for (;;) {
        unsigned slot = kRecordSlots;
        for (unsigned i = 0; i < kRecordSlots; ++i)
            if (slotBusy_[i] && slotFence_[i] && slotFence_[i] <= completedFence && (slot == kRecordSlots || slotFrame_[i] < slotFrame_[slot])) slot = i;
        if (slot == kRecordSlots) return;
        slotBusy_[slot] = false;
        void* data = nullptr;
        const D3D12_RANGE range{SIZE_T(slot) * SIZE_T(kRecordStride), SIZE_T(slot) * SIZE_T(kRecordStride) + kStateBytes};
        if (FAILED(readback_->Map(0, &range, &data)) || !data) continue;
        uint32_t w[kStateBytes / 4]{};
        std::memcpy(w, static_cast<const uint8_t*>(data) + SIZE_T(slot) * SIZE_T(kRecordStride), sizeof(w));
        const D3D12_RANGE none{0, 0};
        readback_->Unmap(0, &none);
        if (w[12] != slotFrame_[slot]) continue;   // not this frame's record
        Result r;
        r.frame = slotFrame_[slot];
        r.seed = (w[4] & 2u) != 0; r.trusted = (w[4] & 4u) != 0; r.checkFailed = (w[4] & 8u) != 0; r.coreLost = (w[4] & 16u) != 0;
        r.ambiguous = (w[4] & 32u) != 0;
        r.dx = std::bit_cast<int32_t>(w[6]); r.dy = std::bit_cast<int32_t>(w[7]);
        r.seedPx = w[5]; r.regionPx = w[13]; r.filled = w[10]; r.moved = w[11];
        for (unsigned k = 0; k < 4; ++k) r.restored += w[16 + k];
        results_[r.frame % results_.size()] = r;
        ++counters_.frames;
        counters_.seeded += r.seed ? 1u : 0u; counters_.trusted += r.trusted ? 1u : 0u; counters_.checkFailed += r.checkFailed ? 1u : 0u;
        counters_.coreLost += r.coreLost ? 1u : 0u; counters_.ambiguous += r.ambiguous ? 1u : 0u;
        counters_.seedPx += r.seedPx; counters_.regionPx += r.regionPx; counters_.filled += r.filled; counters_.moved += r.moved; counters_.restored += r.restored;
    }
}

bool PushHudAimPass::result(uint32_t frame, Result& out) const {
    const auto& r = results_[frame % results_.size()];
    if (frame == 0 || r.frame != frame) return false;
    out = r;
    return true;
}

std::string PushHudAimPass::describe(const Window& w) {
    return std::format(" aimFrames={} aimSeeded={} aimTrusted={} aimAmbiguous={} aimCheckFailed={} aimCoreLost={} aimSeedPx={} aimRegionPx={} aimFilledPx={} "
                       "aimMovedPx={} aimRestoredPx={}", w.frames, w.seeded, w.trusted, w.ambiguous, w.checkFailed, w.coreLost, w.seedPx, w.regionPx, w.filled,
                       w.moved, w.restored);
}

}  // namespace veyra::pipeline
