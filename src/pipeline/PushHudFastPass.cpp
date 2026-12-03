// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#include "veyra/pipeline/PushHudFastPass.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>

namespace veyra::pipeline {
namespace {
constexpr DXGI_FORMAT kPlanFormat = DXGI_FORMAT_R8G8_UINT, kListFormat = DXGI_FORMAT_R32_UINT, kMaskFormat = DXGI_FORMAT_R8_UINT, kWordFormat = DXGI_FORMAT_R32_UINT;
// args_ (PushHudArgs.hlsl): bytes 0-11 the tile counts (lock, clean, guard), 12 the plan's cleaned pixels, 16 the
// restriction, 20 the mark zone's tiles, 24 the tiles with anything to rebuild before the budget, 32 / 48 / 64 the
// dispatch arguments of the lock's, the pre-clean's and the guard's sparse pass.
constexpr UINT kArgsBytes = 80, kLockArgs = 32, kCleanArgs = 48, kGuardArgs = 64, kCountBytes = 28;
constexpr DXGI_FORMAT kTileFormat = DXGI_FORMAT_R8_UINT, kVoteFormat = DXGI_FORMAT_R8_UINT;
// Descriptor layouts (SRVs first, then UAVs, per set):
//   plan   { t0 guard mask, t1 guard state, t2 guard running means, t3 lock state, u0 plan, u1 lock list, u2 tile flags, u3 counts }
//   args   { t0 plan (never read), u0 counts }
//   list   { t0 tile flags, u0 clean list, u1 guard list, u2 counts }
//   vote   per (parity, source 0 / 1) { t0 A, t1 B, t2 plan, u0 vote }
//   apply  per (slot, parity, source, part) { t0 A, t1 B, t2 plan, t3 cleaned, t4 the part's tile list, t5 vote, u0 generated }
//   clean  per (parity, source 0 / 1) { t0 A, t1 B, t2 plan, t3 clean list, t4 vote, u0 cleaned }
constexpr UINT kPlanStride = 8, kListStride = 4, kVoteStride = 4, kApplyStride = 7, kCleanStride = 6, kParts = 2;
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
uint32_t code8(float v) { return pushHudGuardCode8(v); }
uint32_t mille(float v) { return uint32_t(std::floor(double(v) * 1000.0 + 0.5)); }
}  // namespace

// ---- PushHudTimer ----

const char* PushHudTimer::name(unsigned pass) {
    static const char* const names[kPasses] = {"copy", "guardMask", "guardClean", "lockUpdate", "plan", "lockCompose1", "lockCompose2", "lockCompose3",
                                               "guardCompose1", "guardCompose2", "guardCompose3", "guardVote",
                                               "evidenceReal", "evidenceRaw1", "evidenceShown1",
                                               "aimFind", "aimFill", "aimRestore1", "aimRestore2", "aimRestore3", "aimRecord"};
    return pass < kPasses ? names[pass] : "?";
}

bool PushHudTimer::initialize(ID3D12Device* device, ID3D12CommandQueue* queue) {
    heap_.Reset(); readback_.Reset(); slots_ = {}; active_ = -1; awaiting_ = -1; window_ = {}; frequency_ = 0;
    if (!device || !queue || FAILED(queue->GetTimestampFrequency(&frequency_)) || !frequency_) return false;
    D3D12_QUERY_HEAP_DESC q{};
    q.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; q.Count = kSlots * kPasses * 2;
    if (FAILED(device->CreateQueryHeap(&q, IID_PPV_ARGS(&heap_)))) { heap_.Reset(); return false; }
    readback_ = makeBuffer(device, UINT64(kSlots) * kPasses * 2 * 8, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!readback_) { heap_.Reset(); return false; }
    return true;
}

void PushHudTimer::frame(ID3D12GraphicsCommandList* list) {
    if (!heap_) return;
    if (active_ >= 0) {
        auto& s = slots_[size_t(active_)];
        s.recording = false;
        s.ended &= s.begun;
        if (s.ended && list && awaiting_ < 0) {
            for (unsigned pass = 0; pass < kPasses; ++pass)
                if (s.ended & (1u << pass)) {
                    const UINT index = UINT(active_) * kPasses * 2 + pass * 2;
                    list->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index, 2, readback_.Get(), UINT64(index) * 8);
                }
            awaiting_ = active_;
        } else s = {};
    }
    active_ = -1;
    for (unsigned i = 0; i < kSlots; ++i)
        if (!slots_[i].recording && !slots_[i].fence && int(i) != awaiting_) { slots_[i] = {}; slots_[i].recording = true; active_ = int(i); return; }
}

void PushHudTimer::mark(ID3D12GraphicsCommandList* list, Pass pass, bool end, bool critical) {
    if (active_ < 0 || !list || unsigned(pass) >= kPasses) return;
    auto& s = slots_[size_t(active_)];
    list->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(active_) * kPasses * 2 + unsigned(pass) * 2 + (end ? 1u : 0u));
    if (end) s.ended |= 1u << unsigned(pass); else s.begun |= 1u << unsigned(pass);
    if (critical) s.critical |= 1u << unsigned(pass);
}

void PushHudTimer::submitted(uint64_t fence) {
    if (awaiting_ < 0) return;
    slots_[size_t(awaiting_)].fence = fence;
    awaiting_ = -1;
}

void PushHudTimer::collect(uint64_t completedFence) {
    if (!readback_) return;
    for (unsigned i = 0; i < kSlots; ++i) {
        auto& s = slots_[i];
        if (s.recording || !s.fence || s.fence > completedFence || int(i) == awaiting_) continue;
        void* data = nullptr;
        const D3D12_RANGE range{SIZE_T(i) * kPasses * 2 * 8, SIZE_T(i + 1) * kPasses * 2 * 8};
        if (SUCCEEDED(readback_->Map(0, &range, &data)) && data) {
            const auto* values = static_cast<const uint64_t*>(data) + size_t(i) * kPasses * 2;
            double critical = 0;
            for (unsigned pass = 0; pass < kPasses; ++pass) {
                if (!(s.ended & (1u << pass))) continue;
                uint64_t begin = 0, end = 0;
                std::memcpy(&begin, values + pass * 2, 8); std::memcpy(&end, values + pass * 2 + 1, 8);
                if (end < begin) continue;
                const double ms = double(end - begin) * 1000.0 / double(frequency_);
                window_.sum[pass] += ms; window_.max[pass] = std::max(window_.max[pass], ms); ++window_.samples[pass];
                if (s.critical & (1u << pass)) critical += ms;
            }
            const D3D12_RANGE none{0, 0};
            readback_->Unmap(0, &none);
            window_.criticalSum += critical; window_.criticalMax = std::max(window_.criticalMax, critical); ++window_.frames;
        }
        s = {};
    }
}

std::string PushHudTimer::describe(const Window& w) {
    std::string out;
    for (unsigned pass = 0; pass < kPasses; ++pass)
        if (w.samples[pass]) out += std::format("{}Ms={:.3f}/{:.3f} ", name(pass), w.sum[pass] / double(w.samples[pass]), w.max[pass]);
    out += w.frames ? std::format("criticalPathMs={:.3f}/{:.3f} timedFrames={}", w.criticalSum / double(w.frames), w.criticalMax, w.frames)
                    : std::string("criticalPathMs=-1 timedFrames=0");
    return out;
}

// ---- PushHudFast ----

bool PushHudFast::supported(ID3D12Device* device, DXGI_FORMAT format) {
    if (!device) return false;
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) || !options.TypedUAVLoadAdditionalFormats) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = format;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))) return false;
    return (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0 && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
}

bool PushHudFast::initialize(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format, unsigned outputMode, const PushHudGuardParams& guardParams) {
    if (!device || !width || !height || format == DXGI_FORMAT_UNKNOWN || !supported(device, format)) return false;
    width_ = width; height_ = height; format_ = format; outputMode_ = outputMode; params_ = guardParams;
    tilesX_ = (width_ + 15) / 16; tilesY_ = (height_ + 15) / 16;
    if (uint64_t(tilesX_) * tilesY_ > 65535u) return false;   // one thread group per tile in one dispatch dimension (3840x2160: 32 400)
    plan_ = makeTexture(device, width_, height_, kPlanFormat, true);
    lockList_ = makeTexture(device, tilesX_, tilesY_, kListFormat, true);
    cleanList_ = makeTexture(device, tilesX_, tilesY_, kListFormat, true);
    guardList_ = makeTexture(device, tilesX_, tilesY_, kListFormat, true);
    tileFlags_ = makeTexture(device, tilesX_, tilesY_, kTileFormat, true);
    voteW_ = std::max<uint32_t>(1u, std::min(params_.markWindow, width_)); voteH_ = std::max<uint32_t>(1u, std::min(params_.markWindow, height_));
    vote_ = makeTexture(device, voteW_, voteH_, kVoteFormat, true);
    args_ = makeBuffer(device, kArgsBytes, D3D12_HEAP_TYPE_DEFAULT, true, D3D12_RESOURCE_STATE_COMMON);
    readback_ = makeBuffer(device, UINT64(kCountBytes) * kReadbackSlots, D3D12_HEAP_TYPE_READBACK, false, D3D12_RESOURCE_STATE_COPY_DEST);
    dummyMask_ = makeTexture(device, 1, 1, kMaskFormat, false);
    dummyWord_ = makeTexture(device, 1, 1, kWordFormat, false);
    if (!plan_ || !lockList_ || !cleanList_ || !guardList_ || !tileFlags_ || !vote_ || !args_ || !readback_ || !dummyMask_ || !dummyWord_) return false;
    plan_->SetName(L"PushFPS HUD plan"); lockList_->SetName(L"PushFPS HUD lock tiles"); cleanList_->SetName(L"PushFPS HUD clean tiles");
    guardList_->SetName(L"PushFPS HUD guard tiles"); tileFlags_->SetName(L"PushFPS HUD tile flags"); vote_->SetName(L"PushFPS HUD mark vote");
    args_->SetName(L"PushFPS HUD tile counts and dispatch arguments");
    D3D12_INDIRECT_ARGUMENT_DESC argument{};
    argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC sd{};
    sd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS); sd.NumArgumentDescs = 1; sd.pArgumentDescs = &argument;
    if (FAILED(device->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&signature_)))) return false;
    std::vector<uint8_t> cs;
    if (!plan_pass_.loadShader("PushHudPlan.dxil", cs) || !plan_pass_.create(device, cs, kPlanStride, 4, 4, kConstants)) return false;
    if (!args_pass_.loadShader("PushHudArgs.dxil", cs) || !args_pass_.create(device, cs, 2, 1, 1, 8)) return false;
    if (!list_pass_.loadShader("PushHudList.dxil", cs) || !list_pass_.create(device, cs, kListStride, 1, 3, 8)) return false;
    if (!vote_pass_.loadShader("PushHudVote.dxil", cs) || !vote_pass_.create(device, cs, 2 * 2 * kVoteStride, 3, 1, kConstants)) return false;
    if (!apply_pass_.loadShader("PushHudApply.dxil", cs) || !apply_pass_.create(device, cs, kMaxGenerated * 2 * kSources * kParts * kApplyStride, 6, 1, kConstants)) return false;
    if (!clean_pass_.loadShader("PushHudCleanSparse.dxil", cs) || !clean_pass_.create(device, cs, 2 * 2 * kCleanStride, 5, 1, kConstants)) return false;
    veyra::log::info("hud-lock", std::format("fast path created {}x{} tiles={}x{} mode={} mark={} cleanPxBudget={} centreTiles={} (learning after the generated "
                                             "frames; sparse pre-clean and sparse composes in front of them; while more pixels want a pre-clean than the "
                                             "budget, only the centre square is pre-cleaned, decided per plan from that plan's own count; "
                                             "VEYRA_TEST_RP_LEGACY_HUD_FAST or _PACKAGE17 = 1 restores Package 17's order)",
                                             width_, height_, tilesX_, tilesY_, outputMode_, params_.mark ? 1 : 0, budget_, centreTiles_));
    return true;
}

void PushHudFast::createViews(ID3D12Device* device, DescriptorStager& stager, const Views& v) {
    views_ = v;
    generatedCount_ = std::min<unsigned>(v.generatedCount, kMaxGenerated);
    generated_ = {};
    for (unsigned i = 0; i < generatedCount_; ++i) generated_[i] = v.generated ? v.generated[i] : nullptr;
    views_.generated = generated_.data();   // the caller's array does not outlive this call
    hasGuard_ = v.guardMask && v.guardState && v.guardAcc;
    stager.stageSrv(hasGuard_ ? v.guardMask : dummyMask_.Get(), nullptr, plan_pass_.heap.Get(), 0);
    stager.stageSrv(hasGuard_ ? v.guardState : dummyWord_.Get(), nullptr, plan_pass_.heap.Get(), 1);
    stager.stageSrv(hasGuard_ ? v.guardAcc : dummyWord_.Get(), nullptr, plan_pass_.heap.Get(), 2);
    stager.stageSrv(v.lockState, nullptr, plan_pass_.heap.Get(), 3);
    makeUav(device, plan_.Get(), kPlanFormat, cpuHandleOf(plan_pass_, 4));
    makeUav(device, lockList_.Get(), kListFormat, cpuHandleOf(plan_pass_, 5));
    makeUav(device, tileFlags_.Get(), kTileFormat, cpuHandleOf(plan_pass_, 6));
    makeRawUav(device, args_.Get(), kArgsBytes / 4, cpuHandleOf(plan_pass_, 7));
    stager.stageSrv(tileFlags_.Get(), nullptr, list_pass_.heap.Get(), 0);
    makeUav(device, cleanList_.Get(), kListFormat, cpuHandleOf(list_pass_, 1));
    makeUav(device, guardList_.Get(), kListFormat, cpuHandleOf(list_pass_, 2));
    makeRawUav(device, args_.Get(), kArgsBytes / 4, cpuHandleOf(list_pass_, 3));
    stager.stageSrv(plan_.Get(), nullptr, args_pass_.heap.Get(), 0);
    makeRawUav(device, args_.Get(), kArgsBytes / 4, cpuHandleOf(args_pass_, 1));
    for (unsigned parity = 0; parity < 2; ++parity) {
        ID3D12Resource* a = v.real[1 - parity];
        for (unsigned source = 0; source < kSources; ++source) {
            ID3D12Resource* b = source == Video ? v.video[parity] : source == Private ? v.real[parity] : v.held;
            if (!a || !b) continue;
            for (unsigned slot = 0; slot < generatedCount_; ++slot) {
                if (!generated_[slot]) continue;
                for (unsigned part = 0; part < kParts; ++part) {
                    const UINT base = (((slot * 2 + parity) * kSources + source) * kParts + part) * kApplyStride;
                    stager.stageSrv(a, nullptr, apply_pass_.heap.Get(), base);
                    stager.stageSrv(b, nullptr, apply_pass_.heap.Get(), base + 1);
                    stager.stageSrv(plan_.Get(), nullptr, apply_pass_.heap.Get(), base + 2);
                    stager.stageSrv(v.cleaned ? v.cleaned : b, nullptr, apply_pass_.heap.Get(), base + 3);
                    stager.stageSrv(part == 0 ? lockList_.Get() : guardList_.Get(), nullptr, apply_pass_.heap.Get(), base + 4);
                    stager.stageSrv(vote_.Get(), nullptr, apply_pass_.heap.Get(), base + 5);
                    makeUav(device, generated_[slot], format_, cpuHandleOf(apply_pass_, base + 6));
                }
            }
            if (source == Held) continue;
            const UINT voteBase = (parity * 2 + source) * kVoteStride;
            stager.stageSrv(a, nullptr, vote_pass_.heap.Get(), voteBase);
            stager.stageSrv(b, nullptr, vote_pass_.heap.Get(), voteBase + 1);
            stager.stageSrv(plan_.Get(), nullptr, vote_pass_.heap.Get(), voteBase + 2);
            makeUav(device, vote_.Get(), kVoteFormat, cpuHandleOf(vote_pass_, voteBase + 3));
            if (!v.cleaned) continue;
            const UINT base = (parity * 2 + source) * kCleanStride;
            stager.stageSrv(a, nullptr, clean_pass_.heap.Get(), base);
            stager.stageSrv(b, nullptr, clean_pass_.heap.Get(), base + 1);
            stager.stageSrv(plan_.Get(), nullptr, clean_pass_.heap.Get(), base + 2);
            stager.stageSrv(cleanList_.Get(), nullptr, clean_pass_.heap.Get(), base + 3);
            stager.stageSrv(vote_.Get(), nullptr, clean_pass_.heap.Get(), base + 4);
            makeUav(device, v.cleaned, format_, cpuHandleOf(clean_pass_, base + 5));
        }
    }
}

bool PushHudFast::plan(ID3D12GraphicsCommandList* list, StateTracker& tracker, bool guardOn) {
    if (!list || !views_.lockState) return false;
    const bool guard = guardOn && hasGuard_;
    // PushHudArgs, one thread: 0 clears the counters, 1 decides this plan's restriction, 2 writes the dispatch arguments.
    const auto args = [&](uint32_t mode) {
        float c[8]{};
        c[0] = bitsOf(mode); c[1] = bitsOf(tilesX_ * tilesY_); c[2] = bitsOf(budget_);
        args_pass_.bind(list, c, gpuHandleOf(args_pass_, 0).ptr, gpuHandleOf(args_pass_, 1).ptr);
        list->Dispatch(1, 1, 1);
        tracker.uavBarrier(list, args_.Get());
    };
    tracker.transition(list, args_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, plan_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    args(0);
    if (hasGuard_) {
        tracker.transition(list, views_.guardMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        tracker.transition(list, views_.guardState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        tracker.transition(list, views_.guardAcc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    } else {
        tracker.transition(list, dummyMask_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        tracker.transition(list, dummyWord_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    tracker.transition(list, views_.lockState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, plan_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, lockList_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tracker.transition(list, tileFlags_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {
        float c[kConstants]{};
        c[0] = bitsOf(width_); c[1] = bitsOf(height_); c[2] = bitsOf(tilesX_);
        c[3] = bitsOf((guard ? 1u : 0u) | (guard && params_.mark ? 2u : 0u) | 4u);
        c[4] = bitsOf(params_.grow); c[5] = bitsOf(params_.markReach); c[6] = bitsOf(params_.markSoft); c[7] = bitsOf(outputMode_);
        c[8] = bitsOf(views_.winX); c[9] = bitsOf(views_.winY); c[10] = bitsOf(views_.winW); c[11] = bitsOf(views_.winH);
        c[12] = bitsOf(mille(params_.markShare)); c[13] = bitsOf(4u * code8(params_.move)); c[15] = bitsOf(tilesY_);
        plan_pass_.bind(list, c, gpuHandleOf(plan_pass_, 0).ptr, gpuHandleOf(plan_pass_, 4).ptr);
        list->Dispatch(tilesX_, tilesY_, 1);
    }
    tracker.uavBarrier(list, plan_.Get());
    tracker.uavBarrier(list, lockList_.Get());
    tracker.uavBarrier(list, tileFlags_.Get());
    tracker.uavBarrier(list, args_.Get());
    tracker.transition(list, plan_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    args(1);
    {   // The guard's two lists, by this plan's rule (PushHudList).
        tracker.transition(list, tileFlags_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        tracker.transition(list, cleanList_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        tracker.transition(list, guardList_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        float c[8]{};
        c[0] = bitsOf(tilesX_); c[1] = bitsOf(tilesY_); c[2] = bitsOf(centreTiles_);
        list_pass_.bind(list, c, gpuHandleOf(list_pass_, 0).ptr, gpuHandleOf(list_pass_, 1).ptr);
        list->Dispatch((tilesX_ + 7) / 8, (tilesY_ + 7) / 8, 1);
        tracker.uavBarrier(list, cleanList_.Get());
        tracker.uavBarrier(list, guardList_.Get());
        tracker.uavBarrier(list, args_.Get());
    }
    args(2);
    // The counts into this frame's readback slot (read once its fence completed).
    const unsigned slot = nextSlot_;
    nextSlot_ = (nextSlot_ + 1) % kReadbackSlots;
    tracker.transition(list, args_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback_.Get(), UINT64(slot) * kCountBytes, args_.Get(), 0, kCountBytes);
    slotFence_[slot] = 0;
    pendingSlot_ = slot;
    tracker.transition(list, args_.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    tracker.transition(list, lockList_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, cleanList_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, guardList_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, views_.lockState, D3D12_RESOURCE_STATE_COMMON);
    if (hasGuard_) {
        tracker.transition(list, views_.guardMask, D3D12_RESOURCE_STATE_COMMON);
        tracker.transition(list, views_.guardState, D3D12_RESOURCE_STATE_COMMON);
        tracker.transition(list, views_.guardAcc, D3D12_RESOURCE_STATE_COMMON);
    }
    planned_ = true;
    return true;
}

bool PushHudFast::vote(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source) {
    votedPair_ = false;
    restorePair_ = restoreNext_;   // this pair restores the zone of a rule switched off (setMark)
    restoreNext_ = false;
    if (!list || parity > 1 || source > Private) return false;
    if (!(params_.mark || restorePair_) || !planned_ || !hasGuard_ || !views_.winW || !views_.winH) return true;   // nothing reads the vote
    ID3D12Resource* a = views_.real[1 - parity];
    ID3D12Resource* b = source == Video ? views_.video[parity] : views_.real[parity];
    if (!a || !b) return false;
    votedPair_ = true;
    tracker.transition(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, vote_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float c[kConstants]{};
    c[0] = bitsOf(width_); c[1] = bitsOf(height_); c[2] = bitsOf(views_.winX); c[3] = bitsOf(outputMode_);
    c[4] = params_.hold;
    c[8] = bitsOf(views_.winY); c[9] = bitsOf(std::min(views_.winW, voteW_)); c[10] = bitsOf(params_.markRing); c[11] = bitsOf(mille(params_.markVote));
    c[12] = bitsOf(code8(params_.markCap)); c[13] = bitsOf(std::min(views_.winH, voteH_));
    const UINT base = (parity * 2 + unsigned(source)) * kVoteStride;
    vote_pass_.bind(list, c, gpuHandleOf(vote_pass_, base).ptr, gpuHandleOf(vote_pass_, base + 3).ptr);
    list->Dispatch((std::min(views_.winW, voteW_) + 7) / 8, (std::min(views_.winH, voteH_) + 7) / 8, 1);
    tracker.uavBarrier(list, vote_.Get());
    tracker.transition(list, vote_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, a, D3D12_RESOURCE_STATE_COMMON);
    ++votes_;
    return true;
}

bool PushHudFast::clean(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned parity, Source source) {
    if (!list || parity > 1 || source > Private || !planned_ || !views_.cleaned) return false;
    ID3D12Resource* a = views_.real[1 - parity];
    ID3D12Resource* b = source == Video ? views_.video[parity] : views_.real[parity];
    if (!a || !b) return false;
    tracker.transition(list, b, D3D12_RESOURCE_STATE_COPY_SOURCE);
    tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyResource(views_.cleaned, b);
    tracker.transition(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float c[kConstants]{};
    c[0] = bitsOf(width_); c[1] = bitsOf(height_); c[2] = bitsOf(tilesX_); c[3] = bitsOf(outputMode_);
    c[4] = params_.hold;
    c[8] = bitsOf(markReady() ? 8u : 0u); c[9] = bitsOf(params_.markReach); c[10] = bitsOf(windowXY()); c[11] = bitsOf(windowWH());
    c[13] = bitsOf(params_.markMinCore); c[14] = bitsOf(params_.grow); c[15] = bitsOf(params_.fillReach);
    tracker.transition(list, vote_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const UINT base = (parity * 2 + unsigned(source)) * kCleanStride;
    clean_pass_.bind(list, c, gpuHandleOf(clean_pass_, base).ptr, gpuHandleOf(clean_pass_, base + 5).ptr);
    list->ExecuteIndirect(signature_.Get(), 1, args_.Get(), kCleanArgs, nullptr, 0);
    tracker.uavBarrier(list, views_.cleaned);
    tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, a, D3D12_RESOURCE_STATE_COMMON);
    ++cleans_;
    return true;
}

bool PushHudFast::apply(ID3D12GraphicsCommandList* list, StateTracker& tracker, unsigned slot, unsigned parity, float t, Source source, Part part,
                        bool cleanedPair) {
    if (!list || slot >= generatedCount_ || parity > 1 || source >= kSources || !planned_ || !generated_[slot]) return false;
    ID3D12Resource* a = views_.real[1 - parity];
    ID3D12Resource* b = source == Video ? views_.video[parity] : source == Private ? views_.real[parity] : views_.held;
    if (!a || !b) return false;
    const bool guard = part == Part::Guard;
    if (guard && !hasGuard_) return false;
    const bool withCleaned = guard && cleanedPair && views_.cleaned && source != Held;
    tracker.transition(list, a, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (views_.cleaned) tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    tracker.transition(list, generated_[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    float c[kConstants]{};
    c[0] = bitsOf(width_); c[1] = bitsOf(height_); c[2] = bitsOf(tilesX_); c[3] = bitsOf(outputMode_);
    c[4] = source == Held ? 1.0f : std::clamp(t, 0.0f, 1.0f); c[5] = params_.hold; c[6] = params_.move; c[7] = params_.backgroundMatch;
    const uint32_t zoneFlags = markReady() ? 8u : (restorePair_ && votedPair_) ? (8u | 32u) : 0u;
    c[8] = bitsOf(guard ? (1u | (withCleaned ? 2u : 0u) | zoneFlags) : (16u | (source == Held ? 4u : 0u)));
    c[9] = bitsOf(params_.markReach); c[10] = bitsOf(windowXY()); c[11] = bitsOf(windowWH());
    c[12] = bitsOf(code8(params_.markCap)); c[13] = bitsOf(params_.markMinCore); c[14] = bitsOf(params_.grow);
    tracker.transition(list, vote_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const UINT base = (((slot * 2 + parity) * kSources + unsigned(source)) * kParts + (guard ? 1u : 0u)) * kApplyStride;
    apply_pass_.bind(list, c, gpuHandleOf(apply_pass_, base).ptr, gpuHandleOf(apply_pass_, base + 6).ptr);
    list->ExecuteIndirect(signature_.Get(), 1, args_.Get(), guard ? kGuardArgs : kLockArgs, nullptr, 0);
    tracker.uavBarrier(list, generated_[slot]);
    tracker.transition(list, generated_[slot], D3D12_RESOURCE_STATE_COMMON);
    if (views_.cleaned) tracker.transition(list, views_.cleaned, D3D12_RESOURCE_STATE_COMMON);
    tracker.transition(list, b, D3D12_RESOURCE_STATE_COMMON);
    if (a != b) tracker.transition(list, a, D3D12_RESOURCE_STATE_COMMON);
    ++applies_;
    return true;
}

void PushHudFast::submitted(uint64_t fence) {
    if (pendingSlot_ < kReadbackSlots) slotFence_[pendingSlot_] = fence;
    pendingSlot_ = kReadbackSlots;
}

void PushHudFast::collect(uint64_t completedFence) {
    unsigned best = kReadbackSlots;
    for (unsigned i = 0; i < kReadbackSlots; ++i)
        if (slotFence_[i] && slotFence_[i] <= completedFence && slotFence_[i] > newestReadFence_ && (best == kReadbackSlots || slotFence_[i] > slotFence_[best])) best = i;
    if (best == kReadbackSlots) return;
    void* data = nullptr;
    const D3D12_RANGE range{SIZE_T(best) * kCountBytes, SIZE_T(best + 1) * kCountBytes};
    if (FAILED(readback_->Map(0, &range, &data)) || !data) return;
    uint32_t v[7]{};
    std::memcpy(v, static_cast<const uint8_t*>(data) + SIZE_T(best) * kCountBytes, sizeof(v));
    const D3D12_RANGE none{0, 0};
    readback_->Unmap(0, &none);
    lockTiles_ = v[0]; cleanTiles_ = v[1]; guardTiles_ = v[2]; cleanWanted_ = v[3]; restricted_ = v[4] != 0; zoneTiles_ = v[5]; cleanTilesAll_ = v[6];
    ++plans_;
    newestReadFence_ = slotFence_[best];
}

}  // namespace veyra::pipeline
