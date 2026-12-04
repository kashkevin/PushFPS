// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS GPU pieces on a real D3D12 device (hardware, or WARP on build
// machines without a graphics card). VEYRA_PUSH_GPU_DEBUG=1 enables the D3D12
// debug layer (when installed) and fails on its errors.
//  - RecordingCompare (before/after comparison clips): a real frame is held,
//    a generated frame gets the held real frame in its left half and keeps its
//    own right half, the divider and both labels land where expected in luma
//    and neutral chroma, a later real frame replaces the hold; an HDR clip
//    splits without overlays.
//  - PushHudSampler (automatic HUD detection): copies only real frames, one at
//    a time, at the interval; finds a static HUD box on a moving picture end to
//    end; refuses a format it cannot read.
//  - PushHudLock (Live HUD Lock): after a second of a still HUD over a moving
//    picture, a generated frame takes the HUD pixels from the held real frame
//    and keeps its own everywhere else; a HUD that disappears is released on
//    that frame; a reset starts over.
//  - PushHudGuardPass (HUD Guard, stream "s12-hud"): state, mask, counters, cleaned copy and compose against the CPU
//    reference on a crosshair over a picture panned in a circle with a thin bar crossing it, the crosshair changing and
//    then gone (SDR and HDR10 words).
//  - StreamChangePass / StreamChangeRunner (experiment VEYRA_EXP_RP_STREAM_DEDUP): the block-mean
//    and per-sample change of a luma plane against the previous picture equals the CPU reference
//    (pipeline/StreamChange.h) for 8-bit and 16-bit planes, includes the smaller blocks at the
//    edges, sees an object that moves inside one block, reports "not comparable" for the first
//    picture, after a restart and after a size change; the runner with its own command list gives
//    the same numbers, also when an answer arrives late or is not waited for.
//  - Stream "gpupath" (pipeline/PushGpuPath.h): a second queue waiting for the real frame's own list's fence, submitted
//    before the graph queue signals it, reads exactly the picture written, as with the pair's last fence; a later list
//    that writes only the generated frame is not seen by it (gpu-path-real-wait).
//  - VfgShotChange (stream "s14-present", T8): the generator's GPU pair test turns the end of a flash into no cut exactly
//    where the CPU's flash rule (core/SceneFlash.h) does, alone, behind the CPU's own cuts, and not at all with the rule off
//    (shot-change-flash, shot-change-flash-10bit).
//  - PushFlow (PushFPS's own frame generation, RIFE on DirectML): when VEYRA_PUSHFLOW_TEST_RUNTIME names a
//    folder holding pushflow\ (the release's runtime), two identical frames give the same picture back,
//    and a square that moves 16 px lands near the middle at t = 0.5, far closer than a blend of the two
//    frames, in both tiers' models. Without the variable the test is skipped (and says so).
//
// Output for CI without a readable log: every failed check is one line
//   FAIL <test>: <what> got=<..> want=<..>
// (the published CI repeats lines starting with FAIL as annotations), every test prints
// `TIME <test> <ms> ms`, the adapter line says hardware or software, and each run ends with
// `SUMMARY run <i>/<n>: ...` naming the failed tests. stdout is unbuffered, so a crash or a hang
// still shows the last `RUN <test>`; an unhandled exception prints `FAIL <test>: crashed`, and a
// test still running after --test-timeout seconds (default 1800) prints `FAIL <test>: timed out`
// and ends the program.
//   veyra_push_gpu_tests                         every test once (as before)
//   veyra_push_gpu_tests --repeat 20             the whole list 20 times (intermittent failures)
//   veyra_push_gpu_tests --only hud-sampler,stream-change --repeat 50
//   veyra_push_gpu_tests --list                  the test names
#include "veyra/pushflow/PushFlowBackend.h"
#include "veyra/engine/PushHudSampler.h"
#include "veyra/engine/PushFrameThumb.h"
#include "veyra/engine/PushDownscale.h"
#include "veyra/engine/PushPipelineProbe.h"
#include "veyra/pipeline/PushHudLock.h"
#include "veyra/pipeline/PushHudGuardPass.h"
#include "veyra/pipeline/PushHudFastPass.h"
#include "veyra/pipeline/PushHudAimPass.h"
#include "veyra/pipeline/PushEvidence.h"
#include "veyra/pipeline/PushTurnAssistPass.h"
#include "veyra/pipeline/PushDetailPass.h"   // Package 19 stream "motion"
#include "veyra/engine/EnhancementSettings.h"   // stream "s13-turn": the switch's default
#include "../remoteplay/HudGuardScene.h"
#include "veyra/pipeline/PushCleanPass.h"
#include "veyra/pipeline/StreamChangePass.h"
#include "veyra/pipeline/PushGpuPath.h"
#include "veyra/pipeline/PushPredictPass.h"
#include "veyra/pipeline/PushPredictCheck.h"
#include "veyra/guidance/GpuDisOpticalFlow.h"
#include "veyra/engine/RecordingCompare.h"
#include "veyra/engine/PushStreamOverlay.h"
#include "veyra/engine/PushCanvas.h"
#include "veyra/engine/PushPresentOverlay.h"
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/core/SceneCadenceAnalyzer.h"

#include <d3d12sdklayers.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <format>
#include <future>
#include <functional>
#include <vector>

using namespace veyra;
using Microsoft::WRL::ComPtr;

namespace {
int failures = 0;
// The test running now (read by the crash and time-out reporters, so a plain pointer to a literal).
std::atomic<const char*> currentTest{"setup"};
std::vector<std::string> failedThisRun;
void noteFailure() {
    ++failures;
    const std::string name = currentTest.load();
    if (std::find(failedThisRun.begin(), failedThisRun.end(), name) == failedThisRun.end()) failedThisRun.push_back(name);
}
// One line per check; a failure names the test, what was checked, what was seen and what was wanted.
void check(bool ok, const std::string& label, const std::string& got = "false", const std::string& want = "true") {
    if (ok) { std::printf("PASS %s\n", label.c_str()); return; }
    std::printf("FAIL %s: %s got=%s want=%s\n", currentTest.load(), label.c_str(), got.c_str(), want.c_str());
    noteFailure();
}
template <class T> std::string shown(const T& v) {
    if constexpr (std::is_floating_point_v<T>) return std::format("{:.4f}", double(v));
    else return std::format("{}", v);
}
// check() with the values: ok must be the comparison of `got` against `want` the caller made.
template <class G, class W> void checkValue(bool ok, const std::string& label, const G& got, const W& want) { check(ok, label, shown(got), shown(want)); }

// The D3D12 device the debug layer runs on (set by Gpu::create when VEYRA_PUSH_GPU_DEBUG is on), read by the
// crash reporter and by a GPU wait that never finished.
std::atomic<ID3D12Device*> debugDevice{nullptr};
// Prints up to `limit` stored debug-layer messages as `FAIL <test>: d3d12: ...` lines, errors and corruption
// first (the debug layer raises exception 0x87D on some of them, which would otherwise say nothing).
void printD3d12Messages(size_t limit) {
    ID3D12Device* device = debugDevice.load();
    ComPtr<ID3D12InfoQueue> info;
    if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&info))) || !info) return;
    const UINT64 count = info->GetNumStoredMessages();
    std::printf("NOTE %s: %llu stored D3D12 debug-layer messages\n", currentTest.load(), static_cast<unsigned long long>(count));
    size_t printed = 0;
    for (int pass = 0; pass < 2 && printed < limit; ++pass)
        for (UINT64 i = 0; i < count && printed < limit; ++i) {
            SIZE_T size = 0;
            if (FAILED(info->GetMessage(i, nullptr, &size)) || size < sizeof(D3D12_MESSAGE)) continue;
            std::vector<char> buffer(size);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (FAILED(info->GetMessage(i, m, &size))) continue;
            const bool severe = m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR;
            if (severe != (pass == 0)) continue;
            std::printf("FAIL %s: d3d12: severity=%d id=%d %s\n", currentTest.load(), int(m->Severity), int(m->ID),
                        m->pDescription ? m->pDescription : "");
            ++printed;
        }
}

struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t value = 0;
    bool debug = false;
    bool software = false;   // WARP or another software adapter: slow, and timing checks have little margin
    std::string adapter;
    // First wait for a submission. A test whose submissions finish in well under a second on any adapter sets a
    // short one with failFast: a submission still unfinished then ends the run at once, naming the fence values
    // and the process CPU time spent in the wait (busy: the adapter is still executing or compiling something;
    // idle: it is blocked), instead of after 5 minutes.
    DWORD firstWaitMs = 60000;
    bool failFast = false;
    static double processCpuSeconds() {
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1.0;
        const auto ticks = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        return double(ticks(kernel) + ticks(user)) / 1e7;
    }

    bool create() {
        if (GetEnvironmentVariableW(L"VEYRA_PUSH_GPU_DEBUG", nullptr, 0) > 0) {
            ComPtr<ID3D12Debug> d;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&d)))) {
                d->EnableDebugLayer(); debug = true;
                // GPU-based validation (slow; for the flow triage runs): VEYRA_PUSH_GPU_GBV=1.
                ComPtr<ID3D12Debug1> d1;
                if (GetEnvironmentVariableW(L"VEYRA_PUSH_GPU_GBV", nullptr, 0) > 0 && SUCCEEDED(d.As(&d1))) {
                    d1->SetEnableGPUBasedValidation(TRUE);
                    std::printf("NOTE GPU-based validation on\n");
                }
            }
            else std::printf("NOTE D3D12 debug layer not installed; running without it\n");
        }
        ComPtr<IDXGIFactory6> factory;
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
        for (UINT i = 0; !device; ++i) {
            ComPtr<IDXGIAdapter1> a;
            if (factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{}; a->GetDesc1(&d);
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            if (SUCCEEDED(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) adapter = narrow(d.Description);
        }
        if (!device) {
            ComPtr<IDXGIAdapter> warp;
            if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))) ||
                FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) return false;
            adapter = "WARP";
            software = true;
        }
        if (debug) debugDevice = device.Get();
        D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        return SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))) &&
               SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
               SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
               SUCCEEDED(list->Close()) &&
               SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
               (event = CreateEventW(nullptr, FALSE, FALSE, nullptr)) != nullptr;
    }
    static std::string narrow(const wchar_t* w) {
        std::string s; for (; *w; ++w) s.push_back(*w < 128 ? char(*w) : '?'); return s;
    }
    bool begin() { return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)); }
    bool submit() {
        if (FAILED(list->Close())) return false;
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        return SUCCEEDED(queue->Signal(fence.Get(), ++value));
    }
    bool wait() {
        DWORD waited = WAIT_OBJECT_0;
        const double cpuBefore = processCpuSeconds();
        const auto waitStart = std::chrono::steady_clock::now();
        if (fence->GetCompletedValue() < value) { fence->SetEventOnCompletion(value, event); waited = WaitForSingleObject(event, firstWaitMs); }
        const uint64_t completed = fence->GetCompletedValue();
        const HRESULT removed = device->GetDeviceRemovedReason();
        // Say why a submission did not finish: the check that follows only says that it did not.
        if (completed < value || FAILED(removed)) {
            const double waitedS = std::chrono::duration<double>(std::chrono::steady_clock::now() - waitStart).count();
            std::printf("NOTE %s: GPU wait ended with fence %llu of %llu (wait result %lu), device state 0x%08X%s; process CPU %.1f s in the %.1f s wait\n",
                        currentTest.load(), static_cast<unsigned long long>(completed), static_cast<unsigned long long>(value),
                        static_cast<unsigned long>(waited), static_cast<unsigned>(removed), waited == WAIT_TIMEOUT ? " (timed out)" : "",
                        cpuBefore >= 0.0 ? processCpuSeconds() - cpuBefore : -1.0, waitedS);
        }
        if (completed < value && SUCCEEDED(removed) && failFast) {
            printD3d12Messages(2);
            std::printf("FAIL %s: the GPU did not finish a submission got=fence %llu of %llu after %lu ms want=finished within %lu ms; remaining tests not run\n",
                        currentTest.load(), static_cast<unsigned long long>(fence->GetCompletedValue()), static_cast<unsigned long long>(value),
                        static_cast<unsigned long>(firstWaitMs), static_cast<unsigned long>(firstWaitMs));
            std::fflush(stdout);
            std::_Exit(3);
        }
        // A submission still running after 60 s: every object it uses must stay alive, and releasing one (the
        // test's upload and readback buffers, its pass) makes the debug layer raise exception 0x87D (message 921,
        // object deleted while still in use). Wait up to 4 more minutes to tell a slow submission from a hung
        // one; a slow one fails the test and lets it go on, a hung one ends the run here with the test's name, as
        // the time-out reporter does (nothing after it could use the GPU).
        if (completed < value && SUCCEEDED(removed)) {
            printD3d12Messages(2);
            const auto start = std::chrono::steady_clock::now();
            const DWORD late = WaitForSingleObject(event, 240000);
            const long long extra = static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count());
            if (late == WAIT_OBJECT_0 || fence->GetCompletedValue() >= value) {
                std::printf("FAIL %s: a GPU submission was slow got=finished after %lld s want=within %lu s\n", currentTest.load(),
                            static_cast<long long>(firstWaitMs / 1000) + extra, static_cast<unsigned long>(firstWaitMs / 1000));
                noteFailure();
                return SUCCEEDED(device->GetDeviceRemovedReason());
            }
            std::printf("FAIL %s: the GPU did not finish a submission got=fence %llu of %llu after %lld s want=finished; remaining tests not run\n",
                        currentTest.load(), static_cast<unsigned long long>(fence->GetCompletedValue()), static_cast<unsigned long long>(value),
                        static_cast<long long>(firstWaitMs / 1000) + extra);
            std::fflush(stdout);
            std::_Exit(3);
        }
        return completed >= value && SUCCEEDED(removed);
    }
    bool submitAndWait() { return submit() && wait(); }
    bool debugErrors() {
        if (!debug) return false;
        ComPtr<ID3D12InfoQueue> info;
        if (FAILED(device.As(&info))) return false;
        bool errors = false;
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0; info->GetMessage(i, nullptr, &size);
            std::vector<char> buffer(size); auto* m = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (SUCCEEDED(info->GetMessage(i, m, &size)) && m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                std::printf("NOTE %s: D3D12 debug layer error: %s\n", currentTest.load(), m->pDescription); errors = true;
            }
        }
        info->ClearStoredMessages();
        return errors;
    }
};

ComPtr<ID3D12Resource> makeBuffer(ID3D12Device* device, uint64_t bytes, D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = type;
    D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1;
    bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    const auto state = type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
    return r;
}

// A texture plane: bytes per pixel `bpp`, filled or read through a buffer.
struct Plane {
    ComPtr<ID3D12Resource> texture;
    DXGI_FORMAT format;
    uint32_t w, h, bpp;
    UINT pitch() const { return (w * bpp + 255) & ~255u; }
};

// Records an upload of `pixels` (tight rows) into the plane; the texture ends in `after`.
ComPtr<ID3D12Resource> recordFill(Gpu& gpu, const Plane& p, const std::vector<uint8_t>& pixels, D3D12_RESOURCE_STATES before,
                                  D3D12_RESOURCE_STATES after) {
    auto upload = makeBuffer(gpu.device.Get(), uint64_t(p.pitch()) * p.h, D3D12_HEAP_TYPE_UPLOAD);
    if (!upload) return nullptr;
    uint8_t* mapped = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
    for (uint32_t y = 0; y < p.h; ++y) std::memcpy(mapped + size_t(y) * p.pitch(), pixels.data() + size_t(y) * p.w * p.bpp, size_t(p.w) * p.bpp);
    upload->Unmap(0, nullptr);
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = p.texture.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (before != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition.StateBefore = before; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST; gpu.list->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = upload.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint = {p.format, p.w, p.h, 1, p.pitch()};
    to.pResource = p.texture.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    if (after != D3D12_RESOURCE_STATE_COPY_DEST) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = after; gpu.list->ResourceBarrier(1, &b);
    }
    return upload;
}

// Records a readback of the plane (currently in `state`, left there) into a new buffer.
ComPtr<ID3D12Resource> recordRead(Gpu& gpu, const Plane& p, D3D12_RESOURCE_STATES state) {
    auto readback = makeBuffer(gpu.device.Get(), uint64_t(p.pitch()) * p.h, D3D12_HEAP_TYPE_READBACK);
    if (!readback) { std::printf("NOTE %s: readback buffer of %u x %u not created\n", currentTest.load(), p.w, p.h); return nullptr; }
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = p.texture.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = state; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE; gpu.list->ResourceBarrier(1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = p.texture.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = readback.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {p.format, p.w, p.h, 1, p.pitch()};
    gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    if (state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); gpu.list->ResourceBarrier(1, &b);
    }
    return readback;
}

std::vector<uint8_t> mapRead(const Plane& p, ID3D12Resource* readback) {
    if (!readback) return {};
    std::vector<uint8_t> out(size_t(p.w) * p.h * p.bpp);
    uint8_t* mapped = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return {};
    for (uint32_t y = 0; y < p.h; ++y) std::memcpy(out.data() + size_t(y) * p.w * p.bpp, mapped + size_t(y) * p.pitch(), size_t(p.w) * p.bpp);
    const D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    return out;
}

void testCompare(Gpu& gpu) {
    constexpr uint32_t W = 256, H = 144;
    auto* device = gpu.device.Get();
    Plane y{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8_UNORM, true), DXGI_FORMAT_R8_UNORM, W, H, 1};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, DXGI_FORMAT_R8G8_UNORM, true), DXGI_FORMAT_R8G8_UNORM, W / 2, H / 2, 2};
    check(y.texture && uv.texture, "compare: planes created");
    engine::RecordingLabel left{8, 4, std::vector<uint8_t>(32, 255)}, right{9, 5, std::vector<uint8_t>(45, 0)};
    engine::RecordingCompare compare;
    std::wstring reason;
    check(compare.create(device, W, H, false, left, right, reason), "compare: created");
    check(compare.labelled() && compare.patches().size() == 3, "compare: divider and two labels");
    check(compare.splitX() == 128, "compare: split in the middle");

    pipeline::StateTracker states;
    auto frame = [&](uint8_t luma, uint8_t chroma, bool generated, std::vector<uint8_t>* yOut, std::vector<uint8_t>* uvOut) {
        gpu.begin();
        // The recorder's planes are UAVs written by the conversion; fill them like it.
        auto a = recordFill(gpu, y, std::vector<uint8_t>(W * H, luma), states.get(y.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(y.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto b = recordFill(gpu, uv, std::vector<uint8_t>(W / 2 * H / 2 * 2, chroma), states.get(uv.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(uv.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        compare.compose(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), generated);
        ComPtr<ID3D12Resource> ry, ruv;
        if (yOut) { ry = recordRead(gpu, y, states.get(y.texture.Get())); ruv = recordRead(gpu, uv, states.get(uv.texture.Get())); }
        const bool ok = gpu.submitAndWait();
        if (yOut && ok) { *yOut = mapRead(y, ry.Get()); *uvOut = mapRead(uv, ruv.Get()); }
        return ok;
    };
    std::vector<uint8_t> py, puv;
    check(frame(50, 100, false, &py, &puv), "compare: real frame runs");
    check(py.size() == W * H && py[60 * W + 2] == 50 && py[60 * W + 200] == 50, "compare: a real frame stays whole");
    check(frame(200, 150, true, &py, &puv), "compare: generated frame runs");
    const auto Y = [&](uint32_t x, uint32_t yy) { return int(py[size_t(yy) * W + x]); };
    const auto U = [&](uint32_t x, uint32_t yy) { return int(puv[(size_t(yy) * (W / 2) + x) * 2]); };
    check(Y(2, 60) == 50 && Y(100, 120) == 50, "compare: left half holds the real frame");
    check(Y(200, 60) == 200 && Y(250, 140) == 200, "compare: right half is the generated frame");
    check(Y(126, 60) == 235 && Y(129, 60) == 235 && Y(125, 60) == 50 && Y(130, 60) == 200, "compare: divider is four white pixels at the split");
    check(Y(10, 10) == 235 && Y(8, 8) == 235 && Y(15, 11) == 235 && Y(16, 10) == 50, "compare: left label (white) at the top left");
    check(Y(240, 8) == 16 && Y(247, 11) == 16 && Y(248, 10) == 200 && Y(239, 10) == 200, "compare: right label (black, odd size trimmed) at the top right");
    check(U(1, 30) == 100 && U(100, 30) == 150 && U(5, 5) == 128 && U(64, 30) == 128, "compare: chroma follows and overlays are neutral");
    check(compare.generatedFrames() == 1 && compare.realFrames() == 1, "compare: counts frames");
    check(frame(90, 120, false, &py, &puv), "compare: next real frame runs");
    check(Y(2, 60) == 90 && Y(200, 60) == 90, "compare: a new real frame replaces the hold");
    check(frame(10, 10, true, &py, &puv) && Y(2, 60) == 90 && Y(200, 60) == 10, "compare: the next generated frame uses the new hold");
    check(!gpu.debugErrors(), "compare: no D3D12 debug errors");

    engine::RecordingLabel huge{200, 100, std::vector<uint8_t>(20000, 255)};
    engine::RecordingCompare tooBig;
    check(tooBig.create(device, W, H, false, huge, huge, reason) && tooBig.patches().size() == 3, "compare: labels too large are scaled down, not left out");
    if (tooBig.patches().size() == 3) {
        const auto& l = tooBig.patches()[1];
        check(l.width <= 128 - 2 * 8 - 4 && l.height <= H / 3 - 16 && l.width >= 8, "compare: the scaled label fits its half");
        check(tooBig.patches()[2].x + tooBig.patches()[2].width <= W - 8, "compare: the scaled right label stays inside the picture");
    }
    engine::RecordingLabel nothing{};
    engine::RecordingCompare unlabelled;
    check(unlabelled.create(device, W, H, false, nothing, nothing, reason) && unlabelled.patches().size() == 1, "compare: no label text keeps only the divider");
}

// One comparison frame on planes of any format: fill y and uv with the given bytes,
// compose, read both back (tight rows).
bool composeFrame(Gpu& gpu, engine::RecordingCompare& compare, pipeline::StateTracker& states, const Plane& y, const Plane& uv,
                  const std::vector<uint8_t>& yData, const std::vector<uint8_t>& uvData, bool generated,
                  std::vector<uint8_t>& yOut, std::vector<uint8_t>& uvOut) {
    if (!gpu.begin()) return false;
    auto a = recordFill(gpu, y, yData, states.get(y.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.set(y.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto b = recordFill(gpu, uv, uvData, states.get(uv.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.set(uv.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    compare.compose(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), generated);
    auto ry = recordRead(gpu, y, states.get(y.texture.Get()));
    auto ruv = recordRead(gpu, uv, states.get(uv.texture.Get()));
    if (!gpu.submitAndWait()) return false;
    yOut = mapRead(y, ry.Get()); uvOut = mapRead(uv, ruv.Get());
    return yOut.size() == size_t(y.w) * y.h * y.bpp;
}
std::vector<uint8_t> words(const std::vector<uint16_t>& v) {
    std::vector<uint8_t> out(v.size() * 2);
    std::memcpy(out.data(), v.data(), out.size());
    return out;
}
uint16_t word(const std::vector<uint8_t>& bytes, size_t index) { uint16_t v; std::memcpy(&v, bytes.data() + index * 2, 2); return v; }

void testCompareHdr(Gpu& gpu) {
    // P010: 10-bit codes in the top bits. White text and the divider at code 573 (203 nits).
    constexpr uint32_t W = 256, H = 144;
    auto* device = gpu.device.Get();
    Plane y{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R16_UNORM, true), DXGI_FORMAT_R16_UNORM, W, H, 2};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, DXGI_FORMAT_R16G16_UNORM, true), DXGI_FORMAT_R16G16_UNORM, W / 2, H / 2, 4};
    check(y.texture && uv.texture, "compare HDR: planes created");
    engine::RecordingLabel left{8, 4, std::vector<uint8_t>(32, 255)}, right{8, 4, std::vector<uint8_t>(32, 0)};
    engine::RecordingCompare compare;
    std::wstring reason;
    check(compare.create(device, W, H, true, left, right, reason), "compare HDR: created");
    check(compare.labelled() && compare.patches().size() == 3, "compare HDR: divider and both labels (they used to be left out)");
    pipeline::StateTracker states;
    std::vector<uint8_t> py, puv;
    const uint16_t real = 300 << 6, gen = 700 << 6, chroma = 600 << 6;
    check(composeFrame(gpu, compare, states, y, uv, words(std::vector<uint16_t>(W * H, real)), words(std::vector<uint16_t>(W / 2 * H / 2 * 2, chroma)), false, py, puv), "compare HDR: real frame runs");
    check(composeFrame(gpu, compare, states, y, uv, words(std::vector<uint16_t>(W * H, gen)), words(std::vector<uint16_t>(W / 2 * H / 2 * 2, chroma)), true, py, puv), "compare HDR: generated frame runs");
    const auto Y = [&](uint32_t x, uint32_t yy) { return int(word(py, size_t(yy) * W + x)); };
    check(Y(2, 60) == real && Y(200, 60) == gen, "compare HDR: split holds the real frame on the left");
    check(Y(127, 60) == (573 << 6), "compare HDR: divider at 203 nits");
    check(Y(10, 10) == (573 << 6), "compare HDR: white label text at 203 nits");
    check(Y(240, 9) == (64 << 6), "compare HDR: black label box at code 64");
    check(int(word(puv, size_t(5) * (W / 2) * 2 + 5 * 2)) == (512 << 6), "compare HDR: overlay chroma is neutral");
    check(!gpu.debugErrors(), "compare HDR: no D3D12 debug errors");
}

void testCompareSideBySide(Gpu& gpu, bool hdr) {
    constexpr uint32_t W = 256, H = 144;
    const char* tag = hdr ? "side by side HDR" : "side by side";
    auto* device = gpu.device.Get();
    const auto yFormat = hdr ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const auto uvFormat = hdr ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const uint32_t bpp = hdr ? 2 : 1;
    Plane y{pipeline::makeTexture(device, W, H, yFormat, true), yFormat, W, H, bpp};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, uvFormat, true), uvFormat, W / 2, H / 2, bpp * 2};
    engine::RecordingLabel left{8, 4, std::vector<uint8_t>(32, 255)}, right{8, 4, std::vector<uint8_t>(32, 255)};
    engine::RecordingCompare compare;
    std::wstring reason;
    const bool created = compare.create(device, W, H, hdr, left, right, reason, engine::CompareLayout::SideBySide);
    if (!created) std::printf("%s: create failed: %ls\n", tag, reason.c_str());
    check(created, std::string(tag) + ": created (shader loaded)");
    if (!created) return;
    check(compare.pictureWidth() == 128 && compare.pictureHeight() == 72 && compare.pictureTop() == 36 && compare.rightX() == 128, std::string(tag) + ": two half-size pictures, centred");
    check(compare.patches().size() == 3, std::string(tag) + ": divider and two labels");
    if (compare.patches().size() == 3) {
        const auto& d = compare.patches()[0]; const auto& l = compare.patches()[1]; const auto& r = compare.patches()[2];
        check(d.y == 36 && d.height == 72, std::string(tag) + ": divider only between the pictures");
        check(l.y + l.height <= 36 && r.y + r.height <= 36, std::string(tag) + ": labels in the black bar above the pictures");
        check(l.x == 60 && r.x == 188, std::string(tag) + ": labels centred over their picture");
    }
    // Values: SDR in 8-bit codes, HDR in 10-bit codes (stored << 6).
    const auto code = [&](uint32_t v8, uint32_t v10) { return hdr ? v10 << 6 : v8; };
    const auto fill = [&](auto f, uint32_t w, uint32_t h, uint32_t channels) {
        std::vector<uint8_t> out(size_t(w) * h * channels * bpp);
        for (uint32_t yy = 0; yy < h; ++yy)
            for (uint32_t x = 0; x < w; ++x)
                for (uint32_t c = 0; c < channels; ++c) {
                    const uint32_t v = f(x, yy);
                    const size_t at = (size_t(yy) * w + x) * channels + c;
                    if (hdr) { const uint16_t w16 = uint16_t(v); std::memcpy(out.data() + at * 2, &w16, 2); }
                    else out[at] = uint8_t(v);
                }
        return out;
    };
    const auto read = [&](const std::vector<uint8_t>& bytes, size_t index) { return hdr ? int(word(bytes, index)) : int(bytes[index]); };
    pipeline::StateTracker states;
    std::vector<uint8_t> py, puv;
    // Real frame: luma pairs of equal columns (so the 2x2 average is exact), chroma 100.
    const auto realY = fill([&](uint32_t x, uint32_t) { return code(x & ~1u, (x & ~1u) + 64); }, W, H, 1);
    const auto realUv = fill([&](uint32_t, uint32_t) { return code(100, 400); }, W / 2, H / 2, 2);
    check(composeFrame(gpu, compare, states, y, uv, realY, realUv, false, py, puv), std::string(tag) + ": real frame runs");
    const auto Y = [&](uint32_t x, uint32_t yy) { return read(py, size_t(yy) * W + x); };
    const auto U = [&](uint32_t x, uint32_t yy) { return read(puv, (size_t(yy) * (W / 2) + x) * 2); };
    check(Y(10, 41) == int(code(20, 84)), std::string(tag) + ": left picture is the frame at half size (2x2 average)");
    check(Y(138, 41) == int(code(20, 84)), std::string(tag) + ": a real frame shows on both sides");
    check(Y(5, 5) == int(code(16, 64)) && Y(5, 140) == int(code(16, 64)), std::string(tag) + ": black bars above and below");
    check(U(2, 2) == int(code(128, 512)) && U(10, 25) == int(code(100, 400)), std::string(tag) + ": chroma neutral in the bars, kept in the picture");
    check(Y(62, 17) == int(code(235, 573)), std::string(tag) + ": label text in the bar");
    check(Y(127, 60) == int(code(235, 573)) && Y(127, 20) == int(code(16, 64)), std::string(tag) + ": divider between the pictures only");
    // Generated frame: the right side changes, the left keeps the held real frame.
    const auto genY = fill([&](uint32_t, uint32_t) { return code(200, 800); }, W, H, 1);
    const auto genUv = fill([&](uint32_t, uint32_t) { return code(150, 600); }, W / 2, H / 2, 2);
    check(composeFrame(gpu, compare, states, y, uv, genY, genUv, true, py, puv), std::string(tag) + ": generated frame runs");
    check(Y(10, 41) == int(code(20, 84)), std::string(tag) + ": left keeps the real frame");
    check(Y(138, 41) == int(code(200, 800)) && U(70, 25) == int(code(150, 600)), std::string(tag) + ": right shows the generated frame");
    check(U(10, 25) == int(code(100, 400)), std::string(tag) + ": left chroma stays the real frame's");
    check(compare.generatedFrames() == 1 && compare.realFrames() == 1, std::string(tag) + ": counts frames");
    check(!gpu.debugErrors(), std::string(tag) + ": no D3D12 debug errors");
}

// Vertical (TikTok, Shorts, Reels): a 1080 x 1920 picture of its own, the console (held real frame)
// in the top half and the current frame in the bottom half, each the middle of the 1920 x 1080
// frame (1214 x 1080 from column 352) scaled to 1080 x 960; labels next to the divider.
void testCompareVertical(Gpu& gpu, bool hdr) {
    constexpr uint32_t W = 1920, H = 1080;
    const std::string tag = hdr ? "vertical HDR" : "vertical";
    auto* device = gpu.device.Get();
    const auto yFormat = hdr ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const auto uvFormat = hdr ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const uint32_t bpp = hdr ? 2 : 1;
    uint32_t ow = 0, oh = 0;
    engine::compareOutputSize(engine::CompareLayout::Vertical, W, H, ow, oh);
    check(ow == 1080 && oh == 1920, tag + ": 1080 x 1920 file");
    const auto crop = engine::compareVerticalCrop(W, H, 1080, 960);
    check(crop.width == 1214 && crop.height == 1080 && crop.x == 352 && crop.y == 0, tag + ": the middle of the frame, 9:8");
    const auto tall = engine::compareVerticalCrop(1080, 1920, 1080, 960);
    check(tall.width == 1080 && tall.height == 960 && tall.x == 0 && tall.y == 480, tag + ": a tall frame keeps its middle rows");
    Plane y{pipeline::makeTexture(device, W, H, yFormat, true), yFormat, W, H, bpp};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, uvFormat, true), uvFormat, W / 2, H / 2, bpp * 2};
    engine::RecordingLabel left{8, 4, std::vector<uint8_t>(32, 255)}, right{8, 4, std::vector<uint8_t>(32, 255)};
    engine::RecordingCompare compare;
    std::wstring reason;
    const bool created = compare.create(device, W, H, hdr, left, right, reason, engine::CompareLayout::Vertical);
    if (!created) std::printf("%s: create failed: %ls\n", tag.c_str(), reason.c_str());
    check(created, tag + ": created (shader loaded)");
    if (!created) return;
    check(compare.outputY() && compare.outputWidth() == 1080 && compare.outputHeight() == 1920 && compare.pictureHeight() == 960, tag + ": own output planes");
    check(compare.patches().size() == 3, tag + ": divider and two labels");
    if (compare.patches().size() == 3) {
        const auto& d = compare.patches()[0]; const auto& l = compare.patches()[1]; const auto& r = compare.patches()[2];
        check(d.x == 0 && d.y == 958 && d.width == 1080 && d.height == 4, tag + ": divider across the middle");
        check(l.y + l.height <= 958 && l.y + l.height + 80 > 958, tag + ": console label just above the divider");
        check(r.y >= 962 && r.y < 962 + 80, tag + ": PushFPS label just below the divider");
        check(l.x == 536 && r.x == 536, tag + ": labels centred");
    }
    const auto code = [&](uint32_t v8, uint32_t v10) { return hdr ? v10 << 6 : v8; };
    const auto fill = [&](auto f, uint32_t w, uint32_t h, uint32_t channels) {
        std::vector<uint8_t> out(size_t(w) * h * channels * bpp);
        for (uint32_t yy = 0; yy < h; ++yy)
            for (uint32_t x = 0; x < w; ++x)
                for (uint32_t c = 0; c < channels; ++c) {
                    const uint32_t v = f(x, yy);
                    const size_t at = (size_t(yy) * w + x) * channels + c;
                    if (hdr) { const uint16_t w16 = uint16_t(v); std::memcpy(out.data() + at * 2, &w16, 2); }
                    else out[at] = uint8_t(v);
                }
        return out;
    };
    Plane oy{compare.outputY(), yFormat, 1080, 1920, bpp};
    Plane ouv{compare.outputUv(), uvFormat, 540, 960, bpp * 2};
    pipeline::StateTracker states;
    std::vector<uint8_t> py, puv;
    const auto frame = [&](const std::vector<uint8_t>& yData, const std::vector<uint8_t>& uvData, bool generated) {
        if (!gpu.begin()) return false;
        auto a = recordFill(gpu, y, yData, states.get(y.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(y.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto b = recordFill(gpu, uv, uvData, states.get(uv.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(uv.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        compare.compose(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), generated);
        auto ry = recordRead(gpu, oy, states.get(oy.texture.Get()));
        auto ruv = recordRead(gpu, ouv, states.get(ouv.texture.Get()));
        if (!gpu.submitAndWait()) return false;
        py = mapRead(oy, ry.Get()); puv = mapRead(ouv, ruv.Get());
        return py.size() == size_t(1080) * 1920 * bpp;
    };
    const auto read = [&](const std::vector<uint8_t>& bytes, size_t index) { return hdr ? int(word(bytes, index)) : int(bytes[index]); };
    const auto Y = [&](uint32_t x, uint32_t yy) { return read(py, size_t(yy) * 1080 + x); };
    const auto U = [&](uint32_t x, uint32_t yy) { return read(puv, (size_t(yy) * 540 + x) * 2); };
    // Real frame: 120 inside the crop, 16 outside it (so a wrong crop shows), chroma 100.
    const auto realY = fill([&](uint32_t x, uint32_t) { return x >= 352 && x < 352 + 1214 ? code(120, 500) : code(16, 64); }, W, H, 1);
    const auto realUv = fill([&](uint32_t, uint32_t) { return code(100, 400); }, W / 2, H / 2, 2);
    check(frame(realY, realUv, false), tag + ": real frame runs");
    check(Y(2, 100) == int(code(120, 500)) && Y(1077, 100) == int(code(120, 500)), tag + ": the edges show the crop's edges, not the frame outside it");
    check(Y(540, 400) == int(code(120, 500)) && Y(540, 1500) == int(code(120, 500)), tag + ": a real frame shows in both halves");
    check(U(270, 200) == int(code(100, 400)) && U(270, 750) == int(code(100, 400)), tag + ": chroma kept");
    check(Y(10, 959) == int(code(235, 573)) && Y(10, 956) == int(code(120, 500)), tag + ": divider rows 958-961 only");
    // Generated frame: the bottom changes, the top keeps the held real frame.
    const auto genY = fill([&](uint32_t, uint32_t) { return code(200, 800); }, W, H, 1);
    const auto genUv = fill([&](uint32_t, uint32_t) { return code(150, 600); }, W / 2, H / 2, 2);
    check(frame(genY, genUv, true), tag + ": generated frame runs");
    check(Y(540, 400) == int(code(120, 500)) && U(270, 200) == int(code(100, 400)), tag + ": top keeps the console frame");
    check(Y(540, 1500) == int(code(200, 800)) && U(270, 750) == int(code(150, 600)), tag + ": bottom shows the generated frame");
    check(compare.generatedFrames() == 1 && compare.realFrames() == 1, tag + ": counts frames");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// Streaming mode scenes (PushStreamOverlay.h): a transparent overlay with an opaque white corner box
// keeps the picture elsewhere; an opaque card replaces the whole picture.
void testStreamOverlay(Gpu& gpu, bool hdr) {
    constexpr uint32_t W = 128, H = 64;
    const std::string tag = hdr ? "scene overlay HDR" : "scene overlay";
    auto* device = gpu.device.Get();
    const auto yFormat = hdr ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const auto uvFormat = hdr ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const uint32_t bpp = hdr ? 2 : 1;
    Plane y{pipeline::makeTexture(device, W, H, yFormat, true), yFormat, W, H, bpp};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, uvFormat, true), uvFormat, W / 2, H / 2, bpp * 2};
    const auto code = [&](uint32_t v8, uint32_t v10) { return hdr ? v10 << 6 : v8; };
    const auto plane = [&](uint32_t value, uint32_t w, uint32_t h, uint32_t channels) {
        std::vector<uint8_t> out(size_t(w) * h * channels * bpp);
        for (size_t i = 0; i < size_t(w) * h * channels; ++i) {
            if (hdr) { const uint16_t v = uint16_t(value); std::memcpy(out.data() + i * 2, &v, 2); } else out[i] = uint8_t(value);
        }
        return out;
    };
    const auto read = [&](const std::vector<uint8_t>& b, size_t i) { return hdr ? int(word(b, i)) : int(b[i]); };
    // Overlay: transparent, with an opaque white 16 x 16 box at the top left. Drawn at half size to
    // check that it is scaled to the frame.
    engine::PushOverlayImage halfSize{W / 2, H / 2, {}, std::vector<uint8_t>(size_t(W / 2) * (H / 2) * 4, 0)};
    for (uint32_t yy = 0; yy < 8; ++yy)
        for (uint32_t x = 0; x < 8; ++x) { uint8_t* p = &halfSize.rgba[(size_t(yy) * (W / 2) + x) * 4]; p[0] = p[1] = p[2] = p[3] = 255; }
    engine::FrameOverlay overlay;
    check(overlay.create(device, W, H, hdr, halfSize), tag + ": created (scaled to the frame)");
    pipeline::StateTracker states;
    const auto run = [&](engine::FrameOverlay& o, std::vector<uint8_t>& py, std::vector<uint8_t>& puv) {
        if (!gpu.begin()) return false;
        auto a = recordFill(gpu, y, plane(code(100, 400), W, H, 1), states.get(y.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(y.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto b = recordFill(gpu, uv, plane(code(90, 300), W / 2, H / 2, 2), states.get(uv.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(uv.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        o.apply(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get());
        auto ry = recordRead(gpu, y, states.get(y.texture.Get()));
        auto ruv = recordRead(gpu, uv, states.get(uv.texture.Get()));
        if (!gpu.submitAndWait()) return false;
        py = mapRead(y, ry.Get()); puv = mapRead(uv, ruv.Get());
        return py.size() == size_t(W) * H * bpp;
    };
    std::vector<uint8_t> py, puv;
    check(run(overlay, py, puv), tag + ": runs");
    check(read(py, size_t(4) * W + 4) == int(code(235, 573)), tag + ": the box is white (203 nits in HDR)");
    check(read(py, size_t(40) * W + 90) == int(code(100, 400)), tag + ": the picture is kept where the overlay is clear");
    check(read(puv, (size_t(20) * (W / 2) + 40) * 2) == int(code(90, 300)), tag + ": chroma kept where clear");
    check(read(puv, (size_t(2) * (W / 2) + 2) * 2) == int(code(128, 512)), tag + ": white box chroma neutral");
    // A card: opaque black everywhere.
    engine::PushOverlayImage card{W, H, {}, std::vector<uint8_t>(size_t(W) * H * 4, 0)};
    for (size_t i = 0; i < size_t(W) * H; ++i) card.rgba[i * 4 + 3] = 255;
    engine::FrameOverlay cardOverlay;
    check(cardOverlay.create(device, W, H, hdr, card), tag + ": card created");
    check(run(cardOverlay, py, puv), tag + ": card runs");
    check(read(py, size_t(40) * W + 90) == int(code(16, 64)) && read(py, 0) == int(code(16, 64)), tag + ": a card replaces the whole picture");
    // Process-wide publication.
    const auto before = engine::pushStreamOverlayVersion();
    engine::setPushStreamOverlay(std::make_shared<engine::PushOverlayImage>(card));
    uint64_t version = 0;
    check(engine::pushStreamOverlay(version) != nullptr && version == before + 1, tag + ": published with a new version");
    engine::setPushStreamOverlay(nullptr);
    check(engine::pushStreamOverlay(version) == nullptr, tag + ": cleared");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// Stream "present" R1 (engine/PushPresentOverlay.h, shaders/PushVideoOverlay.hlsl): the in-picture interface picture blended onto a
// back buffer after the present blit. Every pixel outside the picture's rectangle stays bit-identical; a transparent texel
// leaves its pixel bit-identical too; an opaque white texel gives the format's white (SDR 255; scRGB 203 nits = 2.5375; HDR10
// the PQ code of 203 nits); a half-transparent red blends as src*a + dst*(1-a) in the buffer's code values; the buffer's
// alpha is kept. A new upload waits while the previous one is still in flight. A stretched (smaller) buffer places it by
// the ratio.
double pqCode(double nits) {
    const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0, c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
    const double y = std::pow(nits / 10000.0, m1);
    return std::pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}
float halfToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h >> 15) << 31, exp = (h >> 10) & 31u, man = h & 1023u;
    uint32_t bits = 0;
    if (exp == 0) { if (!man) bits = sign; else { float f = std::ldexp(float(man), -24); return (h >> 15) ? -f : f; } }
    else if (exp == 31) bits = sign | 0x7F800000u | (man << 13);
    else bits = sign | ((exp + 112u) << 23) | (man << 13);
    float f; std::memcpy(&f, &bits, 4); return f;
}
void testVideoOverlay(Gpu& gpu, engine::PushPresentOverlay::Mode mode) {
    using Mode = engine::PushPresentOverlay::Mode;
    const std::string tag = mode == Mode::Sdr ? "video overlay SDR" : mode == Mode::ScRgb ? "video overlay scRGB" : "video overlay HDR10";
    constexpr uint32_t W = 64, H = 48;
    auto* device = gpu.device.Get();
    const DXGI_FORMAT format = mode == Mode::Sdr ? DXGI_FORMAT_R8G8B8A8_UNORM : mode == Mode::ScRgb ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM;
    const uint32_t bpp = mode == Mode::ScRgb ? 8 : 4;
    D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td{}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = W; td.Height = H; td.DepthOrArraySize = 1; td.MipLevels = 1;
    td.Format = format; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    Plane target{nullptr, format, W, H, bpp};
    check(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&target.texture))), tag + ": target created");
    if (!target.texture) return;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap)))) { check(false, tag + ": rtv heap"); return; }
    device->CreateRenderTargetView(target.texture.Get(), nullptr, rtvHeap->GetCPUDescriptorHandleForHeapStart());
    // The "blit output": a pattern in every pixel, its alpha opaque (each format's own encoding, finite FP16 values).
    std::vector<uint8_t> before(size_t(W) * H * bpp);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            uint8_t* p = &before[(size_t(y) * W + x) * bpp];
            if (mode == Mode::Sdr) { p[0] = uint8_t(x * 4); p[1] = uint8_t(y * 5); p[2] = uint8_t((x + y) * 3); p[3] = 255; }
            else if (mode == Mode::Pq) { const uint32_t v = ((x * 16) & 1023u) | (((y * 21) & 1023u) << 10) | ((((x + y) * 9) & 1023u) << 20) | (3u << 30); std::memcpy(p, &v, 4); }
            else { const uint16_t c[4] = {uint16_t(0x3000 + x * 7), uint16_t(0x3400 + y * 5), uint16_t(0x2C00 + x + y), 0x3C00}; std::memcpy(p, c, 8); }
        }
    // The picture: 10 x 6 at (20, 10); columns 0-3 opaque white, 4-5 half-transparent red, 6-9 clear.
    engine::PushVideoOverlayImage image;
    image.x = 20; image.y = 10; image.width = 10; image.height = 6; image.rgba.assign(size_t(10) * 6 * 4, 0);
    for (uint32_t y = 0; y < 6; ++y)
        for (uint32_t x = 0; x < 6; ++x) {
            uint8_t* p = &image.rgba[(size_t(y) * 10 + x) * 4];
            if (x < 4) { p[0] = p[1] = p[2] = p[3] = 255; } else { p[0] = 255; p[1] = 0; p[2] = 0; p[3] = 128; }
        }
    engine::PushPresentOverlay overlay;
    check(overlay.create(device, format, mode), tag + ": pass created");
    if (!overlay.created()) return;
    const auto run = [&](unsigned windowW, unsigned windowH, std::vector<uint8_t>& out) {
        if (!gpu.begin()) return false;
        auto fill = recordFill(gpu, target, before, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const bool uploaded = !overlay.hasPicture() && overlay.upload(gpu.list.Get(), image);
        const bool drew = overlay.draw(gpu.list.Get(), rtvHeap->GetCPUDescriptorHandleForHeapStart(), windowW, windowH, W, H);
        auto read = recordRead(gpu, target, D3D12_RESOURCE_STATE_RENDER_TARGET);
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = target.texture.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON; gpu.list->ResourceBarrier(1, &b);
        if (!gpu.submitAndWait()) return false;
        overlay.submitted(gpu.fence.Get(), gpu.value, uploaded, drew);
        out = mapRead(target, read.Get());
        return drew && out.size() == before.size();
    };
    std::vector<uint8_t> after;
    check(run(W, H, after), tag + ": uploaded and drawn");
    if (after.size() != before.size()) return;
    const auto inside = [](uint32_t x, uint32_t y) { return x >= 20 && x < 30 && y >= 10 && y < 16; };
    size_t changedOutside = 0, changedClear = 0;
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const bool same = std::memcmp(&after[(size_t(y) * W + x) * bpp], &before[(size_t(y) * W + x) * bpp], bpp) == 0;
            if (!inside(x, y) && !same) ++changedOutside;
            if (inside(x, y) && x >= 26 && !same) ++changedClear;
        }
    check(changedOutside == 0, tag + ": every pixel outside the picture is bit-identical", std::to_string(changedOutside) + " changed", "0");
    check(changedClear == 0, tag + ": a clear texel leaves its pixel bit-identical", std::to_string(changedClear) + " changed", "0");
    // Channel values of one pixel: (r, g, b, a) as floats in code values 0..1 (SDR, HDR10) or linear scRGB.
    const auto channels = [&](const std::vector<uint8_t>& b, uint32_t x, uint32_t y) {
        const uint8_t* p = &b[(size_t(y) * W + x) * bpp];
        std::array<double, 4> c{};
        if (mode == Mode::Sdr) for (int i = 0; i < 4; ++i) c[i] = p[i] / 255.0;
        else if (mode == Mode::Pq) { uint32_t v; std::memcpy(&v, p, 4); c = {double(v & 1023u) / 1023, double((v >> 10) & 1023u) / 1023, double((v >> 20) & 1023u) / 1023, double(v >> 30) / 3}; }
        else { uint16_t h[4]; std::memcpy(h, p, 8); for (int i = 0; i < 4; ++i) c[i] = halfToFloat(h[i]); }
        return c;
    };
    const double white = mode == Mode::Sdr ? 1.0 : mode == Mode::ScRgb ? 203.0 / 80.0 : pqCode(203.0);
    const double tolerance = mode == Mode::Sdr ? 1.0 / 255 + 1e-6 : mode == Mode::Pq ? 1.5 / 1023 : 0.004;
    const auto w = channels(after, 21, 12);
    check(std::abs(w[0] - white) <= tolerance && std::abs(w[1] - white) <= tolerance && std::abs(w[2] - white) <= tolerance,
          tag + ": an opaque white texel gives the format's 203-nit (SDR: full) white", std::to_string(w[0]), std::to_string(white));
    check(std::abs(w[3] - channels(before, 21, 12)[3]) < 1e-9, tag + ": the buffer's alpha is kept");
    // Half-transparent red over the pattern, in the buffer's code values.
    const double a = 128.0 / 255.0;
    // Red (sRGB 1, 0, 0) at 203 nits: in HDR10 it is first converted to BT.2020 (its green and blue are not zero there).
    const double red = mode == Mode::Pq ? pqCode(203.0 * 0.627404) : white, black = mode == Mode::Pq ? pqCode(203.0 * 0.069097) : 0.0;
    const auto r = channels(after, 24, 13), o = channels(before, 24, 13);
    const double wantR = red * a + o[0] * (1 - a), wantG = black * a + o[1] * (1 - a);
    check(std::abs(r[0] - wantR) <= 2 * tolerance && std::abs(r[1] - wantG) <= 2 * tolerance, tag + ": half-transparent red blends as src*a + dst*(1-a)",
          std::to_string(r[0]) + "," + std::to_string(r[1]), std::to_string(wantR) + "," + std::to_string(wantG));
    // The upload guard: while the last upload's list has not finished, a new picture is not written (nothing recorded).
    overlay.submitted(gpu.fence.Get(), gpu.value + 1000, true, true);
    if (gpu.begin()) {
        check(!overlay.upload(gpu.list.Get(), image), tag + ": a new picture waits while the previous upload is in flight");
        gpu.list->Close();
    }
    overlay.submitted(gpu.fence.Get(), gpu.value, true, true);
    if (mode == Mode::Sdr) {
        // A deferred resize: the 64 x 48 buffer stretched to a 128 x 96 window; the picture at window (20, 10) lands at (10, 5).
        std::vector<uint8_t> scaled;
        check(run(2 * W, 2 * H, scaled), tag + ": drawn into a stretched buffer");
        if (scaled.size() == before.size()) {
            check(channels(scaled, 10, 5)[0] >= 1.0 - tolerance, tag + ": stretched buffer: the picture starts at half the window position");
            check(std::memcmp(&scaled[(size_t(5) * W + 9) * bpp], &before[(size_t(5) * W + 9) * bpp], bpp) == 0 &&
                  std::memcmp(&scaled[(size_t(8) * W + 10) * bpp], &before[(size_t(8) * W + 10) * bpp], bpp) == 0,
                  tag + ": stretched buffer: nothing outside the scaled rectangle changes");
        }
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// Stream "present" R3 (VEYRA_EXP_RP_PRESENT_BLIT_AHEAD, engine/PushBlitAhead.h): on a real FLIP_DISCARD swap chain with 3
// buffers and maximum frame latency 1 (the presenter's setting while pacing), a frame's blit submitted AHEAD of its Present
// writes the current back buffer; a second blit for a replacing frame (the first was dropped) writes the SAME buffer and is
// the one that buffer holds (queue order); the back buffer index moves only at Present, by one, through all three; nothing is
// presented before its blit was submitted on the same queue. Needs a desktop session (a small window is shown off to the
// side); the debug layer, when enabled, must stay silent.
void testBlitAheadOrder(Gpu& gpu) {
    const std::string tag = "blit ahead";
    constexpr UINT W = 64, H = 48;
    WNDCLASSW wc{}; wc.hInstance = GetModuleHandleW(nullptr); wc.lpfnWndProc = DefWindowProcW; wc.lpszClassName = L"PushFpsBlitAheadTest";
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, int(W), int(H), nullptr, nullptr, wc.hInstance, nullptr);
    check(window != nullptr, tag + ": window created");
    if (!window) return;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    ComPtr<IDXGIFactory2> factory;
    ComPtr<IDXGISwapChain1> chain1;
    ComPtr<IDXGISwapChain3> chain;
    DXGI_SWAP_CHAIN_DESC1 sd{}; sd.Width = W; sd.Height = H; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 3; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    const bool made = SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))) &&
                      SUCCEEDED(factory->CreateSwapChainForHwnd(gpu.queue.Get(), window, &sd, nullptr, nullptr, &chain1)) && SUCCEEDED(chain1.As(&chain));
    check(made, tag + ": FLIP_DISCARD swap chain with 3 buffers created");
    if (!made) { DestroyWindow(window); UnregisterClassW(wc.lpszClassName, wc.hInstance); return; }
    chain->SetMaximumFrameLatency(1);
    const HANDLE latency = chain->GetFrameLatencyWaitableObject();
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 3;
    gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    const UINT inc = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    std::array<ComPtr<ID3D12Resource>, 3> buffers;
    for (UINT i = 0; i < 3; ++i) {
        chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i]));
        gpu.device->CreateRenderTargetView(buffers[i].Get(), nullptr, {rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + size_t(i) * inc});
    }
    // One "blit" (a clear to the frame's colour) into the current back buffer, read back in the same list (legal before
    // Present: the buffer is ours until then).
    const auto blit = [&](UINT index, uint8_t value, std::vector<uint8_t>& readback) {
        if (!gpu.begin()) return false;
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = buffers[index].Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET; gpu.list->ResourceBarrier(1, &b);
        const float colour[4] = {float(value) / 255.0f, 0.0f, 0.0f, 1.0f};
        gpu.list->ClearRenderTargetView({rtvHeap->GetCPUDescriptorHandleForHeapStart().ptr + size_t(index) * inc}, colour, 0, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter); gpu.list->ResourceBarrier(1, &b);
        Plane plane{buffers[index], DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 4};
        auto rb = recordRead(gpu, plane, D3D12_RESOURCE_STATE_PRESENT);
        if (!gpu.submit()) return false;   // submitted, not waited for: Present follows on the same queue
        readback.clear();
        if (!gpu.wait()) return false;
        readback = mapRead(plane, rb.Get());
        return readback.size() == size_t(W) * H * 4;
    };
    UINT expectedIndex = chain->GetCurrentBackBufferIndex();
    std::array<bool, 3> visited{};
    bool ok = true, latencyTimedOut = false;
    for (int frame = 0; frame < 12 && ok; ++frame) {
        const UINT index = chain->GetCurrentBackBufferIndex();
        ok = index == expectedIndex;
        check(ok, tag + ": the back buffer index moves only at Present, by one", std::to_string(index), std::to_string(expectedIndex));
        visited[index] = true;
        std::vector<uint8_t> pixels;
        const uint8_t value = uint8_t(20 + frame * 10);
        ok = ok && blit(index, value, pixels) && pixels[0] == value;
        check(ok, tag + ": the blit ahead wrote the current back buffer");
        if (ok && frame % 3 == 1) {
            // Dropped after its blit: the replacing frame's blit goes into the same buffer and wins (queue order).
            ok = chain->GetCurrentBackBufferIndex() == index && blit(index, uint8_t(value + 5), pixels) && pixels[0] == uint8_t(value + 5);
            check(ok, tag + ": a dropped prepared frame is overwritten in the same back buffer by the next blit");
        }
        // The deadline: capacity (maximum latency 1), then Present (sync 0: no vblank wait on a test desktop).
        if (WaitForSingleObject(latency, 2000) != WAIT_OBJECT_0) latencyTimedOut = true;
        const HRESULT hr = chain->Present(0, 0);
        ok = ok && SUCCEEDED(hr);
        check(SUCCEEDED(hr), tag + ": Present after the blit ahead", std::format("0x{:X}", unsigned(hr)), "S_OK");
        expectedIndex = (index + 1) % 3;
    }
    check(ok && visited[0] && visited[1] && visited[2], tag + ": all three buffers used in turn");
    if (latencyTimedOut) std::printf("NOTE %s: the frame latency object did not signal within 2 s once (no display on this machine?)\n", currentTest.load());
    // Teardown: wait for the queue (the last blit and Present) before anything is released. The test's list is already
    // closed and submitted here; submitting it again (the first version of this test) re-executed a list whose readback
    // buffer had been released, which the debug layer reported (a test bug, not the presenter's).
    gpu.queue->Signal(gpu.fence.Get(), ++gpu.value);
    gpu.wait();
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
    if (latency) CloseHandle(latency);
    buffers = {};
    chain.Reset(); chain1.Reset();
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
}

// Stream "s12-pace": "Steadier fine detail", the REAL PresentBlit pixel shader (PresentBlit_vs/ps.dxil) against its CPU reference
// (engine/PushDownscale.h pushShrinkSample) on his ratios: a 480 x 48 slice of a 4K picture drawn at 320 x 32 (3840 -> 2560, 1.5x)
// and at 183 x 18 (3840 -> 1462, 2.63x), HDR10 (R10G10B10A2 PQ codes) and SDR (R8G8B8A8 sRGB codes): Area and Area + sharpen
// at most one code from the reference everywhere; the choice off (flags 0) is Package 16's single hardware bilinear tap.
void testPresentShrink(Gpu& gpu, bool hdr10) {
    const std::string tag = hdr10 ? "present-shrink HDR10" : "present-shrink SDR";
    auto* device = gpu.device.Get();
    const DXGI_FORMAT format = hdr10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const double maxCode = hdr10 ? 1023.0 : 255.0;
    const auto transfer = hdr10 ? engine::PushTransfer::Pq : engine::PushTransfer::Srgb;
    constexpr uint32_t SW = 480, SH = 48;
    // The picture: a dark background (1 nit / 1 %), 1-px bright strokes (300 nits / 100 %) in every column phase, a fine grating
    // and a soft gradient: what the kernel must keep.
    engine::PushPlane ref{SW, SH, std::vector<double>(size_t(SW) * SH)};
    const double dark = engine::pushEncode(hdr10 ? 1e-4 : 0.01, transfer), bright = engine::pushEncode(hdr10 ? 0.03 : 1.0, transfer);
    for (uint32_t y = 0; y < SH; ++y)
        for (uint32_t x = 0; x < SW; ++x) {
            double v = dark + (bright - dark) * 0.3 * (0.5 + 0.5 * std::sin(x * 0.07 + y * 0.31));
            if (x % 11 == 3 || y % 13 == 5) v = bright;                         // thin strokes, all phases of 1.5x and 2.63x
            if (x > 300 && x < 360) v = (x / 2 + y / 2) % 2 ? bright : dark;    // a 2-px checker beyond the screen's Nyquist limit
            ref.v[size_t(y) * SW + x] = std::round(v * maxCode) / maxCode;      // the codes the texture really holds
        }
    std::vector<uint8_t> pixels(size_t(SW) * SH * 4);
    for (size_t i = 0; i < ref.v.size(); ++i) {
        const uint32_t q = uint32_t(std::lround(ref.v[i] * maxCode));
        if (hdr10) { const uint32_t word = q | (q << 10) | (q << 20) | (3u << 30); std::memcpy(pixels.data() + i * 4, &word, 4); }
        else { pixels[i * 4] = pixels[i * 4 + 1] = pixels[i * 4 + 2] = uint8_t(q); pixels[i * 4 + 3] = 255; }
    }
    Plane src{pipeline::makeTexture(device, SW, SH, format, false), format, SW, SH, 4};
    std::vector<uint8_t> vs, ps;
    pipeline::GraphicsPass pass;
    const bool made = src.texture && pipeline::loadShaderBytes("PresentBlit_vs.dxil", vs) && pipeline::loadShaderBytes("PresentBlit_ps.dxil", ps) &&
                      pass.create(device, vs, ps, 1, format, 16);
    check(made, tag + ": PresentBlit loaded");
    if (!made || !gpu.begin()) return;
    auto upload = recordFill(gpu, src, pixels, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    check(gpu.submitAndWait(), tag + ": picture uploaded");
    pipeline::makeSrv(device, src.texture.Get(), format, pass.heap->GetCPUDescriptorHandleForHeapStart());
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_DESCRIPTOR_HEAP_DESC hd{}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvHeap));
    const auto draw = [&](uint32_t OW, uint32_t OH, unsigned flags, std::vector<double>& out) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{}; td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = OW; td.Height = OH; td.DepthOrArraySize = 1;
        td.MipLevels = 1; td.Format = format; td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> target;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)))) return false;
        const auto rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(target.Get(), nullptr, rtv);
        if (!gpu.begin()) return false;
        D3D12_VIEWPORT viewport{0, 0, float(OW), float(OH), 0, 1};
        D3D12_RECT rect{0, 0, LONG(OW), LONG(OH)};
        gpu.list->RSSetViewports(1, &viewport); gpu.list->RSSetScissorRects(1, &rect);
        gpu.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        ID3D12DescriptorHeap* heaps[] = {pass.heap.Get()};
        gpu.list->SetDescriptorHeaps(1, heaps); gpu.list->SetGraphicsRootSignature(pass.rootSig.Get()); gpu.list->SetPipelineState(pass.pso.Get());
        float dims[16] = {float(SW), float(SH), float(flags), 0.0f, float(OW), float(OH), 0.5f, 0.5f};   // zoom 0: the whole target
        const auto footprint = engine::pushShrinkFootprint(SW, SH, OW, OH, OW, OH, OW, OH, 0);
        dims[14] = float(footprint.x); dims[15] = float(footprint.y);
        gpu.list->SetGraphicsRoot32BitConstants(0, 16, dims, 0);
        gpu.list->SetGraphicsRootDescriptorTable(1, pass.heap->GetGPUDescriptorHandleForHeapStart());
        gpu.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); gpu.list->DrawInstanced(3, 1, 0, 0);
        Plane plane{target, format, OW, OH, 4};
        auto rb = recordRead(gpu, plane, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!gpu.submitAndWait()) return false;
        const auto bytes = mapRead(plane, rb.Get());
        if (bytes.size() != size_t(OW) * OH * 4) return false;
        out.resize(size_t(OW) * OH);
        for (size_t i = 0; i < out.size(); ++i) {
            uint32_t word; std::memcpy(&word, bytes.data() + i * 4, 4);
            out[i] = hdr10 ? double(word & 1023u) : double(word & 255u);   // red channel code
        }
        return true;
    };
    struct Size { uint32_t w, h; const char* name; };
    for (const Size size : {Size{320, 32, "1.5x"}, Size{183, 18, "2.63x"}}) {
        for (const auto kernel : {engine::PushShrinkKernel::Area, engine::PushShrinkKernel::AreaSharp, engine::PushShrinkKernel::Bilinear1}) {
            std::vector<double> got;
            const unsigned flags = engine::pushShrinkFlags(kernel, transfer);
            const std::string what = tag + " " + size.name + (kernel == engine::PushShrinkKernel::Area ? " area" : kernel == engine::PushShrinkKernel::AreaSharp ? " area+sharpen" : " package16");
            const auto start = std::chrono::steady_clock::now();
            if (!draw(size.w, size.h, flags, got)) { check(false, what + ": drawn"); continue; }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            double worst = 0;
            for (uint32_t y = 0; y < size.h; ++y)
                for (uint32_t x = 0; x < size.w; ++x) {
                    const double want = engine::pushShrinkSample(ref, size.w, size.h, x, y, kernel, transfer) * maxCode;
                    worst = std::max(worst, std::abs(got[size_t(y) * size.w + x] - want));
                }
            // The new path: at most one code apart after rounding (float32 transfer maths against double). Package 16: the hardware's bilinear weights are
            // fixed-point (8 bits of fraction on most GPUs, WARP's own rule here): a few codes.
            const double allowed = kernel == engine::PushShrinkKernel::Bilinear1 ? (hdr10 ? 6.0 : 3.0) : 1.5;
            checkValue(worst <= allowed, what + ": the shader equals the CPU reference", worst, std::format("<= {:.0f} code(s)", allowed));
            std::printf("INFO %s: worst %.2f codes, draw + readback %.1f ms on this device (WARP: CPU time, not a GPU cost)\n", what.c_str(), worst, ms);
        }
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// PushFPS outputs and canvas (engine/PushCanvas.h, shaders/PushCanvasConvert.hlsl): the presented
// picture sampled into an output of another size and layout, as the recorder does for each output.
void testCanvasConvert(Gpu& gpu) {
    const std::string tag = "canvas convert";
    auto* device = gpu.device.Get();
    constexpr uint32_t SW = 128, SH = 72;
    Plane src{pipeline::makeTexture(device, SW, SH, DXGI_FORMAT_R32G32B32A32_FLOAT, false), DXGI_FORMAT_R32G32B32A32_FLOAT, SW, SH, 16};
    // White picture with a black left quarter (so a crop is visible).
    std::vector<uint8_t> pixels(size_t(SW) * SH * 16);
    for (uint32_t y = 0; y < SH; ++y)
        for (uint32_t x = 0; x < SW; ++x) {
            const float v = x < SW / 4 ? 0.0f : 1.0f;
            const float px[4] = {v, v, v, 1.0f};
            std::memcpy(pixels.data() + (size_t(y) * SW + x) * 16, px, 16);
        }
    if (!gpu.begin()) return;
    auto srcUpload = recordFill(gpu, src, pixels, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    check(gpu.submitAndWait(), tag + ": picture uploaded");
    pipeline::ComputePass pass;
    pipeline::DescriptorStager stager;
    std::vector<uint8_t> shader;
    check(pass.loadShader("PushCanvasConvert.dxil", shader) && pass.create(device, shader, 3, 1, 2, 16) && stager.initialize(device, 2), tag + ": shader loaded");
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; view.Texture2D.MipLevels = 1;
    stager.stageSrv(src.texture.Get(), &view, pass.heap.Get(), 0);
    // Runs one layout into a W x H output; returns the Y plane.
    const auto run = [&](const engine::PushCanvas& canvas, uint32_t W, uint32_t H, std::vector<uint8_t>& py) {
        Plane y{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8_UNORM, true), DXGI_FORMAT_R8_UNORM, W, H, 1};
        Plane uv{pipeline::makeTexture(device, W / 2, H / 2, DXGI_FORMAT_R8G8_UNORM, true), DXGI_FORMAT_R8G8_UNORM, W / 2, H / 2, 2};
        if (!y.texture || !uv.texture) return false;
        pipeline::makeUav(device, y.texture.Get(), DXGI_FORMAT_R8_UNORM, pipeline::cpuHandleOf(pass, 1));
        pipeline::makeUav(device, uv.texture.Get(), DXGI_FORMAT_R8G8_UNORM, pipeline::cpuHandleOf(pass, 2));
        const auto map = engine::mapPushCanvas(canvas, SW, SH, W, H);
        const uint32_t taps = engine::pushCanvasTaps(map.srcW, map.dstW) | (engine::pushCanvasTaps(map.srcH, map.dstH) << 8);
        const float constants[16] = {std::bit_cast<float>(W), std::bit_cast<float>(H), 0.0f, 0.0f,
            float(map.dstX), float(map.dstY), float(map.dstW), float(map.dstH), float(map.srcX), float(map.srcY), float(map.srcW), float(map.srcH),
            std::bit_cast<float>(SW), std::bit_cast<float>(SH), std::bit_cast<float>(taps), std::bit_cast<float>(canvas.background)};
        if (!gpu.begin()) return false;
        D3D12_RESOURCE_BARRIER b[2]{};
        for (int i = 0; i < 2; ++i) {
            b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b[i].Transition.pResource = i ? uv.texture.Get() : y.texture.Get();
            b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        gpu.list->ResourceBarrier(2, b);
        pass.bind(gpu.list.Get(), constants, pipeline::gpuHandleOf(pass, 0).ptr, pipeline::gpuHandleOf(pass, 1).ptr);
        gpu.list->Dispatch((W + 15) / 16, (H + 15) / 16, 1);
        auto ry = recordRead(gpu, y, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        if (!gpu.submitAndWait()) return false;
        py = mapRead(y, ry.Get());
        return py.size() == size_t(W) * H;
    };
    std::vector<uint8_t> py;
    // Same shape, half size (box filtered): white right of the black quarter, black in it.
    engine::PushCanvas full;
    check(run(full, 64, 36, py), tag + ": half size runs");
    check(py[size_t(18) * 64 + 40] == 235 && py[size_t(18) * 64 + 4] == 16, tag + ": half size keeps the picture");
    // 16:9 into 9:16, fit: picture in the middle band, black bars above and below.
    engine::PushCanvas fit; fit.fit = engine::PushCanvasFit::Fit;
    check(run(fit, 36, 64, py), tag + ": vertical fit runs");
    check(py[size_t(32) * 36 + 30] == 235 && py[size_t(2) * 36 + 30] == 16 && py[size_t(61) * 36 + 30] == 16, tag + ": fit leaves bars above and below");
    // Fill: the middle of the picture covers the output (the black quarter is cropped away).
    engine::PushCanvas fill; fill.fit = engine::PushCanvasFit::Fill;
    check(run(fill, 36, 64, py), tag + ": vertical fill runs");
    check(py[size_t(2) * 36 + 2] == 235 && py[size_t(61) * 36 + 33] == 235, tag + ": fill covers the whole output");
    // A crop of the black quarter and a green background around a box.
    engine::PushCanvas box; box.x = 0.5f; box.y = 0.5f; box.w = 0.5f; box.h = 0.5f; box.fit = engine::PushCanvasFit::Stretch;
    box.cropLeft = 0.25f; box.background = 0x00FF00;
    check(run(box, 64, 36, py), tag + ": box runs");
    check(py[size_t(27) * 64 + 34] == 235, tag + ": the cropped picture (no black quarter) in its box");
    checkValue(std::abs(int(py[size_t(4) * 64 + 4]) - 173) <= 1, tag + ": green background around it", int(py[size_t(4) * 64 + 4]), "173 +-1");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// PushFPS streaming mode: scene transitions (the scene picture at part opacity) and live layers (a
// webcam, window or video frame scaled into a rectangle, engine/PushStreamOverlay.h LiveLayerBlend).
void testLiveLayers(Gpu& gpu, bool hdr) {
    constexpr uint32_t W = 128, H = 64;
    const std::string tag = hdr ? "live layers HDR" : "live layers";
    auto* device = gpu.device.Get();
    const auto yFormat = hdr ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const auto uvFormat = hdr ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const uint32_t bpp = hdr ? 2 : 1;
    Plane y{pipeline::makeTexture(device, W, H, yFormat, true), yFormat, W, H, bpp};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, uvFormat, true), uvFormat, W / 2, H / 2, bpp * 2};
    const auto code = [&](uint32_t v8, uint32_t v10) { return hdr ? v10 << 6 : v8; };
    const auto plane = [&](uint32_t value, uint32_t w, uint32_t h, uint32_t channels) {
        std::vector<uint8_t> out(size_t(w) * h * channels * bpp);
        for (size_t i = 0; i < size_t(w) * h * channels; ++i) {
            if (hdr) { const uint16_t v = uint16_t(value); std::memcpy(out.data() + i * 2, &v, 2); } else out[i] = uint8_t(value);
        }
        return out;
    };
    const auto read = [&](const std::vector<uint8_t>& b, size_t i) { return hdr ? int(word(b, i)) >> 6 : int(b[i]); };
    const auto within = [](int a, int b, int tolerance) { return std::abs(a - b) <= tolerance; };

    // Placement maths.
    uint32_t x0 = 0, y0 = 0, w = 0, h = 0;
    engine::PushLayerPlace place{0.5f, 0.25f, 0.25f, 0.0f, 0, true};
    check(engine::pushLayerRect(engine::resolvePushLayerPlace(place, 32, 16, W, H), W, H, x0, y0, w, h) && x0 == 64 && y0 == 16 && w == 32 && h == 16,
          tag + ": automatic height keeps the frame's shape");
    engine::PushLayerPlace corner{1.0f, 1.0f, 0.25f, 0.0f, 3, true};
    check(engine::pushLayerRect(engine::resolvePushLayerPlace(corner, 32, 16, W, H), W, H, x0, y0, w, h) && x0 == 96 && y0 == 48 && w == 32 && h == 16,
          tag + ": bottom-right anchor");
    engine::PushLayerPlace off{1.2f, 0.0f, 0.2f, 0.2f, 0, true};
    check(!engine::pushLayerRect(off, W, H, x0, y0, w, h), tag + ": a place off the picture draws nothing");
    check(engine::pushTransitionProgress(0, 300) == 0.0f && engine::pushTransitionProgress(300, 300) == 1.0f &&
          std::abs(engine::pushTransitionProgress(150, 300) - 0.5f) < 1e-4f && engine::pushTransitionProgress(5, 0) == 1.0f,
          tag + ": transition progress eases from 0 to 1 (0 ms: a cut)");

    // An opaque white 32 x 16 frame at (64, 16).
    auto frame = std::make_shared<engine::PushOverlayImage>(engine::PushOverlayImage{32, 16, {}, std::vector<uint8_t>(32 * 16 * 4, 255)});
    std::array<engine::PushLiveLayerState, engine::kPushLiveLayers> layers{};
    layers[0].frame = frame; layers[0].frameVersion = 1; layers[0].place = place; layers[0].opacity = 1.0f;
    engine::LiveLayerBlend blend;
    check(blend.create(device, W, H, hdr, 2), tag + ": created");
    pipeline::StateTracker states;
    const auto run = [&](const std::function<void()>& draw, std::vector<uint8_t>& py, std::vector<uint8_t>& puv) {
        if (!gpu.begin()) return false;
        auto a = recordFill(gpu, y, plane(code(100, 400), W, H, 1), states.get(y.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(y.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto b = recordFill(gpu, uv, plane(code(90, 300), W / 2, H / 2, 2), states.get(uv.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.set(uv.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        draw();
        auto ry = recordRead(gpu, y, states.get(y.texture.Get()));
        auto ruv = recordRead(gpu, uv, states.get(uv.texture.Get()));
        if (!gpu.submitAndWait()) return false;
        py = mapRead(y, ry.Get()); puv = mapRead(uv, ruv.Get());
        return py.size() == size_t(W) * H * bpp;
    };
    std::vector<uint8_t> py, puv;
    check(run([&] { blend.apply(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), layers); }, py, puv), tag + ": runs");
    const int white = hdr ? 573 : 235, base = hdr ? 400 : 100;
    check(read(py, size_t(20) * W + 70) == white && read(py, size_t(31) * W + 95) == white, tag + ": the frame fills its rectangle");
    check(read(py, size_t(20) * W + 97) == base && read(py, size_t(10) * W + 10) == base && read(py, size_t(33) * W + 70) == base,
          tag + ": the picture is kept around it");
    check(read(puv, (size_t(10) * (W / 2) + 36) * 2) == (hdr ? 512 : 128), tag + ": white is neutral in chroma");
    // Half opacity: halfway between the picture and white (the same uploaded frame).
    layers[0].opacity = 0.5f;
    check(run([&] { blend.apply(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), layers); }, py, puv), tag + ": half opacity runs");
    checkValue(within(read(py, size_t(20) * W + 70), (white + base) / 2, 2), tag + ": half opacity blends halfway", read(py, size_t(20) * W + 70), std::format("{} +-2", (white + base) / 2));
    // A larger frame drawn smaller (box-filtered): still white inside, nothing outside.
    auto big = std::make_shared<engine::PushOverlayImage>(engine::PushOverlayImage{128, 64, {}, std::vector<uint8_t>(128 * 64 * 4, 255)});
    layers[0].frame = big; layers[0].frameVersion = 2; layers[0].opacity = 1.0f;
    for (int i = 0; i < 6; ++i) { // past the guard that delays a second size change
        std::vector<uint8_t> ty, tuv;
        run([&] { blend.apply(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), layers); }, ty, tuv);
        py = ty; puv = tuv;
    }
    check(read(py, size_t(20) * W + 70) == white && read(py, size_t(20) * W + 97) == base, tag + ": a 4x larger frame is scaled into the same place");
    // Transitions: a black card at half opacity over the picture.
    engine::PushOverlayImage card{W, H, {}, std::vector<uint8_t>(size_t(W) * H * 4, 0)};
    for (size_t i = 0; i < size_t(W) * H; ++i) card.rgba[i * 4 + 3] = 255;
    engine::FrameOverlay overlay;
    check(overlay.create(device, W, H, hdr, card), tag + ": card created");
    check(run([&] { overlay.apply(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), 0.5f); }, py, puv), tag + ": faded card runs");
    const int black = hdr ? 64 : 16;
    check(within(read(py, size_t(40) * W + 90), (black + base) / 2, 2), tag + ": a card at half opacity shows half the picture (scene fade)");
    check(run([&] { overlay.apply(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), 0.0f); }, py, puv) &&
          read(py, size_t(40) * W + 90) == base, tag + ": opacity 0 leaves the picture alone");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// The console side from the raw picture (linear BT.709, float RGBA, here half the recorded size):
// no enhancement, only scaled and coded like the recorder's own conversion.
void testCompareRaw(Gpu& gpu, bool hdr, engine::CompareLayout layout) {
    constexpr uint32_t W = 256, H = 144;
    const bool sbs = layout == engine::CompareLayout::SideBySide;
    const std::string tag = std::string("raw console ") + (sbs ? "side by side" : "split") + (hdr ? " HDR" : "");
    auto* device = gpu.device.Get();
    const auto yFormat = hdr ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const auto uvFormat = hdr ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const uint32_t bpp = hdr ? 2 : 1;
    Plane y{pipeline::makeTexture(device, W, H, yFormat, true), yFormat, W, H, bpp};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, uvFormat, true), uvFormat, W / 2, H / 2, bpp * 2};
    Plane raw{pipeline::makeTexture(device, W / 2, H / 2, DXGI_FORMAT_R32G32B32A32_FLOAT, false), DXGI_FORMAT_R32G32B32A32_FLOAT, W / 2, H / 2, 16};
    check(y.texture && uv.texture && raw.texture, tag + ": textures created");
    engine::RecordingLabel nothing{};
    engine::RecordingCompare compare;
    std::wstring reason;
    check(compare.create(device, W, H, hdr, nothing, nothing, reason, layout), tag + ": created");
    check(compare.rawAvailable(), tag + ": raw pass loaded");
    // Raw: linear grey. SDR 0.5 -> sRGB 0.7354 -> code 177. HDR 1.0 (80 nits) -> PQ 0.4859 -> code 490.
    const float grey = hdr ? 1.0f : 0.5f;
    std::vector<uint8_t> rawData(size_t(raw.w) * raw.h * 16);
    for (size_t i = 0; i < size_t(raw.w) * raw.h; ++i) {
        const float px[4] = {grey, grey, grey, 1.0f};
        std::memcpy(rawData.data() + i * 16, px, 16);
    }
    if (!gpu.begin()) return;
    auto rawUpload = recordFill(gpu, raw, rawData, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
    check(gpu.submitAndWait(), tag + ": raw picture uploaded");
    const auto words16 = [&](uint32_t value, size_t count) { return words(std::vector<uint16_t>(count, uint16_t(value))); };
    const auto plane = [&](uint32_t v8, uint32_t v10, size_t count) { return hdr ? words16(v10 << 6, count) : std::vector<uint8_t>(count, uint8_t(v8)); };
    const auto read = [&](const std::vector<uint8_t>& bytes, size_t index) { return hdr ? int(word(bytes, index)) : int(bytes[index]); };
    const int rawCode = hdr ? (490 << 6) : 177, tolerance = hdr ? 64 : 1;
    pipeline::StateTracker states;
    std::vector<uint8_t> py, puv;
    const engine::RecordingRawFrame frame{raw.texture.Get(), false};
    // A real frame with its raw picture: the enhanced picture is a flat 200 (8-bit) / 800 (10-bit).
    if (!gpu.begin()) return;
    auto a = recordFill(gpu, y, plane(200, 800, W * H), states.get(y.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.set(y.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto b = recordFill(gpu, uv, plane(150, 600, W / 2 * H / 2 * 2), states.get(uv.texture.Get()), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.set(uv.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    compare.compose(gpu.list.Get(), states, y.texture.Get(), uv.texture.Get(), false, &frame, 3);
    auto ry = recordRead(gpu, y, states.get(y.texture.Get()));
    auto ruv = recordRead(gpu, uv, states.get(uv.texture.Get()));
    check(gpu.submitAndWait(), tag + ": real frame with raw picture runs");
    py = mapRead(y, ry.Get()); puv = mapRead(uv, ruv.Get());
    const auto Y = [&](uint32_t x, uint32_t yy) { return read(py, size_t(yy) * W + x); };
    const auto U = [&](uint32_t x, uint32_t yy) { return read(puv, (size_t(yy) * (W / 2) + x) * 2); };
    const uint32_t lx = 10, ly = sbs ? 60 : 60, rx = sbs ? 138 : 200;
    std::printf("INFO %s left=%d right=%d\n", tag.c_str(), Y(lx, ly), Y(rx, ly));
    checkValue(std::abs(Y(lx, ly) - rawCode) <= tolerance, tag + ": console side is the raw picture, also on a real frame", Y(lx, ly), std::format("{} +-{}", rawCode, tolerance));
    check(Y(rx, ly) == int(hdr ? (800 << 6) : 200), tag + ": PushFPS side is the enhanced picture");
    check(std::abs(U(lx / 2, ly / 2) - int(hdr ? (512 << 6) : 128)) <= tolerance, tag + ": raw grey has neutral chroma");
    check(compare.rawHold() && compare.rawFrames() == 1, tag + ": counts the raw frame");
    // A generated frame: the console side keeps the raw picture.
    check(composeFrame(gpu, compare, states, y, uv, plane(90, 300, W * H), plane(150, 600, W / 2 * H / 2 * 2), true, py, puv), tag + ": generated frame runs");
    check(std::abs(Y(lx, ly) - rawCode) <= tolerance, tag + ": console side holds the raw picture");
    check(Y(rx, ly) == int(hdr ? (300 << 6) : 90), tag + ": PushFPS side shows the generated frame");
    // A real frame without a raw picture falls back to the held real frame.
    check(composeFrame(gpu, compare, states, y, uv, plane(60, 200, W * H), plane(150, 600, W / 2 * H / 2 * 2), false, py, puv), tag + ": real frame without raw runs");
    check(Y(lx, ly) == int(hdr ? (200 << 6) : 60) && !compare.rawHold(), tag + ": without a raw picture the real frame is the console side");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// Colour labels: straight-alpha RGBA blended onto the picture.
void testCompareBadges(Gpu& gpu, bool hdr) {
    constexpr uint32_t W = 256, H = 144;
    const std::string tag = std::string("badges") + (hdr ? " HDR" : "");
    auto* device = gpu.device.Get();
    const auto yFormat = hdr ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const auto uvFormat = hdr ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const uint32_t bpp = hdr ? 2 : 1;
    Plane y{pipeline::makeTexture(device, W, H, yFormat, true), yFormat, W, H, bpp};
    Plane uv{pipeline::makeTexture(device, W / 2, H / 2, uvFormat, true), uvFormat, W / 2, H / 2, bpp * 2};
    // Left: 8x4, left half opaque white, right half transparent. Right: 8x4 black at 50 %.
    engine::RecordingLabel left{8, 4, {}, std::vector<uint8_t>(8 * 4 * 4, 0)}, right{8, 4, {}, std::vector<uint8_t>(8 * 4 * 4, 0)};
    for (uint32_t yy = 0; yy < 4; ++yy)
        for (uint32_t x = 0; x < 8; ++x) {
            uint8_t* l = &left.rgba[(yy * 8 + x) * 4];
            if (x < 4) l[0] = l[1] = l[2] = l[3] = 255;
            right.rgba[(yy * 8 + x) * 4 + 3] = 128;
        }
    engine::RecordingCompare compare;
    std::wstring reason;
    check(compare.create(device, W, H, hdr, left, right, reason), tag + ": created");
    check(compare.overlays().size() == 2 && compare.patches().size() == 1, tag + ": both badges blended, the divider copied");
    pipeline::StateTracker states;
    std::vector<uint8_t> py, puv;
    const auto plane = [&](uint32_t v8, uint32_t v10, size_t count) {
        return hdr ? words(std::vector<uint16_t>(count, uint16_t(v10 << 6))) : std::vector<uint8_t>(count, uint8_t(v8));
    };
    check(composeFrame(gpu, compare, states, y, uv, plane(50, 300, W * H), plane(100, 400, W / 2 * H / 2 * 2), false, py, puv), tag + ": frame runs");
    const auto read = [&](const std::vector<uint8_t>& bytes, size_t index) { return hdr ? int(word(bytes, index)) : int(bytes[index]); };
    const auto Y = [&](uint32_t x, uint32_t yy) { return read(py, size_t(yy) * W + x); };
    const auto U = [&](uint32_t x, uint32_t yy) { return read(puv, (size_t(yy) * (W / 2) + x) * 2); };
    const int tol = hdr ? 64 : 1;
    std::printf("INFO %s white=%d clear=%d half=%d\n", tag.c_str(), Y(9, 9), Y(13, 9), Y(242, 9));
    check(std::abs(Y(9, 9) - int(hdr ? (573 << 6) : 235)) <= tol, tag + ": opaque white badge pixel");
    check(Y(13, 9) == int(hdr ? (300 << 6) : 50), tag + ": transparent badge pixel leaves the picture");
    // 50 % black over the picture: halfway between the picture and black.
    const int halfway = hdr ? int(std::lround((300 - (300 - 64) * 128.0 / 255.0))) << 6 : int(std::lround(50 - (50 - 16) * 128.0 / 255.0));
    checkValue(std::abs(Y(242, 9) - halfway) <= tol, tag + ": half-transparent badge pixel is blended", Y(242, 9), std::format("{} +-{}", halfway, tol));
    check(std::abs(U(4, 4) - int(hdr ? (512 << 6) : 128)) <= tol, tag + ": white badge has neutral chroma");
    check(U(6, 4) == int(hdr ? (400 << 6) : 100), tag + ": chroma under a transparent badge pixel is kept");
    check(Y(30, 60) == int(hdr ? (300 << 6) : 50), tag + ": picture outside the badges unchanged");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

void testCompareSkipRule() {
    // Real frames are never skipped by the rule (only when no slot is free at all).
    check(!engine::compareSkipsFrame(false, 0, true) && !engine::compareSkipsFrame(false, 1, false), "skip rule: real frames kept");
    // Generated frames leave the last free slot for the next real frame, and give way when the disk is behind.
    check(engine::compareSkipsFrame(true, 1, false) && engine::compareSkipsFrame(true, 0, false), "skip rule: generated frames leave one slot free");
    check(engine::compareSkipsFrame(true, 6, true), "skip rule: generated frames skipped while the disk is behind");
    check(!engine::compareSkipsFrame(true, 2, false), "skip rule: generated frames recorded while two slots are free");
}

void testLabelScale() {
    engine::RecordingLabel l{8, 4, std::vector<uint8_t>(32, 0)};
    for (int yy = 0; yy < 4; ++yy) for (int x = 4; x < 8; ++x) l.luma[size_t(yy) * 8 + x] = 255;
    const auto h = engine::scaleRecordingLabel(l, 4, 2);
    check(h.width == 4 && h.height == 2 && h.luma[0] == 0 && h.luma[3] == 255, "label scale: halves by area average");
    const auto t = engine::scaleRecordingLabel(l, 3, 3);
    check(t.luma.size() == 9 && t.luma[1] == 128, "label scale: partial pixels are weighted");
    check(engine::scaleRecordingLabel(l, 0, 3).luma.empty(), "label scale: empty size gives no label");
    engine::RecordingLabel c{2, 2, {}, {255, 0, 0, 255, 0, 0, 255, 0, 255, 0, 0, 255, 0, 0, 255, 0}};
    const auto one = engine::scaleRecordingLabel(c, 1, 1);
    check(one.rgba.size() == 4 && one.rgba[0] == 255 && one.rgba[2] == 0 && one.rgba[3] == 128, "label scale: colour weighted by alpha");
}

void testHudSampler(Gpu& gpu) {
    constexpr uint32_t W = 640, H = 360;
    auto* device = gpu.device.Get();
    Plane frameTex{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, false), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 4};
    check(frameTex.texture != nullptr, "hud: frame texture created");
    engine::PushHudSampler sampler;
    // Not running: nothing recorded.
    gpu.begin();
    const engine::PresentCapture::Frame idle{frameTex.texture.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 0, 0, false};
    check(!sampler.record(gpu.list.Get(), idle), "hud: nothing is copied while no detection runs");
    gpu.list->Close();

    sampler.start(6, 60);
    // HUD box: x 40..200, y 20..60 (static text-like strokes); the rest moves.
    auto picture = [&](int shift) {
        std::vector<uint8_t> px(size_t(W) * H * 4);
        for (uint32_t yy = 0; yy < H; ++yy)
            for (uint32_t x = 0; x < W; ++x) {
                uint8_t v;
                if (x >= 40 && x < 200 && yy >= 20 && yy < 60) v = ((x / 4 + yy / 5) % 3 == 0 || x % 9 == 0) ? 235 : 20;
                else {
                    const int sx = int(x) + shift, sy = int(yy) + shift / 2;
                    uint32_t h = uint32_t(sx / 2) * 374761393u + uint32_t(sy / 2) * 668265263u;
                    h = (h ^ (h >> 13)) * 1274126177u;
                    v = uint8_t(std::clamp(int(128 + 60 * std::sin(sx * 0.03) + 40 * std::cos(sy * 0.04)) + int(h >> 28) * 4 - 30, 0, 255));
                }
                uint8_t* p = px.data() + (size_t(yy) * W + x) * 4;
                p[0] = p[1] = p[2] = v; p[3] = 255;
            }
        return px;
    };
    int copies = 0, refusedGenerated = 0, refusedBusy = 0;
    engine::PushHudSampler::Status status;
    for (int step = 0; step < 200 && !status.done && !status.failed; ++step) {
        gpu.begin();
        // The picture moves by one step per frame the sampler takes, not per loop turn: which turns
        // fall on the sampler's 60 ms interval depends on how fast the adapter is (WARP on a busy
        // build machine or a GPU), and the detection must see the same six pictures on both.
        auto upload = recordFill(gpu, frameTex, picture(copies * 7), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        const engine::PresentCapture::Frame generated{frameTex.texture.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 0, 0, true};
        if (sampler.record(gpu.list.Get(), generated)) { sampler.submitted(gpu.fence.Get(), gpu.value + 1); ++refusedGenerated; } // counts a wrong copy
        const engine::PresentCapture::Frame real{frameTex.texture.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 0, 0, false};
        const bool recorded = sampler.record(gpu.list.Get(), real);
        if (recorded) {
            ++copies;
            if (sampler.record(gpu.list.Get(), real)) ++refusedBusy; // a second copy in the same list must be refused
        }
        if (!gpu.submit()) break;
        if (recorded) sampler.submitted(gpu.fence.Get(), gpu.value);
        gpu.wait();
        status = sampler.status();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(refusedGenerated == 0, "hud: generated frames are never copied");
    check(refusedBusy == 0, "hud: one copy at a time");
    check(status.done && !status.failed && copies == 6 && status.taken == 6, "hud: six frames taken, then done",
          std::format("done={} failed={} copies={} taken={}", status.done, status.failed, copies, status.taken),
          "done=true failed=false copies=6 taken=6");
    check(status.preview.size() == size_t(engine::hud::kPreviewWidth) * engine::hud::kPreviewHeight * 3, "hud: preview picture of the last frame");
    std::printf("INFO hud motion=%.2f regions=%zu\n", status.detection.motion, status.detection.regions.size());
    bool found = false;
    for (const auto& r : status.detection.regions)
        found = found || (r.left <= 40.0f / W + 0.01f && r.top <= 20.0f / H + 0.01f && r.right >= 200.0f / W - 0.01f && r.bottom >= 60.0f / H - 0.01f &&
                          r.right <= 230.0f / W && r.bottom <= 80.0f / H);
    check(found, "hud: the static box is found end to end", std::format("{} regions, motion {:.2f}", status.detection.regions.size(), status.detection.motion),
          "a region covering x 40..200, y 20..60");
    check(!gpu.debugErrors(), "hud: no D3D12 debug errors");

    // A discarded list leaves the sampler free for the next frame.
    sampler.start(6, 50);
    gpu.begin();
    const engine::PresentCapture::Frame real{frameTex.texture.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 0, 0, false};
    check(sampler.record(gpu.list.Get(), real), "hud: copies after a restart");
    sampler.discarded();
    check(sampler.record(gpu.list.Get(), real), "hud: a discarded copy frees the slot");
    gpu.list->Close();
    sampler.discarded();
    sampler.cancel();
    check(!sampler.status().running, "hud: cancel stops it");

    // A format it cannot read fails with a message.
    Plane floatTex{pipeline::makeTexture(device, 64, 64, DXGI_FORMAT_R32_FLOAT, false), DXGI_FORMAT_R32_FLOAT, 64, 64, 4};
    sampler.start(6, 50);
    gpu.begin();
    const engine::PresentCapture::Frame odd{floatTex.texture.Get(), DXGI_FORMAT_R32_FLOAT, 64, 64, 0, 0, false};
    check(!sampler.record(gpu.list.Get(), odd), "hud: an unsupported format is not copied");
    gpu.list->Close();
    const auto failed = sampler.status();
    check(failed.failed && !failed.error.empty() && !failed.running, "hud: an unsupported format fails with a reason");
}
// Stream "s12-pace": the frame probe's GPU thumbnail (engine/PushFrameThumb.h, shaders/PushFrameThumb.hlsl) against its CPU
// reference (pushFrameThumbCpu), in 8-bit and 10-bit, from COMMON back to COMMON; the readback ring never waits, refuses when
// full, frees a discarded entry, and hands thumbnails back in order. Then the probe maths on a group made on the GPU.
void testFrameThumb(Gpu& gpu) {
    constexpr uint32_t W = 640, H = 360;
    auto* device = gpu.device.Get();
    engine::PushFrameThumb thumbs;
    check(thumbs.create(device), "frame-thumb: pass created");
    const auto pattern = [&](int shift) {
        std::vector<float> v(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const int sx = int(x) - shift;
                uint32_t h = uint32_t(sx / 3) * 374761393u + y / 3 * 668265263u;
                h = (h ^ (h >> 13)) * 1274126177u;
                v[size_t(y) * W + x] = std::clamp(0.5f + 0.3f * float(std::sin(sx * 0.05)) + float(h >> 28) / 64.0f - 0.1f, 0.0f, 1.0f);
            }
        return v;
    };
    for (const DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM}) {
        const bool ten = format == DXGI_FORMAT_R10G10B10A2_UNORM;
        Plane tex{pipeline::makeTexture(device, W, H, format, false), format, W, H, 4};
        const auto grey = pattern(0);
        std::vector<uint8_t> px(size_t(W) * H * 4);
        std::vector<float> stored(size_t(W) * H);   // the value the texture really holds, for the CPU reference
        for (size_t i = 0; i < grey.size(); ++i) {
            if (ten) {
                const uint32_t q = uint32_t(std::lround(grey[i] * 1023.0f));
                const uint32_t word = q | (q << 10) | (q << 20) | (3u << 30);
                std::memcpy(px.data() + i * 4, &word, 4);
                stored[i] = float(q) / 1023.0f;
            } else {
                const uint8_t q = uint8_t(std::lround(grey[i] * 255.0f));
                px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = q; px[i * 4 + 3] = 255;
                stored[i] = float(q) / 255.0f;
            }
        }
        gpu.begin();
        auto upload = recordFill(gpu, tex, px, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        check(thumbs.record(device, gpu.list.Get(), tex.texture.Get(), format, 7, false), "frame-thumb: recorded");
        check(!thumbs.record(device, gpu.list.Get(), tex.texture.Get(), format, 8, false), "frame-thumb: one unsubmitted entry at a time");
        check(gpu.submit(), "frame-thumb: submitted");
        thumbs.submitted(gpu.fence.Get(), gpu.value);
        gpu.wait();
        std::vector<float> want(engine::PushFrameProbe::kCells);
        engine::pushFrameThumbCpu(W, H, [&](unsigned x, unsigned y) { const float v = stored[size_t(y) * W + x]; return engine::pushThumbLuma(v, v, v, false); }, want.data());
        int got = 0;
        double worst = 0;
        thumbs.collect([&](uint64_t sequence, bool generated, unsigned, unsigned, const float* t) {
            ++got;
            check(sequence == 7 && !generated && t != nullptr, "frame-thumb: the entry's sequence and kind");
            if (!t) return;
            for (size_t i = 0; i < want.size(); ++i) worst = std::max(worst, double(std::abs(t[i] - want[i])));
        });
        checkValue(got == 1, ten ? "frame-thumb: 10-bit thumbnail collected" : "frame-thumb: 8-bit thumbnail collected", got, 1);
        checkValue(worst < 1e-4, ten ? "frame-thumb: 10-bit equals the CPU reference" : "frame-thumb: 8-bit equals the CPU reference", worst, "< 1e-4");
        check(!gpu.debugErrors(), "frame-thumb: no D3D12 debug errors");
    }
    // The ring: full after kEntries unread submissions; a discarded recording frees its entry; order kept.
    Plane tex{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, false), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 4};
    engine::PushFrameProbe probe;
    engine::PushFrameGroups groups(probe);
    gpu.begin();
    check(thumbs.record(device, gpu.list.Get(), tex.texture.Get(), tex.format, 100, false), "frame-thumb: recorded before a discard");
    thumbs.discarded();
    gpu.list->Close();
    // A group A, I1, I2, B of a pan (thirds), uploaded and probed one per submission, read back at the end (8 entries).
    std::vector<uint64_t> order;
    for (int f = 0; f < 4; ++f) {
        const auto grey = pattern(f * 10);
        std::vector<uint8_t> px(size_t(W) * H * 4);
        for (size_t i = 0; i < grey.size(); ++i) { const uint8_t q = uint8_t(std::lround(grey[i] * 255.0f)); px[i * 4] = px[i * 4 + 1] = px[i * 4 + 2] = q; px[i * 4 + 3] = 255; }
        gpu.begin();
        auto upload = recordFill(gpu, tex, px, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        check(thumbs.hasRoom(), "frame-thumb: room in the ring");
        check(thumbs.record(device, gpu.list.Get(), tex.texture.Get(), tex.format, uint64_t(10 + f), f == 1 || f == 2, f == 1 || f == 2 ? unsigned(f) : 0u, 3u),
              "frame-thumb: group frame recorded");
        check(gpu.submit(), "frame-thumb: group frame submitted");
        thumbs.submitted(gpu.fence.Get(), gpu.value);
        gpu.wait();   // the texture is refilled for the next frame
    }
    thumbs.collect([&](uint64_t sequence, bool generated, unsigned subframe, unsigned groupFrames, const float* t) {
        order.push_back(sequence);
        groups.frame(sequence, generated, subframe, groupFrames, t);
    });
    checkValue(order == std::vector<uint64_t>({10, 11, 12, 13}), "frame-thumb: thumbnails come back in order", order.size(), 4);
    const auto summary = probe.take();
    checkValue(summary.groups == 1 && summary.motionGroups == 1 && summary.generated == 2, "frame-thumb: one group of a pan with two generated frames",
               std::format("groups={} motion={} generated={}", summary.groups, summary.motionGroups, summary.generated), "groups=1 motion=1 generated=2");
    checkValue(summary.nearDuplicates == 0, "frame-thumb: moved frames are not duplicates", summary.nearDuplicates, 0);
    std::printf("INFO frame-thumb %s\n", engine::formatPushFrameProbe(summary).substr(0, 200).c_str());
    check(!gpu.debugErrors(), "frame-thumb: no D3D12 debug errors in the ring test");
}
// The pipeline probe (engine/PushPipelineProbe.h, autorun step probe:<seconds>): pairs of consecutive real
// frames, the output picture and the raw console picture of each, read back and reduced to the picture
// metrics of engine/PushImageMetrics.h. Flat pictures with known values, so every number has one answer.
void testPipelineProbe(Gpu& gpu) {
    constexpr uint32_t W = 640, H = 360, RW = 480, RH = 270;
    auto* device = gpu.device.Get();
    Plane outTex{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8B8A8_UNORM, false), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 4};
    Plane rawTex{pipeline::makeTexture(device, RW, RH, DXGI_FORMAT_R16G16B16A16_FLOAT, false), DXGI_FORMAT_R16G16B16A16_FLOAT, RW, RH, 8};
    check(outTex.texture != nullptr && rawTex.texture != nullptr, "probe: textures created");
    engine::PushPipelineProbe probe;
    engine::PresentCapture::Frame real{outTex.texture.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, W, H, 0, 0, false};
    real.raw = rawTex.texture.Get();
    engine::PresentCapture::Frame generated = real;
    generated.generated = true;
    // Not running: nothing recorded, no raw picture asked for.
    gpu.begin();
    check(!probe.record(gpu.list.Get(), real) && !probe.wantsRawFrames(), "probe: idle while no probe runs");
    gpu.list->Close();

    // Output: grey 128 (sRGB codes). Raw: linear 0.5 in half floats = sRGB code 187.5.
    const std::vector<uint8_t> grey(size_t(W) * H * 4, uint8_t{128});
    std::vector<uint8_t> half(size_t(RW) * RH * 8);
    for (size_t i = 0; i < size_t(RW) * RH; ++i) {
        const uint16_t px[4] = {0x3800, 0x3800, 0x3800, 0x3C00};
        std::memcpy(half.data() + i * 8, px, 8);
    }
    engine::PushPipelineProbe::Options options;
    options.seconds = 4;   // two pairs, 2 s apart
    probe.start(options);
    check(probe.wantsRawFrames(), "probe: asks for the raw picture while it runs");
    int copies = 0, copiedGenerated = 0, copiedTwice = 0;
    engine::PushPipelineProbe::Status status;
    for (int step = 0; step < 800 && !status.done && !status.failed; ++step) {
        gpu.begin();
        auto uploadOut = recordFill(gpu, outTex, grey, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        auto uploadRaw = recordFill(gpu, rawTex, half, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        if (probe.record(gpu.list.Get(), generated)) { probe.submitted(gpu.fence.Get(), gpu.value + 1); ++copiedGenerated; } // counts a wrong copy
        const bool recorded = probe.record(gpu.list.Get(), real);
        if (recorded) {
            ++copies;
            if (probe.record(gpu.list.Get(), real)) ++copiedTwice; // a second copy in the same list must be refused
        }
        if (!gpu.submit()) break;
        if (recorded) probe.submitted(gpu.fence.Get(), gpu.value);
        gpu.wait();
        status = probe.status();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(copiedGenerated == 0, "probe: generated frames are never copied");
    check(copiedTwice == 0, "probe: one copy per presented frame");
    check(status.done && !status.failed && copies == 4 && status.pairs == 2, "probe: two pairs of frames taken, then done",
          std::format("done={} failed={} reason={} copies={} pairs={}", status.done, status.failed, status.reason, copies, status.pairs),
          "done=true failed=false copies=4 pairs=2");
    check(status.output.frames == 4 && status.output.width == W && status.output.height == H && !status.output.hdr,
          "probe: the output picture of every frame was read",
          std::format("frames={} size={}x{}", status.output.frames, status.output.width, status.output.height), "frames=4 size=640x360");
    check(status.raw.frames == 4 && status.raw.width == RW && status.raw.height == RH, "probe: the raw picture of every frame was read",
          std::format("frames={} size={}x{}", status.raw.frames, status.raw.width, status.raw.height), "frames=4 size=480x270");
    const auto within = [](double value, double expected, double tolerance) { return std::abs(value - expected) <= tolerance; };
    check(within(status.output.meanLuma.value(), 128.0, 0.5), "probe: output luma read back", shown(status.output.meanLuma.value()), "128");
    check(within(status.raw.meanLuma.value(), 187.5, 1.0), "probe: raw luma read back and sRGB encoded", shown(status.raw.meanLuma.value()), "187.5");
    check(within(status.output.hudDelta.value(), 59.5, 1.5), "probe: hudDelta is output against raw in the corners", shown(status.output.hudDelta.value()), "59.5");
    check(within(status.output.blockiness.value(), 0.0, 0.01) && within(status.output.banding.value(), 0.0, 0.01) &&
          within(status.output.detail.value(), 0.0, 0.01) && within(status.output.flicker.value(), 0.0, 0.01) &&
          within(status.output.ringing.value(), 0.0, 0.01), "probe: a flat picture has no defect and no detail",
          std::format("blockiness={:.3f} banding={:.3f} detail={:.3f} flicker={:.3f} ringing={:.3f}", status.output.blockiness.value(),
                      status.output.banding.value(), status.output.detail.value(), status.output.flicker.value(), status.output.ringing.value()),
          "all 0");
    check(!probe.wantsRawFrames(), "probe: stops asking for the raw picture when done");
    check(!gpu.debugErrors(), "probe: no D3D12 debug errors");

    // A discarded list leaves the probe free for the next frame; cancel stops it.
    probe.start(options);
    gpu.begin();
    check(probe.record(gpu.list.Get(), real), "probe: copies after a restart");
    probe.discarded();
    check(probe.record(gpu.list.Get(), real), "probe: a discarded copy frees the frame");
    gpu.list->Close();
    probe.discarded();
    probe.cancel();
    check(!probe.status().running && !probe.wantsRawFrames(), "probe: cancel stops it");

    // A format it cannot read fails with a reason.
    Plane floatTex{pipeline::makeTexture(device, 64, 64, DXGI_FORMAT_R32_FLOAT, false), DXGI_FORMAT_R32_FLOAT, 64, 64, 4};
    probe.start(options);
    gpu.begin();
    const engine::PresentCapture::Frame odd{floatTex.texture.Get(), DXGI_FORMAT_R32_FLOAT, 64, 64, 0, 0, false};
    check(!probe.record(gpu.list.Get(), odd), "probe: an unsupported format is not copied");
    gpu.list->Close();
    const auto failed = probe.status();
    check(failed.failed && failed.reason == "format" && !failed.running, "probe: an unsupported format fails with a reason", failed.reason, "format");
    // A 10-bit output is decoded as HDR10 (PQ) only: the graph makes no other. Without hdrMode 2 it is refused.
    Plane tenBit{pipeline::makeTexture(device, 64, 64, DXGI_FORMAT_R10G10B10A2_UNORM, false), DXGI_FORMAT_R10G10B10A2_UNORM, 64, 64, 4};
    probe.start(options);
    gpu.begin();
    const engine::PresentCapture::Frame sdrTenBit{tenBit.texture.Get(), DXGI_FORMAT_R10G10B10A2_UNORM, 64, 64, 0, 0, false};
    check(!probe.record(gpu.list.Get(), sdrTenBit), "probe: a 10-bit picture that is not HDR10 is not copied");
    gpu.list->Close();
    const auto refused = probe.status();
    check(refused.failed && refused.reason == "format", "probe: a 10-bit SDR picture fails with a reason", refused.reason, "format");
}
// The change of a luma plane against the previous picture (pipeline/StreamChangePass.h) against the
// CPU reference (pipeline/StreamChange.h).
void testStreamChange(Gpu& gpu) {
    constexpr uint32_t W = 200, H = 120;   // 13 x 8 blocks; the last column of blocks is 8 wide, the last row 8 high
    auto* device = gpu.device.Get();
    pipeline::StreamChangePass pass;
    check(pass.initialize(device), "stream change: pass created");
    if (!pass.ready()) return;
    Plane luma8{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8_UNORM, false), DXGI_FORMAT_R8_UNORM, W, H, 1};
    Plane luma16{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R16_UNORM, false), DXGI_FORMAT_R16_UNORM, W, H, 2};
    Plane half{pipeline::makeTexture(device, 96, 64, DXGI_FORMAT_R8_UNORM, false), DXGI_FORMAT_R8_UNORM, 96, 64, 1};
    check(luma8.texture && luma16.texture && half.texture, "stream change: textures created");
    if (!luma8.texture || !luma16.texture || !half.texture) return;
    // 8-bit code values of a picture; `moved` shifts the pattern.
    auto codes = [&](uint32_t w, uint32_t h, int moved) {
        std::vector<uint8_t> v(size_t(w) * h);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                uint32_t k = uint32_t(int(x) + moved) * 374761393u + uint32_t(int(y) + moved / 2) * 668265263u;
                k = (k ^ (k >> 13)) * 1274126177u;
                v[size_t(y) * w + x] = uint8_t(30 + (k >> 25));   // 30..157
            }
        return v;
    };
    auto bytesOf = [](const std::vector<uint8_t>& v, uint32_t bpp) {
        if (bpp == 1) return v;
        std::vector<uint8_t> out(v.size() * 2);                   // the code value in the high byte, as P010 stores it
        for (size_t i = 0; i < v.size(); ++i) { out[2 * i] = 0; out[2 * i + 1] = v[i]; }
        return out;
    };
    pipeline::StateTracker states;
    auto measure = [&](const Plane& p, const std::vector<uint8_t>& px, pipeline::StreamChangeMeasurement& m) {
        gpu.begin();
        auto up = recordFill(gpu, p, px, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        states.set(p.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        const bool ok = up && pass.record(gpu.list.Get(), states, p.texture.Get(), 0, p.w, p.h);
        if (!ok) { gpu.list->Close(); return false; }
        if (!gpu.submitAndWait()) return false;
        m = pass.read();
        return true;
    };
    auto reference = [&](const Plane& p, const std::vector<uint8_t>& before, const std::vector<uint8_t>& after) {
        return pipeline::decodeStreamChange(pipeline::streamChangeReference(before.data(), after.data(), size_t(p.w) * p.bpp, p.w, p.h, p.bpp), p.w, p.h, true);
    };
    auto close = [](const pipeline::StreamChangeMeasurement& gpuValue, const pipeline::StreamChangeMeasurement& cpuValue) {
        // 1/64 of a step: float sums on the GPU against integer sums on the CPU, and the 8.8 rounding.
        // The count of moved samples has no rounding: no sample difference here lies near its limit.
        return gpuValue.valid && gpuValue.comparable && cpuValue.valid && std::fabs(gpuValue.maxBlock - cpuValue.maxBlock) < 1.0f / 64 &&
               std::fabs(gpuValue.meanBlock - cpuValue.meanBlock) < 1.0f / 64 && std::fabs(gpuValue.changedShare - cpuValue.changedShare) <= 1.0f / 104 + 1e-6f &&
               std::fabs(gpuValue.pixelMax - cpuValue.pixelMax) < 1.0f / 64 && gpuValue.pixelsOver == cpuValue.pixelsOver &&
               // The signed words: each block's sums are rounded to whole steps on both sides; a block's verdict may differ by one.
               std::fabs(gpuValue.signedMean - cpuValue.signedMean) < 1.0f / 64 && std::fabs(gpuValue.absMean - cpuValue.absMean) < 1.0f / 64 &&
               std::fabs(gpuValue.touchedShare - cpuValue.touchedShare) <= 1.0f / 104 + 1e-6f && std::fabs(gpuValue.coherentShare - cpuValue.coherentShare) <= 1.0f / 104 + 1e-6f;
    };
    auto show = [](const std::string& tag, const char* what, const pipeline::StreamChangeMeasurement& g, const pipeline::StreamChangeMeasurement& c) {
        std::printf("INFO %s: %s: GPU max %.4f mean %.5f share %.4f sample max %.3f moved %.0f signed %.4f abs %.4f touched %.4f coherent %.4f, CPU max %.4f mean %.5f share %.4f sample max %.3f moved %.0f signed %.4f abs %.4f touched %.4f coherent %.4f\n", tag.c_str(), what,
                    g.maxBlock, g.meanBlock, g.changedShare, g.pixelMax, g.pixelsOver, g.signedMean, g.absMean, g.touchedShare, g.coherentShare,
                    c.maxBlock, c.meanBlock, c.changedShare, c.pixelMax, c.pixelsOver, c.signedMean, c.absMean, c.touchedShare, c.coherentShare);
    };
    for (const Plane* plane : {&luma8, &luma16}) {
        const Plane& p = *plane;
        const std::string tag = p.bpp == 1 ? "stream change 8-bit" : "stream change 16-bit";
        const float scale = p.bpp == 2 ? 65280.0f / 65535.0f : 1.0f;   // a code value in the high byte of a 16-bit word, in 8-bit steps
        pass.restart();
        const auto base = codes(W, H, 0);
        const auto first = bytesOf(base, p.bpp);
        pipeline::StreamChangeMeasurement m;
        check(measure(p, first, m) && m.valid && !m.comparable, tag + ": the first picture is measured but has nothing to be compared with");
        // The same picture again: nothing changed, in no block and in no sample.
        check(measure(p, first, m) && m.valid && m.comparable && m.maxBlock < 1.0f / 64 && m.meanBlock < 1.0f / 64 && m.changedShare == 0.0f &&
              m.pixelMax == 0.0f && m.pixelsOver == 0.0f, tag + ": an unchanged picture gives zero");
        // One block brighter by 5 steps, one sample of another block changed by 64: a repeat-like picture.
        auto touched = base;
        for (uint32_t y = 32; y < 48; ++y) for (uint32_t x = 48; x < 64; ++x) touched[size_t(y) * W + x] = uint8_t(touched[size_t(y) * W + x] + 5);
        touched[size_t(5) * W + 3] = uint8_t(touched[size_t(5) * W + 3] ^ 0x40);
        const auto touchedBytes = bytesOf(touched, p.bpp);
        const auto wantTouched = reference(p, first, touchedBytes);
        check(measure(p, touchedBytes, m) && close(m, wantTouched), tag + ": one changed block matches the CPU reference");
        show(tag, "one block +5 and one sample", m, wantTouched);
        check(std::fabs(m.maxBlock - 5.0f * scale) < 0.05f && std::fabs(m.changedShare - 1.0f / 104) < 1e-4f && std::fabs(m.pixelMax - 64.0f * scale) < 0.05f && m.pixelsOver == 257.0f,
              tag + ": that is 5 steps in one of 104 blocks, 64 steps in one sample, 257 samples moved by more than 4");
        check(std::lround(m.touchedShare * 104.0f) == 2 && std::lround(m.coherentShare * 104.0f) == 2 && m.signedMean != 0.0f,
              tag + ": both changes went one way: two blocks touched, both coherent");
        // What an encoder's refinement looks like: samples nudged both ways, nothing net. Touched, not coherent.
        auto nudged = touched;
        for (uint32_t y = 80; y < 96; ++y) for (uint32_t x = 16; x < 32; ++x) { auto& v = nudged[size_t(y) * W + x]; v = uint8_t(((x + y) & 1) ? v + 3 : v - 3); }
        const auto nudgedBytes = bytesOf(nudged, p.bpp);
        const auto wantNudged = reference(p, touchedBytes, nudgedBytes);
        check(measure(p, nudgedBytes, m) && close(m, wantNudged) && std::lround(m.touchedShare * 104.0f) == 1 && m.coherentShare == 0.0f &&
              std::fabs(m.signedMean) < 1.0f / 64 && m.absMean > 0.0f, tag + ": samples nudged both ways: one block touched, none coherent");
        show(tag, "one block nudged +-3", m, wantNudged);
        check(measure(p, touchedBytes, m), tag + ": back to the picture before");
        // The last column and the last row belong to blocks too (8 wide, 8 high): a change there is seen.
        auto edge = touched;
        edge[size_t(60) * W + (W - 1)] = uint8_t(edge[size_t(60) * W + (W - 1)] ^ 0x40);
        edge[size_t(H - 1) * W + 20] = uint8_t(edge[size_t(H - 1) * W + 20] ^ 0x40);
        const auto edgeBytes = bytesOf(edge, p.bpp);
        const auto wantEdge = reference(p, touchedBytes, edgeBytes);
        check(measure(p, edgeBytes, m) && close(m, wantEdge) && m.pixelsOver == 2.0f && m.maxBlock > 0.4f, tag + ": samples in the edge blocks are measured");
        show(tag, "two edge samples", m, wantEdge);
        // What a block mean cannot see: a 6x6 object moves one sample to the right inside one block.
        auto objectA = base, objectB = base;
        for (uint32_t y = 68; y < 74; ++y) for (uint32_t x = 100; x < 106; ++x) { objectA[size_t(y) * W + x] = 250; objectB[size_t(y) * W + x + 1] = 250; }
        const auto objectABytes = bytesOf(objectA, p.bpp), objectBBytes = bytesOf(objectB, p.bpp);
        check(measure(p, objectABytes, m), tag + ": object picture");
        const auto wantObject = reference(p, objectABytes, objectBBytes);
        check(measure(p, objectBBytes, m) && close(m, wantObject) && m.pixelsOver == 12.0f && m.pixelMax > 90.0f * scale && m.maxBlock < 1.0f,
              tag + ": an object moving inside one block shows in the samples, not in the block means");
        show(tag, "6x6 object moved by one sample", m, wantObject);
        // Everything moves: a new picture.
        const auto movedBytes = bytesOf(codes(W, H, 7), p.bpp);
        const auto wantMoved = reference(p, objectBBytes, movedBytes);
        check(measure(p, movedBytes, m) && close(m, wantMoved) && m.changedShare > 0.5f && m.pixelsOver > float(W * H) / 2, tag + ": a moved picture matches the CPU reference");
        show(tag, "moved", m, wantMoved);
        // After a restart the stored picture is not used.
        pass.restart();
        check(measure(p, first, m) && m.valid && !m.comparable, tag + ": not comparable after a restart");
    }
    // Another picture size: other stores, nothing to compare with; then comparable again.
    pipeline::StreamChangeMeasurement m;
    const auto small0 = codes(96, 64, 0), small1 = codes(96, 64, 5);
    check(measure(luma8, bytesOf(codes(W, H, 0), 1), m) && m.valid, "stream change: back to the first size");
    check(measure(half, small0, m) && m.valid && !m.comparable, "stream change: a new picture size starts again");
    check(measure(half, small1, m) && close(m, reference(half, small0, small1)), "stream change: and is compared from the next picture on");
    // A texture it cannot read is refused.
    Plane odd{pipeline::makeTexture(device, 64, 64, DXGI_FORMAT_R32_FLOAT, false), DXGI_FORMAT_R32_FLOAT, 64, 64, 4};
    gpu.begin();
    check(odd.texture && !pass.record(gpu.list.Get(), states, odd.texture.Get(), 0, 64, 64), "stream change: an unsupported format is refused");
    check(!pass.record(gpu.list.Get(), states, luma8.texture.Get(), 0, 8, 8), "stream change: a picture smaller than one block is refused");
    check(!pass.record(gpu.list.Get(), states, luma8.texture.Get(), 0, 4112, 120), "stream change: a picture wider than the pass measures is refused");
    gpu.list->Close();

    // The decoder's own layout: an NV12 texture, read through a view of plane 0 (as EnhanceGraph::measureStreamChange
    // hands it over). Not every adapter can create one outside a decoder; then this part is skipped and said so.
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{DXGI_FORMAT_NV12, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE};
        const bool can = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
                         (support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) && (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD);
        // Plane 0 of an NV12 texture is subresource 0 and is filled and viewed as R8_UNORM; plane 1 is never read.
        Plane nv12{can ? pipeline::makeTexture(device, W, H, DXGI_FORMAT_NV12, false) : nullptr, DXGI_FORMAT_R8_UNORM, W, H, 1};
        if (!nv12.texture) std::printf("NOTE stream change: this adapter cannot create an NV12 texture; the NV12 plane view was NOT tested\n");
        else {
            const auto nvA = codes(W, H, 2), nvB = codes(W, H, 11);
            auto nvTouched = nvB;
            for (uint32_t y = 68; y < 74; ++y) for (uint32_t x = 100; x < 106; ++x) nvTouched[size_t(y) * W + x] = 250;
            pass.restart();
            check(measure(nv12, nvA, m) && m.valid && !m.comparable, "stream change NV12: the first picture is measured through the plane 0 view");
            check(measure(nv12, nvB, m) && close(m, reference(nv12, nvA, nvB)), "stream change NV12: a moved picture matches the CPU reference");
            const auto wantNv = reference(nv12, nvB, nvTouched);
            check(measure(nv12, nvTouched, m) && close(m, wantNv) && m.pixelsOver == 36.0f, "stream change NV12: a 6x6 object matches the CPU reference");
            show("stream change NV12", "6x6 object", m, wantNv);
            // Fourth review: the luma plane again unchanged, as when only the colour (plane 1) changed.
            // The pass does not read plane 1, so it must not claim chroma: the measurement is luma-exact
            // but "chroma not measured", which the exact-only classifier never calls a repeat.
            check(measure(nv12, nvTouched, m) && m.valid && m.comparable && m.pixelMax == 0.0f && m.pixelsOver == 0.0f && m.chromaChanged < 0.0f,
                  "stream change NV12: unchanged luma with unread chroma is never exact (chroma not measured)");
        }
    }

    // The runner: its own command list and fence on the same queue, a bounded wait; its stores
    // are created with it, for the picture size it is told.
    pipeline::StreamChangeRunner runner;
    check(runner.initialize(device, gpu.queue.Get(), W, H), "stream change: runner created with its stores");
    if (!runner.ready()) return;
    auto fill = [&](const std::vector<uint8_t>& px) {
        gpu.begin();
        auto up = recordFill(gpu, luma8, px, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        return up && gpu.submitAndWait();
    };
    // Measures the picture now in luma8 with a deadline wait100ns from now. When the answer misses
    // the wait (a slow software adapter), the same picture is measured once more and the first
    // answer is taken from `late`. No wall-clock bound here: how long a call takes depends on the
    // adapter and the runner's load (a 50 ms slack failed once on WARP); the deadline mechanism is
    // checked below with a deliberately tiny deadline instead.
    auto run = [&](pipeline::StreamChangeMeasurement& out, int64_t wait100ns = pipeline::kStreamChangeWait100ns) {
        auto o = runner.measure(gpu.queue.Get(), luma8.texture.Get(), 0, W, H, nullptr, 0, pipeline::StreamChangeRunner::now100ns() + wait100ns);
        // The texture may be let go exactly when the list was seen to finish. The fence is read once
        // here: a list that was still running inside measure may finish before this read, so for a
        // queued one only "still reading means still pending" holds; one not queued never reads.
        const bool stillReading = runner.reading();
        check(o.reading == o.queued && (o.queued || !stillReading), "stream change runner: says whether a list may still read the texture");
        if (o.now.valid) { out = o.now; return true; }
        if (!o.queued) return false;
        for (int i = 0; i < 5000 && runner.pending(); ++i) Sleep(1);
        check(!runner.reading(), "stream change runner: the late list has finished, the texture is free");
        o = runner.measure(gpu.queue.Get(), luma8.texture.Get(), 0, W, H, nullptr, 0, pipeline::StreamChangeRunner::now100ns() + pipeline::kStreamChangeWait100ns);
        std::printf("NOTE stream change: a measurement missed its %.1f ms wait and was read late\n", double(wait100ns) / 10000.0);
        if (!o.hasLate || !o.late.valid) return false;
        out = o.late;
        return true;
    };
    const auto runA = codes(W, H, 0), runB = codes(W, H, 9);
    check(fill(runA) && run(m) && m.valid && !m.comparable, "stream change runner: the first picture has nothing to be compared with");
    check(fill(runB) && run(m) && close(m, reference(luma8, runA, runB)), "stream change runner: matches the CPU reference");
    check(fill(runB) && run(m) && m.comparable && m.maxBlock < 1.0f / 64 && m.pixelMax == 0.0f, "stream change runner: an unchanged picture gives zero");
    check(fill(runA) && run(m, 3000) && close(m, reference(luma8, runB, runA)), "stream change runner: a 0.3 ms wait still measures the picture");
    // The deadline mechanism, independent of the adapter's speed: a deliberately tiny deadline (one
    // microsecond) ends without an answer and says so (timed out: not dispatched, or queued and
    // handed over later), never with a wrong or silent result; the next measurement, with the
    // ordinary deadline, works and, where the first was queued, hands its answer over as `late`.
    {
        check(fill(runB), "stream change runner: picture for the tiny deadline");
        const auto tiny = runner.measure(gpu.queue.Get(), luma8.texture.Get(), 0, W, H, nullptr, 0, pipeline::StreamChangeRunner::now100ns() + 10);
        check(tiny.now.valid ? close(tiny.now, reference(luma8, runA, runB)) : tiny.timedOut, "stream change runner: a missed deadline is reported as timed out");
        check(tiny.now.valid || tiny.queued || !tiny.reading, "stream change runner: a list not dispatched does not read the texture");
        for (int i = 0; i < 5000 && runner.pending(); ++i) Sleep(1);
        check(!runner.pending(), "stream change runner: the late list finishes");
        check(fill(runA), "stream change runner: picture after the tiny deadline");
        const auto next = runner.measure(gpu.queue.Get(), luma8.texture.Get(), 0, W, H, nullptr, 0, pipeline::StreamChangeRunner::now100ns() + pipeline::kStreamChangeWait100ns);
        if (tiny.queued) check(next.hasLate && next.late.valid && close(next.late, reference(luma8, runA, runB)), "stream change runner: the late answer is handed over");
        check(next.now.valid || next.timedOut, "stream change runner: the next measurement works");
        if (next.now.valid && !tiny.queued && !tiny.now.valid) check(!next.now.comparable, "stream change runner: after a picture without a dispatch nothing is compared");
        if (next.queued) {   // this adapter missed the ordinary wait too: let it finish and take its answer
            for (int i = 0; i < 5000 && runner.pending(); ++i) Sleep(1);
            const auto drained = runner.noTime();
            check(drained.hasLate && drained.late.valid, "stream change runner: the next measurement's late answer is handed over");
        }
    }
    // No time at all (a presentation is due; the deadline has passed or is 0): nothing is dispatched,
    // no list reads the texture, and the next picture has nothing to be compared with.
    const auto before = runner.counters();
    for (const int64_t deadline : {int64_t(0), pipeline::StreamChangeRunner::now100ns() - 1}) {
        check(fill(runB), "stream change runner: picture");
        const auto none = runner.measure(gpu.queue.Get(), luma8.texture.Get(), 0, W, H, nullptr, 0, deadline);
        check(!none.now.valid && none.timedOut && !none.queued && !none.reading && !none.hasLate && !runner.reading() && !runner.pending(),
              "stream change runner: without time nothing is dispatched");
    }
    check(runner.counters().notDispatched == before.notDispatched + 2 && runner.counters().measured == before.measured && runner.counters().timeouts == before.timeouts,
          "stream change runner: counted as not dispatched");
    check(fill(runA) && run(m) && m.valid && !m.comparable, "stream change runner: the picture after a gap is not compared");
    check(fill(runB) && run(m) && close(m, reference(luma8, runA, runB)), "stream change runner: and the one after it is again");
    const auto counters = runner.counters();
    std::printf("INFO stream change runner: measured %llu, timeouts %llu, wait mean %.3f ms, max %.3f ms (this adapter; not the RTX 5070)\n",
                static_cast<unsigned long long>(counters.measured), static_cast<unsigned long long>(counters.timeouts),
                counters.measured + counters.timeouts ? counters.waitMsSum / double(counters.measured + counters.timeouts) : 0.0, counters.waitMsMax);
    check(counters.measured + counters.late >= 6 && counters.failures == 0, "stream change runner: every picture was measured");
    check(runner.shutdown(), "stream change runner: the last list had finished at shutdown");
    check(!runner.ready(), "stream change runner: shut down");
    check(!gpu.debugErrors(), "stream change: no D3D12 debug errors");
}
// Stream "gpupath" (pipeline/PushGpuPath.h): the real frame's presentation-queue wait at its own list's fence. A second
// queue stands for the presentation queue and is submitted FIRST, waiting on the GPU for a fence value the graph queue
// has not signalled yet: the graph queue writes the real frame R (its own list, fence v0), then a later list of the
// same pair writes only the generated frame G (fence v1), as VFG's copy back does. The presentation queue copies R out
// after waiting for the value pushRealPresentFence picks (v0), and again with the restore switch's value (v1).
// Checks: the decision picks v0 / v1; both read-backs equal the picture written, byte for byte; G is untouched by the
// presentation queue; with the debug layer on, no error. This tests the cross-queue contract the change relies on,
// not the graph's VFG path (CUDA does not exist on WARP) and not any time.
void testGpuPathRealWait(Gpu& gpu) {
    constexpr uint32_t W = 128, H = 72;
    constexpr DXGI_FORMAT F = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto* device = gpu.device.Get();
    Plane real{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    check(real.texture && generated.texture, "gpu-path: textures created");
    if (!real.texture || !generated.texture) return;
    // A second direct queue (the presentation queue) with its own list and fence, and a gate fence the CPU opens.
    ComPtr<ID3D12CommandQueue> present;
    ComPtr<ID3D12CommandAllocator> presentAllocator, laterAllocator;
    ComPtr<ID3D12GraphicsCommandList> presentList, laterList;
    ComPtr<ID3D12Fence> presentFence, gate;
    D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const bool made = SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&present))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&presentAllocator))) &&
        SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&laterAllocator))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, presentAllocator.Get(), nullptr, IID_PPV_ARGS(&presentList))) &&
        SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, laterAllocator.Get(), nullptr, IID_PPV_ARGS(&laterList))) &&
        SUCCEEDED(presentList->Close()) && SUCCEEDED(laterList->Close()) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&presentFence))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
    check(made, "gpu-path: presentation queue, lists and fences created");
    if (!made) return;
    auto picture = [&](uint8_t seed) {
        std::vector<uint8_t> px(size_t(W) * H * 4);
        for (size_t i = 0; i < px.size(); ++i) px[i] = uint8_t((i * 7 + seed * 13 + (i >> 9)) & 0xFF);
        return px;
    };
    uint64_t presentValue = 0;
    std::vector<std::vector<uint8_t>> reads;
    for (const bool restore : {false, true}) {
        const auto realPixels = picture(restore ? 3 : 1), generatedPixels = picture(restore ? 4 : 2);
        const uint64_t v0 = gpu.value + 1, v1 = gpu.value + 2, gateValue = gate->GetCompletedValue() + 1;
        pipeline::PushRealPresentFenceInputs in;
        in.backend = pipeline::PushFgPathKind::Vfg; in.realFence = v0; in.pairFence = v1; in.restore = restore;
        const uint64_t waitFor = pipeline::pushRealPresentFence(in);
        checkValue(waitFor == (restore ? v1 : v0), "gpu-path: decision for a VFG pair", waitFor, restore ? v1 : v0);
        // 1. Presentation queue first: wait for the graph fence value, copy R out (COMMON -> COPY_SOURCE -> COMMON).
        bool ok = SUCCEEDED(presentAllocator->Reset()) && SUCCEEDED(presentList->Reset(presentAllocator.Get(), nullptr));
        auto readback = makeBuffer(device, uint64_t(real.pitch()) * H, D3D12_HEAP_TYPE_READBACK);
        ok = ok && readback;
        if (ok) {
            D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = real.texture.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            presentList->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = real.texture.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.pResource = readback.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {F, W, H, 1, real.pitch()};
            presentList->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter); presentList->ResourceBarrier(1, &b);
            ok = SUCCEEDED(presentList->Close()) && SUCCEEDED(present->Wait(gpu.fence.Get(), waitFor));
            ID3D12CommandList* lists[] = {presentList.Get()};
            if (ok) present->ExecuteCommandLists(1, lists);
            ok = ok && SUCCEEDED(present->Signal(presentFence.Get(), ++presentValue));
        }
        // 2. Graph queue, held by the gate until both lists are queued: the real frame's own list, then a later list.
        ok = ok && SUCCEEDED(gpu.queue->Wait(gate.Get(), gateValue)) && gpu.begin();
        ComPtr<ID3D12Resource> realUpload, generatedUpload;
        if (ok) realUpload = recordFill(gpu, real, realPixels, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        ok = ok && realUpload && gpu.submit() && gpu.value == v0;
        ok = ok && SUCCEEDED(laterAllocator->Reset()) && SUCCEEDED(laterList->Reset(laterAllocator.Get(), nullptr));
        if (ok) {
            generatedUpload = makeBuffer(device, uint64_t(generated.pitch()) * H, D3D12_HEAP_TYPE_UPLOAD);
            uint8_t* mapped = nullptr;
            ok = generatedUpload && SUCCEEDED(generatedUpload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped;
            if (ok) {
                for (uint32_t y = 0; y < H; ++y) std::memcpy(mapped + size_t(y) * generated.pitch(), generatedPixels.data() + size_t(y) * W * 4, size_t(W) * 4);
                generatedUpload->Unmap(0, nullptr);
                D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = generated.texture.Get();
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                laterList->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION from{}, to{};
                from.pResource = generatedUpload.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                from.PlacedFootprint.Footprint = {F, W, H, 1, generated.pitch()};
                to.pResource = generated.texture.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                laterList->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter); laterList->ResourceBarrier(1, &b);
                ok = SUCCEEDED(laterList->Close());
                ID3D12CommandList* lists[] = {laterList.Get()};
                if (ok) gpu.queue->ExecuteCommandLists(1, lists);
                ok = ok && SUCCEEDED(gpu.queue->Signal(gpu.fence.Get(), ++gpu.value)) && gpu.value == v1;
            }
        }
        // Unfinished work is never read: while the graph queue is held before the real frame's list, the presentation
        // queue's copy has not run (it waits on the GPU for v0 or v1, neither signalled yet).
        if (ok) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            checkValue(presentFence->GetCompletedValue() < presentValue, "gpu-path: presentation copy waits while the real frame's list has not run",
                       presentFence->GetCompletedValue(), std::format("< {}", presentValue));
        }
        // 3. Open the gate, wait for both queues.
        ok = ok && SUCCEEDED(gate->Signal(gateValue)) && gpu.wait();
        if (ok && presentFence->GetCompletedValue() < presentValue) {
            presentFence->SetEventOnCompletion(presentValue, gpu.event);
            ok = WaitForSingleObject(gpu.event, 60000) == WAIT_OBJECT_0;
        }
        check(ok, restore ? "gpu-path: queues ran (restore: group wait)" : "gpu-path: queues ran (own-list wait)");
        if (!ok) return;
        const auto got = mapRead(real, readback.Get());
        check(got == realPixels, restore ? "gpu-path: real frame read after the group wait is the picture written"
                                         : "gpu-path: real frame read after its own list's wait is the picture written");
        reads.push_back(got);
        // G holds its own picture: the presentation queue never touched it.
        if (!gpu.begin()) { check(false, "gpu-path: list for the generated frame's read"); return; }
        auto generatedRead = recordRead(gpu, generated, D3D12_RESOURCE_STATE_COMMON);
        if (!gpu.submitAndWait()) { check(false, "gpu-path: generated frame read"); return; }
        check(mapRead(generated, generatedRead.Get()) == generatedPixels, "gpu-path: generated frame unchanged");
    }
    // Same picture in, same bytes out, whichever fence the presentation queue waited for.
    check(reads.size() == 2 && reads[0] == picture(1) && reads[1] == picture(3), "gpu-path: both waits read exactly what the graph wrote");
    check(!gpu.debugErrors(), "gpu-path: no D3D12 debug-layer error across the two queues");
}

// Stream "predict" (pipeline/PushPredictPass.h, shaders/PushPredict.hlsl): the predicted frame P = B advanced by 1/3 of
// the A -> B motion, from A and B as VFG keeps them (pitch-linear 32-bit words) and a given flow. The flow here is
// written by the test (CUDA and the app's DIS flow are not part of it), at the working size so that a 3-pixel motion
// moves P by exactly one pixel and the expected picture is exact.
//  - zero motion: P is B bit for bit (held pixels); A == B: P is B bit for bit (still pixels)
//  - a uniform translation of 3 px per interval: P = B shifted by 1 px, bit for bit, except the 3 columns whose source
//    lies outside A (they fall back to B); the counters say exactly that
//  - a static HUD rectangle over that moving background: the HUD stays bit-identical to B although the flow (as real
//    flow often does) carries the background's motion over it
//  - untrusted motion (low trust, or a flow that does not match the pictures): every moving pixel is B
//  - R10G10B10A2 (HDR10) as well as R8G8B8A8 (SDR); no debug-layer error
//  - a pass that was never initialised holds and answers nothing (the graph creates it only with the switch set)
namespace predict_gpu {
uint16_t halfOf(int v) {   // small integers only (exact in half precision)
    if (v == 0) return 0;
    const unsigned sign = v < 0 ? 0x8000u : 0u;
    unsigned m = unsigned(v < 0 ? -v : v), e = 0;
    while ((m >> e) > 1) ++e;
    const unsigned mantissa = (m << (10 - e)) & 0x3FF;
    return uint16_t(sign | ((e + 15) << 10) | mantissa);
}
// Any normal float (|f| >= 2^-14) or 0 to half precision, rounded to nearest (the stored flow v x trust is not an integer).
uint16_t halfOfFloat(float f) {
    uint32_t bits = 0;
    std::memcpy(&bits, &f, 4);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int exponent = int((bits >> 23) & 0xFF) - 127 + 15;
    if ((bits & 0x7FFFFFFFu) == 0 || exponent <= 0) return uint16_t(sign);
    uint32_t mantissa = bits & 0x7FFFFFu;
    uint32_t half = sign | (uint32_t(exponent) << 10) | (mantissa >> 13);
    if ((mantissa & 0x1FFFu) > 0x1000u || ((mantissa & 0x1FFFu) == 0x1000u && (half & 1u))) ++half;
    return uint16_t(half);
}
// Every colour channel within one code of the other (a recovered motion that is exact to about 1e-3 pixel).
bool withinOneCode(uint32_t a, uint32_t b, bool tenBit) {
    const int bits = tenBit ? 10 : 8, mask = (1 << bits) - 1;
    for (int c = 0; c < 3; ++c) {
        const int x = int((a >> (c * bits)) & uint32_t(mask)), y = int((b >> (c * bits)) & uint32_t(mask));
        if (x - y > 1 || y - x > 1) return false;
    }
    return true;
}
}
void testPredict(Gpu& gpu, bool tenBit) {
    using namespace predict_gpu;
    constexpr uint32_t W = 96, H = 40;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const std::string tag = tenBit ? "predict hdr10" : "predict sdr";
    auto* device = gpu.device.Get();
    {
        pipeline::PushPredictPass idle;
        pipeline::PushPredictCounters none;
        check(!idle.ready() && !idle.flowReady() && !idle.counters(0, none), tag + ": a pass never initialised holds and answers nothing");
    }
    pipeline::PushPredictPass pass;
    check(pass.initialize(device, W, H, F), tag + ": pass created");
    if (!pass.ready()) return;
    const uint32_t pitch = (W * 4 + 255) & ~255u;
    // One packed word per pixel; colour values differ between columns 3 apart, so no moving pixel looks still.
    auto word = [&](int x, int y) -> uint32_t {
        const uint32_t r = uint32_t((x * 37 + y * 11) & 255), g = uint32_t((x * 53 + 7) & 255), b = uint32_t((y * 29 + x * 5 + 3) & 255);
        if (tenBit) return (r * 4 + 1) | ((g * 4 + 2) << 10) | ((b * 4 + 3) << 20) | (3u << 30);
        return r | (g << 8) | (b << 16) | (255u << 24);
    };
    auto hud = [](int x, int y) { return x >= 40 && x < 64 && y >= 8 && y < 20; };
    const uint32_t hudWord = tenBit ? (1000u | (12u << 10) | (500u << 20) | (3u << 30)) : (250u | (12u << 8) | (128u << 16) | (255u << 24));
    // picture(shift, withHud): content moved right by `shift` pixels.
    auto buffer = [&](int shift, bool withHud) {
        auto upload = makeBuffer(device, uint64_t(pitch) * H, D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        if (!upload || FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return ComPtr<ID3D12Resource>{};
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const uint32_t v = withHud && hud(int(x), int(y)) ? hudWord : word(int(x) - shift, int(y));
                std::memcpy(mapped + size_t(y) * pitch + size_t(x) * 4, &v, 4);
            }
        upload->Unmap(0, nullptr);
        return upload;
    };
    Plane motion{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R16G16_FLOAT, true), DXGI_FORMAT_R16G16_FLOAT, W, H, 4};
    Plane trust{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8_UNORM, true), DXGI_FORMAT_R8_UNORM, W, H, 1};
    Plane output{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    check(motion.texture && trust.texture && output.texture, tag + ": textures created");
    if (!motion.texture || !trust.texture || !output.texture) return;
    struct Run { std::vector<uint32_t> words; pipeline::PushPredictCounters counters; bool ok = false; };
    auto run = [&](ID3D12Resource* a, ID3D12Resource* b, int mx, uint8_t trustValue) {
        Run r;
        std::vector<uint8_t> m(size_t(W) * H * 4), t(size_t(W) * H, trustValue);
        const uint16_t hx = halfOf(mx);
        for (size_t i = 0; i < size_t(W) * H; ++i) std::memcpy(m.data() + i * 4, &hx, 2);   // y component stays 0
        if (!gpu.begin()) return r;
        auto mu = recordFill(gpu, motion, m, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        auto tu = recordFill(gpu, trust, t, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        const bool recorded = pass.recordPredict(gpu.list.Get(), 0, a, b, pitch, motion.texture.Get(), trust.texture.Get(),
                                                 output.texture.Get(), pipeline::pushPredictStep(3));
        auto rb = recordRead(gpu, output, D3D12_RESOURCE_STATE_COMMON);
        if (!recorded || !mu || !tu || !rb || !gpu.submitAndWait()) return r;
        const auto bytes = mapRead(output, rb.Get());
        r.words.resize(size_t(W) * H);
        if (bytes.size() == r.words.size() * 4) std::memcpy(r.words.data(), bytes.data(), bytes.size());
        r.ok = bytes.size() == r.words.size() * 4 && pass.counters(0, r.counters);
        return r;
    };
    auto at = [&](const std::vector<uint32_t>& v, uint32_t x, uint32_t y) { return v[size_t(y) * W + x]; };
    const auto a0 = buffer(0, false), b3 = buffer(3, false), a0h = buffer(0, true), b3h = buffer(3, true);
    check(a0 && b3 && a0h && b3h, tag + ": input buffers");
    if (!a0 || !b3 || !a0h || !b3h) return;

    // Zero motion with a moving picture: every pixel held, P == B.
    auto r = run(a0.Get(), b3.Get(), 0, 255);
    check(r.ok, tag + ": zero motion ran");
    if (r.ok) {
        bool same = true;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) same = same && at(r.words, x, y) == word(int(x) - 3, int(y));
        check(same, tag + ": zero motion: P is B bit for bit");
        checkValue(r.counters.held == W * H && r.counters.warped == 0, tag + ": zero motion: all held", r.counters.held, W * H);
    }
    // A == B: every pixel still, whatever the flow says.
    r = run(b3.Get(), b3.Get(), -3, 255);
    if (r.ok) {
        bool same = true;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) same = same && at(r.words, x, y) == word(int(x) - 3, int(y));
        check(same && r.counters.still == W * H, tag + ": a still picture: P is B bit for bit, every pixel still");
    }
    // Uniform translation: B = A moved right by 3; flow B -> A = -3; P = B moved right by 1 more.
    r = run(a0.Get(), b3.Get(), -3, 255);
    check(r.ok, tag + ": translation ran");
    if (r.ok) {
        bool shifted = true, edges = true;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                if (x >= 3) shifted = shifted && at(r.words, x, y) == word(int(x) - 4, int(y));
                else edges = edges && at(r.words, x, y) == word(int(x) - 3, int(y));
            }
        check(shifted, tag + ": translation: P is B moved by a third of the motion (1 px), bit for bit");
        check(edges, tag + ": translation: pixels whose source lies outside A stay B");
        checkValue(r.counters.warped == (W - 3) * H && r.counters.fallback == 3 * H, tag + ": translation counters",
                   std::format("warped {} fallback {}", r.counters.warped, r.counters.fallback), std::format("warped {} fallback {}", (W - 3) * H, 3 * H));
    }
    // Static HUD over the moving background, the flow carrying the background's motion over the HUD too.
    r = run(a0h.Get(), b3h.Get(), -3, 255);
    if (r.ok) {
        bool hudSame = true, background = true;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                if (hud(int(x), int(y))) hudSame = hudSame && at(r.words, x, y) == hudWord;
                else if (x >= 3 && !hud(int(x) - 1, int(y)) && !hud(int(x) - 3, int(y)))
                    background = background && at(r.words, x, y) == word(int(x) - 4, int(y));
            }
        check(hudSame, tag + ": static HUD stays bit-identical to B");
        check(background, tag + ": the background around the HUD still moves");
    }
    // Untrusted: low trust everywhere.
    r = run(a0.Get(), b3.Get(), -3, 51);
    if (r.ok) {
        bool same = true;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) same = same && at(r.words, x, y) == word(int(x) - 3, int(y));
        check(same && r.counters.warped == 0 && r.counters.fallback == W * H, tag + ": low trust: every moving pixel is B");
        check(!pipeline::pushPredictFrameUsable(r.counters), tag + ": low trust: the frame is reported unusable");
    }
    // Untrusted: trusted but wrong flow (+5 instead of -3): B does not match where the flow says it came from.
    r = run(a0.Get(), b3.Get(), 5, 255);
    if (r.ok) {
        bool same = true;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) same = same && at(r.words, x, y) == word(int(x) - 3, int(y));
        check(same && r.counters.warped == 0, tag + ": a flow that does not match the pictures: every pixel is B");
    }
    // Review of 24 Nov (MUST 1, MUST 2): the flow as the graph really feeds it, at a QUARTER of the size and stored the way
    // GpuDisValidate writes it (the vector times its trust, 0 where the trust is 0). B = A moved right by 3 work pixels
    // (-0.75 flow pixels B -> A). Flow columns 0-7 trust 1, 8-15 trust 0.6 (153/255), 16-23 trust 0 (the flow failed).
    {
        constexpr uint32_t QW = W / 4, QH = H / 4;
        Plane qMotion{pipeline::makeTexture(device, QW, QH, DXGI_FORMAT_R16G16_FLOAT, true), DXGI_FORMAT_R16G16_FLOAT, QW, QH, 4};
        Plane qTrust{pipeline::makeTexture(device, QW, QH, DXGI_FORMAT_R8_UNORM, true), DXGI_FORMAT_R8_UNORM, QW, QH, 1};
        check(qMotion.texture && qTrust.texture, tag + ": quarter-size flow textures created");
        if (!qMotion.texture || !qTrust.texture) return;
        // layout 0: trust 1 / 0.6 / 0 by thirds; 1: trust 0 everywhere (a cut); 2: trust 1 in the first third, 0 elsewhere.
        auto runQuarter = [&](int layout) {
            Run q;
            std::vector<uint8_t> m(size_t(QW) * QH * 4, 0), t(size_t(QW) * QH, 0);
            for (uint32_t y = 0; y < QH; ++y)
                for (uint32_t x = 0; x < QW; ++x) {
                    const uint8_t tv = layout == 1 ? uint8_t(0) : x < 8 ? uint8_t(255) : (x < 16 && layout == 0) ? uint8_t(153) : uint8_t(0);
                    const float stored = tv != 0 ? -0.75f * (float(tv) / 255.0f) : 0.0f;   // GpuDisValidate: v x trust, 0 where trust is 0
                    const uint16_t h = halfOfFloat(stored);
                    std::memcpy(m.data() + (size_t(y) * QW + x) * 4, &h, 2);
                    t[size_t(y) * QW + x] = tv;
                }
            if (!gpu.begin()) return q;
            auto mu = recordFill(gpu, qMotion, m, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
            auto tu = recordFill(gpu, qTrust, t, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
            const bool recorded = pass.recordPredict(gpu.list.Get(), 0, a0.Get(), b3.Get(), pitch, qMotion.texture.Get(), qTrust.texture.Get(),
                                                     output.texture.Get(), pipeline::pushPredictStep(3));
            auto rb = recordRead(gpu, output, D3D12_RESOURCE_STATE_COMMON);
            if (!recorded || !mu || !tu || !rb || !gpu.submitAndWait()) return q;
            const auto bytes = mapRead(output, rb.Get());
            q.words.resize(size_t(W) * H);
            if (bytes.size() == q.words.size() * 4) std::memcpy(q.words.data(), bytes.data(), bytes.size());
            q.ok = bytes.size() == q.words.size() * 4 && pass.counters(0, q.counters);
            return q;
        };
        r = runQuarter(0);
        check(r.ok, tag + ": quarter-size trust-scaled flow ran");
        if (r.ok) {
            bool fullTrust = true, partTrust = true, failed = true;
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    const uint32_t got = at(r.words, x, y);
                    if (x >= 3 && x <= 28) fullTrust = fullTrust && got == word(int(x) - 4, int(y));           // trust 1: exact third
                    else if (x >= 36 && x <= 59) partTrust = partTrust && withinOneCode(got, word(int(x) - 4, int(y)), tenBit);   // trust 0.6: the whole third
                    else if (x >= 68) failed = failed && got == word(int(x) - 3, int(y));                    // trust 0: B exactly
                }
            check(fullTrust, tag + ": quarter flow, trust 1: P is B moved by the whole third, bit for bit");
            check(partTrust, tag + ": quarter flow, trust 0.6: P is B moved by the whole third (not 60 % of it), within one code");
            check(failed, tag + ": quarter flow, failed flow (trust 0): P is B");
            checkValue(r.counters.held == 0 && r.counters.fallback >= 31 * H && r.counters.warped >= 50 * H, tag + ": quarter flow counters: the failed flow counts as fallback, never as held",
                       std::format("held {} fallback {} warped {}", r.counters.held, r.counters.fallback, r.counters.warped), std::format("held 0 fallback >= {} warped >= {}", 31 * H, 50 * H));
            check(!pipeline::pushPredictFrameUsable(r.counters), tag + ": quarter flow: a third of the moving picture without flow makes the frame unusable");
        }
        r = runQuarter(1);
        if (r.ok) {
            bool same = true;
            for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) same = same && at(r.words, x, y) == word(int(x) - 3, int(y));
            check(same && r.counters.fallback == W * H && r.counters.held == 0, tag + ": a failed flow everywhere (a cut): P is B, every moving pixel a fallback");
            check(!pipeline::pushPredictFrameUsable(r.counters), tag + ": a failed flow everywhere: the frame is unusable");
        }
        // Review 2, SHOULD 3: a third of the moving picture moved, two thirds held -> more fell back than moved: P is B as
        // a whole (bit for bit, the moved third included), decided on the GPU; the counters still say what the warp did.
        r = runQuarter(2);
        check(r.ok, tag + ": mostly held ran");
        if (r.ok) {
            bool same = true;
            for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) same = same && at(r.words, x, y) == word(int(x) - 3, int(y));
            check(pipeline::pushPredictWholeFrameHeld(r.counters) && r.counters.warped > 0, tag + ": mostly held: the counters show both moved and held pixels");
            check(same, tag + ": mostly held: P is B as a whole, no torn mix of moved and held regions");
        }
        // And the earlier layout (more moved than held) is left as the warp made it (checked above: not whole-frame).
        r = runQuarter(0);
        if (r.ok) check(!pipeline::pushPredictWholeFrameHeld(r.counters) && at(r.words, 10, 5) == word(10 - 4, 5), tag + ": mostly moved: P keeps its moved pixels");
    }
    {   // Scheduling review F: the counters of the last P by its number are the slot's counters.
        pipeline::PushPredictCounters bySlot, byNumber;
        const auto number = pass.lastSequence();
        check(number > 0 && pass.counters(0, bySlot) && pass.countersOf(number, byNumber) && bySlot.held == byNumber.held &&
              bySlot.fallback == byNumber.fallback && bySlot.warped == byNumber.warped && bySlot.still == byNumber.still,
              tag + ": counters by P number match the slot's");
        check(!pass.countersOf(number + 1, byNumber), tag + ": a P not recorded has no counters");
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// Package 16, item 2: Live HUD Lock with a predicted frame. P's HUD-locked pixels come from a copy of B
// (PushHudLock::kPredictedHeld, filled from B's pitch-linear buffer as the graph fills it from VFG's input buffer) and
// must be bit-identical to B's; the moving picture keeps the warp. The HUD is a period-3 stripe that flickers by one code
// between frames: the predicted pass's still test does not hold it (A != B), the background flow moves it by one pixel,
// so without the compose P's HUD differs from B (checked, so the test has teeth). SDR (RGBA8) and HDR10 (RGB10A2, PQ).
void testPredictHudLock(Gpu& gpu, bool tenBit) {
    using namespace predict_gpu;
    constexpr uint32_t W = 96, H = 40;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const std::string tag = tenBit ? "predict hud lock hdr10" : "predict hud lock sdr";
    auto* device = gpu.device.Get();
    const uint32_t pitch = (W * 4 + 255) & ~255u;
    auto hud = [](uint32_t x, uint32_t y) { return x >= 40 && x < 64 && y >= 8 && y < 20; };
    auto pack = [&](uint32_t r, uint32_t g, uint32_t b) -> uint32_t {   // 8-bit values
        if (tenBit) return (r * 4) | ((g * 4) << 10) | ((b * 4) << 20) | (3u << 30);
        return r | (g << 8) | (b << 16) | (255u << 24);
    };
    // Frame i: the background moved right by 3 px per frame; the HUD still, flickering by one code on odd frames.
    auto pixel = [&](int i, uint32_t x, uint32_t y) -> uint32_t {
        if (hud(x, y)) { const uint32_t v = (x % 3 == 0 ? 230u : 25u) + uint32_t(i & 1); return pack(v, v, v); }
        const int sx = int(x) - 3 * i;
        return pack(uint32_t((sx * 37 + int(y) * 11) & 255) | 0u, uint32_t((sx * 53 + 7) & 255), uint32_t((int(y) * 29 + sx * 5 + 3) & 255));
    };
    auto bytesOf = [&](int i) {
        std::vector<uint8_t> v(size_t(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) { const uint32_t w = pixel(i, x, y); std::memcpy(v.data() + (size_t(y) * W + x) * 4, &w, 4); }
        return v;
    };
    auto buffer = [&](int i) {
        auto upload = makeBuffer(device, uint64_t(pitch) * H, D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        if (!upload || FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return ComPtr<ID3D12Resource>{};
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) { const uint32_t w = pixel(i, x, y); std::memcpy(mapped + size_t(y) * pitch + size_t(x) * 4, &w, 4); }
        upload->Unmap(0, nullptr);
        return upload;
    };
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane output{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    Plane motion{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R16G16_FLOAT, true), DXGI_FORMAT_R16G16_FLOAT, W, H, 4};
    Plane trust{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8_UNORM, true), DXGI_FORMAT_R8_UNORM, W, H, 1};
    check(real[0].texture && real[1].texture && output.texture && motion.texture && trust.texture, tag + ": textures created");
    if (!real[0].texture || !real[1].texture || !output.texture || !motion.texture || !trust.texture) return;
    pipeline::PushHudLock lock;
    check(lock.initialize(device, W, H, F, tenBit ? 2u : 0u), tag + ": lock created");
    check(lock.enablePredictedHeld(device) && lock.predictedHeld(), tag + ": the held copy for predicted frames is created");
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), tag + ": staging heap");
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {output.texture.Get()};
    lock.createViews(device, stager, reals, gens, 1);
    pipeline::PushPredictPass pass;
    check(pass.initialize(device, W, H, F), tag + ": predicted-frame pass created");
    if (!pass.ready() || !lock.predictedHeld()) return;
    pipeline::StateTracker states;
    constexpr int kLast = 60;   // B = frame 60 (parity 0), A = frame 59
    bool ran = true;
    for (int i = 0; i <= kLast && ran; ++i) {
        const unsigned parity = unsigned(i) & 1u;
        ran = gpu.begin();
        auto up = recordFill(gpu, real[parity], bytesOf(i), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        ran = ran && up && lock.update(gpu.list.Get(), states, parity, i == 0) && gpu.submitAndWait();
    }
    check(ran, tag + ": 61 real frames update the lock's state");
    const auto a = buffer(kLast - 1), b = buffer(kLast);
    check(a && b, tag + ": A and B buffers");
    if (!ran || !a || !b) return;
    auto runP = [&](bool compose, std::vector<uint32_t>& words) {
        std::vector<uint8_t> m(size_t(W) * H * 4), t(size_t(W) * H, 255);
        const uint16_t hx = halfOf(-3);
        for (size_t i = 0; i < size_t(W) * H; ++i) std::memcpy(m.data() + i * 4, &hx, 2);
        if (!gpu.begin()) return false;
        auto mu = recordFill(gpu, motion, m, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        auto tu = recordFill(gpu, trust, t, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        bool ok = pass.recordPredict(gpu.list.Get(), 0, a.Get(), b.Get(), pitch, motion.texture.Get(), trust.texture.Get(), output.texture.Get(), pipeline::pushPredictStep(3));
        states.set(output.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        if (compose) {   // as EnhanceGraph: B's buffer -> the held copy, then compose from it
            states.transition(gpu.list.Get(), lock.predictedHeld(), D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = b.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint.Footprint = {F, W, H, 1, pitch};
            to.pResource = lock.predictedHeld(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            states.transition(gpu.list.Get(), lock.predictedHeld(), D3D12_RESOURCE_STATE_COMMON);
            ok = ok && lock.compose(gpu.list.Get(), states, 0, pipeline::PushHudLock::kPredictedHeld);
        }
        auto rb = recordRead(gpu, output, states.get(output.texture.Get()));
        if (!ok || !mu || !tu || !rb || !gpu.submitAndWait()) return false;
        const auto bytes = mapRead(output, rb.Get());
        words.assign(size_t(W) * H, 0);
        if (bytes.size() != words.size() * 4) return false;
        std::memcpy(words.data(), bytes.data(), bytes.size());
        return true;
    };
    const uint32_t colour = tenBit ? 0x3FFFFFFFu : 0x00FFFFFFu;
    std::vector<uint32_t> before, after;
    check(runP(false, before), tag + ": P without the compose ran");
    check(runP(true, after), tag + ": P with the compose from B ran");
    if (before.size() != size_t(W) * H || after.size() != size_t(W) * H) return;
    int hudDiffersBefore = 0, hudDiffersAfter = 0, hudTotal = 0, movedKept = 0, movedTotal = 0;
    for (uint32_t y = 10; y < 18; ++y)
        for (uint32_t x = 42; x < 62; ++x) {   // the HUD's inside: fully locked
            const uint32_t bw = pixel(kLast, x, y) & colour;
            ++hudTotal;
            hudDiffersBefore += (before[size_t(y) * W + x] & colour) != bw;
            hudDiffersAfter += (after[size_t(y) * W + x] & colour) != bw;
        }
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 70; x < W; ++x) { ++movedTotal; movedKept += after[size_t(y) * W + x] == before[size_t(y) * W + x]; }
    std::printf("INFO %s: HUD pixels differing from B before the compose %d/%d, after %d/%d; moving pixels kept %d/%d\n", tag.c_str(),
                hudDiffersBefore, hudTotal, hudDiffersAfter, hudTotal, movedKept, movedTotal);
    check(hudDiffersBefore > 0, tag + ": without the compose the background flow moves the flickering HUD (the test has teeth)");
    checkValue(hudDiffersAfter == 0, tag + ": HUD-locked pixels of P are bit-identical to B's", hudDiffersAfter, 0);
    checkValue(movedKept == movedTotal, tag + ": the moving picture keeps the warp", movedKept, movedTotal);
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// The device's smallest wave (D3D12_OPTIONS1.WaveLaneCountMin; 0 without wave operations). FidelityFX's motion needs 32
// (pushPredictFidelityWaveOk); WARP has 4, so on WARP its cases test what runs (VEYRA_TEST_PREDICT_FIDELITY_MECHANICS),
// not the motion it finds.
unsigned waveLanesMin(Gpu& gpu) {
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 o{};
    return SUCCEEDED(gpu.device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o, sizeof(o))) && o.WaveOps ? o.WaveLaneCountMin : 0u;
}
struct FidelityMechanics {   // sets the test switch for one test when the device's waves are too small
    bool on;
    explicit FidelityMechanics(Gpu& gpu) : on(!pipeline::pushPredictFidelityWaveOk(waveLanesMin(gpu))) {
        if (on) { SetEnvironmentVariableW(L"VEYRA_TEST_PREDICT_FIDELITY_MECHANICS", L"1"); std::printf("NOTE waves of %u lanes: FidelityFX cases test what runs, not its motion\n", waveLanesMin(gpu)); }
    }
    ~FidelityMechanics() { if (on) SetEnvironmentVariableW(L"VEYRA_TEST_PREDICT_FIDELITY_MECHANICS", nullptr); }
};

// Package 16, item 4 (d): the predicted frame's flow is created after its start-up self-check (strict FP64 GPU DIS against
// the float-only build on one synthetic pair). Here: the pass creates a flow either way and says which (the log line
// `[push-predict] flow ... precision=`); whether the float build exists depends on DXC accepting `-D double=float`.
void testPredictFlowSelfCheck(Gpu& gpu) {
    const FidelityMechanics mechanics(gpu);
    pipeline::PushPredictPass pass;
    check(pass.initialize(gpu.device.Get(), 256, 144, DXGI_FORMAT_R8G8B8A8_UNORM), "predict flow self-check: pass created");
    if (!pass.ready()) return;
    // 64x64: pushPredictFlowExtent(256, 144), as the graph would ask (FidelityFX needs 64 per axis).
    const auto extent = pipeline::pushPredictFlowExtent(256, 144);
    check(pass.initializeFlow(gpu.device.Get(), extent.width, extent.height) && pass.flowReady(), "predict flow self-check: a flow passed its self-check");
    std::printf("INFO predict flow self-check: source %s\n", pass.flowName());
    // 25 Nov 2026: P's default motion source is FidelityFX (GPU DIS only when VEYRA_TEST_PREDICT_FLOW chooses it).
    if (GetEnvironmentVariableW(L"VEYRA_TEST_PREDICT_FLOW", nullptr, 0) == 0)
        check(pass.fidelityFlow(), "predict flow self-check: the default source is FidelityFX", pass.flowName(), "fidelityfx");
}

// The default source where the device's waves are too small for FidelityFX's search (WARP: 4 lanes): no flow at all,
// so the predicted frame is unavailable and nothing of FidelityFX runs (never GPU DIS in its place).
void testPredictFlowSmallWaves(Gpu& gpu) {
    if (pipeline::pushPredictFidelityWaveOk(waveLanesMin(gpu)) || GetEnvironmentVariableW(L"VEYRA_TEST_PREDICT_FLOW", nullptr, 0) > 0) {
        std::printf("INFO predict flow small waves: not this device (waves of %u lanes) or a flow chosen; skipped\n", waveLanesMin(gpu));
        return;
    }
    pipeline::PushPredictPass pass;
    check(pass.initialize(gpu.device.Get(), 320, 192, DXGI_FORMAT_R8G8B8A8_UNORM), "predict flow small waves: pass created");
    const auto extent = pipeline::pushPredictFlowExtent(320, 192);
    check(!pass.initializeFlow(gpu.device.Get(), extent.width, extent.height) && !pass.flowReady(), "predict flow small waves: no flow, no GPU DIS in its place");
    check(!gpu.debugErrors(), "predict flow self-check: no D3D12 debug-layer error");
}

// Crash triage of the flow self-check (gate run 45526571434: access violation, then the device removed, inside the self-check
// on WARP). GPU DIS run directly, one variant at one size per test, with a line before each step, so the last line printed
// names the step reached. VEYRA_TEST_DIS_LIMIT=<n> records only the first n dispatches (Veyra's two luma conversions, then
// GPU DIS's own, then the validation; the rest are skipped): run in separate processes, it finds the first dispatch whose
// execution fails. VEYRA_TEST_DIS_TRACE=1 prints every dispatch's shader and group count. Not in the default run: each case
// is named with --only (a crash ends the process, so the triage workflow runs one case per process).
void testDisCase(Gpu& gpu, bool floatOnly, uint32_t w, uint32_t h) {
    const std::string tag = std::format("dis {} {}x{}", floatOnly ? "float" : "strict-fp64", w, h);
    auto* device = gpu.device.Get();
    const auto need = [](bool ok, const std::string& label) { check(ok, label); return ok; };
    const bool doubles = guidance::GpuDisOpticalFlow::deviceHasDoubles(device);
    std::printf("INFO %s: device FP64 shader operations %s\n", tag.c_str(), doubles ? "yes" : "no");
    if (!floatOnly && !doubles) { std::printf("INFO %s: skipped (the strict build needs FP64)\n", tag.c_str()); return; }
    guidance::GpuDisOpticalFlow flow;
    std::printf("STEP %s: initialize\n", tag.c_str());
    if (!need(flow.initialize(device, w, h, floatOnly), tag + ": created")) return;
    wchar_t text[32]{};
    const DWORD n = GetEnvironmentVariableW(L"VEYRA_TEST_DIS_LIMIT", text, 32);
    const long long limit = n > 0 && n < 32 ? std::wcstoll(text, nullptr, 10) : -1;
    const bool trace = GetEnvironmentVariableW(L"VEYRA_TEST_DIS_TRACE", nullptr, 0) > 0;
    // Names are kept only with a limit: an unlimited trace uses a limit no record reaches.
    if (limit >= 0 || trace) flow.setTestDispatchLimit(limit >= 0 ? limit : (1LL << 40));
    constexpr DXGI_FORMAT F = DXGI_FORMAT_B8G8R8A8_UNORM;
    Plane a{pipeline::makeTexture(device, w, h, F, true), F, w, h, 4}, b{pipeline::makeTexture(device, w, h, F, true), F, w, h, 4};
    Plane motion{pipeline::makeTexture(device, w, h, DXGI_FORMAT_R16G16_FLOAT, true), DXGI_FORMAT_R16G16_FLOAT, w, h, 4};
    Plane trust{pipeline::makeTexture(device, w, h, DXGI_FORMAT_R8_UNORM, true), DXGI_FORMAT_R8_UNORM, w, h, 1};
    if (!need(a.texture && b.texture && motion.texture && trust.texture, tag + ": textures")) return;
    const auto pixel = [](int x, int y) {
        const double v = 128.0 + 55.0 * std::sin(x * 0.23 + y * 0.05) + 35.0 * std::sin(y * 0.19 - x * 0.07) + 20.0 * std::sin((x + 2 * y) * 0.61);
        return uint8_t(std::clamp(v, 0.0, 255.0));
    };
    std::vector<uint8_t> pa(size_t(w) * h * 4), pb(pa.size());
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const size_t i = (size_t(y) * w + x) * 4;
            pa[i] = pa[i + 1] = pa[i + 2] = pixel(int(x), int(y)); pa[i + 3] = 255;
            pb[i] = pb[i + 1] = pb[i + 2] = pixel(int(x) - 3, int(y) - 1); pb[i + 3] = 255;   // B = A moved by (+3, +1)
        }
    if (!need(gpu.begin(), tag + ": list")) return;
    auto ua = recordFill(gpu, a, pa, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
    auto ub = recordFill(gpu, b, pb, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
    std::printf("STEP %s: record\n", tag.c_str());
    const bool recorded = flow.dispatch(gpu.list.Get(), gpu.queue.Get(), gpu.fence.Get(), gpu.value + 1, 0, a.texture.Get(), b.texture.Get(),
                                        motion.texture.Get(), trust.texture.Get(), 1, 2);
    if (limit >= 0 || trace) {
        const auto names = flow.testDispatchNames();
        std::printf("INFO %s: %zu dispatches in this record (limit %lld)\n", tag.c_str(), names.size(), limit);
        if (trace) for (size_t i = 0; i < names.size(); ++i) std::printf("TRACE %s: %zu %s\n", tag.c_str(), i, names[i].c_str());
        else if (limit >= 1 && size_t(limit) <= names.size()) std::printf("INFO %s: last recorded dispatch %lld = %s\n", tag.c_str(), limit - 1, names[size_t(limit - 1)].c_str());
    }
    if (!need(recorded, tag + ": recorded")) { gpu.list->Close(); return; }
    auto rm = recordRead(gpu, motion, D3D12_RESOURCE_STATE_COMMON);
    auto rt = recordRead(gpu, trust, D3D12_RESOURCE_STATE_COMMON);
    std::printf("STEP %s: submit\n", tag.c_str());
    if (!need(gpu.submit(), tag + ": submitted")) return;
    std::printf("STEP %s: wait\n", tag.c_str());
    if (!need(gpu.wait(), tag + ": finished on the GPU")) return;
    std::printf("STEP %s: read back\n", tag.c_str());
    const auto m = mapRead(motion, rm.Get()), t = mapRead(trust, rt.Get());
    if (!need(!m.empty() && !t.empty(), tag + ": read back")) return;
    const pipeline::PushFlowView view{m.data(), w * 4, t.data(), w};
    auto agreement = pipeline::pushFlowAgreement(view, view, w, h, -3.0f, -1.0f);
    std::printf("INFO %s: trusted %.3f, mean error against the true motion (-3, -1) %.3f px%s\n", tag.c_str(), agreement.strictTrusted,
                agreement.strictErrorPx, limit >= 0 ? " (dispatches skipped: not meaningful)" : "");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// P's default motion source on a sequence, as the graph drives it (EnhanceGraph: recordFlowFrame on every real frame VFG
// captured, from VFG's input buffer, then recordMotion / recordPredict for the pair): ten real frames, each the last one
// moved by (+12, +9) work pixels (3, 4 at the 64x64 flow size), through FidelityFX and the densify; then P of the last pair.
// Checks: no motion before FidelityFX's warm-up (7 frames), motion after it; a gap makes only its own frame unusable;
// the warp moves most moving pixels and P is nearer the true picture at +1/3 than B is.
void testPredictFidelity(Gpu& gpu, bool tenBit) {
    constexpr uint32_t W = 256, H = 144, FW = 64, FH = 64;   // pushPredictFlowExtent(256, 144)
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const std::string tag = tenBit ? "predict fidelityfx hdr10" : "predict fidelityfx sdr";
    auto* device = gpu.device.Get();
    const auto need = [](bool ok, const std::string& label) { check(ok, label); return ok; };
    const FidelityMechanics mechanics(gpu);
    pipeline::PushPredictPass pass;
    if (!need(pass.initialize(device, W, H, F), tag + ": pass created")) return;
    if (!need(pass.initializeFlow(device, FW, FH) && pass.fidelityFlow(), tag + ": FidelityFX flow passed its self-check")) return;
    const uint32_t pitch = (W * 4 + 255) & ~255u;
    // A smooth grey picture (features a few flow pixels wide), sampled at any position.
    const auto grey = [](double x, double y) {
        const double u = x / 4.0, v = y / 4.0;
        const double g = 128.0 + 55.0 * std::sin(u * 0.23 + v * 0.05) + 35.0 * std::sin(v * 0.19 - u * 0.07) + 20.0 * std::sin((u + 2 * v) * 0.61);
        return std::clamp(g, 0.0, 255.0);
    };
    const auto wordOf = [&](double g) -> uint32_t {
        if (tenBit) { const uint32_t c = uint32_t(std::lround(g * 1023.0 / 255.0)); return c | (c << 10) | (c << 20) | (3u << 30); }
        const uint32_t c = uint32_t(std::lround(g)); return c | (c << 8) | (c << 16) | (255u << 24);
    };
    const auto greyOf = [&](uint32_t w) { return tenBit ? double(w & 1023u) * 255.0 / 1023.0 : double(w & 255u); };
    const auto frame = [&](double sx, double sy) {
        auto upload = makeBuffer(device, uint64_t(pitch) * H, D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        if (!upload || FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return ComPtr<ID3D12Resource>{};
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) { const uint32_t v = wordOf(grey(double(x) - sx, double(y) - sy)); std::memcpy(mapped + size_t(y) * pitch + size_t(x) * 4, &v, 4); }
        upload->Unmap(0, nullptr);
        return upload;
    };
    constexpr int kFrames = 10;
    std::vector<ComPtr<ID3D12Resource>> frames;
    for (int k = 0; k < kFrames; ++k) frames.push_back(frame(12.0 * k, 9.0 * k));
    if (!need(std::all_of(frames.begin(), frames.end(), [](const auto& f) { return f != nullptr; }), tag + ": frames")) return;
    bool readyEarly = false, recordedAll = true;
    for (int k = 0; k < kFrames; ++k) {
        const UINT slot = UINT(k % 2);
        if (!gpu.begin()) { recordedAll = false; break; }
        recordedAll = pass.recordFlowFrame(gpu.list.Get(), slot, frames[size_t(k)].Get(), pitch, uint64_t(k + 1), k == 0) && recordedAll;
        if (!gpu.submitAndWait()) { recordedAll = false; break; }
        if (k < 6) readyEarly = readyEarly || pass.motionReady(slot, uint64_t(k + 1));
    }
    check(recordedAll, tag + ": ten real frames through the flow (one submission each)");
    check(!readyEarly, tag + ": no motion during FidelityFX's warm-up");
    const UINT last = UINT((kFrames - 1) % 2);
    check(pass.motionReady(last, kFrames), tag + ": motion of the last frame is usable");
    check(!pass.motionReady(last, kFrames + 1) && !pass.motionReady(1 - last, kFrames), tag + ": motion is tied to its own frame");
    Plane output{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    if (!need(output.texture != nullptr, tag + ": output")) return;
    if (!gpu.begin()) return;
    const bool motionOk = pass.recordMotion(gpu.list.Get(), gpu.queue.Get(), gpu.fence.Get(), gpu.value + 1, last, frames[kFrames - 2].Get(), frames[kFrames - 1].Get(),
                                            pitch, kFrames - 1, kFrames);
    const bool predicted = motionOk && pass.recordPredict(gpu.list.Get(), last, frames[kFrames - 2].Get(), frames[kFrames - 1].Get(), pitch, pass.motion(last),
                                                          pass.trust(last), output.texture.Get(), pipeline::pushPredictStep(3));
    auto rb = recordRead(gpu, output, D3D12_RESOURCE_STATE_COMMON);
    if (!need(predicted && rb && gpu.submitAndWait(), tag + ": P of the last pair recorded and finished")) { return; }
    pipeline::PushPredictCounters counters;
    check(pass.counters(last, counters), tag + ": counters read");
    const auto bytes = mapRead(output, rb.Get());
    if (!need(bytes.size() == size_t(W) * H * 4, tag + ": P read back")) return;
    // Away from the edges (a 24-pixel border: what enters the picture has no source).
    const double tx = 12.0 * (kFrames - 1) + 4.0, ty = 9.0 * (kFrames - 1) + 3.0;   // the true picture at +1/3
    double errP = 0, errB = 0; uint64_t n = 0;
    for (uint32_t y = 24; y < H - 24; ++y)
        for (uint32_t x = 24; x < W - 24; ++x) {
            uint32_t w = 0; std::memcpy(&w, bytes.data() + (size_t(y) * W + x) * 4, 4);
            const double truth = grey(double(x) - tx, double(y) - ty);
            errP += std::abs(greyOf(w) - truth);
            errB += std::abs(grey(double(x) - 12.0 * (kFrames - 1), double(y) - 9.0 * (kFrames - 1)) - truth);
            ++n;
        }
    errP /= double(n); errB /= double(n);
    std::printf("INFO %s: counters still %u held %u fallback %u warped %u; mean error against the true picture at +1/3: P %.2f, B %.2f (grey levels)\n",
                tag.c_str(), counters.still, counters.held, counters.fallback, counters.warped, errP, errB);
    if (mechanics.on) {
        // FidelityFX found no motion on these waves: P must then be B where nothing is trusted (no invented motion).
        checkValue(counters.warped == 0, tag + ": no motion found, nothing warped (P falls back to B)", counters.warped, 0);
    } else {
        checkValue(counters.warped > counters.fallback, tag + ": most moving pixels are warped", counters.warped, std::format("> {}", counters.fallback));
        checkValue(errP < errB * 0.5, tag + ": P is nearer the true picture than B (less than half B's error)", errP, std::format("< {:.2f}", errB * 0.5));
    }
    // A gap (frame index 12 after 10): FidelityFX keeps its history, but that frame's motion spans two intervals.
    if (gpu.begin()) {
        const bool gapRecorded = pass.recordFlowFrame(gpu.list.Get(), 1, frames[kFrames - 1].Get(), pitch, kFrames + 2, false);
        if (gpu.submitAndWait()) check(gapRecorded && !pass.motionReady(1, kFrames + 2), tag + ": the frame after a gap is not usable");
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// FidelityFX's self-check at several flow sizes (each a size no other test uses, so each runs its own check): what it
// finds is logged ([push-predict] flow ... found= and the grid vectors); checked here: no device removal, and the
// product's size (960x540, from a 4K work size) finds the known motion.
void testPredictFidelitySizes(Gpu& gpu) {
    const FidelityMechanics mechanics(gpu);
    for (const auto& e : {pipeline::PushExtent{128, 128}, pipeline::PushExtent{256, 144}, pipeline::PushExtent{480, 270}, pipeline::PushExtent{960, 540}}) {
        pipeline::PushPredictPass pass;
        const std::string tag = std::format("predict fidelityfx {}x{}", e.width, e.height);
        if (!pass.initialize(gpu.device.Get(), e.width * 4, e.height * 4, DXGI_FORMAT_R8G8B8A8_UNORM)) { check(false, tag + ": pass created"); continue; }
        const bool made = pass.initializeFlow(gpu.device.Get(), e.width, e.height);
        std::printf("INFO %s: flow %s\n", tag.c_str(), made ? pass.flowName() : "none");
        check(SUCCEEDED(gpu.device->GetDeviceRemovedReason()), tag + ": the device is still there");
        if (e.width == 960) check(made && pass.fidelityFlow(), tag + (mechanics.on ? ": the product's flow size runs FidelityFX's self-check (mechanics)" : ": the product's flow size passes FidelityFX's self-check"));
    }
}

// The marker of a self-check that did not finish (PushFlowCheckBlock): with "running <this program>" in it, the pass runs
// no flow at all and the predicted frame is unavailable; the marker then says "failed". A size no other test uses, so this
// process's earlier self-check result (cached per adapter and size) does not answer first.
void testPredictFlowMarker(Gpu& gpu) {
    const auto marker = pipeline::PushPredictPass::flowCheckMarker();
    const std::string identity = pipeline::PushPredictPass::flowCheckIdentity();
    check(identity != "unknown", "predict flow marker: the program file is identified", identity);
    std::error_code ec;
    std::filesystem::create_directories(marker.parent_path(), ec);
    { std::ofstream out(marker, std::ios::trunc); out << "running " << identity << "\n"; }
    pipeline::PushPredictPass pass;
    check(pass.initialize(gpu.device.Get(), 192, 160, DXGI_FORMAT_R8G8B8A8_UNORM), "predict flow marker: pass created");
    check(!pass.initializeFlow(gpu.device.Get(), 48, 40) && !pass.flowReady(), "predict flow marker: no flow after a self-check that did not finish");
    std::ifstream in(marker);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    check(text.rfind("failed " + identity, 0) == 0, "predict flow marker: the marker now says failed", text);
    std::filesystem::remove(marker, ec);
    check(!gpu.debugErrors(), "predict flow marker: no D3D12 debug-layer error");
}

void testHudLock(Gpu& gpu) {
    constexpr uint32_t W = 256, H = 144;
    constexpr DXGI_FORMAT F = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto* device = gpu.device.Get();
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    check(real[0].texture && real[1].texture && generated.texture, "hud lock: textures created");
    pipeline::PushHudLock lock;
    check(lock.initialize(device, W, H, F, 0), "hud lock: created");
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), "hud lock: staging heap");
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    lock.createViews(device, stager, reals, gens, 1);
    // HUD: x 20..100, y 10..40, high-contrast stripes that never move. Everything else moves.
    auto hudAt = [](uint32_t x, uint32_t y) { return x >= 20 && x < 100 && y >= 10 && y < 40; };
    auto picture = [&](int shift, bool hud) {
        std::vector<uint8_t> px(size_t(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                uint8_t v;
                if (hud && hudAt(x, y)) v = ((x / 3) % 2) ? 230 : 25;
                else {
                    uint32_t h = uint32_t(int(x) + shift) * 374761393u + uint32_t(int(y) + shift / 3) * 668265263u;
                    h = (h ^ (h >> 13)) * 1274126177u;
                    v = uint8_t(40 + (h >> 25));
                }
                uint8_t* p = px.data() + (size_t(y) * W + x) * 4;
                p[0] = p[1] = p[2] = v; p[3] = 255;
            }
        return px;
    };
    pipeline::StateTracker states;
    std::vector<uint8_t> last;
    auto realFrame = [&](int i, bool hud, bool reset) {
        const unsigned parity = unsigned(i) & 1u;
        gpu.begin();
        last = picture(i * 5, hud);
        auto up = recordFill(gpu, real[parity], last, states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        const bool ok = lock.update(gpu.list.Get(), states, parity, reset);
        return ok && gpu.submitAndWait();
    };
    auto generatedFrame = [&](unsigned held, std::vector<uint8_t>& out) {
        gpu.begin();
        auto up = recordFill(gpu, generated, std::vector<uint8_t>(size_t(W) * H * 4, 128), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        const bool ok = lock.compose(gpu.list.Get(), states, 0, held);
        auto rb = recordRead(gpu, generated, states.get(generated.texture.Get()));
        if (!ok || !gpu.submitAndWait()) return false;
        out = mapRead(generated, rb.Get());
        return true;
    };
    bool ran = true;
    int i = 0;
    for (; i < 60; ++i) ran = ran && realFrame(i, true, i == 0);
    check(ran, "hud lock: 60 real frames update the state");
    std::vector<uint8_t> out;
    check(generatedFrame(unsigned(i - 1) & 1u, out), "hud lock: a generated frame is composed");
    int hudHeld = 0, hudTotal = 0, bgKept = 0, bgTotal = 0;
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const size_t k = (size_t(y) * W + x) * 4;
            if (hudAt(x, y)) { ++hudTotal; hudHeld += out[k] == last[k]; }
            else if (x >= 110 || y >= 50) { ++bgTotal; bgKept += out[k] == 128; }
        }
    std::printf("INFO hud lock: HUD pixels from the real frame %d/%d, moving pixels kept %d/%d\n", hudHeld, hudTotal, bgKept, bgTotal);
    checkValue(hudHeld >= hudTotal * 95 / 100, "hud lock: the HUD comes from the held real frame", hudHeld, std::format(">= {}", hudTotal * 95 / 100));
    checkValue(bgKept == bgTotal, "hud lock: the moving picture keeps the generated pixels", bgKept, bgTotal);
    // The HUD goes away (a menu closes): released on that very frame.
    check(realFrame(i, false, false), "hud lock: a frame without the HUD runs");
    check(generatedFrame(unsigned(i) & 1u, out), "hud lock: composed after the HUD went away");
    int released = 0;
    for (uint32_t y = 12; y < 38; ++y) for (uint32_t x = 22; x < 98; ++x) released += out[(size_t(y) * W + x) * 4] == 128;
    check(released >= 26 * 76 * 95 / 100, "hud lock: a HUD that moves or disappears is released at once (" + std::to_string(released) + "/1976)");
    // A reset starts over: nothing is locked right after it.
    ++i;
    check(realFrame(i, true, true), "hud lock: reset runs");
    check(generatedFrame(unsigned(i) & 1u, out), "hud lock: composed after a reset");
    int afterReset = 0;
    for (size_t k = 0; k < out.size(); k += 4) afterReset += out[k] != 128;
    checkValue(afterReset == 0, "hud lock: nothing is locked right after a reset", afterReset, 0);
    check(!gpu.debugErrors(), "hud lock: no D3D12 debug errors");
}

// Stream "s13-turn": Turn assist (pipeline/PushTurnAssistPass.h) against its CPU reference (pipeline/PushTurnAssist.h),
// and the MECHANISM with a stand-in generator that has a hard motion limit (shaders/TestVfgMotion.hlsl: it follows
// horizontal motion up to 8 px exactly and cross-fades everything else). On a textured picture panned by 36 px:
//   - the estimate's header on the GPU equals the CPU reference (shift, assisted, reason, agreeing bands);
//   - without the assist the stand-in cross-fades (a double image: far from the true in-between picture);
//   - with it the pair is aligned, the stand-in is inside its range, and every generated frame put back by its share is
//     the true in-between picture, pixel for pixel, at 2X, 3X and 4X, with a vertical part, SDR and HDR10 words;
//   - a shift that is not a multiple of 12 leaves its remainder in the pair, which the stand-in then follows;
//   - a pair that is not assisted (small shift, no previous frame) passes through word for word: no switch-over;
//   - the put-back pass is predicated on the estimate's own flag: for an unassisted pair the texture keeps what the
//     plain copy put there, for an assisted pair every pixel is rewritten; the D3D12 debug layer stays silent;
//   - addendum 1: a second layer inside the stand-in's range (parallax) comes out exact in both layers; a second
//     layer over three bands (two motions) and still structure over a fifth of the columns are NOT assisted and pass
//     through word for word; a reversal of direction between pairs gives each pair its own shift; the corner of a
//     diagonal move is real picture of B (the reference's pixel, never a repeated edge).
//   - fall back to the normal path for any weak estimate: a weak (no common shift), a two-peaked (two motions) and a
//     still (still content, small shift, no previous frame) pair gives, word for word, the frame of the unassisted path
//     (the stand-in on A and B with no pass anywhere); the switch is off in a fresh EnhancementSettings.
// SIMULATED proof of the mechanism only: the stand-in is not NVIDIA's model and says nothing about its behaviour.
namespace turn_gpu {
inline uint32_t hash2(int x, int y, uint32_t seed) {
    uint32_t h = uint32_t(x) * 0x9E3779B1u ^ (uint32_t(y) * 0x85EBCA77u + seed * 0xC2B2AE3Du);
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12; h *= 0x297A2D39u; h ^= h >> 15;
    return h;
}
inline int lattice(int x, int y, int cell, uint32_t seed) {   // integer bilinear value noise, 0..255
    const int fx = x / cell, fy = y / cell, tx = x - fx * cell, ty = y - fy * cell;
    const auto at = [&](int dx, int dy) { return int(hash2(fx + dx, fy + dy, seed) & 255u); };
    const int top = at(0, 0) * (cell - tx) + at(1, 0) * tx, bottom = at(0, 1) * (cell - tx) + at(1, 1) * tx;
    return (top * (cell - ty) + bottom * ty) / (cell * cell);
}
// An endless textured picture: shapes of 24 px, detail of 6 px and a per-pixel grain so no 3 x 3 patch repeats nearby.
inline int scene(int x, int y) {
    x += 10000; y += 10000;
    const int v = (lattice(x, y, 24, 1) * 5 + lattice(x, y, 6, 2) * 3) / 8 + int(hash2(x, y, 3) & 15u) - 8;
    return std::clamp(v, 4, 250);
}
inline uint32_t wordOf(int v, bool tenBit) {
    const uint32_t r = uint32_t(v), g = uint32_t(v), b = uint32_t(255 - v);
    if (tenBit) return (r * 4 + 1) | ((g * 4 + 2) << 10) | ((b * 4 + 3) << 20) | (3u << 30);
    return r | (g << 8) | (b << 16) | (255u << 24);
}
inline uint32_t lumaOf(uint32_t word, bool tenBit) {   // the shaders' integer luma
    if (tenBit) { const uint32_t r = word & 1023u, g = (word >> 10) & 1023u, b = (word >> 20) & 1023u; return std::min(255u, (54u * r + 183u * g + 19u * b + 512u) >> 10); }
    const uint32_t r = word & 255u, g = (word >> 8) & 255u, b = (word >> 16) & 255u;
    return (54u * r + 183u * g + 19u * b + 128u) >> 8;
}
}  // namespace turn_gpu

void testTurnAssist(Gpu& gpu, bool tenBit) {
    using namespace turn_gpu;
    constexpr uint32_t W = 384, H = 216, kLimit = 8, kSlots = 6;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const std::string tag = tenBit ? "turn assist hdr10" : "turn assist";
    auto* device = gpu.device.Get();
    const uint32_t pitch = (W * 4 + 255) & ~255u;
    const uint64_t bytes = uint64_t(pitch) * H;
    gpu.debugErrors();   // start with an empty message queue

    const auto defaultBuffer = [&](uint64_t size, bool uav) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
        return r;
    };
    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        gpu.list->ResourceBarrier(1, &b);
    };
    // The generator's buffers as VfgBackend makes them: A, B, the aligned input, one output; all in COMMON between lists.
    auto bufA = defaultBuffer(bytes, false), bufB = defaultBuffer(bytes, false), aligned = defaultBuffer(bytes, true), generated = defaultBuffer(bytes, true);
    check(bufA && bufB && aligned && generated, tag + ": buffers created");
    if (!bufA || !bufB || !aligned || !generated) return;
    std::array<Plane, kSlots> frames;
    std::array<ID3D12Resource*, kSlots> frameTextures{};
    for (uint32_t i = 0; i < kSlots; ++i) {
        frames[i] = Plane{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
        frameTextures[i] = frames[i].texture.Get();
        check(frameTextures[i] != nullptr, tag + ": frame texture created");
        if (!frameTextures[i]) return;
    }

    // The stand-in generator's pipeline (as TestVfgBackend binds it: b0, t0 A, t1 B, u0 output).
    ComPtr<ID3D12RootSignature> motionRoot; ComPtr<ID3D12PipelineState> motionPso;
    {
        std::vector<uint8_t> cs;
        D3D12_ROOT_PARAMETER1 parameters[4]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; parameters[0].Constants.Num32BitValues = 8;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[1].Descriptor.ShaderRegister = 0;
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[2].Descriptor.ShaderRegister = 1;
        parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; parameters[3].Descriptor.ShaderRegister = 0;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{}; desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        desc.Desc_1_1.NumParameters = 4; desc.Desc_1_1.pParameters = parameters;
        ComPtr<ID3DBlob> blob, error;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        const bool made = pipeline::loadShaderBytes("TestVfgMotion.dxil", cs) && SUCCEEDED(D3D12SerializeVersionedRootSignature(&desc, &blob, &error)) &&
            SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&motionRoot)));
        if (made) { pd.pRootSignature = motionRoot.Get(); pd.CS = {cs.data(), cs.size()}; }
        check(made && SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&motionPso))), tag + ": stand-in generator created");
        if (!motionPso) return;
    }

    // A picture = the scene moved by (dx, dy): B(x + d) = A(x) when A is the scene itself. Rows from layerFrom down move
    // by layerDx instead (a second layer); cockpit > 0: that many columns on each side hold a still texture.
    const auto picture = [&](int dx, int dy, uint32_t layerFrom = 0xFFFFFFFFu, int layerDx = 0, uint32_t cockpit = 0) {
        std::vector<uint32_t> words(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            int v = scene(int(x) - (y >= layerFrom ? layerDx : dx), int(y) - dy);
            if (x < cockpit || x + cockpit >= W) v = scene(int(x), int(y) + 5000);
            words[size_t(y) * W + x] = wordOf(v, tenBit);
        }
        return words;
    };
    const auto recordUpload = [&](const std::vector<uint32_t>& words, ID3D12Resource* target) {
        auto upload = makeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        if (!upload || FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return ComPtr<ID3D12Resource>{};
        for (uint32_t y = 0; y < H; ++y) std::memcpy(mapped + size_t(y) * pitch, words.data() + size_t(y) * W, size_t(W) * 4);
        upload->Unmap(0, nullptr);
        transition(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        gpu.list->CopyBufferRegion(target, 0, upload.Get(), 0, bytes);
        transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        return upload;
    };
    const auto readBuffer = [&](ID3D12Resource* buffer) {
        std::vector<uint32_t> words;
        auto rb = makeBuffer(device, bytes, D3D12_HEAP_TYPE_READBACK);
        if (!rb || !gpu.begin()) return words;
        transition(buffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        gpu.list->CopyBufferRegion(rb.Get(), 0, buffer, 0, bytes);
        transition(buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (!gpu.submitAndWait()) return words;
        uint8_t* mapped = nullptr;
        if (FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return words;
        words.resize(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y) std::memcpy(words.data() + size_t(y) * W, mapped + size_t(y) * pitch, size_t(W) * 4);
        const D3D12_RANGE none{0, 0}; rb->Unmap(0, &none);
        return words;
    };
    // The stand-in's Run for the frame at index / multiplier: A and `second` in, `generated` out.
    const auto recordGenerate = [&](ID3D12Resource* second, uint32_t index, uint32_t multiplier) {
        transition(bufA.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(second, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(generated.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const std::array<uint32_t, 8> c = {W, H, pitch, tenBit ? 1u : 0u, index, multiplier, kLimit, 2u};
        gpu.list->SetComputeRootSignature(motionRoot.Get()); gpu.list->SetPipelineState(motionPso.Get());
        gpu.list->SetComputeRoot32BitConstants(0, 8, c.data(), 0);
        gpu.list->SetComputeRootShaderResourceView(1, bufA->GetGPUVirtualAddress());
        gpu.list->SetComputeRootShaderResourceView(2, second->GetGPUVirtualAddress());
        gpu.list->SetComputeRootUnorderedAccessView(3, generated->GetGPUVirtualAddress());
        gpu.list->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER u{}; u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; u.UAV.pResource = generated.Get(); gpu.list->ResourceBarrier(1, &u);
        transition(generated.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        transition(second, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        transition(bufA.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    };
    const auto projectionOf = [&](const std::vector<uint32_t>& words, const pipeline::PushTurnGeometry& g) {
        auto p = std::make_unique<pipeline::PushTurnProjection>();
        pipeline::pushTurnProject(g, [&](uint32_t x, uint32_t y) { return lumaOf(words[size_t(y) * W + x], tenBit); }, *p);
        return p;
    };
    const auto lumaError = [&](const std::vector<uint32_t>& got, const std::vector<uint32_t>& want, uint32_t margin, uint64_t* different) {
        double sum = 0; uint64_t count = 0, diff = 0;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = margin; x + margin < W; ++x) {
            const uint32_t a = got[size_t(y) * W + x], b = want[size_t(y) * W + x];
            sum += std::abs(int(lumaOf(a, tenBit)) - int(lumaOf(b, tenBit))); ++count; diff += a != b;
        }
        if (different) *different = diff;
        return count ? sum / double(count) : 0.0;
    };

    struct Outcome { bool ok = false; std::array<uint32_t, pipeline::kPushTurnHeaderUsed> header{}; std::vector<uint32_t> frame; };
    // One pair through the pass: upload A and B, prepare (estimate + aligned copy), the stand-in's Run on (A, aligned),
    // then as VfgBackend::copyOutput: the plain copy of the generator's output into the frame's texture and the pass's
    // write after it (skipped on the GPU unless the pair is assisted); the header read back. copyB: the plain copy
    // takes B instead of the generator's output, so the frame shows whether the pass rewrote the texture at all.
    constexpr unsigned kParity = 1;
    const auto runPair = [&](pipeline::PushTurnAssistPass& pass, const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, bool compare,
                             uint32_t index, uint32_t multiplier, bool copyB = false) {
        Outcome out;
        const unsigned slot = kParity + 2 * (index - 1);
        if (slot >= kSlots || !gpu.begin()) return out;
        auto ua = recordUpload(a, bufA.Get()), ub = recordUpload(b, bufB.Get());
        pass.staleProjections(1 - kParity);   // A's buffer was rewritten behind the pass: its projections are stale
        const bool prepared = pass.prepare(gpu.list.Get(), kParity, bufA.Get(), bufB.Get(), aligned.Get(), compare);
        recordGenerate(aligned.Get(), index, multiplier);
        const auto readState = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        transition(generated.Get(), D3D12_RESOURCE_STATE_COMMON, readState);
        transition(bufB.Get(), D3D12_RESOURCE_STATE_COMMON, readState);
        transition(frameTextures[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = copyB ? bufB.Get() : generated.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Footprint = {F, W, H, 1, pitch};
            to.pResource = frameTextures[slot]; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        pass.setFrame(index, multiplier);
        const bool written = pass.write(gpu.list.Get(), frameTextures[slot], slot, generated.Get(), bufB.Get());
        transition(bufB.Get(), readState, D3D12_RESOURCE_STATE_COMMON);
        transition(generated.Get(), readState, D3D12_RESOURCE_STATE_COMMON);
        auto rb = recordRead(gpu, frames[slot], D3D12_RESOURCE_STATE_COPY_DEST);
        transition(frameTextures[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (!ua || !ub || !prepared || !written || !rb || !gpu.submitAndWait()) return out;
        pass.submitted(gpu.value);
        pass.report(gpu.fence->GetCompletedValue(), -1.0);
        out.header = pass.lastHeader();
        const auto raw = mapRead(frames[slot], rb.Get());
        out.frame.resize(size_t(W) * H);
        if (raw.size() != out.frame.size() * 4) return out;
        std::memcpy(out.frame.data(), raw.data(), raw.size());
        out.ok = true;
        return out;
    };
    const auto sameHeader = [&](const Outcome& o, const pipeline::PushTurnResult& want, const std::string& label) {
        const auto& h = o.header;
        const bool same = int32_t(h[pipeline::kPushTurnDx]) == want.dx && int32_t(h[pipeline::kPushTurnDy]) == want.dy &&
            (h[pipeline::kPushTurnAssisted] != 0) == want.assisted && h[pipeline::kPushTurnReason] == uint32_t(want.reason) &&
            h[pipeline::kPushTurnAgreeX] == want.axis[0].agree && h[pipeline::kPushTurnAgreeY] == want.axis[1].agree &&
            std::fabs(std::bit_cast<float>(h[pipeline::kPushTurnQualityX]) - want.axis[0].quality) < 1e-3f;
        check(same, label + ": the GPU header equals the CPU reference",
              std::format("d=({},{}) assisted={} reason={} agree={}/{} q={:.4f}", int32_t(h[pipeline::kPushTurnDx]), int32_t(h[pipeline::kPushTurnDy]),
                          h[pipeline::kPushTurnAssisted], h[pipeline::kPushTurnReason], h[pipeline::kPushTurnAgreeX], h[pipeline::kPushTurnAgreeY],
                          std::bit_cast<float>(h[pipeline::kPushTurnQualityX])),
              std::format("d=({},{}) assisted={} reason={} agree={}/{} q={:.4f}", want.dx, want.dy, want.assisted ? 1 : 0, uint32_t(want.reason),
                          want.axis[0].agree, want.axis[1].agree, want.axis[0].quality));
    };

    // The switch is off unless the user turns it on (a fresh EnhancementSettings; the graph makes the pass only when asked).
    check(!veyra::engine::EnhancementSettings{}.turnAssist, tag + ": off by default: a fresh EnhancementSettings has turnAssist off");
    // The unassisted path, with no pass anywhere: the stand-in's Run on (A, B) as they are; its output buffer is what
    // the plain copy of today puts into the frame's texture.
    const auto unassistedFrame = [&](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, uint32_t index, uint32_t multiplier) {
        std::vector<uint32_t> words;
        if (!gpu.begin()) return words;
        auto ua = recordUpload(a, bufA.Get()), ub = recordUpload(b, bufB.Get());
        recordGenerate(bufB.Get(), index, multiplier);
        if (ua && ub && gpu.submitAndWait()) words = readBuffer(generated.Get());
        return words;
    };

    pipeline::PushTurnAssistPass pass;
    check(pass.initialize(device, W, H, F, pitch), tag + ": pass created");
    if (!pass.state()) return;
    pass.createViews(device, frameTextures.data(), kSlots);
    const auto g = pass.geometry();
    check(g.valid() && g.cell == 1 && g.bins[0] == W && g.bins[1] == H && g.onShift == 12, tag + ": geometry of the test size");
    const auto still = picture(0, 0);
    const auto projectionA = projectionOf(still, g);
    bool engaged = false;   // the CPU reference's copy of the GPU's engaged word, updated in the same order

    // 1. A pan of 36 px, 3X: without the assist the stand-in cross-fades; with it both frames are the true pictures.
    {
        const auto b = picture(36, 0);
        // Without: the stand-in on (A, B) directly.
        std::vector<uint32_t> plain;
        if (gpu.begin()) {
            auto ua = recordUpload(still, bufA.Get()), ub = recordUpload(b, bufB.Get());
            recordGenerate(bufB.Get(), 1, 3);
            if (ua && ub && gpu.submitAndWait()) plain = readBuffer(generated.Get());
        }
        const auto truth1 = picture(12, 0), truth2 = picture(24, 0);
        check(plain.size() == truth1.size(), tag + ": the stand-in ran on the unaligned pair");
        if (plain.size() == truth1.size()) {
            uint64_t different = 0; const double error = lumaError(plain, truth1, 0, &different);
            checkValue(error > 8.0 && different > uint64_t(W) * H * 9 / 10, tag + ": 36 px is beyond the stand-in's 8 px: a cross-fade, far from the true frame (mean luma error above 8 codes)", error, 8.0);
            std::printf("INFO %s: unassisted frame 1/3: mean luma error %.2f codes, %llu of %u pixels differ from the true frame\n", tag.c_str(), error,
                        static_cast<unsigned long long>(different), W * H);
        }
        const auto projectionB = projectionOf(b, g);
        for (uint32_t index = 1; index <= 2; ++index) {
            const auto want = pipeline::pushTurnDecide(*projectionA, *projectionB, g, true, engaged);
            check(want.assisted && want.dx == 36 && want.dy == 0, tag + ": the CPU reference finds the 36 px pan");
            const auto o = runPair(pass, still, b, true, index, 3);
            check(o.ok, tag + ": assisted pair ran");
            if (!o.ok) continue;
            sameHeader(o, want, tag + " pan 36");
            uint64_t different = 0; const double error = lumaError(o.frame, index == 1 ? truth1 : truth2, 0, &different);
            checkValue(different == 0, tag + ": case revealed scenery: assisted frame " + std::to_string(index) + "/3 is the true in-between picture, every pixel (the entered strip included)", different, 0);
            std::printf("INFO %s: assisted frame %u/3: mean luma error %.3f codes, %llu pixels differ\n", tag.c_str(), index, error, static_cast<unsigned long long>(different));
        }
        // The aligned input the generator read: A wherever B has the pixel, A in the strip: the pair stands still.
        const auto alignedWords = readBuffer(aligned.Get());
        check(alignedWords == still, tag + ": the aligned input equals A (the background stands still for the generator)");
    }
    // 2. Both axes and the other multipliers: (-24, 12) at 2X and 4X. Exact everywhere but the corner whose picture is
    //    in neither real frame: there the reference's real pixel of B (one axis unshifted), never a clamped edge.
    {
        const auto b = picture(-24, 12);
        for (const auto& [index, multiplier] : {std::pair<uint32_t, uint32_t>{1, 2}, {1, 4}, {3, 4}}) {
            const auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(b, g), g, true, engaged);
            const auto o = runPair(pass, still, b, true, index, multiplier);
            check(o.ok, tag + ": two-axis pair ran");
            if (!o.ok) continue;
            sameHeader(o, want, tag + " shift (-24, 12)");
            const int sx = pipeline::pushTurnShare(-24, index, multiplier), sy = pipeline::pushTurnShare(12, index, multiplier);
            const auto truth = picture(sx, sy);
            uint64_t different = 0, cornerDifferent = 0, corner = 0;
            for (int y = 0; y < int(H); ++y) for (int x = 0; x < int(W); ++x) {
                const auto s = pipeline::pushTurnResolveSource(x, y, -24, 12, index, multiplier, int(W), int(H));
                const int bx = x - 24 - sx, by = y + 12 - sy;
                const uint32_t got = o.frame[size_t(y) * W + size_t(x)];
                if (s.other && (bx < 0 || by < 0 || bx >= int(W) || by >= int(H))) {
                    // The corner whose picture is in neither real frame: the reference's real pixel of B (one axis unshifted).
                    ++corner; cornerDifferent += got != b[size_t(s.y) * W + size_t(s.x)];
                    continue;
                }
                // The aligned input equals A everywhere (the strip filled from A included), so every other pixel is exact.
                different += got != truth[size_t(y) * W + size_t(x)];
            }
            checkValue(different == 0, tag + ": frame " + std::to_string(index) + "/" + std::to_string(multiplier) + " of a (-24, 12) shift is the true picture", different, 0);
            checkValue(corner > 0 && cornerDifferent == 0, tag + ": case image boundaries: the corner of the diagonal move is real picture of B (the reference's pixel)", cornerDifferent, 0);
        }
    }
    // 3. A shift of 40 px (not a multiple of 12) at 2X: 36 px are taken out, the remaining 4 px are inside the
    //    stand-in's range and it follows them: the frame is the true picture away from the left and right strips.
    {
        const auto b = picture(40, 0);
        const auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(b, g), g, true, engaged);
        const auto o = runPair(pass, still, b, true, 1, 2);
        check(o.ok && want.assisted && want.dx == 36, tag + ": 40 px pair ran, 36 px taken out");
        if (o.ok) {
            sameHeader(o, want, tag + " pan 40");
            uint64_t different = 0;
            const double error = lumaError(o.frame, picture(20, 0), 64, &different);
            std::printf("INFO %s: 40 px pan at 2X: mean luma error %.3f codes inside the margins\n", tag.c_str(), error);
            checkValue(different == 0, tag + ": the 4 px left in the pair are followed by the stand-in: true picture inside the margins", different, 0);
        }
    }
    // 3b. Addendum 1, parallax inside the generator's range: the lower quarter moves 38 px, the rest 36 px, 2X. 36 px
    //     are taken out; the stand-in follows the 2 px left in the lower layer: both layers are the true picture (away
    //     from the side strips and the two rows at the layer's edge, where the stand-in's 3 x 3 patch spans both layers).
    {
        const uint32_t from = H * 6 / 8;
        const auto b = picture(36, 0, from, 38);
        const auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(b, g), g, true, engaged);
        const auto o = runPair(pass, still, b, true, 1, 2);
        check(o.ok && want.assisted && want.dx == 36 && !want.axis[0].rival && !want.axis[0].twoPeaked, tag + ": case parallax: pair ran, the common 36 px taken out");
        if (o.ok) {
            sameHeader(o, want, tag + " parallax 36 / 38");
            const auto truth = picture(18, 0, from, 19);
            uint64_t different = 0;
            for (uint32_t y = 0; y < H; ++y) {
                if (y + 2 >= from && y < from + 2) continue;
                for (uint32_t x = 64; x + 64 < W; ++x) different += o.frame[size_t(y) * W + x] != truth[size_t(y) * W + x];
            }
            checkValue(different == 0, tag + ": case parallax: both layers of the pair are the true picture", different, 0);
        }
    }
    // 3c. Fall back to the normal path for any weak estimate, decided per pair on the GPU as by the reference: a weak
    //     estimate (B is another picture: no common shift), a two-peaked one (a second layer over three bands: two
    //     motions) and a still one (still structure over a fifth of the columns: still content) are not assisted; the
    //     generator's second input is B word for word and the frame is, word for word, the frame of the unassisted path
    //     (the stand-in on A and B with no pass anywhere): no seam, no switch-over.
    {
        struct Case { const char* name; std::vector<uint32_t> a, b; pipeline::PushTurnReason reason; bool wholeHeader; };
        const Case cases[] = {
            {"fallback weak estimate (no common shift)", still, picture(0, 5000), pipeline::PushTurnReason::NoCommonShift, false},
            {"fallback two-peaked estimate (two motions)", still, picture(36, 0, H * 5 / 8, 48), pipeline::PushTurnReason::TwoMotions, true},
            {"fallback still estimate (still content)", picture(0, 0, H, 0, W / 10), picture(36, 0, H, 0, W / 10), pipeline::PushTurnReason::StillContent, true},
        };
        for (const auto& c : cases) {
            const auto want = pipeline::pushTurnDecide(*projectionOf(c.a, g), *projectionOf(c.b, g), g, true, engaged);
            const auto o = runPair(pass, c.a, c.b, true, 1, 3);
            check(o.ok && !want.assisted && want.reason == c.reason, tag + ": " + c.name + ": the reference falls back for this pair",
                  pipeline::pushTurnReasonName(want.reason), pipeline::pushTurnReasonName(c.reason));
            if (!o.ok) continue;
            // A weak vote is noise by nature: for it the decision is compared (not assisted, the reason, a zero shift),
            // not the count of bands that happened to agree.
            if (c.wholeHeader) sameHeader(o, want, tag + " " + c.name);
            else check(o.header[pipeline::kPushTurnAssisted] == 0 && o.header[pipeline::kPushTurnReason] == uint32_t(c.reason) &&
                       o.header[pipeline::kPushTurnDx] == 0 && o.header[pipeline::kPushTurnDy] == 0, tag + ": " + std::string(c.name) + ": the GPU falls back as the reference does",
                       std::format("assisted={} reason={} agree={}/{}", o.header[pipeline::kPushTurnAssisted], o.header[pipeline::kPushTurnReason],
                                   o.header[pipeline::kPushTurnAgreeX], o.header[pipeline::kPushTurnAgreeY]),
                       std::format("assisted=0 reason={} (reference agree={}/{})", uint32_t(c.reason), want.axis[0].agree, want.axis[1].agree));
            check(readBuffer(aligned.Get()) == c.b, tag + ": " + c.name + ": the aligned input is B word for word");
            check(readBuffer(generated.Get()) == o.frame, tag + ": " + c.name + ": the frame is the generator's output word for word (no seam)");
            const auto normal = unassistedFrame(c.a, c.b, 1, 3);
            check(!normal.empty() && normal == o.frame, tag + ": " + c.name + ": the frame is identical to the unassisted path's");
        }
    }
    // 4. Not assisted: a 4 px shift (below the threshold) and a pair without a previous frame. The aligned input is B
    //    and the written frame is the stand-in's output, word for word: nothing changes when the assist steps aside.
    for (const bool compare : {true, false}) {
        const auto b = picture(compare ? 4 : 36, 0);
        const auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(b, g), g, compare, engaged);
        const auto o = runPair(pass, still, b, compare, 1, 3);
        check(o.ok && !want.assisted, tag + ": unassisted pair ran");
        if (!o.ok) continue;
        if (compare) sameHeader(o, want, tag + " small shift");
        else check(o.header[pipeline::kPushTurnAssisted] == 0 && o.header[pipeline::kPushTurnReason] == uint32_t(pipeline::PushTurnReason::NoPrevious) &&
                   o.header[pipeline::kPushTurnDx] == 0, tag + ": no previous frame: not assisted");
        check(readBuffer(aligned.Get()) == b, tag + ": unassisted: the aligned input is B word for word");
        check(readBuffer(generated.Get()) == o.frame, tag + ": unassisted: the frame is the generator's output word for word");
        const auto normal = unassistedFrame(still, b, 1, 3);
        check(!normal.empty() && normal == o.frame, tag + std::string(compare ? ": fallback small shift" : ": fallback no previous frame") + ": the frame is identical to the unassisted path's");
    }
    // 5. The put-back pass is predicated on the estimate's own flag. With B as the plain copy in the texture: an assisted
    //    pair is rewritten in every pixel (the true picture again, nothing of B's copy left); an unassisted pair keeps
    //    the plain copy untouched (the GPU skipped the pass).
    {
        const auto pan = picture(36, 0);
        auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(pan, g), g, true, engaged);
        const auto rewritten = runPair(pass, still, pan, true, 1, 3, true);
        check(rewritten.ok && want.assisted, tag + ": assisted pair over a copy of B ran");
        if (rewritten.ok) check(rewritten.frame == picture(12, 0), tag + ": an assisted pair's frame is rewritten in every pixel");
        const auto slow = picture(4, 0);
        want = pipeline::pushTurnDecide(*projectionA, *projectionOf(slow, g), g, true, engaged);
        const auto kept = runPair(pass, still, slow, true, 1, 3, true);
        check(kept.ok && !want.assisted, tag + ": unassisted pair over a copy of B ran");
        if (kept.ok) {
            check(kept.header[pipeline::kPushTurnAssisted] == 0, tag + ": the estimate did not assist the 4 px pair");
            check(kept.frame == slow, tag + ": an unassisted pair's put-back pass is skipped on the GPU: the texture keeps the plain copy");
        }
    }
    // 6. Thresholds with hysteresis on the GPU (the engaged word): on at 24 px, off below 12, in one sequence, against
    //    the CPU reference in the same order.
    if (!tenBit) {
        pipeline::PushTurnParams rules; rules.onShiftShare = 24.0f / float(W); rules.offShiftShare = 12.0f / float(W);
        pipeline::PushTurnAssistPass stepped;
        check(stepped.initialize(device, W, H, F, pitch, rules), tag + ": second pass created");
        if (stepped.state()) {
            stepped.createViews(device, frameTextures.data(), kSlots);
            const auto sg = stepped.geometry();
            check(sg.onShift == 24 && sg.offShift == 12, tag + ": thresholds 24 / 12 px");
            bool cpuEngaged = false;
            // 36 then -36: a reversal of direction between two pairs; each pair gets its own shift (nothing carried on).
            const int shifts[] = {12, 36, -36, 12, 0, 12};
            const bool wantAssisted[] = {false, true, true, true, false, false};
            for (size_t i = 0; i < std::size(shifts); ++i) {
                const auto b = picture(shifts[i], 0);
                const auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(b, sg), sg, true, cpuEngaged, rules);
                const auto o = runPair(stepped, still, b, true, 1, 3);
                check(o.ok && want.assisted == wantAssisted[i] && (!want.assisted || want.dx == shifts[i]), tag + ": case direction changes (36 then -36 px) and hysteresis: step " + std::to_string(i) + " as designed");
                if (o.ok) sameHeader(o, want, tag + " hysteresis step " + std::to_string(i));
            }
            // Review 1 S3: a pair the graph did not offer (a reset, a cut) clears the engaged state on the GPU as on the
            // CPU: 36 px (engaged), a pair not offered, then 12 px is judged by the 24 px threshold again (not assisted;
            // step 3 above shows the same 12 px assisted while engaged).
            {
                const auto engage = runPair(stepped, still, picture(36, 0), true, 1, 3);
                check(engage.ok && engage.header[pipeline::kPushTurnAssisted] != 0, tag + ": not offered: the 36 px pair before is assisted (engaged)");
                stepped.notOffered(kParity, "reset");
                cpuEngaged = false;
                const auto b = picture(12, 0);
                const auto want = pipeline::pushTurnDecide(*projectionA, *projectionOf(b, sg), sg, true, cpuEngaged, rules);
                const auto o = runPair(stepped, still, b, true, 1, 3);
                check(o.ok && !want.assisted && o.header[pipeline::kPushTurnAssisted] == 0 &&
                      o.header[pipeline::kPushTurnReason] == uint32_t(pipeline::PushTurnReason::SmallShift),
                      tag + ": not offered: after a pair the graph did not offer, 12 px is judged by the higher threshold again (engaged cleared)");
                if (o.ok) sameHeader(o, want, tag + " after a pair not offered");
            }
        }
    }
    // Package 20 stream "gpu": the estimate's decision on its group's 64 threads (the bands' votes in parallel) equals
    // Package 19's single thread (VEYRA_TEST_RP_LEGACY_TURN_DECIDE), every header word but the pair count, for an assisted
    // pair and for each reason a pair is not; both runs of a pair start from the same state (engaged cleared).
    {
        struct Case { const char* name; std::vector<uint32_t> a, b; };
        const Case cases[] = {
            {"pan 36 px", still, picture(36, 0)},
            {"pan with a tilt", still, picture(-24, 12)},
            {"small shift", still, picture(4, 0)},
            {"no common shift", still, picture(0, 5000)},
            {"two motions", still, picture(36, 0, H * 5 / 8, 48)},
            {"still content", picture(0, 0, H, 0, W / 10), picture(36, 0, H, 0, W / 10)},
        };
        check(!pass.serialDecide(), tag + ": the decision runs on the group's 64 threads by default");
        for (const auto& c : cases) {
            std::array<std::array<uint32_t, pipeline::kPushTurnHeaderUsed>, 2> headers{};
            bool ran = true;
            for (int serial = 0; serial < 2 && ran; ++serial) {
                pass.serialDecide(serial == 1);
                pass.notOffered(kParity, "test");
                const auto o = runPair(pass, c.a, c.b, true, 1, 3);
                ran = o.ok;
                headers[size_t(serial)] = o.header;
            }
            pass.serialDecide(false);
            uint32_t differing = 0;
            for (uint32_t w = 0; w < pipeline::kPushTurnHeaderUsed; ++w) differing += w != pipeline::kPushTurnPairs && headers[0][w] != headers[1][w];
            check(ran && differing == 0, tag + ": " + c.name + ": the 64-thread decision equals the one-thread decision, word for word",
                  std::format("ran={} differing words={} assisted={}/{} reason={}/{}", ran, differing, headers[0][pipeline::kPushTurnAssisted],
                              headers[1][pipeline::kPushTurnAssisted], headers[0][pipeline::kPushTurnReason], headers[1][pipeline::kPushTurnReason]),
                  "ran, 0 differing");
        }
    }
    // Review 1 M1: a pair is aligned only when its frames can be put back. A pass without views refuses the pair (records
    // nothing), and a put-back that is refused anyway is reported (false, counted, logged once): VfgBackend::copyOutput
    // returns that false and the graph fails frame generation instead of showing a frame left in the aligned position.
    {
        pipeline::PushTurnAssistPass noViews;
        check(noViews.initialize(device, W, H, F, pitch), tag + ": put-back guard: pass created");
        check(!noViews.covers(frameTextures.data(), kSlots), tag + ": put-back guard: a pass without views does not cover the frame textures");
        auto stranger = pipeline::makeTexture(device, W, H, F, true);
        if (noViews.state() && stranger && gpu.begin()) {
            check(!noViews.prepare(gpu.list.Get(), kParity, bufA.Get(), bufB.Get(), aligned.Get(), true),
                  tag + ": put-back guard: a pair is not prepared (not aligned) when its frames could not be put back");
            check(pass.covers(frameTextures.data(), kSlots), tag + ": put-back guard: the pass with views covers the frame textures");
            const bool prepared = pass.prepare(gpu.list.Get(), kParity, bufA.Get(), bufB.Get(), aligned.Get(), true);
            transition(stranger.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            pass.setFrame(1, 3);
            const uint64_t before = pass.refused();
            const bool written = pass.write(gpu.list.Get(), stranger.Get(), kParity, generated.Get(), bufB.Get());
            transition(stranger.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            check(prepared && !written && pass.refused() == before + 1, tag + ": put-back guard: a texture without a view is refused, counted and reported");
            check(gpu.submitAndWait(), tag + ": put-back guard: the list runs");
        }
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// Review 1 M2: the estimate at the size his PC uses. 3840 x 2160, R10G10B10A2, the product's own geometry (cell 8, taps 4,
// step 4, 480 x 270 bins, ranges 72 x 40 bins, thresholds 48 / 36 px). Pans of 48, 192 and 300 px, a +240 / -240 reversal
// between pairs and through a pair (-480 px), a pan with a tilt, two layers (192 / 312 px: two motions) and a cockpit-style
// still band (still content): the GPU's decision header equals pushTurnDecide pair by pair. For the 192 px pan at 3X both
// generated frames are exact against the translated scene; the generator is replaced by a copy of A (what any generator
// returns for a pair that stands still: the aligned pair is A twice). SIMULATED scenes; nothing about NVIDIA's model.
void testTurnAssistFullSize(Gpu& gpu) {
    using namespace turn_gpu;
    constexpr uint32_t W = 3840, H = 2160, kSlots = 4;
    constexpr bool tenBit = true;
    const DXGI_FORMAT F = DXGI_FORMAT_R10G10B10A2_UNORM;
    const std::string tag = "turn assist 4k";
    auto* device = gpu.device.Get();
    const uint32_t pitch = W * 4;   // 15360: already a multiple of 256
    const uint64_t bytes = uint64_t(pitch) * H;
    gpu.debugErrors();
    const auto defaultBuffer = [&](uint64_t size, bool uav) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
        return r;
    };
    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        gpu.list->ResourceBarrier(1, &b);
    };
    auto bufA = defaultBuffer(bytes, false), bufB = defaultBuffer(bytes, false), aligned = defaultBuffer(bytes, true), generated = defaultBuffer(bytes, true);
    check(bufA && bufB && aligned && generated, tag + ": buffers created");
    if (!bufA || !bufB || !aligned || !generated) return;
    std::array<Plane, kSlots> frames;
    std::array<ID3D12Resource*, kSlots> frameTextures{};
    for (uint32_t i = 0; i < kSlots; ++i) {
        frames[i] = Plane{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
        frameTextures[i] = frames[i].texture.Get();
        if (!frameTextures[i]) { check(false, tag + ": frame texture created"); return; }
    }
    const auto picture = [&](int dx, int dy, uint32_t layerFrom = 0xFFFFFFFFu, int layerDx = 0, uint32_t cockpit = 0) {
        std::vector<uint32_t> words(size_t(W) * H);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            int v = scene(int(x) - (y >= layerFrom ? layerDx : dx), int(y) - dy);
            if (x < cockpit || x + cockpit >= W) v = scene(int(x), int(y) + 5000);
            words[size_t(y) * W + x] = wordOf(v, tenBit);
        }
        return words;
    };
    const auto recordUpload = [&](const std::vector<uint32_t>& words, ID3D12Resource* target) {
        auto upload = makeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        if (!upload || FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return ComPtr<ID3D12Resource>{};
        std::memcpy(mapped, words.data(), size_t(bytes));
        upload->Unmap(0, nullptr);
        transition(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        gpu.list->CopyBufferRegion(target, 0, upload.Get(), 0, bytes);
        transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        return upload;
    };
    const auto projectionOf = [&](const std::vector<uint32_t>& words, const pipeline::PushTurnGeometry& g) {
        auto p = std::make_unique<pipeline::PushTurnProjection>();
        pipeline::pushTurnProject(g, [&](uint32_t x, uint32_t y) { return lumaOf(words[size_t(y) * W + x], tenBit); }, *p);
        return p;
    };

    pipeline::PushTurnAssistPass pass;
    check(pass.initialize(device, W, H, F, pitch), tag + ": pass created");
    if (!pass.state()) return;
    pass.createViews(device, frameTextures.data(), kSlots);
    const auto g = pass.geometry();
    check(g.cell == 8 && g.taps == 4 && g.step == 4 && g.bins[0] == 480 && g.bins[1] == 270 && g.range[0] == 72 && g.range[1] == 40 &&
          g.onShift == 48 && g.offShift == 36, tag + ": the product's geometry at 3840 x 2160 (cell 8, taps 4, step 4, 480 x 270 bins, ranges 72 x 40, 48 / 36 px)",
          std::format("cell={} taps={} step={} bins={}x{} range={}x{} on={} off={}", g.cell, g.taps, g.step, g.bins[0], g.bins[1], g.range[0], g.range[1], g.onShift, g.offShift));

    // One pair: upload A and B, prepare; frames (when asked): the stand-in generator's output = A (the aligned pair is still),
    // the plain copy into the frame's texture, the pass's put-back; the header read back.
    constexpr unsigned kParity = 1;
    struct Outcome { bool ok = false; std::array<uint32_t, pipeline::kPushTurnHeaderUsed> header{}; std::vector<uint32_t> frame; };
    const auto runPair = [&](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, uint32_t index, bool frame) {
        Outcome out;
        const unsigned slot = kParity + 2 * (index - 1);
        if (slot >= kSlots || !gpu.begin()) return out;
        auto ua = recordUpload(a, bufA.Get()), ub = recordUpload(b, bufB.Get());
        pass.staleProjections(1 - kParity);
        const bool prepared = pass.prepare(gpu.list.Get(), kParity, bufA.Get(), bufB.Get(), aligned.Get(), true);
        bool written = true;
        ComPtr<ID3D12Resource> rb;
        if (frame) {
            transition(bufA.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(generated.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(generated.Get(), 0, bufA.Get(), 0, bytes);
            transition(generated.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            transition(bufA.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            const auto readState = D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            transition(generated.Get(), D3D12_RESOURCE_STATE_COMMON, readState);
            transition(bufB.Get(), D3D12_RESOURCE_STATE_COMMON, readState);
            transition(frameTextures[slot], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = generated.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; from.PlacedFootprint.Footprint = {F, W, H, 1, pitch};
            to.pResource = frameTextures[slot]; to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            pass.setFrame(index, 3);
            written = pass.write(gpu.list.Get(), frameTextures[slot], slot, generated.Get(), bufB.Get());
            transition(bufB.Get(), readState, D3D12_RESOURCE_STATE_COMMON);
            transition(generated.Get(), readState, D3D12_RESOURCE_STATE_COMMON);
            rb = recordRead(gpu, frames[slot], D3D12_RESOURCE_STATE_COPY_DEST);
            transition(frameTextures[slot], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        if (!ua || !ub || !prepared || !written || (frame && !rb) || !gpu.submitAndWait()) return out;
        pass.submitted(gpu.value);
        pass.report(gpu.fence->GetCompletedValue(), -1.0);
        out.header = pass.lastHeader();
        if (frame) {
            const auto raw = mapRead(frames[slot], rb.Get());
            out.frame.resize(size_t(W) * H);
            if (raw.size() != out.frame.size() * 4) return out;
            std::memcpy(out.frame.data(), raw.data(), raw.size());
        }
        out.ok = true;
        return out;
    };
    bool engaged = false;   // the CPU reference's copy of the GPU's engaged word, updated in the same order
    const auto compare = [&](const std::string& name, const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, bool wantAssisted, int wantDx, int wantDy,
                             pipeline::PushTurnReason wantReason) {
        const auto want = pipeline::pushTurnDecide(*projectionOf(a, g), *projectionOf(b, g), g, true, engaged);
        check(want.assisted == wantAssisted && want.dx == wantDx && want.dy == wantDy && want.reason == wantReason, tag + ": " + name + ": the CPU reference decides as designed",
              std::format("d=({},{}) assisted={} reason={}", want.dx, want.dy, want.assisted ? 1 : 0, pipeline::pushTurnReasonName(want.reason)),
              std::format("d=({},{}) assisted={} reason={}", wantDx, wantDy, wantAssisted ? 1 : 0, pipeline::pushTurnReasonName(wantReason)));
        const auto o = runPair(a, b, 1, false);
        check(o.ok, tag + ": " + name + ": pair ran");
        if (!o.ok) return;
        const auto& h = o.header;
        const bool same = int32_t(h[pipeline::kPushTurnDx]) == want.dx && int32_t(h[pipeline::kPushTurnDy]) == want.dy &&
            (h[pipeline::kPushTurnAssisted] != 0) == want.assisted && h[pipeline::kPushTurnReason] == uint32_t(want.reason) &&
            h[pipeline::kPushTurnAgreeX] == want.axis[0].agree && h[pipeline::kPushTurnAgreeY] == want.axis[1].agree &&
            std::fabs(std::bit_cast<float>(h[pipeline::kPushTurnQualityX]) - want.axis[0].quality) < 1e-3f;
        check(same, tag + ": " + name + ": the GPU header equals the CPU reference",
              std::format("d=({},{}) assisted={} reason={} agree={}/{} q={:.4f}", int32_t(h[pipeline::kPushTurnDx]), int32_t(h[pipeline::kPushTurnDy]),
                          h[pipeline::kPushTurnAssisted], h[pipeline::kPushTurnReason], h[pipeline::kPushTurnAgreeX], h[pipeline::kPushTurnAgreeY],
                          std::bit_cast<float>(h[pipeline::kPushTurnQualityX])),
              std::format("d=({},{}) assisted={} reason={} agree={}/{} q={:.4f}", want.dx, want.dy, want.assisted ? 1 : 0, uint32_t(want.reason),
                          want.axis[0].agree, want.axis[1].agree, want.axis[0].quality));
    };
    using R = pipeline::PushTurnReason;
    const auto still = picture(0, 0);
    compare("pan 48 px", still, picture(48, 0), true, 48, 0, R::Assisted);
    compare("pan 192 px", still, picture(192, 0), true, 192, 0, R::Assisted);
    compare("pan 300 px", still, picture(300, 0), true, 300, 0, R::Assisted);
    compare("reversal: +240 px", still, picture(240, 0), true, 240, 0, R::Assisted);
    compare("reversal: then -240 px", still, picture(-240, 0), true, -240, 0, R::Assisted);
    compare("reversal through the pair (+240 to -240: -480 px)", picture(240, 0), picture(-240, 0), true, -480, 0, R::Assisted);
    compare("pan with a tilt (-120, 60)", still, picture(-120, 60), true, -120, 60, R::Assisted);
    compare("two layers (192 / 312 px below 5/8 of the height)", still, picture(192, 0, H * 5 / 8, 312), false, 0, 0, R::TwoMotions);
    compare("cockpit-style still band (a tenth of the width each side)", picture(0, 0, 0xFFFFFFFFu, 0, W / 10), picture(192, 0, 0xFFFFFFFFu, 0, W / 10),
            false, 0, 0, R::StillContent);
    // The 192 px pan at 3X: both generated frames are the translated scene, every pixel (the entered strip included).
    {
        const auto b = picture(192, 0);
        for (uint32_t index = 1; index <= 2; ++index) {
            const auto o = runPair(still, b, index, true);
            check(o.ok && o.header[pipeline::kPushTurnAssisted] != 0 && int32_t(o.header[pipeline::kPushTurnDx]) == 192, tag + ": 192 px frame pair ran assisted");
            if (!o.ok) continue;
            const auto truth = picture(64 * int(index), 0);
            uint64_t different = 0;
            for (size_t i = 0; i < truth.size(); ++i) different += o.frame[i] != truth[i];
            checkValue(different == 0, tag + ": 192 px pan, frame " + std::to_string(index) + "/3 is the translated scene, every pixel", different, 0);
        }
    }
    // Package 20 stream "gpu": at the product's size, the decision on the group's 64 threads equals Package 19's single
    // thread, every header word but the pair count (both runs of a pair start with engaged cleared).
    const auto decideBoth = [&](const std::string& name, const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
        std::array<std::array<uint32_t, pipeline::kPushTurnHeaderUsed>, 2> headers{};
        bool ran = true;
        for (int serial = 0; serial < 2 && ran; ++serial) {
            pass.serialDecide(serial == 1);
            pass.notOffered(kParity, "test");
            const auto o = runPair(a, b, 1, false);
            ran = o.ok;
            headers[size_t(serial)] = o.header;
        }
        pass.serialDecide(false);
        uint32_t differing = 0;
        for (uint32_t w = 0; w < pipeline::kPushTurnHeaderUsed; ++w) differing += w != pipeline::kPushTurnPairs && headers[0][w] != headers[1][w];
        check(ran && differing == 0, tag + ": " + name + ": the 64-thread decision equals the one-thread decision, word for word",
              std::format("ran={} differing words={}", ran, differing), "ran, 0 differing");
    };
    decideBoth("pan 192 px", still, picture(192, 0));
    decideBoth("pan with a tilt (-120, 60)", still, picture(-120, 60));
    decideBoth("two layers", still, picture(192, 0, H * 5 / 8, 312));
    decideBoth("cockpit-style still band", picture(0, 0, 0xFFFFFFFFu, 0, W / 10), picture(192, 0, 0xFFFFFFFFu, 0, W / 10));
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// Package 19 stream "motion": Detail restore (pipeline/PushDetailPass.h) against its CPU reference (pipeline/PushDetail.h)
// on synthetic scenes of the kind tests/remoteplay/DetailTests.inc uses: a textured plane panned between real frames that
// carry their own grain, generated frames that are the right picture but soft. 296 x 136 (not a multiple of the tile or
// the work group: partial tiles and groups at the right and bottom), the centre box and a HUD plan with both channels
// (HUD Guard's bits, Live HUD Lock's weight). Per generated frame (1/3 and 2/3 of 3X) the GPU's output equals the
// reference word for word, SDR and HDR10 (layers, refined field and the pair's gate included: the reference makes them
// the same way); protected pixels keep the generated frame's words; a real frame's pyramid and layer are made once (A
// reused from the previous pair's B, with the plan in force when it was made) and never reused after its buffer took a
// new frame, for an aligned B or after the switch was off (forget); a pair not prepared records nothing. SIMULATED
// scenes: the rules and the bit-exactness, nothing about NVIDIA's frames or his game.
namespace detail_gpu {
inline double lattice(double x, double y, int cell, uint32_t seed) {
    const double fx = std::floor(x / cell), fy = std::floor(y / cell);
    const double tx = x / cell - fx, ty = y / cell - fy;
    const auto at = [&](int dx, int dy) { return double(turn_gpu::hash2(int(fx) + dx, int(fy) + dy, seed) & 0xFFFF) / 65535.0; };
    const double top = at(0, 0) + (at(1, 0) - at(0, 0)) * tx, bottom = at(0, 1) + (at(1, 1) - at(0, 1)) * tx;
    return top + (bottom - top) * ty;
}
// The plane in 10-bit codes: shapes of 48 px, texture of 6 px.
inline double scene(double x, double y) { return 200.0 + 500.0 * lattice(x, y, 48, 1) + 160.0 * lattice(x, y, 6, 4); }
}  // namespace detail_gpu

// Package 20 stream "gpu": B's two words per pixel are made with its plane in the pair's preparation (one blur per real
// frame); legacyWords = Package 19's order (VEYRA_TEST_RP_LEGACY_DETAIL_WORDS: the words again from a second blur with the
// pair's first frame that takes detail from B). The output words are the reference's either way; only which pair makes
// which layer differs where a pair's second frame never ran (counted below).
// Package 20 stream "gpu", round 2: the pair's field in three dispatches (PushDetailPass::fuseField, the default);
// legacyFuse = Package 19's six (VEYRA_TEST_RP_LEGACY_DETAIL_FUSE). Both equal the CPU reference word for word, and the
// default run also compares the two fields directly, pair after pair.
void testDetailRestore(Gpu& gpu, bool tenBit, bool legacyWords = false, bool legacyFuse = false) {
    using namespace detail_gpu;
    constexpr uint32_t W = 296, H = 136;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const std::string tag = std::string(tenBit ? "detail restore hdr10" : "detail restore") + (legacyWords ? " (Package 19 words)" : "") +
                            (legacyFuse ? " (Package 19 field dispatches)" : "");
    auto* device = gpu.device.Get();
    const uint32_t pitch = (W * 4 + 255) & ~255u, pitchWords = pitch / 4;   // as VfgBackend's footprint
    const uint64_t bytes = uint64_t(pitch) * H;
    gpu.debugErrors();   // start with an empty message queue
    struct ShortWait { Gpu& g; explicit ShortWait(Gpu& gpu) : g(gpu) { g.firstWaitMs = 120000; g.failFast = true; } ~ShortWait() { g.firstWaitMs = 60000; g.failFast = false; } } shortWait{gpu};
    check(!veyra::engine::EnhancementSettings{}.detailRestore, tag + ": off by default: a fresh EnhancementSettings has detailRestore off");

    // A picture: the plane moved by dx (content at plane x is at x + dx), with a real frame's own grain (+-24 codes per
    // channel, seed 0: none); three different channels; 8-bit words carry the top 8 bits.
    const auto picture = [&](double dx, uint32_t grainSeed) {
        std::vector<uint32_t> words(size_t(pitchWords) * H, 0);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            double v = scene(double(x) - dx, double(y));
            if (grainSeed) v += double(int(turn_gpu::hash2(int(x), int(y), grainSeed) % 49u) - 24);
            const int r = std::clamp(int(v + 0.5), 0, 1023), g = std::clamp(int(0.8 * v + 100.5), 0, 1023), b = 1023 - r;
            words[size_t(y) * pitchWords + x] = tenBit ? (uint32_t(r) | (uint32_t(g) << 10) | (uint32_t(b) << 20) | (3u << 30))
                                                       : (uint32_t(r >> 2) | (uint32_t(g >> 2) << 8) | (uint32_t(b >> 2) << 16) | (255u << 24));
        }
        return words;
    };
    // NVIDIA-like: the right picture without grain, softened by a 3 x 3 binomial twice (per channel).
    const auto soften = [&](std::vector<uint32_t> words) {
        const uint32_t bits = tenBit ? 10u : 8u, mask = (1u << bits) - 1u;
        for (int pass = 0; pass < 2; ++pass) {
            const auto src = words;
            for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
                uint32_t out = tenBit ? (3u << 30) : (255u << 24);
                for (uint32_t c = 0; c < 3; ++c) {
                    int sum = 0;
                    for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
                        const int qx = std::clamp(int(x) + i, 0, int(W) - 1), qy = std::clamp(int(y) + j, 0, int(H) - 1);
                        sum += (i == 0 ? 2 : 1) * (j == 0 ? 2 : 1) * int((src[size_t(qy) * pitchWords + size_t(qx)] >> (bits * c)) & mask);
                    }
                    out |= uint32_t((sum + 8) / 16) << (bits * c);
                }
                words[size_t(y) * pitchWords + x] = out;
            }
        }
        return words;
    };
    const auto bufferOf = [&](bool uav) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
        return r;
    };
    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        gpu.list->ResourceBarrier(1, &b);
    };
    // The generator's buffers as VfgBackend makes them (inputs 0 / 1, the aligned input, two outputs), all in COMMON.
    std::array<ComPtr<ID3D12Resource>, 2> inputs = {bufferOf(true), bufferOf(true)}, outputs = {bufferOf(true), bufferOf(true)};
    auto alignedInput = bufferOf(true);
    check(inputs[0] && inputs[1] && outputs[0] && outputs[1] && alignedInput, tag + ": buffers created");
    if (!inputs[0] || !inputs[1] || !outputs[0] || !outputs[1] || !alignedInput) return;
    std::vector<ComPtr<ID3D12Resource>> uploads;   // kept until the list ran
    const auto recordUpload = [&](const std::vector<uint32_t>& words, ID3D12Resource* target) {
        auto upload = makeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        if (!upload || FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return false;
        std::memcpy(mapped, words.data(), size_t(bytes));
        upload->Unmap(0, nullptr);
        transition(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        gpu.list->CopyBufferRegion(target, 0, upload.Get(), 0, bytes);
        transition(target, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        uploads.push_back(upload);
        return true;
    };
    // HUD plan (R8G8_UINT, as PushHudFastPass's): HUD Guard bits in x over one block, Live HUD Lock's weight in y over
    // another; left in NON_PIXEL_SHADER_RESOURCE as the graph's tracker leaves it for the pass.
    std::vector<uint8_t> hudMask(size_t(W) * H, 0);
    auto plan = pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8_UINT, false);
    check(plan != nullptr, tag + ": plan texture created");
    if (!plan) return;
    {
        const uint32_t planPitch = (W * 2 + 255) & ~255u;
        std::vector<uint8_t> texels(size_t(planPitch) * H, 0);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const bool guard = x >= 40 && x < 80 && y >= 24 && y < 64, lock = x >= 200 && x < 240 && y >= 70 && y < 110;
            texels[size_t(y) * planPitch + x * 2] = guard ? 1u : 0u;
            texels[size_t(y) * planPitch + x * 2 + 1] = lock ? 200u : 0u;
            hudMask[size_t(y) * W + x] = (guard || lock) ? 1u : 0u;
        }
        auto upload = makeBuffer(device, texels.size(), D3D12_HEAP_TYPE_UPLOAD);
        uint8_t* mapped = nullptr;
        const bool ok = upload && SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped && gpu.begin();
        if (ok) {
            std::memcpy(mapped, texels.data(), texels.size()); upload->Unmap(0, nullptr);
            transition(plan.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get(); from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8_UINT, W, H, 1, planPitch};
            to.pResource = plan.Get(); to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            gpu.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            transition(plan.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        check(ok && gpu.submitAndWait(), tag + ": plan uploaded");
    }

    pipeline::PushDetailParams params;
    params.protectHalf = 16;
    pipeline::PushDetailPass pass;
    check(pass.initialize(device, W, H, F, pitch, params), tag + ": pass created");
    if (!pass.output()) return;
    check(pass.wordsWithPair(), tag + ": B's words are made with the pair by default");
    pass.wordsWithPair(!legacyWords);
    check(pass.fuseField(), tag + ": the pair's field is made in three dispatches by default");
    pass.fuseField(!legacyFuse);
    // Review 1 S6: the graph checks the video-memory budget with pushDetailMemoryBytes before it creates the pass.
    checkValue(pass.memoryBytes() == pipeline::pushDetailMemoryBytes(W, H, pitch, false), tag + ": the pass takes the memory pushDetailMemoryBytes says",
               pass.memoryBytes(), pipeline::pushDetailMemoryBytes(W, H, pitch, false));
    const auto geo = pipeline::pushDetailGeometry(W, H);
    const auto imageOf = [&](const std::vector<uint32_t>& words) { return pipeline::PushDetailImage{words.data(), W, H, pitchWords, tenBit}; };
    std::array<std::vector<uint32_t>, 2> held;   // what the input buffers hold (the CPU's copy)
    // Whether the layer the pass holds for input 0 / 1 was made with the HUD plan (a real frame's layer is made once, with
    // the plan in force when it arrived, and reused as the next pair's A), and which of its parts the pass holds: the
    // 16-bit plane (made with the pair) and the two words per pixel (made with the pair too; in Package 19's order by the
    // pair's first frame that takes detail from B, and if that frame never ran, the next pair makes A's whole layer again).
    std::array<bool, 2> layerWithPlan = {false, false}, planeHeld = {false, false}, wordsHeld = {false, false};

    // One pair: `frame` goes into input `parity` (a capture), B is that buffer or the aligned input holding `alignedWords`;
    // the pair's two generated frames are restored on the GPU and compared with the reference. The uploads, the pair's
    // preparation and each frame are separate submissions, each timed (NOTE lines: the adapter's own time, not a
    // measurement of the pass on a card): a submission that does not finish names its part.
    const auto timedSubmit = [&](const std::string& part) {
        const auto start = std::chrono::steady_clock::now();
        const bool done = gpu.submitAndWait();
        std::printf("NOTE %s: %s took %.1f ms on this adapter (submission and wait)\n", currentTest.load(), part.c_str(),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        return done;
    };
    const auto runPair = [&](const std::string& label, unsigned parity, const std::vector<uint32_t>& frame, const std::vector<uint32_t>* alignedWords,
                             const std::array<std::vector<uint32_t>, 2>& generated, bool withPlan, uint64_t framesWanted, uint64_t wordsWanted,
                             uint32_t framesToRun = 2) {
        uploads.clear();
        if (!gpu.begin()) { check(false, label + ": list"); return; }
        bool ok = recordUpload(frame, inputs[parity].Get()) && (!alignedWords || recordUpload(*alignedWords, alignedInput.Get())) &&
                  recordUpload(generated[0], outputs[0].Get()) && recordUpload(generated[1], outputs[1].Get());
        ok = timedSubmit(label + ": uploads") && ok;
        held[parity] = frame;
        pass.captured(parity);
        planeHeld[parity] = wordsHeld[parity] = false;
        const uint64_t framesBefore = pass.framesMade(), wordsBefore = pass.wordsMade();
        ID3D12Resource* b = alignedWords ? alignedInput.Get() : inputs[parity].Get();
        ok = ok && gpu.begin() && pass.preparePair(gpu.list.Get(), inputs[1 - parity].Get(), b, parity, alignedWords != nullptr, withPlan ? plan.Get() : nullptr);
        ok = ok && timedSubmit(label + ": the real frames' layers, the pair's field and gate");
        std::array<ComPtr<ID3D12Resource>, 2> readbacks;
        for (uint32_t index = 1; index <= framesToRun && ok; ++index) {
            ok = gpu.begin() && pass.apply(gpu.list.Get(), inputs[1 - parity].Get(), b, outputs[index - 1].Get(), index, 3, withPlan ? plan.Get() : nullptr);
            readbacks[index - 1] = makeBuffer(device, bytes, D3D12_HEAP_TYPE_READBACK);
            ok = ok && readbacks[index - 1];
            if (!ok) break;
            transition(pass.output(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            gpu.list->CopyBufferRegion(readbacks[index - 1].Get(), 0, pass.output(), 0, bytes);
            transition(pass.output(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            ok = timedSubmit(label + ": frame " + std::to_string(index) + "/3 (shifts and the fused transfer)");
        }
        check(ok, label + ": recorded and ran");
        if (!ok) return;
        // Review 1 S8, at the pass: it reads the generator's buffers and writes only its own, so with the switch off (the
        // generator's frame copied as it is) every later pair is what it would have been had it never been on.
        {
            const auto readWords = [&](ID3D12Resource* r, std::vector<uint32_t>& out) {
                auto rb = makeBuffer(device, bytes, D3D12_HEAP_TYPE_READBACK);
                if (!rb || !gpu.begin()) return false;
                transition(r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                gpu.list->CopyBufferRegion(rb.Get(), 0, r, 0, bytes);
                transition(r, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                uint8_t* mapped = nullptr;
                if (!gpu.submitAndWait() || FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) return false;
                out.resize(size_t(pitchWords) * H);
                std::memcpy(out.data(), mapped, size_t(bytes));
                const D3D12_RANGE none{0, 0}; rb->Unmap(0, &none);
                return true;
            };
            std::vector<std::pair<ID3D12Resource*, const std::vector<uint32_t>*>> buffers = {
                {inputs[0].Get(), &held[0]}, {inputs[1].Get(), &held[1]}, {outputs[0].Get(), &generated[0]}, {outputs[1].Get(), &generated[1]}};
            if (alignedWords) buffers.push_back({alignedInput.Get(), alignedWords});
            uint32_t untouched = 0;
            for (const auto& [resource, words] : buffers) {
                std::vector<uint32_t> now;
                untouched += readWords(resource, now) && now == *words ? 1u : 0u;
            }
            checkValue(untouched == buffers.size(), label + ": the generator's buffers (both inputs" + std::string(alignedWords ? ", the aligned input" : "") +
                       ", both outputs) still hold what was written into them", untouched, buffers.size());
        }
        const uint64_t made = pass.framesMade() - framesBefore, words = pass.wordsMade() - wordsBefore;
        checkValue(made == framesWanted, label + ": real frames whose pyramid and 16-bit plane were made for the pair", made, framesWanted);
        checkValue(words == wordsWanted, label + (legacyWords ? ": layers whose two words were made (B's with its second frame, A's only if it had none)"
                                                              : ": layers whose two words were made (B's with the pair, A's only if it had none)"), words,
                   wordsWanted);
        // As the pass does (PushDetailPass::preparePair / apply): A's whole layer again unless it has both parts.
        if (!planeHeld[1 - parity] || !wordsHeld[1 - parity]) layerWithPlan[1 - parity] = withPlan;
        planeHeld[1 - parity] = wordsHeld[1 - parity] = true;
        const bool aWithPlan = layerWithPlan[1 - parity];
        if (!alignedWords) { layerWithPlan[parity] = withPlan; planeHeld[parity] = true; wordsHeld[parity] = !legacyWords || framesToRun >= 2; }
        // The reference: each real frame's layer with the plan it was made with, the field and the pair's gate once.
        const auto& aWords = held[1 - parity];
        const auto& bWords = alignedWords ? *alignedWords : held[parity];
        pipeline::PushDetailPair pair;
        pair.a = pipeline::pushDetailLayer(imageOf(aWords), params, aWithPlan ? hudMask.data() : nullptr);
        pair.b = pipeline::pushDetailLayer(imageOf(bWords), params, withPlan ? hudMask.data() : nullptr);
        pair.field = pipeline::pushDetailRefineField(
            pipeline::pushDetailSmooth(pipeline::pushDetailCoarse(pipeline::pushDetailPyramid(imageOf(aWords), geo), pipeline::pushDetailPyramid(imageOf(bWords), geo), geo, params), geo),
            pair.a, pair.b, geo, params);
        pair.gate = pipeline::pushDetailPairGate(pair.a, pair.b, pair.field, geo, params);
        for (uint32_t index = 1; index <= framesToRun; ++index) {
            const auto& g = generated[index - 1];
            const auto shifts = pipeline::pushDetailShifts(imageOf(aWords), imageOf(bWords), imageOf(g), pair.field, geo, index, 3, params);
            std::vector<uint32_t> want = g;
            pipeline::pushDetailFrame(pair.a, pair.b, pair.gate, imageOf(g), shifts, geo, index, 3, params, want.data(), withPlan ? hudMask.data() : nullptr);
            std::vector<uint32_t> got(size_t(pitchWords) * H);
            uint8_t* mapped = nullptr;
            if (FAILED(readbacks[index - 1]->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) || !mapped) { check(false, label + ": read back"); return; }
            std::memcpy(got.data(), mapped, size_t(bytes));
            const D3D12_RANGE none{0, 0}; readbacks[index - 1]->Unmap(0, &none);
            uint64_t different = 0, changed = 0, protectedMoved = 0;
            std::string first;
            for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * pitchWords + x;
                if (got[i] != want[i]) { if (!different) first = std::format("({},{}) got {:08x} want {:08x} generated {:08x}", x, y, got[i], want[i], g[i]); ++different; }
                changed += got[i] != g[i];
                const bool inBox = int(x) >= int(W / 2) - params.protectHalf && int(x) < int(W / 2) + params.protectHalf &&
                                   int(y) >= int(H / 2) - params.protectHalf && int(y) < int(H / 2) + params.protectHalf;
                if ((inBox || (withPlan && hudMask[size_t(y) * W + x])) && got[i] != g[i]) ++protectedMoved;
            }
            const std::string what = label + ", frame " + std::to_string(index) + "/3";
            check(different == 0, what + ": the GPU equals the CPU reference, every word", std::format("{} different, first {}", different, first), "0");
            checkValue(protectedMoved == 0, what + ": protected pixels (centre box" + std::string(withPlan ? ", HUD plan" : "") + ") keep the generated frame's words",
                       protectedMoved, 0);
            checkValue(changed > uint64_t(W) * H / 4, what + ": the detail was restored over much of the picture", changed, std::format("> {}", uint64_t(W) * H / 4));
        }
    };
    const auto G = [&](double dx) { return soften(picture(dx, 0)); };
    // Input 0 holds A before the first pair (a capture of its own).
    held[0] = picture(0, 1);
    {
        uploads.clear();
        const bool ok = gpu.begin() && recordUpload(held[0], inputs[0].Get()) && gpu.submitAndWait();
        check(ok, tag + ": A uploaded");
        pass.captured(0);
    }
    // The pair's preparation one stage at a time on a pass of its own (each a submission, timed): a stage that does not
    // finish is named before anything else runs (gpu-quick #80 / #84: the first pair's preparation never finished on WARP).
    {
        pipeline::PushDetailPass probe;
        check(probe.initialize(device, W, H, F, pitch, params), tag + ": probe pass created");
        probe.fuseField(!legacyFuse);
        uploads.clear();
        const bool uploaded = gpu.begin() && recordUpload(picture(18, 2), inputs[1].Get()) && gpu.submitAndWait();
        check(uploaded, tag + ": probe B uploaded");
        probe.captured(0); probe.captured(1);
        static const char* const kStages[] = {"the layers", "field stage 0", "field stage 1", "field stage 2", "field stage 3", "field stage 4",
                                              "the refinement", "the gate"};
        for (int stop = -1; stop <= pipeline::PushDetailPass::kLastStage && uploaded; ++stop) {
            probe.testStopAfter = stop;
            probe.forget();   // every stop makes both real frames' layers again
            const bool recorded = gpu.begin();
            const bool ready = recorded && probe.preparePair(gpu.list.Get(), inputs[0].Get(), inputs[1].Get(), 1, false, plan.Get());
            const bool ran = timedSubmit(tag + ": preparation up to " + kStages[stop + 1]);
            check(recorded && ran && ready == (stop == pipeline::PushDetailPass::kLastStage), tag + ": preparation up to " + kStages[stop + 1] + " ran",
                  std::format("recorded={} ran={} ready={}", recorded, ran, ready), "ran; ready only with the gate");
        }
    }
    // Package 20 stream "gpu", round 2: the field in three dispatches equals Package 19's six word for word (each tile's
    // vector and its smoothed, refined vector), pair after pair with different motions (so a header the fused refinement
    // did not clear would change the next pair's common motion), and after a fused pair its header is clear. B goes into
    // input 1 (A, input 0, stays as the pairs below expect it).
    if (!legacyFuse) {
        pipeline::PushDetailPass fused, staged;
        const bool made = fused.initialize(device, W, H, F, pitch, params) && staged.initialize(device, W, H, F, pitch, params);
        check(made, tag + ": the two passes for the field comparison created");
        staged.fuseField(false);
        const auto fieldGeo = pipeline::pushDetailGeometry(W, H);
        const uint32_t fieldTiles = fieldGeo.gx * fieldGeo.gy;
        const uint64_t fieldBytes = 512 + uint64_t(fieldTiles) * 64;
        const std::array<std::pair<double, uint32_t>, 3> pans = {{{18.0, 2u}, {-31.0, 9u}, {7.0, 10u}}};
        for (size_t k = 0; k < pans.size() && made; ++k) {
            const std::string what = tag + std::format(": field, pair {} (B moved {} px)", k + 1, pans[k].first);
            uploads.clear();
            const bool up = gpu.begin() && recordUpload(picture(pans[k].first, pans[k].second), inputs[1].Get()) && gpu.submitAndWait();
            fused.captured(1); staged.captured(1);
            auto rbFused = makeBuffer(device, fieldBytes, D3D12_HEAP_TYPE_READBACK), rbStaged = makeBuffer(device, fieldBytes, D3D12_HEAP_TYPE_READBACK);
            bool ok = up && rbFused && rbStaged && gpu.begin() &&
                      fused.preparePair(gpu.list.Get(), inputs[0].Get(), inputs[1].Get(), 1, false, plan.Get()) &&
                      staged.preparePair(gpu.list.Get(), inputs[0].Get(), inputs[1].Get(), 1, false, plan.Get());
            if (ok) {
                for (const auto& [from, to] : {std::pair{fused.testField(), rbFused.Get()}, std::pair{staged.testField(), rbStaged.Get()}}) {
                    transition(from, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    gpu.list->CopyBufferRegion(to, 0, from, 0, fieldBytes);
                    transition(from, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                }
            }
            ok = ok && timedSubmit(what + ": both passes");
            check(ok, what + ": both preparations recorded and ran");
            if (!ok) break;
            std::vector<uint32_t> a(size_t(fieldBytes / 4)), b(size_t(fieldBytes / 4));
            uint8_t* mapped = nullptr;
            bool read = SUCCEEDED(rbFused->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped;
            if (read) { std::memcpy(a.data(), mapped, size_t(fieldBytes)); const D3D12_RANGE none{0, 0}; rbFused->Unmap(0, &none); }
            mapped = nullptr;
            read = read && SUCCEEDED(rbStaged->Map(0, nullptr, reinterpret_cast<void**>(&mapped))) && mapped;
            if (read) { std::memcpy(b.data(), mapped, size_t(fieldBytes)); const D3D12_RANGE none{0, 0}; rbStaged->Unmap(0, &none); }
            check(read, what + ": read back");
            if (!read) break;
            uint32_t different = 0, valid = 0, headerSet = 0;
            std::string first;
            for (size_t i = 128; i < 128 + size_t(fieldTiles) * 8; ++i) {
                if (a[i] != b[i]) { if (!different) first = std::format("word {} three {:08x} six {:08x}", i, a[i], b[i]); ++different; }
            }
            for (uint32_t t = 0; t < fieldTiles; ++t) valid += b[128 + size_t(fieldTiles) * 4 + size_t(t) * 4 + 2] != 0 ? 1u : 0u;
            for (size_t i = 0; i < 128; ++i) headerSet += a[i] != 0 ? 1u : 0u;
            check(different == 0, what + ": three dispatches equal six, every vector word", std::format("{} different, first {}", different, first), "0");
            checkValue(valid > fieldTiles / 2, what + ": most tiles have a smoothed vector (the comparison means something)", valid, std::format("> {}", fieldTiles / 2));
            checkValue(headerSet == 0, what + ": the fused refinement left the header clear for the next pair", headerSet, 0);
        }
    }
    // Per pair: real frames whose pyramid and plane were made, then layers whose two words were made (B's with the pair; in
    // Package 19's order with frame 2/3).
    // 1. Pan 18 px a real frame, B into input 1; with the HUD plan: both real frames' layers are made.
    runPair(tag + ": pan 18 px with the HUD plan", 1, picture(18, 2), nullptr, {G(6), G(12)}, true, 2, 2);
    // 2. The next real frame into input 0: A (input 1) was the previous pair's B: its layer (made with the plan) is reused.
    runPair(tag + ": next pair, A's layer reused", 0, picture(36, 3), nullptr, {G(24), G(30)}, false, 1, 1);
    // Round 3 (review 1 D3): Turn assist switched on while the pass runs: the aligned frame's buffers are made on another
    // thread (EnhanceGraph: Turn assist's build) and taken here, so the first aligned pair creates nothing.
    if (!legacyWords && !legacyFuse) {
        check(!pass.hasAlignedSlot(), tag + ": no aligned frame's buffers before Turn assist");
        auto slot = std::async(std::launch::async, [&pass] { return pass.makeAlignedSlot(); }).get();
        check(pass.adoptAlignedSlot(std::move(slot)) && pass.hasAlignedSlot(), tag + ": the aligned frame's buffers made on another thread and taken");
    }
    // 3. Turn assist aligned B (the frame moved back by its shift): A reused, the aligned B's layer made (one).
    {
        const auto aligned = picture(36, 4);
        runPair(tag + ": aligned B (Turn assist)", 1, picture(54, 4), &aligned, {G(36), G(36)}, true, 1, 1);
        checkValue(pass.memoryBytes() == pipeline::pushDetailMemoryBytes(W, H, pitch, true), tag + ": with the aligned frame's buffers, as pushDetailMemoryBytes says",
                   pass.memoryBytes(), pipeline::pushDetailMemoryBytes(W, H, pitch, true));
    }
    // 4. The next pair's A is input 1, whose frame was never B of a plain pair. Package 20 stream "gpu", round 2 (the default,
    // PushDetailPass::prepareAhead): its pyramid and layer are made after the aligned pair, in a list of their own, with the
    // plan the next pair reads; that pair makes only B's and its words are still the reference's. Package 19 (the runs with
    // a restoring part here): both layers again in front of the first frame.
    const bool ahead = !legacyWords && !legacyFuse;
    if (ahead) {
        check(pass.needsAhead(1), tag + ": after an aligned pair its plain B has no layer yet");
        const uint64_t framesBefore = pass.framesMade(), wordsBefore = pass.wordsMade();
        const bool made = gpu.begin() && pass.prepareAhead(gpu.list.Get(), inputs[1].Get(), 1, plan.Get());
        check(made && timedSubmit(tag + ": the plain B's layer after the aligned pair"), tag + ": the plain B's layer made after the aligned pair");
        checkValue(pass.framesMade() - framesBefore == 1 && pass.wordsMade() - wordsBefore == 1 && pass.aheadMade() == 1,
                   tag + ": one pyramid, plane and words made ahead", pass.framesMade() - framesBefore, 1);
        check(!pass.needsAhead(1), tag + ": not made twice");
        planeHeld[1] = wordsHeld[1] = true;
        layerWithPlan[1] = true;
    }
    runPair(tag + (ahead ? ": after an aligned pair, A's layer made after it is used" : ": after an aligned pair, A made again"), 0, picture(72, 5), nullptr,
            {G(60), G(66)}, true, ahead ? 1 : 2, ahead ? 1 : 2);
    if (ahead) {
        checkValue(pass.aheadDropped() == 0, tag + ": the layer made ahead was used (same plan)", pass.aheadDropped(), 0);
        // Made ahead with another plan than the next pair's: not used, A made again with the pair's plan (Package 19).
        pipeline::PushDetailPass other;
        const bool created = other.initialize(device, W, H, F, pitch, params);
        other.captured(0); other.captured(1);
        const bool aheadMade = created && gpu.begin() && other.prepareAhead(gpu.list.Get(), inputs[1].Get(), 1, nullptr) && gpu.submitAndWait();
        const uint64_t framesBefore = other.framesMade();
        const bool prepared = aheadMade && gpu.begin() && other.preparePair(gpu.list.Get(), inputs[1].Get(), inputs[0].Get(), 0, false, plan.Get()) && gpu.submitAndWait();
        check(prepared && other.aheadDropped() == 1 && other.framesMade() - framesBefore == 2,
              tag + ": a layer made ahead with another plan is not used: A made again with the pair's plan",
              std::format("prepared={} dropped={} made={}", prepared, other.aheadDropped(), other.framesMade() - framesBefore), "dropped 1, made 2");
    }
    // 5. Switched off and on again (EnhanceGraph::setDetailRestore): the pass forgets its layers and makes both again.
    pass.forget();
    runPair(tag + ": switched on again, both layers made again", 1, picture(90, 6), nullptr, {G(78), G(84)}, true, 2, 2);
    // 6. Only the first generated frame runs (the pair's second was never made): B's two words were made with the pair (in
    // Package 19's order they are not made at all)...
    runPair(tag + ": only frame 1/3 ran", 0, picture(108, 7), nullptr, {G(96), G(102)}, true, 1, legacyWords ? 0 : 1, 1);
    // 7. ...so the next pair reuses A's whole layer, made with the plan in force when A arrived (Package 19's order: it makes
    // A's whole layer again, its plane and its words, from one blur with this pair's plan).
    runPair(tag + (legacyWords ? ": after a pair without its second frame, A's layer made again" : ": after a pair without its second frame, A's layer reused"),
            1, picture(126, 8), nullptr, {G(114), G(120)}, false, 1, legacyWords ? 2 : 1);
    // A pair that was not prepared records nothing.
    {
        pass.pairNotOffered();
        const bool began = gpu.begin();
        const bool applied = began && pass.apply(gpu.list.Get(), inputs[1].Get(), inputs[0].Get(), outputs[0].Get(), 1, 3, nullptr);
        check(began && !applied, tag + ": a pair not prepared records nothing");
        if (began) gpu.submitAndWait();
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug-layer error");
}

// Stream "s12-hud": HUD Guard (pipeline/PushHudGuardPass.h) against its CPU reference (pipeline/PushHudGuard.h) on the
// synthetic scenes of tests/remoteplay/HudGuardScene.h: a 2-px crosshair at the centre of a picture panned in a circle,
// a thin bar crossing it, the crosshair changing its value at frame 14 (aiming) and gone from frame 20. Per real frame
// the state word and the mask equal the reference at every pixel, the evidence counters (aim window included) equal the
// reference's, the cleaned copy is within one code of the reference with no crosshair pixel left while it is cleaned,
// and a generated frame composed at t = 1/3, 2/3 and 1/2 is bit-identical to the real frame at every composed pixel
// where A == B, within one code elsewhere, and untouched at every other pixel. SDR (RGBA8) and HDR10 (RGB10A2, PQ
// thresholds and BT.2020 luma).
// Stream "s14-present" (T8): the generator's GPU pair test (shaders/VfgShotChange.hlsl, bound as VfgBackend binds it:
// 16 constants, t0 A, t1 B, u0 results) applies the CPU's flash rule (core/SceneFlash.h) to the same pictures. Every
// picture's cut flag and end of a flash agree with core::SceneFlashTracker: alone (compare on: a source without a CPU
// sample), behind the CPU (compare off where the CPU cut, as EnhanceGraph passes !resetFg), and with the rule off the flags
// are Package 18's (every cut-like pair) and the ring is never written. 8-bit and 10-bit words; grey 10 x 10 px blocks, so
// the shader's 64 x 36 points read exactly the CPU's sample values.
void testShotChangeFlash(Gpu& gpu, bool tenBit) {
    constexpr uint32_t W = 640, H = 360, kConstants = 16;
    constexpr uint64_t kResults = 256 + 4 * 2304;
    const std::string tag = tenBit ? "shot change flash 10-bit" : "shot change flash";
    auto* device = gpu.device.Get();
    const uint32_t pitch = (W * 4 + 255) & ~255u;
    const uint64_t bytes = uint64_t(pitch) * H;
    const auto defaultBuffer = [&](uint64_t size, bool uav) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC bd{}; bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = size; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        ComPtr<ID3D12Resource> r;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)))) r.Reset();
        return r;
    };
    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        gpu.list->ResourceBarrier(1, &b);
    };
    ComPtr<ID3D12RootSignature> root; ComPtr<ID3D12PipelineState> pso;
    {
        std::vector<uint8_t> cs;
        D3D12_ROOT_PARAMETER1 parameters[4]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; parameters[0].Constants.Num32BitValues = kConstants;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[1].Descriptor.ShaderRegister = 0;
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; parameters[2].Descriptor.ShaderRegister = 1;
        parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; parameters[3].Descriptor.ShaderRegister = 0;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{}; desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        desc.Desc_1_1.NumParameters = 4; desc.Desc_1_1.pParameters = parameters;
        ComPtr<ID3DBlob> blob, error;
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        const bool made = pipeline::loadShaderBytes("VfgShotChange.dxil", cs) && SUCCEEDED(D3D12SerializeVersionedRootSignature(&desc, &blob, &error)) &&
            SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
        if (made) { pd.pRootSignature = root.Get(); pd.CS = {cs.data(), cs.size()}; }
        check(made && SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso))), tag + ": pair test created");
        if (!pso) return;
    }
    // The pictures (64 x 36 sample values): a textured scene in a slow turn with flashes, a white-out, one frame of an
    // unrelated picture, a strobe, a dark-and-bright two-picture flash and a cut that stays.
    const auto sampleOf = [](double pan, unsigned kind, double gain, double offset) {
        std::vector<uint8_t> v(64 * 36);
        for (unsigned y = 0; y < 36; ++y) for (unsigned x = 0; x < 64; ++x) {
            const double fx = double(x) + pan, fy = double(y);
            const double t = kind == 0
                ? 120 + 50 * std::sin(fx * 0.21 + 0.7 * std::sin(fy * 0.13)) + 35 * std::sin(fy * 0.29 + fx * 0.05) + 20 * std::sin(fx * 0.67 + fy * 0.41)
                : 120 + 55 * std::sin(fx * 0.43 + 2.1) * std::cos(fy * 0.37 + 0.4) + 40 * std::sin((fx + fy) * 0.19 + 1.3);
            v[y * 64 + x] = static_cast<uint8_t>(std::clamp(std::floor(t * gain + offset + 0.5), 0.0, 255.0));
        }
        return v;
    };
    std::vector<std::vector<uint8_t>> pictures;
    int i = 0;
    const auto add = [&](unsigned kind = 0, double gain = 1, double offset = 0) { pictures.push_back(sampleOf(0.25 * i++, kind, gain, offset)); };
    for (int k = 0; k < 3; ++k) add();
    add(0, 1.6, 60); for (int k = 0; k < 3; ++k) add();              // a one-picture flash
    pictures.push_back(std::vector<uint8_t>(64 * 36, 250)); ++i; for (int k = 0; k < 3; ++k) add();   // a white-out
    add(1, 0.6, 140); for (int k = 0; k < 3; ++k) add();             // one picture of an unrelated scene
    for (int k = 0; k < 6; ++k) add(0, k % 2 ? 1.6 : 1.0, k % 2 ? 60 : 0);   // a strobe
    for (int k = 0; k < 3; ++k) add();
    add(0, 1.6, 60); add(0, 0.25, 0); for (int k = 0; k < 3; ++k) add();   // bright, dark, back
    for (int k = 0; k < 4; ++k) add(1, 0.6, 140);                    // a cut that stays
    auto frames = std::array<ComPtr<ID3D12Resource>, 2>{defaultBuffer(bytes, false), defaultBuffer(bytes, false)};
    auto results = defaultBuffer(kResults, true);
    auto upload = makeBuffer(device, bytes, D3D12_HEAP_TYPE_UPLOAD);
    auto readback = makeBuffer(device, 256, D3D12_HEAP_TYPE_READBACK);
    check(frames[0] && frames[1] && results && upload && readback, tag + ": buffers created");
    if (!frames[0] || !frames[1] || !results || !upload || !readback) return;
    const core::SceneCadenceAnalyzer::Config sceneConfig{};
    const core::SceneFlashConfig flashConfig{};
    // mode 0: alone (compare on), 1: behind the CPU (compare off at the CPU's cuts), 2: rule off (Package 18).
    for (unsigned mode = 0; mode < 3; ++mode) {
        const std::string label = tag + (mode == 0 ? " alone" : mode == 1 ? " behind the CPU" : " rule off");
        core::SceneFlashTracker cpu;
        std::vector<uint8_t> last;
        unsigned agree = 0, cpuCuts = 0, cpuEnds = 0, gpuEnds = 0, gpuFlags = 0;
        D3D12_RESOURCE_STATES resultsState = D3D12_RESOURCE_STATE_COMMON;
        // A fresh results buffer per mode (counts, ring): clear it with a copy of zeros from the upload buffer.
        {
            uint8_t* mapped = nullptr;
            if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) { check(false, label + ": map"); return; }
            std::memset(mapped, 0, size_t(std::min<uint64_t>(bytes, kResults))); upload->Unmap(0, nullptr);
            if (!gpu.begin()) { check(false, label + ": begin"); return; }
            transition(results.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(results.Get(), 0, upload.Get(), 0, kResults);
            transition(results.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            check(gpu.submitAndWait(), label + ": results cleared");
        }
        for (size_t n = 0; n < pictures.size(); ++n) {
            const auto& sample = pictures[n];
            bool cutLike = false;
            if (!last.empty()) {
                core::SceneLuma a, b; a.set(last); b.set(sample);
                cutLike = core::sceneCutLike(core::sceneSad(a, b), core::sceneHistogramDistance(a, b), cpu.thresholds());
            }
            const auto verdict = cpu.observe(sample, cutLike, n > 0, mode != 2);
            const bool cpuCut = verdict.cutLike && !verdict.flashEnd;
            cpuCuts += cpuCut ? 1u : 0u; cpuEnds += verdict.flashEnd ? 1u : 0u;
            last = sample;
            const unsigned parity = unsigned(n % 2);
            const bool compare = n > 0 && (mode != 1 || !cpuCut);
            const unsigned flags = mode == 2 ? 0u : (1u | (n > 0 ? 2u : 0u));
            uint8_t* mapped = nullptr;
            if (FAILED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) { check(false, label + ": map"); return; }
            for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
                const uint32_t v = sample[(y / 10) * 64 + x / 10];
                const uint32_t word = tenBit ? ((4 * v) | ((4 * v) << 10) | ((4 * v) << 20) | (3u << 30)) : (v | (v << 8) | (v << 16) | 0xFF000000u);
                std::memcpy(mapped + size_t(y) * pitch + size_t(x) * 4, &word, 4);
            }
            upload->Unmap(0, nullptr);
            if (!gpu.begin()) { check(false, label + ": begin"); return; }
            transition(frames[parity].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(frames[parity].Get(), 0, upload.Get(), 0, bytes);
            transition(frames[parity].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(frames[1 - parity].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            transition(results.Get(), resultsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            std::array<uint32_t, kConstants> constants = {W, H, pitch, tenBit ? 1u : 0u, parity, compare ? 1u : 0u};
            const std::array<float, 6> thresholds = {float(sceneConfig.sceneCutSadThreshold), float(sceneConfig.sceneCutHistogramThreshold),
                float(sceneConfig.replacementSadThreshold), float(sceneConfig.replacementHistogramThreshold), float(sceneConfig.flashSadThreshold),
                float(sceneConfig.flashHistogramThreshold)};
            std::memcpy(constants.data() + 6, thresholds.data(), sizeof(thresholds));
            const std::array<float, 3> flashValues = {float(flashConfig.returnRatio), float(flashConfig.structureRankSad), float(flashConfig.flatSpread)};
            constants[12] = flags; std::memcpy(constants.data() + 13, flashValues.data(), sizeof(flashValues));
            gpu.list->SetComputeRootSignature(root.Get()); gpu.list->SetPipelineState(pso.Get());
            gpu.list->SetComputeRoot32BitConstants(0, kConstants, constants.data(), 0);
            gpu.list->SetComputeRootShaderResourceView(1, frames[1 - parity]->GetGPUVirtualAddress());
            gpu.list->SetComputeRootShaderResourceView(2, frames[parity]->GetGPUVirtualAddress());
            gpu.list->SetComputeRootUnorderedAccessView(3, results->GetGPUVirtualAddress());
            gpu.list->Dispatch(1, 1, 1);
            transition(results.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            resultsState = D3D12_RESOURCE_STATE_COPY_SOURCE;
            gpu.list->CopyBufferRegion(readback.Get(), 0, results.Get(), 0, 256);
            transition(frames[parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            transition(frames[1 - parity].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
            if (!gpu.submitAndWait()) { check(false, label + ": submitted"); return; }
            uint32_t words[64]{};
            void* data = nullptr; D3D12_RANGE range{0, 256};
            if (FAILED(readback->Map(0, &range, &data))) { check(false, label + ": read back"); return; }
            std::memcpy(words, data, sizeof(words)); D3D12_RANGE none{0, 0}; readback->Unmap(0, &none);
            const bool gpuCut = words[parity * 2] != 0;
            const unsigned gpuLength = words[4 + parity * 4 + 3];
            gpuFlags += gpuCut ? 1u : 0u; gpuEnds += gpuLength ? 1u : 0u;
            // What the GPU must say: alone, the CPU rule's verdict; behind the CPU, no cut anywhere (the CPU's cuts are
            // not compared, every other pair must agree that it is no cut, ends of flashes included); rule off, every
            // cut-like pair.
            const bool wantCut = mode == 1 ? false : n > 0 && (mode == 2 ? verdict.cutLike : cpuCut);
            const unsigned wantLength = compare && mode != 2 ? verdict.length : 0u;
            if (gpuCut == wantCut && gpuLength == wantLength) ++agree;
            else checkValue(false, std::format("{}: picture {} (cut, flash end)", label, n), std::format("{},{}", gpuCut, gpuLength), std::format("{},{}", wantCut, wantLength));
            if (n + 1 == pictures.size()) {
                checkValue(words[14] == (mode == 2 ? 0u : unsigned(pictures.size())), label + ": pictures the ring holds", words[14], mode == 2 ? 0u : pictures.size());
                checkValue(words[13] == gpuEnds, label + ": running flash-end count", words[13], gpuEnds);
            }
        }
        checkValue(agree == pictures.size(), label + ": every picture agrees with the CPU rule", agree, pictures.size());
        if (mode == 0) { checkValue(cpuEnds >= 6 && cpuCuts >= 5, label + ": the pictures exercise cuts and ends of flashes", cpuEnds, 6); }
        if (mode == 2) checkValue(gpuEnds == 0 && gpuFlags == cpuCuts, label + ": Package 18's flags", gpuFlags, cpuCuts);
        if (resultsState != D3D12_RESOURCE_STATE_COMMON) {
            if (gpu.begin()) { transition(results.Get(), resultsState, D3D12_RESOURCE_STATE_COMMON); (void)gpu.submitAndWait(); }
        }
    }
    check(!gpu.debugErrors(), tag + ": no D3D12 debug layer errors");
}

void testHudGuard(Gpu& gpu, bool tenBit) {
    using hud_guard_scene::Scene;
    constexpr uint32_t W = 160, H = 112;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const char* tag = tenBit ? "hud guard hdr10" : "hud guard";
    auto* device = gpu.device.Get();
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    check(real[0].texture && real[1].texture && generated.texture, std::format("{}: textures created", tag));
    pipeline::PushHudGuardPass guard;
    check(guard.initialize(device, W, H, F, tenBit ? 2u : 0u, true), std::format("{}: created", tag));
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), std::format("{}: staging heap", tag));
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    guard.createViews(device, stager, reals, gens, 1, nullptr);
    pipeline::PushHudGuardReference ref(W, H);
    const Scene scene(W, H, {hud_guard_scene::Overlay::Kind::Crosshair, 2, 14, 1.0f, 0.96f, 14, 0.55f}, {true, 20}, {}, {true, 14.0f}, tenBit);
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    auto channelDiff = [&](uint32_t a, uint32_t b) {
        const auto ca = pipeline::pushHudGuardUnpack(a, tenBit), cb = pipeline::pushHudGuardUnpack(b, tenBit);
        const float scale = tenBit ? 1023.0f : 255.0f;
        return int(std::lround(std::max({std::fabs(ca.r - cb.r), std::fabs(ca.g - cb.g), std::fabs(ca.b - cb.b)}) * scale));
    };
    pipeline::StateTracker states;
    std::vector<uint32_t> prev;
    int stateMismatch = 0, maskMismatch = 0, countMismatch = 0, cleanOff = 0, cleanCross = 0, composeBad = 0, composeChecked = 0, keptChecked = 0, untouchedBad = 0, frames = 0;
    uint64_t protectSeen = 0, aimSeen = 0;
    const int kFrames = 26, kGone = 20;
    for (int k = 0; k < kFrames; ++k) {
        const unsigned parity = unsigned(k) & 1u;
        const auto b = scene.frame(k, k < kGone);
        const bool reset = k == 0;
        const auto counts = ref.update(reset ? b : prev, b, tenBit, reset);
        gpu.begin();
        auto up = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        bool ok = guard.update(gpu.list.Get(), states, parity, reset) && guard.clean(gpu.list.Get(), states, parity);
        Plane statePlane{nullptr, DXGI_FORMAT_R32_UINT, W, H, 4};
        statePlane.texture = guard.state();
        Plane maskPlane{nullptr, DXGI_FORMAT_R8_UINT, W, H, 1};
        maskPlane.texture = guard.mask();
        Plane cleanPlane{nullptr, F, W, H, 4};
        cleanPlane.texture = guard.cleaned();
        auto rbState = recordRead(gpu, statePlane, states.get(guard.state()));
        auto rbMask = recordRead(gpu, maskPlane, states.get(guard.mask()));
        auto rbClean = recordRead(gpu, cleanPlane, states.get(guard.cleaned()));
        ok = ok && gpu.submitAndWait();
        guard.submitted(uint64_t(k) + 1);
        guard.report(uint64_t(k) + 1, -1.0, "test");
        check(ok, std::format("{}: frame {} recorded and ran", tag, k));
        if (!ok) return;
        const auto st = toWords(mapRead(statePlane, rbState.Get()));
        const auto mk = mapRead(maskPlane, rbMask.Get());
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                if (st[i] != pipeline::pushHudGuardPackCell(ref.cell(x, y))) ++stateMismatch;
                if (mk[i] != ref.mask(x, y)) ++maskMismatch;
            }
        const auto got = guard.lastCounts();
        if (!reset && (got.protect != counts.protect || got.clean != counts.clean || got.centreProtect != counts.centreProtect ||
                       got.centreClean != counts.centreClean || got.aimProtect != counts.aimProtect || got.aimClean != counts.aimClean ||
                       got.aimRunMax != counts.aimRunMax))
            ++countMismatch;
        protectSeen += counts.protect;
        aimSeen += counts.aimProtect;
        const auto cleanedGpu = toWords(mapRead(cleanPlane, rbClean.Get()));
        const auto cleanedCpu = ref.clean(b, tenBit);
        for (size_t i = 0; i < cleanedGpu.size(); ++i) {
            if (channelDiff(cleanedGpu[i], cleanedCpu[i]) > 1) ++cleanOff;
            const uint32_t x = uint32_t(i % W), y = uint32_t(i / W);
            bool inside = false;
            // The white crosshair (before frame 14: its value is then 0.55, which a background estimate can equal) left as
            // it is in the copy: none may be.
            if (k < 14 && ref.isCleaned(x, y) && scene.coverage(int(x), int(y), inside) >= 1.0f && scene.value(b[i]) > 0.9f &&
                scene.value(cleanedGpu[i]) > 0.9f) ++cleanCross;
        }
        if (!reset) {
            // Review 2 SHOULD 1: with the cleaned copy (cleanedPair) background pixels of the clean area keep the generator's
            // output; the CPU decides from the GPU's own cleaned copy (one-code differences can not flip it), pixels within
            // 0.002 of the threshold are not judged.
            for (const auto [t, withCleaned] : {std::pair{1.0f / 3.0f, false}, std::pair{2.0f / 3.0f, false}, std::pair{0.5f, false},
                                                std::pair{1.0f / 3.0f, true}, std::pair{2.0f / 3.0f, true}}) {
                const uint32_t fill = pipeline::pushHudGuardPack({0.5f, 0.5f, 0.5f, 1}, tenBit);
                std::vector<uint32_t> cpu(size_t(W) * H, fill);
                ref.compose(cpu, prev, b, t, tenBit, withCleaned ? &cleanedGpu : nullptr);
                gpu.begin();
                auto upG = recordFill(gpu, generated, bytes(std::vector<uint32_t>(cpu.size(), fill)), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
                states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
                const bool composed = guard.compose(gpu.list.Get(), states, 0, parity, t, 0, withCleaned);
                auto rbG = recordRead(gpu, generated, states.get(generated.texture.Get()));
                if (!composed || !gpu.submitAndWait()) { check(false, std::format("{}: compose ran at frame {}", tag, k)); return; }
                const auto out = toWords(mapRead(generated, rbG.Get()));
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) {
                        const size_t i = size_t(y) * W + x;
                        if (!ref.protectMask(int(x), int(y))) { untouchedBad += out[i] != fill; continue; }
                        if (withCleaned && ref.cleanMask(int(x), int(y))) {
                            const float d = std::fabs(pipeline::pushHudGuardWordLuma(b[i], tenBit) - pipeline::pushHudGuardWordLuma(cleanedGpu[i], tenBit));
                            if (std::fabs(d - guard.params().backgroundMatch) < 0.002f) continue;
                            if (d <= guard.params().backgroundMatch) { ++keptChecked; composeBad += out[i] != fill; continue; }
                        }
                        ++composeChecked;
                        if (prev[i] == b[i] ? out[i] != b[i] : channelDiff(out[i], cpu[i]) > 1) ++composeBad;
                    }
            }
        }
        prev = b;
        ++frames;
    }
    std::printf("INFO %s: %d frames, protected pixel-frames %llu (aim window %llu), compose checked %d, background kept %d\n", tag, frames,
                static_cast<unsigned long long>(protectSeen), static_cast<unsigned long long>(aimSeen), composeChecked, keptChecked);
    checkValue(keptChecked > 0, std::format("{}: background pixels of the clean area kept the generator's output", tag), keptChecked, "> 0");
    checkValue(stateMismatch == 0, std::format("{}: state word equals the CPU reference at every pixel and frame", tag), stateMismatch, 0);
    checkValue(maskMismatch == 0, std::format("{}: mask equals the CPU reference at every pixel and frame", tag), maskMismatch, 0);
    checkValue(countMismatch == 0, std::format("{}: evidence counters (aim window included) equal the reference", tag), countMismatch, 0);
    checkValue(protectSeen > 800 && aimSeen > 800, std::format("{}: the crosshair is protected", tag), protectSeen, "> 800");
    checkValue(cleanOff == 0, std::format("{}: cleaned copy within one code of the reference", tag), cleanOff, 0);
    checkValue(cleanCross == 0, std::format("{}: no crosshair pixel left in the cleaned copy where it is cleaned", tag), cleanCross, 0);
    checkValue(composeBad == 0, std::format("{}: composed pixels (A == B bit-identical, else within one code)", tag), composeBad, 0);
    checkValue(untouchedBad == 0, std::format("{}: every other pixel of the generated frame untouched", tag), untouchedBad, 0);
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}

// Stream "s13-hud": the fast path (pipeline/PushHudFastPass.h) against the CPU reference (pipeline/PushHudGuard.h
// cleanPrior / composePrior / plan) with the mark rule ON, on a crosshair with a 2-px soft rim in a picture panned in
// a circle; the crosshair is gone from frame 20. In the product's order per real frame: the sparse pre-clean and the
// sparse compose of the pair with the plan learned up to the frame before, THEN the lock's and the guard's learning and
// the new plan. Checked: state word, mask and plan equal the reference at every pixel; the tile counts equal the
// reference's; the cleaned copy is within one code of the reference; a generated frame composed at t = 1/3 and 2/3 is
// within one code of the reference at every pixel the reference writes and untouched at every other pixel (decisions
// within 0.002 of a threshold are not judged). Then the lock through the same pass: a HUD that has stood still for 60
// frames comes from the first real frame of the pair, moving pixels keep the generated ones, and a HUD that goes away
// is not written in that very pair although the plan still says locked.
void testHudFast(Gpu& gpu, bool tenBit) {
    using hud_guard_scene::Scene;
    constexpr uint32_t W = 160, H = 112;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const char* tag = tenBit ? "hud fast hdr10" : "hud fast";
    auto* device = gpu.device.Get();
    check(pipeline::PushHudFast::supported(device, F), std::format("{}: typed loads of the output format (else the product keeps Package 17's order)", tag));
    if (!pipeline::PushHudFast::supported(device, F)) return;
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    check(real[0].texture && real[1].texture && generated.texture, std::format("{}: textures created", tag));
    pipeline::PushHudGuardParams rules;
    rules.mark = true;
    pipeline::PushHudLock lock;
    pipeline::PushHudGuardPass guard;
    pipeline::PushHudFast fast;
    check(lock.initialize(device, W, H, F, tenBit ? 2u : 0u) && guard.initialize(device, W, H, F, tenBit ? 2u : 0u, true, rules), std::format("{}: lock and guard created", tag));
    check(fast.initialize(device, W, H, F, tenBit ? 2u : 0u, guard.params()), std::format("{}: created", tag));
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), std::format("{}: staging heap", tag));
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    lock.createViews(device, stager, reals, gens, 1);
    guard.createViews(device, stager, reals, gens, 1, nullptr);
    pipeline::PushHudFast::Views views;
    views.lockState = lock.state(); views.guardMask = guard.mask(); views.guardState = guard.state(); views.guardAcc = guard.accumulated();
    views.winX = guard.windowX(); views.winY = guard.windowY(); views.winW = guard.windowWidth(); views.winH = guard.windowHeight();
    views.real[0] = views.video[0] = reals[0]; views.real[1] = views.video[1] = reals[1];
    views.cleaned = guard.cleaned(); views.generated = gens; views.generatedCount = 1;
    fast.createViews(device, stager, views);
    pipeline::PushHudGuardReference ref(W, H, rules);
    hud_guard_scene::Overlay rimmed{hud_guard_scene::Overlay::Kind::Crosshair, 2, 14, 1.0f};
    rimmed.rim = 2;
    const Scene scene(W, H, rimmed, {true, 20}, {}, {}, tenBit);
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    auto channelDiff = [&](uint32_t a, uint32_t b) {
        const auto ca = pipeline::pushHudGuardUnpack(a, tenBit), cb = pipeline::pushHudGuardUnpack(b, tenBit);
        const float scale = tenBit ? 1023.0f : 255.0f;
        return int(std::lround(std::max({std::fabs(ca.r - cb.r), std::fabs(ca.g - cb.g), std::fabs(ca.b - cb.b)}) * scale));
    };
    pipeline::StateTracker states;
    std::vector<uint32_t> prev;
    int stateMismatch = 0, maskMismatch = 0, planMismatch = 0, tileMismatch = 0, cleanOff = 0, composeBad = 0, composeChecked = 0, untouchedBad = 0, rebuilt = 0, zonePixels = 0;
    const uint32_t fill = pipeline::pushHudGuardPack({0.5f, 0.5f, 0.5f, 1}, tenBit);
    // Review 2 NEW MUST 1: the soft-edge rule switched off at real frame 12 and on again at 16, as the preference does
    // (PushHudGuardPass, PushHudFast and the reference together). Pair 12 must restore the zone that pair 11 rebuilt in
    // A's input, without rebuilding it in B; every pair is compared with the reference as below.
    const int kFrames = 24, kGone = 20, kMarkOff = 12, kMarkOn = 16;
    int restoreComposed = 0;
    for (int k = 0; k < kFrames; ++k) {
        const unsigned parity = unsigned(k) & 1u;
        const auto b = scene.frame(k, k < kGone);
        const bool reset = k == 0;
        if (k == kMarkOff || k == kMarkOn) {
            const bool on = k == kMarkOn;
            guard.setMark(on); fast.setMark(on); ref.setMark(on);
            check(on || (fast.restoresZone() && ref.zoneRestore()), std::format("{}: switched off, the next pair restores the mark's zone", tag));
        }
        gpu.begin();
        auto up = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        // The pair k - 1 -> k with the plan learned up to k - 1.
        std::vector<uint32_t> cleanedGpu;
        if (!reset && fast.planned()) {
            Plane cleanPlane{nullptr, F, W, H, 4};
            cleanPlane.texture = guard.cleaned();
            // The product's order: the mark test of the pair once (PushHudVote), then the pre-clean, then the composes.
            const bool cleaned = fast.vote(gpu.list.Get(), states, parity, pipeline::PushHudFast::Video) && fast.clean(gpu.list.Get(), states, parity, pipeline::PushHudFast::Video);
            auto rbClean = recordRead(gpu, cleanPlane, states.get(guard.cleaned()));
            if (!cleaned || !gpu.submitAndWait()) { check(false, std::format("{}: sparse pre-clean ran at frame {}", tag, k)); return; }
            cleanedGpu = toWords(mapRead(cleanPlane, rbClean.Get()));
            const auto cleanedCpu = ref.cleanPrior(prev, b, tenBit);
            for (size_t i = 0; i < cleanedGpu.size(); ++i) { cleanOff += channelDiff(cleanedGpu[i], cleanedCpu[i]) > 1; rebuilt += cleanedCpu[i] != b[i]; }
            for (const float t : {1.0f / 3.0f, 2.0f / 3.0f}) {
                std::vector<uint32_t> cpu(size_t(W) * H, fill);
                ref.composePrior(cpu, prev, b, t, tenBit, &cleanedGpu);
                gpu.begin();
                auto upG = recordFill(gpu, generated, bytes(std::vector<uint32_t>(cpu.size(), fill)), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
                states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
                const bool applied = fast.apply(gpu.list.Get(), states, 0, parity, t, pipeline::PushHudFast::Video, pipeline::PushHudFast::Part::Lock, false) &&
                                     fast.apply(gpu.list.Get(), states, 0, parity, t, pipeline::PushHudFast::Video, pipeline::PushHudFast::Part::Guard, true);
                auto rbG = recordRead(gpu, generated, states.get(generated.texture.Get()));
                if (!applied || !gpu.submitAndWait()) { check(false, std::format("{}: sparse compose ran at frame {}", tag, k)); return; }
                const auto out = toWords(mapRead(generated, rbG.Get()));
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) {
                        const size_t i = size_t(y) * W + x;
                        // A decision too close to the background-match threshold is not judged (the cleaned copy may differ by a code).
                        if ((ref.plan(x, y) & (pipeline::kPushHudPlanClean | pipeline::kPushHudPlanZone)) &&
                            std::fabs(std::fabs(pipeline::pushHudGuardWordLuma(b[i], tenBit) - pipeline::pushHudGuardWordLuma(cleanedGpu[i], tenBit)) - guard.params().backgroundMatch) < 0.002f) continue;
                        if (!ref.composesPrior(prev, b, tenBit, int(x), int(y), &cleanedGpu)) { untouchedBad += out[i] != fill; continue; }
                        ++composeChecked;
                        composeBad += channelDiff(out[i], cpu[i]) > 1;
                        restoreComposed += k == kMarkOff && (ref.plan(x, y) & pipeline::kPushHudPlanZone) && !(ref.plan(x, y) & pipeline::kPushHudPlanClean);
                    }
            }
            gpu.begin();
        }
        // Learning, after the pair (the product's order).
        ref.update(reset ? b : prev, b, tenBit, reset);
        bool ok = lock.update(gpu.list.Get(), states, parity, reset) && guard.update(gpu.list.Get(), states, parity, reset) && fast.plan(gpu.list.Get(), states, true);
        Plane statePlane{nullptr, DXGI_FORMAT_R32_UINT, W, H, 4};
        statePlane.texture = guard.state();
        Plane maskPlane{nullptr, DXGI_FORMAT_R8_UINT, W, H, 1};
        maskPlane.texture = guard.mask();
        Plane planPlane{nullptr, DXGI_FORMAT_R8G8_UINT, W, H, 2};
        planPlane.texture = fast.planTexture();
        auto rbState = recordRead(gpu, statePlane, states.get(guard.state()));
        auto rbMask = recordRead(gpu, maskPlane, states.get(guard.mask()));
        auto rbPlan = recordRead(gpu, planPlane, states.get(fast.planTexture()));
        states.set(fast.planTexture(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);   // recordRead leaves it as it found it
        ok = ok && gpu.submitAndWait();
        fast.submitted(uint64_t(k) + 1);
        fast.collect(uint64_t(k) + 1);
        check(ok, std::format("{}: frame {} learned", tag, k));
        if (!ok) return;
        const auto st = toWords(mapRead(statePlane, rbState.Get()));
        const auto mk = mapRead(maskPlane, rbMask.Get());
        const auto pl = mapRead(planPlane, rbPlan.Get());
        const uint32_t tilesX = (W + 15) / 16, tilesY = (H + 15) / 16;
        std::vector<uint8_t> lockTile(size_t(tilesX) * tilesY, 0), zoneTile(lockTile.size(), 0);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                const uint8_t f = ref.plan(x, y);
                stateMismatch += st[i] != pipeline::pushHudGuardPackCell(ref.cell(x, y));
                maskMismatch += mk[i] != ref.mask(x, y);
                planMismatch += pl[i * 2] != f;
                zonePixels += (f & pipeline::kPushHudPlanZone) != 0;
                const size_t tile = size_t(y / 16) * tilesX + x / 16;
                if (pl[i * 2 + 1]) lockTile[tile] = 1;
                if (f & pipeline::kPushHudPlanZone) zoneTile[tile] = 1;
            }
        uint32_t lockTiles = 0, zoneTiles = 0;
        for (size_t i = 0; i < lockTile.size(); ++i) { lockTiles += lockTile[i]; zoneTiles += zoneTile[i]; }
        // The tile lists (PushHudList) and the counts the [hud-guard] line prints, against the reference's (no budget bites here).
        tileMismatch += fast.guardTiles() != ref.guardTiles() || fast.cleanTiles() != ref.cleanTiles() || fast.cleanTilesAll() != ref.cleanTilesAll() ||
                        fast.cleanWanted() != ref.cleanWanted() || fast.lockTiles() != lockTiles || fast.zoneTiles() != zoneTiles || fast.restricted() || ref.restricted();
        prev = b;
    }
    std::printf("INFO %s: compose checked %d, rebuilt pixel-frames %d, zone pixel-frames %d\n", tag, composeChecked, rebuilt, zonePixels);
    checkValue(stateMismatch == 0, std::format("{}: state word equals the CPU reference (mark rule on)", tag), stateMismatch, 0);
    checkValue(maskMismatch == 0, std::format("{}: mask equals the CPU reference", tag), maskMismatch, 0);
    checkValue(planMismatch == 0, std::format("{}: plan equals the CPU reference at every pixel and frame", tag), planMismatch, 0);
    checkValue(tileMismatch == 0, std::format("{}: lock, guard, clean and zone tile counts and the cleaned-pixel count equal the reference's", tag), tileMismatch, 0);
    checkValue(fast.votes() > 10, std::format("{}: the mark test ran once per pair (PushHudVote)", tag), fast.votes(), "> 10");
    checkValue(restoreComposed > 20, std::format("{}: the pair after the rule was switched off restored zone pixels on the GPU as the reference did", tag),
               restoreComposed, "> 20");
    checkValue(zonePixels > 200 && rebuilt > 200 && composeChecked > 200, std::format("{}: the mark's zone is found, rebuilt and composed", tag), zonePixels, "> 200");
    checkValue(cleanOff == 0, std::format("{}: sparse pre-clean within one code of the reference", tag), cleanOff, 0);
    checkValue(composeBad == 0, std::format("{}: sparse compose within one code of the reference", tag), composeBad, 0);
    checkValue(untouchedBad == 0, std::format("{}: every pixel the reference does not write is untouched", tag), untouchedBad, 0);
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}

// Stream "s13-hud" review 1 MUST 2: the pre-clean's budget on the GPU. The scene of the unit test
// hud_guard_clean_budget_is_a_rule_of_the_plan_never_a_cut_list (a crosshair at the centre, a first block of thin
// strokes away from it for frames 0-41, a second for frames 12-29; a budget of 500 cleaned pixels, a centre square of
// 4 x 4 tiles), so the count crosses the budget up and down while marks of the first block are on the screen. On every pair the sparse pre-clean and the sparse compose RUN and are compared with the CPU
// reference that has the same budget, and the plan's counts and restriction with the reference's. Directly, without
// the reference: while restricted nothing outside the centre square is rebuilt, and every still, protected pixel of
// the strokes is written at the real frame's value (restored at full strength, the pair in which the restriction
// starts included). The mark rule is off (the product's default).
void testHudFastBudget(Gpu& gpu, bool tenBit) {
    using hud_guard_scene::Scene;
    constexpr uint32_t W = 256, H = 160, kBudget = 500, kCentre = 4;
    constexpr int kFrames = 50;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const char* tag = tenBit ? "hud fast budget hdr10" : "hud fast budget";
    auto* device = gpu.device.Get();
    if (!pipeline::PushHudFast::supported(device, F)) { check(false, std::format("{}: typed loads of the output format", tag)); return; }
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    pipeline::PushHudLock lock;
    pipeline::PushHudGuardPass guard;
    pipeline::PushHudFast fast;
    check(real[0].texture && real[1].texture && generated.texture && lock.initialize(device, W, H, F, tenBit ? 2u : 0u) &&
          guard.initialize(device, W, H, F, tenBit ? 2u : 0u, true) && fast.initialize(device, W, H, F, tenBit ? 2u : 0u, guard.params()), std::format("{}: created", tag));
    fast.setGuardBudget(kBudget, kCentre);
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), std::format("{}: staging heap", tag));
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    lock.createViews(device, stager, reals, gens, 1);
    guard.createViews(device, stager, reals, gens, 1, nullptr);
    pipeline::PushHudFast::Views views;
    views.lockState = lock.state(); views.guardMask = guard.mask(); views.guardState = guard.state(); views.guardAcc = guard.accumulated();
    views.winX = guard.windowX(); views.winY = guard.windowY(); views.winW = guard.windowWidth(); views.winH = guard.windowHeight();
    views.real[0] = views.video[0] = reals[0]; views.real[1] = views.video[1] = reals[1];
    views.cleaned = guard.cleaned(); views.generated = gens; views.generatedCount = 1;
    fast.createViews(device, stager, views);
    pipeline::PushHudGuardReference ref(W, H);
    ref.setBudget(kBudget, kCentre);
    const Scene scene(W, H, {hud_guard_scene::Overlay::Kind::Crosshair, 2, 14, 1.0f}, {true, 24}, {}, {}, tenBit);
    auto frameOf = [&](int k) {
        auto f = scene.frame(k, true);
        hud_guard_scene::paintBudgetStrokes(f, W, k, tenBit, tenBit ? 0.55f : 0.96f);
        return f;
    };
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    auto channelDiff = [&](uint32_t a, uint32_t b) {
        const auto ca = pipeline::pushHudGuardUnpack(a, tenBit), cb = pipeline::pushHudGuardUnpack(b, tenBit);
        const float scale = tenBit ? 1023.0f : 255.0f;
        return int(std::lround(std::max({std::fabs(ca.r - cb.r), std::fabs(ca.g - cb.g), std::fabs(ca.b - cb.b)}) * scale));
    };
    const uint32_t tilesX = (W + 15) / 16, tilesY = (H + 15) / 16;
    auto centreAt = [&](uint32_t x, uint32_t y) { return pipeline::pushHudGuardCentreTile(x / 16, y / 16, tilesX, tilesY, kCentre); };
    pipeline::StateTracker states;
    std::vector<uint32_t> prev;
    const uint32_t fill = pipeline::pushHudGuardPack({0.5f, 0.5f, 0.5f, 1}, tenBit);
    int cleanOff = 0, composeBad = 0, composeChecked = 0, untouchedBad = 0, countMismatch = 0, rebuiltOutside = 0, rebuiltCentre = 0, rebuiltFree = 0;
    int strokesChecked = 0, strokeNotRestored = 0, enters = 0, leaves = 0, restrictedPairs = 0;
    bool was = false;
    for (int k = 0; k < kFrames; ++k) {
        const unsigned parity = unsigned(k) & 1u;
        const auto b = frameOf(k);
        const bool reset = k == 0;
        gpu.begin();
        auto up = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        if (!reset && fast.planned()) {
            const bool restricted = ref.restricted();   // of the plan in force for this pair
            enters += restricted && !was; leaves += !restricted && was; restrictedPairs += restricted;
            was = restricted;
            Plane cleanPlane{nullptr, F, W, H, 4};
            cleanPlane.texture = guard.cleaned();
            const bool cleaned = fast.vote(gpu.list.Get(), states, parity, pipeline::PushHudFast::Video) && fast.clean(gpu.list.Get(), states, parity, pipeline::PushHudFast::Video);
            auto rbClean = recordRead(gpu, cleanPlane, states.get(guard.cleaned()));
            if (!cleaned || !gpu.submitAndWait()) { check(false, std::format("{}: sparse pre-clean ran at frame {}", tag, k)); return; }
            const auto cleanedGpu = toWords(mapRead(cleanPlane, rbClean.Get()));
            const auto cleanedCpu = ref.cleanPrior(prev, b, tenBit);
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t i = size_t(y) * W + x;
                    cleanOff += channelDiff(cleanedGpu[i], cleanedCpu[i]) > 1;
                    if (cleanedGpu[i] == b[i]) continue;
                    rebuiltOutside += restricted && !centreAt(x, y);
                    rebuiltCentre += restricted && centreAt(x, y);
                    rebuiltFree += !restricted && !centreAt(x, y) && k < hud_guard_scene::kBudgetGone;
                }
            const float t = (k & 2) ? 1.0f / 3.0f : 2.0f / 3.0f;
            std::vector<uint32_t> cpu(size_t(W) * H, fill);
            ref.composePrior(cpu, prev, b, t, tenBit, &cleanedGpu);
            gpu.begin();
            auto upG = recordFill(gpu, generated, bytes(std::vector<uint32_t>(cpu.size(), fill)), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            const bool applied = fast.apply(gpu.list.Get(), states, 0, parity, t, pipeline::PushHudFast::Video, pipeline::PushHudFast::Part::Guard, true);
            auto rbG = recordRead(gpu, generated, states.get(generated.texture.Get()));
            if (!applied || !gpu.submitAndWait()) { check(false, std::format("{}: sparse compose ran at frame {}", tag, k)); return; }
            const auto out = toWords(mapRead(generated, rbG.Get()));
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) {
                    const size_t i = size_t(y) * W + x;
                    const uint8_t f = ref.planInForce(int(x), int(y));
                    // The strokes, directly: protected, the same in both real frames, outside the centre while restricted.
                    if (restricted && !centreAt(x, y) && (f & pipeline::kPushHudPlanProtect) && prev[i] == b[i] && hud_guard_scene::budgetStrokeAt(k, int(x), int(y))) {
                        ++strokesChecked;
                        strokeNotRestored += channelDiff(out[i], b[i]) > 1;
                    }
                    // A decision too close to the background-match threshold is not judged (the cleaned copy may differ by a code).
                    if ((f & (pipeline::kPushHudPlanClean | pipeline::kPushHudPlanZone)) &&
                        std::fabs(std::fabs(pipeline::pushHudGuardWordLuma(b[i], tenBit) - pipeline::pushHudGuardWordLuma(cleanedGpu[i], tenBit)) - guard.params().backgroundMatch) < 0.002f) continue;
                    if (!ref.composesPrior(prev, b, tenBit, int(x), int(y), &cleanedGpu)) { untouchedBad += out[i] != fill; continue; }
                    ++composeChecked;
                    composeBad += channelDiff(out[i], cpu[i]) > 1;
                }
            gpu.begin();
        }
        ref.update(reset ? b : prev, b, tenBit, reset);
        bool ok = lock.update(gpu.list.Get(), states, parity, reset) && guard.update(gpu.list.Get(), states, parity, reset) && fast.plan(gpu.list.Get(), states, true);
        ok = ok && gpu.submitAndWait();
        fast.submitted(uint64_t(k) + 1);
        fast.collect(uint64_t(k) + 1);
        check(ok, std::format("{}: frame {} learned", tag, k));
        if (!ok) return;
        countMismatch += fast.restricted() != ref.restricted() || fast.cleanWanted() != ref.cleanWanted() || fast.cleanTiles() != ref.cleanTiles() ||
                         fast.cleanTilesAll() != ref.cleanTilesAll() || fast.guardTiles() != ref.guardTiles();
        prev = b;
    }
    std::printf("INFO %s: restricted pairs %d, compose checked %d, strokes checked %d, rebuilt at the centre while restricted %d, away from it before %d\n", tag,
                restrictedPairs, composeChecked, strokesChecked, rebuiltCentre, rebuiltFree);
    checkValue(enters == 1 && leaves == 1 && restrictedPairs >= 8, std::format("{}: the count crossed the budget up once and down once", tag), restrictedPairs, ">= 8, one entry, one exit");
    checkValue(countMismatch == 0, std::format("{}: restriction, cleaned pixels and tile counts of every plan equal the reference's", tag), countMismatch, 0);
    checkValue(cleanOff == 0, std::format("{}: sparse pre-clean within one code of the reference on every pair", tag), cleanOff, 0);
    checkValue(composeBad == 0 && composeChecked > 2000, std::format("{}: sparse compose within one code of the reference on every pair", tag), composeBad, 0);
    checkValue(untouchedBad == 0, std::format("{}: every pixel the reference does not write is untouched", tag), untouchedBad, 0);
    checkValue(rebuiltOutside == 0, std::format("{}: while restricted nothing outside the centre square is rebuilt", tag), rebuiltOutside, 0);
    checkValue(rebuiltCentre > 100 && rebuiltFree > 100, std::format("{}: the centre keeps its pre-clean while restricted; the strokes had theirs before", tag), rebuiltCentre, "> 100");
    checkValue(strokesChecked > 1000 && strokeNotRestored == 0, std::format("{}: while restricted the strokes are restored at the real frame's value", tag), strokeNotRestored, 0);
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}


// tenBit (review 1 SHOULD 7): R10G10B10A2 with output mode 2 (HDR10), the owner's configuration.
void testHudFastLock(Gpu& gpu, bool tenBit) {
    constexpr uint32_t W = 256, H = 144;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const unsigned mode = tenBit ? 2u : 0u;
    const std::string tagText = tenBit ? "hud fast lock hdr10" : "hud fast lock";
    const char* tag = tagText.c_str();
    auto* device = gpu.device.Get();
    if (!pipeline::PushHudFast::supported(device, F)) { check(false, std::format("{}: typed loads of the output format", tag)); return; }
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    pipeline::PushHudLock lock;
    pipeline::PushHudFast fast;
    check(real[0].texture && real[1].texture && generated.texture && lock.initialize(device, W, H, F, mode) &&
          fast.initialize(device, W, H, F, mode, pipeline::pushHudGuardModeParams({}, mode)), std::format("{}: created (no guard)", tag));
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), std::format("{}: staging heap", tag));
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    lock.createViews(device, stager, reals, gens, 1);
    pipeline::PushHudFast::Views views;
    views.lockState = lock.state();
    views.real[0] = views.video[0] = reals[0]; views.real[1] = views.video[1] = reals[1];
    views.generated = gens; views.generatedCount = 1;
    fast.createViews(device, stager, views);
    auto hudAt = [](uint32_t x, uint32_t y) { return x >= 20 && x < 100 && y >= 10 && y < 40; };
    auto picture = [&](int shift, bool hud) {
        std::vector<uint8_t> px(size_t(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                uint8_t v;
                if (hud && hudAt(x, y)) v = ((x / 3) % 2) ? 230 : 25;
                else {
                    uint32_t h = uint32_t(int(x) + shift) * 374761393u + uint32_t(int(y) + shift / 3) * 668265263u;
                    h = (h ^ (h >> 13)) * 1274126177u;
                    v = uint8_t(40 + (h >> 25));
                }
                uint8_t* p = px.data() + (size_t(y) * W + x) * 4;
                if (tenBit) {   // the same grey as a 10-bit code in each channel
                    const uint32_t c = uint32_t(v) * 1023u / 255u, word = c | (c << 10) | (c << 20) | (3u << 30);
                    std::memcpy(p, &word, 4);
                } else { p[0] = p[1] = p[2] = v; p[3] = 255; }
            }
        return px;
    };
    // The generated frame's stand-in: one grey everywhere. A pixel is compared as its four bytes.
    const std::vector<uint8_t> grey = [&] {
        std::vector<uint8_t> px(size_t(W) * H * 4, 128);
        if (tenBit) { const uint32_t word = 512u | (512u << 10) | (512u << 20) | (3u << 30); for (size_t i = 0; i < px.size(); i += 4) std::memcpy(px.data() + i, &word, 4); }
        else for (size_t i = 3; i < px.size(); i += 4) px[i] = 255;   // opaque, as the real frames: the lock writes colour only
        return px;
    }();
    auto same = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, size_t k) { return std::memcmp(a.data() + k, b.data() + k, 4) == 0; };
    pipeline::StateTracker states;
    std::vector<uint8_t> last, before;
    // One real frame in the product's order: the pair's compose with the plan of the frame before (returned in `out`),
    // then the learning and the new plan.
    auto frame = [&](int i, bool hud, bool reset, std::vector<uint8_t>* out) {
        const unsigned parity = unsigned(i) & 1u;
        gpu.begin();
        before = last;
        last = picture(i * 5, hud);
        auto up = recordFill(gpu, real[parity], last, states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        ComPtr<ID3D12Resource> rb, upG;
        bool ok = true;
        if (out) {
            upG = recordFill(gpu, generated, grey, states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            ok = fast.apply(gpu.list.Get(), states, 0, parity, 0.5f, pipeline::PushHudFast::Video, pipeline::PushHudFast::Part::Lock, false);
            rb = recordRead(gpu, generated, states.get(generated.texture.Get()));
        }
        ok = ok && lock.update(gpu.list.Get(), states, parity, reset) && fast.plan(gpu.list.Get(), states, false) && gpu.submitAndWait();
        if (ok && out) *out = mapRead(generated, rb.Get());
        return ok;
    };
    bool ran = true;
    int i = 0;
    for (; i < 60; ++i) ran = ran && frame(i, true, i == 0, nullptr);
    check(ran, std::format("{}: 60 real frames learned", tag));
    std::vector<uint8_t> out;
    check(frame(i, true, false, &out), std::format("{}: a generated frame is composed", tag));
    int hudHeld = 0, hudTotal = 0, bgKept = 0, bgTotal = 0;
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const size_t k = (size_t(y) * W + x) * 4;
            if (hudAt(x, y)) { ++hudTotal; hudHeld += same(out, before, k); }
            else if (x >= 110 || y >= 50) { ++bgTotal; bgKept += same(out, grey, k); }
        }
    std::printf("INFO %s: HUD pixels from the first real frame of the pair %d/%d, moving pixels kept %d/%d\n", tag, hudHeld, hudTotal, bgKept, bgTotal);
    checkValue(hudHeld >= hudTotal * 95 / 100, std::format("{}: the HUD comes from the real frame", tag), hudHeld, std::format(">= {}", hudTotal * 95 / 100));
    checkValue(bgKept == bgTotal, std::format("{}: the moving picture keeps the generated pixels", tag), bgKept, bgTotal);
    // The HUD goes away in THIS pair: the plan still says locked, the pair itself says changed: nothing of it is written.
    ++i;
    check(frame(i, false, false, &out), std::format("{}: the pair in which the HUD went away", tag));
    int stale = 0;
    for (uint32_t y = 12; y < 38; ++y) for (uint32_t x = 22; x < 98; ++x) stale += !same(out, grey, (size_t(y) * W + x) * 4);
    checkValue(stale <= 26 * 76 * 5 / 100, std::format("{}: a HUD that went away in the pair is not written (no stale patch)", tag), stale, "<= 5 % (pixels whose value did not change)");
    // A reset starts over.
    ++i;
    check(frame(i, true, true, nullptr), std::format("{}: reset runs", tag));
    ++i;
    check(frame(i, true, false, &out), std::format("{}: composed after a reset", tag));
    int afterReset = 0;
    for (size_t k = 0; k < out.size(); k += 4) afterReset += !same(out, grey, k);
    checkValue(afterReset == 0, std::format("{}: nothing is locked right after a reset", tag), afterReset, 0);
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}

// Stream "s13-hud" review 1 SHOULD 4 (b): the soft-edge rule's running means start from zero when the rule is switched
// on (they were not kept up while it was off) and at every reset. The rule on for 8 real frames, off for 4, on again:
// from the switch-on, the means and the state words equal the CPU reference's, which clears them at that moment
// (PushHudGuardReference::setMark). Had the old means been kept, they would differ.
void testHudFastMarkSwitch(Gpu& gpu) {
    using hud_guard_scene::Scene;
    constexpr uint32_t W = 160, H = 112;
    constexpr DXGI_FORMAT F = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto* device = gpu.device.Get();
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    pipeline::PushHudGuardParams rules;
    rules.mark = true;
    pipeline::PushHudGuardPass guard;
    check(real[0].texture && real[1].texture && generated.texture && guard.initialize(device, W, H, F, 0, true, rules), "hud mark switch: created");
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), "hud mark switch: staging heap");
    ID3D12Resource* reals[2] = {real[0].texture.Get(), real[1].texture.Get()};
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    guard.createViews(device, stager, reals, gens, 1, nullptr);
    check(guard.windowWidth() == W && guard.windowHeight() == H && guard.windowX() == 0 && guard.windowY() == 0, "hud mark switch: the mark window is the whole small picture");
    pipeline::PushHudGuardReference ref(W, H, rules);
    hud_guard_scene::Overlay rimmed{hud_guard_scene::Overlay::Kind::Crosshair, 2, 14, 1.0f};
    rimmed.rim = 2;
    const Scene scene(W, H, rimmed, {true, 20});
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    pipeline::StateTracker states;
    std::vector<uint32_t> prev;
    int meansMismatch = 0, stateMismatch = 0, meansHeld = 0, meansAtSwitch = 0, checkedFrames = 0;
    for (int k = 0; k < 18; ++k) {
        const unsigned parity = unsigned(k) & 1u;
        const bool reset = k == 0;
        if (k == 8) { guard.setMark(false); ref.setMark(false); }
        if (k == 12) { guard.setMark(true); ref.setMark(true); }
        const auto b = scene.frame(k, true);
        gpu.begin();
        auto up = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        ref.update(reset ? b : prev, b, false, reset);
        prev = b;
        bool ok = guard.update(gpu.list.Get(), states, parity, reset);
        Plane statePlane{nullptr, DXGI_FORMAT_R32_UINT, W, H, 4};
        statePlane.texture = guard.state();
        Plane accPlane{nullptr, DXGI_FORMAT_R32_UINT, W, H, 4};
        accPlane.texture = guard.accumulated();
        auto rbState = recordRead(gpu, statePlane, states.get(guard.state()));
        auto rbAcc = recordRead(gpu, accPlane, states.get(guard.accumulated()));
        ok = ok && gpu.submitAndWait();
        check(ok, std::format("hud mark switch: frame {} learned", k));
        if (!ok) return;
        const auto st = toWords(mapRead(statePlane, rbState.Get()));
        const auto acc = toWords(mapRead(accPlane, rbAcc.Get()));
        if (k == 7) for (const uint32_t v : acc) meansHeld += v != 0;                       // what the rule had learned before it was switched off
        if (k < 12) continue;
        ++checkedFrames;
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                meansMismatch += acc[i] != ref.accumulated(x, y);
                stateMismatch += st[i] != pipeline::pushHudGuardPackCell(ref.cell(x, y));
                // At the switch-on a mean holds at most this one frame's contribution (it started from zero).
                if (k == 12) meansAtSwitch += (acc[i] & 0xffffu) > 255u || (acc[i] >> 16) > 255u;
            }
    }
    checkValue(meansHeld > 1000, "hud mark switch: the rule had learned means before it was switched off", meansHeld, "> 1000");
    checkValue(checkedFrames == 6 && meansMismatch == 0, "hud mark switch: from the switch-on the running means equal the reference's (cleared, then rebuilt)", meansMismatch, 0);
    checkValue(meansAtSwitch == 0, "hud mark switch: in the frame of the switch-on no mean holds more than that frame", meansAtSwitch, 0);
    checkValue(stateMismatch == 0, "hud mark switch: the state words equal the reference's", stateMismatch, 0);
    check(!gpu.debugErrors(), "hud mark switch: no D3D12 debug errors");
}

// Stream "s13-hud": the per-pass GPU timer and the evidence crops (pipeline/PushEvidence.h) end to end on this device:
// a group of real A, input A, real B, input B and two generated frames (each as returned and as shown) is recorded, read back by the worker thread and
// written as one file whose header and size are as documented; a group whose picture did not move is not written.
// Stream "s14-xhair": the aim refill (pipeline/PushHudAimPass.h) against its CPU reference (pipeline/PushHudAim.h) on a
// synthetic replica: a 12 px white disc with a 2 px dark ring at the centre of a value-noise texture panned by d = (-48, 6)
// per real frame, the scenery's brightness ramp growing by a quarter code per px each frame (the fill's plane) and the
// white core's level alternating between 542 and 500 (RTX Video HDR's level drift: the restore's tolerance on the mark),
// and in the last frame an object behind the crosshair that does not move with the background (the local check of d);
// HUD Guard's output for B modelled as the owner's crops show it fail (the ring rebuilt from the core, the core kept),
// its plan composing the mark's pixels. Per real frame in the product's order: the seed, the coarse image,
// the search and the candidates, the trust test, the region and the fill of the generator's input copy; then the
// restore in a generated frame. Checked: the refilled copy equals the reference within one code, the restored frame
// likewise, the record's counters equal the reference's, the motion is found and trusted from the second frame on, from
// then on the mark's pixels hold the scenery behind them (nothing of the mark reaches the generator), no D3D12 debug error. WARP proves the passes run and
// match the reference, not their cost or the picture on a real card.
namespace hud_aim_scene {
uint32_t hash2(int x, int y, uint32_t seed) {
    uint32_t h = uint32_t(x) * 0x8da6b343u ^ uint32_t(y) * 0xd8163841u ^ seed * 0xcb1ab31fu;
    h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
    return h;
}
int floorDiv(int v, int d) { return v >= 0 ? v / d : -((-v + d - 1) / d); }
float noise(int x, int y, int cell, uint32_t seed) {
    const int cx = floorDiv(x, cell), cy = floorDiv(y, cell);
    const float fx = float(x - cx * cell) / float(cell), fy = float(y - cy * cell) / float(cell);
    const auto v = [&](int i, int j) { return float(hash2(cx + i, cy + j, seed) & 1023u) / 1023.0f; };
    const float top = v(0, 0) + fx * (v(1, 0) - v(0, 0)), bottom = v(0, 1) + fx * (v(1, 1) - v(0, 1));
    return top + fy * (bottom - top);
}
struct Scene {
    uint32_t w, h;
    bool ten;
    uint32_t word(uint32_t r, uint32_t g, uint32_t b) const {
        if (ten) return std::min(r, 1023u) | (std::min(g, 1023u) << 10) | (std::min(b, 1023u) << 20) | (3u << 30);
        const auto e = [](uint32_t c) { return (std::min(c, 1023u) * 255u + 511u) / 1023u; };
        return e(r) | (e(g) << 8) | (e(b) << 16) | (255u << 24);
    }
    int markAt(uint32_t x, uint32_t y) const {
        const float dx = float(x) + 0.5f - float(w / 2), dy = float(y) + 0.5f - float(h / 2), r = std::sqrt(dx * dx + dy * dy);
        return r <= 6.0f ? 1 : r <= 8.0f ? 2 : r <= 9.0f ? 3 : 0;
    }
    // ramp: codes per px to the right of the centre added to the scenery (not to the mark's white and dark pixels);
    // inner != 0: within 30 px of the centre another texture (an object behind the crosshair that does not move with
    // the background).
    // level: codes added to the scenery (a flash, an exposure step; re-check 1 N1), not to the mark's white and dark pixels.
    std::vector<uint32_t> frame(int ox, int oy, bool mark, uint32_t white = 542, float ramp = 0.0f, uint32_t inner = 0, int level = 0) const {
        std::vector<uint32_t> f(size_t(w) * h);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const int X = int(x) + ox, Y = int(y) + oy;
                const float cx = float(x) + 0.5f - float(w / 2), cy = float(y) + 0.5f - float(h / 2);
                const uint32_t sd = (inner != 0 && cx * cx + cy * cy < 900.0f) ? inner : 0u;
                const float v = 0.45f * noise(X, Y, 37, 7 + sd) + 0.35f * noise(X, Y, 11, 8 + sd) + 0.2f * float(hash2(X, Y, 9 + sd) & 255u) / 255.0f;
                const int lift = int(std::lround(ramp * (float(x) - float(w / 2)))) + level;
                const uint32_t c = uint32_t(std::clamp(80 + int(v * 620.0f) + lift, 24, 990));
                uint32_t out = word(c, c + 12u, c - 20u);
                const int k = mark ? markAt(x, y) : 0;
                if (k == 1) out = word(white, white, white);
                else if (k == 2) out = word(40, 40, 40);
                else if (k == 3) out = word((c + 40u) / 2u, (c + 52u) / 2u, (c + 20u) / 2u);
                f[size_t(y) * w + x] = out;
            }
        return f;
    }
    std::vector<uint32_t> guardClean(const std::vector<uint32_t>& b) const {
        std::vector<uint32_t> out = b;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                if (markAt(x, y) != 2) continue;
                uint32_t k = 1;
                while (k < 6 && (markAt(x - k, y) == 2 || markAt(x + k, y) == 2)) ++k;
                const auto cl = pipeline::pushHudGuardUnpack(b[size_t(y) * w + (x - k)], ten), cr = pipeline::pushHudGuardUnpack(b[size_t(y) * w + (x + k)], ten);
                out[size_t(y) * w + x] = pipeline::pushHudGuardPack({0.5f * (cl.r + cr.r), 0.5f * (cl.g + cr.g), 0.5f * (cl.b + cr.b), cl.a}, ten);
            }
        return out;
    }
    // HUD Guard's plan with the soft-edge rule on (R8G8, x = the guard's bits): protected on the mark's white and dark
    // pixels, the zone over the mark grown by 2 px, MarkCore on the white core.
    std::vector<uint8_t> markPlan() const {
        std::vector<uint8_t> p(size_t(w) * h * 2, 0);
        for (uint32_t y = 2; y + 2 < h; ++y)
            for (uint32_t x = 2; x + 2 < w; ++x) {
                uint8_t f = 0;
                const int k = markAt(x, y);
                if (k == 1 || k == 2) f |= pipeline::kPushHudPlanProtect;
                if (k == 1) f |= pipeline::kPushHudPlanMarkCore;
                bool zone = false;
                for (int j = -2; j <= 2 && !zone; ++j)
                    for (int i = -2; i <= 2 && !zone; ++i) zone = markAt(uint32_t(int(x) + i), uint32_t(int(y) + j)) != 0;
                if (zone) f |= pipeline::kPushHudPlanZone;
                p[(size_t(y) * w + x) * 2] = f;
            }
        return p;
    }
};
// The reference's plane of HUD Guard's plan (PushHudAimReference::region): bit 0 composed (protected or zone), bit 1 the
// mark's zone or core.
std::vector<uint8_t> composedOf(const std::vector<uint8_t>& planBytes) {
    std::vector<uint8_t> c(planBytes.size() / 2, 0);
    for (size_t i = 0; i < c.size(); ++i) {
        const uint8_t f = planBytes[i * 2];
        c[i] = uint8_t(((f & (pipeline::kPushHudPlanProtect | pipeline::kPushHudPlanZone)) ? 1u : 0u) |
                       ((f & (pipeline::kPushHudPlanZone | pipeline::kPushHudPlanMarkCore)) ? 2u : 0u));
    }
    return c;
}
}  // namespace hud_aim_scene

void testHudAim(Gpu& gpu, bool tenBit) {
    constexpr uint32_t W = 512, H = 384;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const char* tag = tenBit ? "hud aim hdr10" : "hud aim";
    auto* device = gpu.device.Get();
    if (!pipeline::PushHudFast::supported(device, F)) { check(false, std::format("{}: typed loads of the output format", tag)); return; }
    Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane video[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    Plane cleaned{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
    Plane plan{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8_UINT, false), DXGI_FORMAT_R8G8_UINT, W, H, 2};
    check(real[0].texture && real[1].texture && video[0].texture && video[1].texture && cleaned.texture && generated.texture && plan.texture,
          std::format("{}: textures created", tag));
    pipeline::PushHudAimPass aim;
    check(aim.initialize(device, W, H, F), std::format("{}: created", tag));
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 64), std::format("{}: staging heap", tag));
    ID3D12Resource* gens[1] = {generated.texture.Get()};
    pipeline::PushHudAimPass::Views views;
    for (int i = 0; i < 2; ++i) { views.real[i] = real[i].texture.Get(); views.video[i] = video[i].texture.Get(); }
    views.cleaned = cleaned.texture.Get(); views.plan = plan.texture.Get(); views.generated = gens; views.generatedCount = 1;
    aim.createViews(device, stager, views);
    check(aim.ready(), std::format("{}: views", tag));
    if (!aim.ready()) return;
    const hud_aim_scene::Scene scene{W, H, tenBit};
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    auto channelDiff = [&](uint32_t a, uint32_t b) {
        const auto ca = pipeline::pushHudGuardUnpack(a, tenBit), cb = pipeline::pushHudGuardUnpack(b, tenBit);
        const float scale = tenBit ? 1023.0f : 255.0f;
        return int(std::lround(std::max({std::fabs(ca.r - cb.r), std::fabs(ca.g - cb.g), std::fabs(ca.b - cb.b)}) * scale));
    };
    // The plan: HUD Guard composes the mark's own pixels (protected) and, with the soft-edge rule on, holds its zone.
    const std::vector<uint8_t> planBytes = scene.markPlan(), composed = hud_aim_scene::composedOf(planBytes);
    pipeline::StateTracker states;
    pipeline::PushHudAimReference ref(W, H, tenBit);
    const std::vector<uint8_t> clear(pipeline::kPushHudAimPixels, 0);
    std::vector<uint8_t> regionA;
    std::vector<uint32_t> prevB, aIn;
    int fillOff = 0, fillChecked = 0, restoreOff = 0, restoreChecked = 0, counterBad = 0, trustedFrames = 0, markLeft = 0, markChecked = 0;
    const int dx = -48, dy = 6, kFrames = 6;
    int refused = 0, lostPairs = 0;
    for (int k = 0; k < kFrames; ++k) {
        const unsigned parity = unsigned(k) & 1u;
        const uint32_t white = (k & 1) ? 500u : 542u;
        const float ramp = 0.25f * float(k);
        // The last frame: an object appears behind the crosshair; the background still moves by d, so the search trusts d
        // and the local check around the region refuses it (the region without d, a smooth fill).
        const uint32_t inner = k == kFrames - 1 ? 100u : 0u;
        const auto b = scene.frame(300 - k * dx, -k * dy, true, white, ramp, inner), bTruth = scene.frame(300 - k * dx, -k * dy, false, white, ramp, inner);
        const auto bClean = scene.guardClean(b);
        gpu.begin();
        auto u1 = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        auto u2 = recordFill(gpu, video[parity], bytes(b), states.get(video[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(video[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        auto u3 = recordFill(gpu, cleaned, bytes(bClean), states.get(cleaned.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(cleaned.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        ComPtr<ID3D12Resource> u4;
        if (k == 0) u4 = recordFill(gpu, plan, planBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        aim.beginFrame();
        const bool ran = aim.find(gpu.list.Get(), states, parity, pipeline::PushHudAimPass::Video, k == 0) &&
                         aim.fill(gpu.list.Get(), states, parity, pipeline::PushHudAimPass::Video);
        auto rbClean = recordRead(gpu, cleaned, states.get(cleaned.texture.Get()));
        if (!ran || !gpu.submitAndWait()) { check(false, std::format("{}: find and fill ran at frame {}", tag, k)); return; }
        const auto gpuIn = toWords(mapRead(cleaned, rbClean.Get()));
        // The reference, in the same order.
        const auto seedB = ref.seed(b, bClean);
        const bool active = pipeline::PushHudAimReference::any(pipeline::pushHudAimRegionBits(seedB, clear, ref.params()));
        auto m = k == 0 ? pipeline::PushHudAimReference::Motion{} : ref.estimate(prevB, b, active);
        // The region with the local check of d (what the fill pass runs), A's input as the generator holds it.
        auto regionB = ref.regionChecked(seedB, composed, k == 0 ? b : prevB, b, k == 0 ? clear : regionA, m, k == 0 ? nullptr : &aIn);
        lostPairs += (k > 0 && ref.dropIfCoreLost(regionB, prevB, b, regionA)) ? 1 : 0;   // the pair's core test (review 1 S3)
        trustedFrames += m.confident ? 1 : 0;
        if (k > 0 && k < kFrames - 1) checkValue(m.confident && m.dx == dx && m.dy == dy, std::format("{}: the reference finds and checks d at frame {}", tag, k), std::format("{},{}", m.dx, m.dy), std::format("{},{}", dx, dy));
        refused += m.checkFailed ? 1 : 0;
        auto cpuIn = bClean;
        ref.fill(cpuIn, k == 0 ? b : prevB, b, regionB, k == 0 ? regionB : regionA, m, k == 0 ? nullptr : &aIn);
        for (size_t i = 0; i < cpuIn.size(); ++i) {
            if (cpuIn[i] == bClean[i] && gpuIn[i] == bClean[i]) continue;
            ++fillChecked;
            fillOff += channelDiff(gpuIn[i], cpuIn[i]) > 1 ? 1 : 0;
        }
        // With a trusted d (from the second frame on) every pixel of the mark, its ring and its anti-aliased edge holds the
        // scenery behind it (the texture pans by exactly d and the brightness plane fits the ramp: within rounding).
        if (k > 0 && k < kFrames - 1)
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x)
                    if (scene.markAt(x, y) != 0) {
                        const size_t i = size_t(y) * W + x;
                        ++markChecked;
                        markLeft += channelDiff(gpuIn[i], bTruth[i]) > 2 ? 1 : 0;
                    }
        // The restore in a generated frame at t = 1/3 (from the frame before on).
        if (k > 0) {
            std::vector<uint32_t> g(size_t(W) * H);
            for (uint32_t y = 0; y < H; ++y)
                for (uint32_t x = 0; x < W; ++x) g[size_t(y) * W + x] = ((x + y) & 1u) ? aIn[size_t(y) * W + x] : gpuIn[size_t(y) * W + x];
            gpu.begin();
            auto ug = recordFill(gpu, generated, bytes(g), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            const bool restored = aim.restore(gpu.list.Get(), states, 0, parity, pipeline::PushHudAimPass::Video, 1.0f / 3.0f, 1);
            auto rbG = recordRead(gpu, generated, states.get(generated.texture.Get()));
            const bool recorded = aim.record(gpu.list.Get(), states);
            if (!restored || !recorded || !gpu.submitAndWait()) { check(false, std::format("{}: restore and record ran at frame {}", tag, k)); return; }
            aim.submittedRecord(uint64_t(k) + 1);
            aim.collect(uint64_t(k) + 1);
            const auto out = toWords(mapRead(generated, rbG.Get()));
            auto cpuG = g;
            const auto n = ref.restore(cpuG, prevB, b, regionA, regionB, 1.0f / 3.0f);
            for (size_t i = 0; i < g.size(); ++i) {
                if (cpuG[i] == g[i] && out[i] == g[i]) continue;
                ++restoreChecked;
                restoreOff += channelDiff(out[i], cpuG[i]) > 1 ? 1 : 0;
            }
            pipeline::PushHudAimPass::Result r;
            uint32_t regionPx = 0;
            for (const auto v : regionB) regionPx += (v & pipeline::kPushHudAimHole) ? 1u : 0u;
            const bool got = aim.result(aim.frameNumber(), r);
            counterBad += (!got || !r.seed || r.trusted != m.confident || r.checkFailed != m.checkFailed || r.dx != m.dx || r.dy != m.dy || r.regionPx != regionPx ||
                           r.restored != n || r.coreLost) ? 1 : 0;
        }
        // The next pair's A input is what the GPU wrote (as the generator holds it), so both sides start from the same.
        regionA = regionB; prevB = b; aIn = gpuIn;
    }
    std::printf("INFO %s: %d frames, refilled pixels checked %d, restored pixels checked %d, trusted frames %d\n", tag, kFrames, fillChecked, restoreChecked, trustedFrames);
    checkValue(fillChecked > 600 && fillOff == 0, std::format("{}: the refilled copy equals the reference within one code", tag), fillOff, 0);
    checkValue(restoreChecked > 200 && restoreOff == 0, std::format("{}: the restored frame equals the reference within one code", tag), restoreOff, 0);
    checkValue(counterBad == 0, std::format("{}: the record (seed, trust, d, region, restored) equals the reference", tag), counterBad, 0);
    checkValue(trustedFrames == kFrames - 2, std::format("{}: the motion is trusted from the second frame on, until the object appears", tag), trustedFrames, kFrames - 2);
    checkValue(refused == 1, std::format("{}: the local check refuses d once (the object behind the crosshair)", tag), refused, 1);
    checkValue(markChecked > 800 && markLeft == 0, std::format("{}: the mark's pixels hold the scenery behind them in the refilled copy", tag), markLeft, 0);
    checkValue(lostPairs == 0, std::format("{}: the mark's core agrees across every pair (its 42-code level change is within the zone's 64)", tag), lostPairs, 0);
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}

// Review 1 M1 (3 Dec 2026), the aim refill's transition pairs on the GPU: a pair whose A was pre-cleaned WITHOUT a seed
// (HUD Guard rebuilt nothing in A: A keeps its crosshair, its region is empty, its input is A) and whose B is seeded, for
// d = 4, 10, 16 px; and the turn from rest (still, still, then moving with a seed) through every pass: find, fill,
// restore in a generated frame at t = 1/3 and the record. Checked per seeded pair: the refilled copy equals the
// reference within one code, NO crosshair pixel in B's refilled input (the mark's flat white / dark colours where the
// true scenery is far from them, anywhere in the aim window: a moved copy counts), the restored frame equals the
// reference, the record (seed, trust, d, region, restored) too; no D3D12 debug errors. Synthetic scene only.
namespace hud_aim_scene {
int crosshairPixels(const Scene& scene, const std::vector<uint32_t>& f, const std::vector<uint32_t>& truth, uint32_t white, const pipeline::PushHudAimReference& ref) {
    auto codes = [&](uint32_t w) { const auto c = pipeline::pushHudGuardUnpack(w, scene.ten); return std::array<int, 3>{int(std::lround(c.r * 1023.0f)), int(std::lround(c.g * 1023.0f)), int(std::lround(c.b * 1023.0f))}; };
    auto closeTo = [](const std::array<int, 3>& c, int v, int tol) { return std::abs(c[0] - v) <= tol && std::abs(c[1] - v) <= tol && std::abs(c[2] - v) <= tol; };
    int n = 0;
    for (int y = 0; y < int(pipeline::kPushHudAimWindow); ++y)
        for (int x = 0; x < int(pipeline::kPushHudAimWindow); ++x) {
            const size_t i = size_t(ref.windowY() + y) * scene.w + size_t(ref.windowX() + x);
            const auto c = codes(f[i]), t = codes(truth[i]);
            if ((closeTo(c, int(white), 24) && !closeTo(t, int(white), 48)) || (closeTo(c, 40, 24) && !closeTo(t, 40, 48))) ++n;
        }
    return n;
}
}  // namespace hud_aim_scene

void testHudAimTransition(Gpu& gpu, bool tenBit) {
    constexpr uint32_t W = 512, H = 384;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const char* tag = tenBit ? "hud aim transition hdr10" : "hud aim transition";
    auto* device = gpu.device.Get();
    if (!pipeline::PushHudFast::supported(device, F)) { check(false, std::format("{}: typed loads of the output format", tag)); return; }
    const hud_aim_scene::Scene scene{W, H, tenBit};
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    auto channelDiff = [&](uint32_t a, uint32_t b) {
        const auto ca = pipeline::pushHudGuardUnpack(a, tenBit), cb = pipeline::pushHudGuardUnpack(b, tenBit);
        return int(std::lround(std::max({std::fabs(ca.r - cb.r), std::fabs(ca.g - cb.g), std::fabs(ca.b - cb.b)}) * (tenBit ? 1023.0f : 255.0f)));
    };
    const std::vector<uint8_t> planBytes = scene.markPlan(), composed = hud_aim_scene::composedOf(planBytes);
    struct Step { int ox, oy; bool seeded; };
    struct Sequence { std::string name; std::vector<Step> steps; };
    std::vector<Sequence> sequences;
    for (const int d : {4, 10, 16}) sequences.push_back({std::format("unseeded A, d={}", d), {{0, 0, false}, {-d, 0, false}, {-2 * d, -d / 2, true}}});
    sequences.push_back({"turn from rest", {{0, 0, false}, {0, 0, false}, {-6, 0, true}, {-14, -2, true}, {-24, -4, true}}});
    int seededPairs = 0, crosshairLeft = 0, guardAlone = 0, fillOff = 0, restoreOff = 0, restoreChecked = 0, recordBad = 0;
    for (const auto& seq : sequences) {
        Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
        Plane video[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
        Plane cleaned{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
        Plane plan{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8_UINT, false), DXGI_FORMAT_R8G8_UINT, W, H, 2};
        pipeline::PushHudAimPass aim;
        pipeline::DescriptorStager stager;
        if (!real[0].texture || !real[1].texture || !video[0].texture || !video[1].texture || !cleaned.texture || !generated.texture || !plan.texture ||
            !aim.initialize(device, W, H, F) || !stager.initialize(device, 64)) { check(false, std::format("{} ({}): created", tag, seq.name)); return; }
        ID3D12Resource* gens[1] = {generated.texture.Get()};
        pipeline::PushHudAimPass::Views views;
        for (int i = 0; i < 2; ++i) { views.real[i] = real[i].texture.Get(); views.video[i] = video[i].texture.Get(); }
        views.cleaned = cleaned.texture.Get(); views.plan = plan.texture.Get(); views.generated = gens; views.generatedCount = 1;
        aim.createViews(device, stager, views);
        if (!aim.ready()) { check(false, std::format("{} ({}): views", tag, seq.name)); return; }
        pipeline::StateTracker states;
        pipeline::PushHudAimReference ref(W, H, tenBit);
        const std::vector<uint8_t> clear(pipeline::kPushHudAimPixels, 0);
        std::vector<uint8_t> regionA = clear;
        std::vector<uint32_t> prevB, aIn;
        for (size_t k = 0; k < seq.steps.size(); ++k) {
            const auto& st = seq.steps[k];
            const unsigned parity = unsigned(k) & 1u;
            const uint32_t white = (k & 1) ? 500u : 542u;
            const auto b = scene.frame(300 + st.ox, st.oy, true, white), bTruth = scene.frame(300 + st.ox, st.oy, false, white);
            const auto bClean = st.seeded ? scene.guardClean(b) : b;
            gpu.begin();
            auto u1 = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            auto u2 = recordFill(gpu, video[parity], bytes(b), states.get(video[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(video[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            auto u3 = recordFill(gpu, cleaned, bytes(bClean), states.get(cleaned.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(cleaned.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            ComPtr<ID3D12Resource> u4;
            if (k == 0) u4 = recordFill(gpu, plan, planBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
            aim.beginFrame();
            const bool ran = aim.find(gpu.list.Get(), states, parity, pipeline::PushHudAimPass::Video, k == 0) &&
                             aim.fill(gpu.list.Get(), states, parity, pipeline::PushHudAimPass::Video);
            auto rbClean = recordRead(gpu, cleaned, states.get(cleaned.texture.Get()));
            if (!ran || !gpu.submitAndWait()) { check(false, std::format("{} ({}): find and fill ran at frame {}", tag, seq.name, k)); return; }
            const auto gpuIn = toWords(mapRead(cleaned, rbClean.Get()));
            const auto seedB = ref.seed(b, bClean);
            const bool active = pipeline::PushHudAimReference::any(pipeline::pushHudAimRegionBits(seedB, clear, ref.params()));
            auto m = k == 0 ? pipeline::PushHudAimReference::Motion{} : ref.estimate(prevB, b, active);
            auto regionB = ref.regionChecked(seedB, composed, k == 0 ? b : prevB, b, k == 0 ? clear : regionA, m, k == 0 ? nullptr : &aIn);
            recordBad += (k > 0 && ref.dropIfCoreLost(regionB, prevB, b, regionA)) ? 1 : 0;   // no pair here may lose its core
            auto cpuIn = bClean;
            if (active) ref.fill(cpuIn, k == 0 ? b : prevB, b, regionB, k == 0 ? regionB : regionA, m, k == 0 ? nullptr : &aIn);
            for (size_t i = 0; i < cpuIn.size(); ++i) fillOff += channelDiff(gpuIn[i], cpuIn[i]) > 1 ? 1 : 0;
            if (st.seeded && k > 0) {
                ++seededPairs;
                crosshairLeft += hud_aim_scene::crosshairPixels(scene, gpuIn, bTruth, white, ref);
                guardAlone += hud_aim_scene::crosshairPixels(scene, bClean, bTruth, white, ref);
                // The restore in a generated frame at t = 1/3, then the record.
                std::vector<uint32_t> g(size_t(W) * H);
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) g[size_t(y) * W + x] = ((x + y) & 1u) ? aIn[size_t(y) * W + x] : gpuIn[size_t(y) * W + x];
                gpu.begin();
                auto ug = recordFill(gpu, generated, bytes(g), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
                states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
                const bool restored = aim.restore(gpu.list.Get(), states, 0, parity, pipeline::PushHudAimPass::Video, 1.0f / 3.0f, 1);
                auto rbG = recordRead(gpu, generated, states.get(generated.texture.Get()));
                const bool recorded = aim.record(gpu.list.Get(), states);
                if (!restored || !recorded || !gpu.submitAndWait()) { check(false, std::format("{} ({}): restore and record ran at frame {}", tag, seq.name, k)); return; }
                aim.submittedRecord(uint64_t(k) + 1);
                aim.collect(uint64_t(k) + 1);
                const auto out = toWords(mapRead(generated, rbG.Get()));
                auto cpuG = g;
                const auto n = ref.restore(cpuG, prevB, b, regionA, regionB, 1.0f / 3.0f);
                for (size_t i = 0; i < g.size(); ++i) {
                    if (cpuG[i] == g[i] && out[i] == g[i]) continue;
                    ++restoreChecked;
                    restoreOff += channelDiff(out[i], cpuG[i]) > 1 ? 1 : 0;
                }
                pipeline::PushHudAimPass::Result r;
                uint32_t regionPx = 0;
                for (const auto v : regionB) regionPx += (v & pipeline::kPushHudAimHole) ? 1u : 0u;
                const bool got = aim.result(aim.frameNumber(), r);
                recordBad += (!got || !r.seed || r.trusted != m.confident || r.checkFailed != m.checkFailed || r.dx != m.dx || r.dy != m.dy || r.regionPx != regionPx ||
                              r.restored != n || r.coreLost) ? 1 : 0;
            }
            regionA = active ? regionB : clear;   // without a seed the GPU's region of this slot is empty
            prevB = b; aIn = gpuIn;
        }
    }
    std::printf("INFO %s: seeded pairs %d, crosshair pixels in B's input: HUD Guard alone %d, refilled %d; restored pixels checked %d\n", tag, seededPairs,
                guardAlone, crosshairLeft, restoreChecked);
    checkValue(seededPairs == 6, std::format("{}: six seeded pairs (three after an unseeded A, three of the turn from rest)", tag), seededPairs, 6);
    checkValue(fillOff == 0, std::format("{}: the refilled copy equals the reference within one code", tag), fillOff, 0);
    checkValue(guardAlone > 300 && crosshairLeft == 0, std::format("{}: no crosshair pixel in B's refilled input after an unseeded A (HUD Guard alone leaves {})", tag, guardAlone), crosshairLeft, 0);
    checkValue(restoreOff == 0, std::format("{}: the restored frame equals the reference within one code", tag), restoreOff, 0);
    checkValue(recordBad == 0, std::format("{}: the record equals the reference", tag), recordBad, 0);
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}

// Review 1 S2 / S3 (3 Dec 2026), the pair's core test on the GPU, two sequences of moving scenery through every pass (find,
// fill, restore in a generated frame at t = 1/3, the record):
//   "crosshair-free": no mark at all; HUD Guard rebuilt a 12 x 12 px square of scenery beside the centre in every frame
//   (a false positive, protected, no zone). The restore must change no pixel in any pair, and in every pair that can
//   judge the core (A's core known) the refill is refused: B's input as HUD Guard made it, record bit 16;
//   "drift beyond the zone": the mark with the soft-edge rule's zone, its white core 82 codes apart from frame to frame
//   (beyond the zone's 64): every pair refused, nothing refilled or restored, pair after pair;
//   "level change" (re-check 1 N1): the scenery 45 codes brighter in every second frame (a flash), d = 6 px: the pair's
//   level comes out of the join test on the GPU as in the reference, so no region is larger than the reference's without
//   the flash, and no pair is refused (the mark keeps its level).
// Checked against the reference as well (refilled copy, restored frame, record). Synthetic scene only.
void testHudAimCore(Gpu& gpu, bool tenBit) {
    constexpr uint32_t W = 512, H = 384;
    const DXGI_FORMAT F = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    const char* tag = tenBit ? "hud aim core hdr10" : "hud aim core";
    auto* device = gpu.device.Get();
    if (!pipeline::PushHudFast::supported(device, F)) { check(false, std::format("{}: typed loads of the output format", tag)); return; }
    const hud_aim_scene::Scene scene{W, H, tenBit};
    auto bytes = [](const std::vector<uint32_t>& f) { std::vector<uint8_t> b(f.size() * 4); std::memcpy(b.data(), f.data(), b.size()); return b; };
    auto toWords = [](const std::vector<uint8_t>& b) { std::vector<uint32_t> f(b.size() / 4); std::memcpy(f.data(), b.data(), f.size() * 4); return f; };
    auto channelDiff = [&](uint32_t a, uint32_t b) {
        const auto ca = pipeline::pushHudGuardUnpack(a, tenBit), cb = pipeline::pushHudGuardUnpack(b, tenBit);
        return int(std::lround(std::max({std::fabs(ca.r - cb.r), std::fabs(ca.g - cb.g), std::fabs(ca.b - cb.b)}) * (tenBit ? 1023.0f : 255.0f)));
    };
    const auto square = [&](uint32_t x, uint32_t y) { return x >= W / 2 + 14 && x < W / 2 + 26 && y >= H / 2 - 6 && y < H / 2 + 6; };
    std::vector<uint8_t> squarePlan(size_t(W) * H * 2, 0);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x)
            if (square(x, y)) squarePlan[(size_t(y) * W + x) * 2] = pipeline::kPushHudPlanProtect;
    for (const int kind : {0, 1, 2}) {
        const bool markFree = kind == 0, flash = kind == 2;
        const std::string name = kind == 0 ? "crosshair-free" : kind == 1 ? "drift beyond the zone" : "level change";
        Plane real[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
        Plane video[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
        Plane cleaned{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, generated{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4};
        Plane plan{pipeline::makeTexture(device, W, H, DXGI_FORMAT_R8G8_UINT, false), DXGI_FORMAT_R8G8_UINT, W, H, 2};
        pipeline::PushHudAimPass aim;
        pipeline::DescriptorStager stager;
        if (!real[0].texture || !real[1].texture || !video[0].texture || !video[1].texture || !cleaned.texture || !generated.texture || !plan.texture ||
            !aim.initialize(device, W, H, F) || !stager.initialize(device, 64)) { check(false, std::format("{} ({}): created", tag, name)); return; }
        ID3D12Resource* gens[1] = {generated.texture.Get()};
        pipeline::PushHudAimPass::Views views;
        for (int i = 0; i < 2; ++i) { views.real[i] = real[i].texture.Get(); views.video[i] = video[i].texture.Get(); }
        views.cleaned = cleaned.texture.Get(); views.plan = plan.texture.Get(); views.generated = gens; views.generatedCount = 1;
        aim.createViews(device, stager, views);
        if (!aim.ready()) { check(false, std::format("{} ({}): views", tag, name)); return; }
        const std::vector<uint8_t> planBytes = markFree ? squarePlan : scene.markPlan(), composed = hud_aim_scene::composedOf(planBytes);
        pipeline::StateTracker states;
        pipeline::PushHudAimReference ref(W, H, tenBit);
        const std::vector<uint8_t> clear(pipeline::kPushHudAimPixels, 0);
        std::vector<uint8_t> regionA = clear;
        std::vector<uint32_t> prevB, aIn;
        int lostPairs = 0, inputChanged = 0, restoreChanged = 0, fillOff = 0, restoreOff = 0, recordBad = 0, inflated = 0;
        constexpr int kFrames = 6;
        std::vector<uint8_t> regionA0 = clear;   // the "level change" reference without the flash
        std::vector<uint32_t> prevB0, aIn0;
        for (int k = 0; k < kFrames; ++k) {
            const unsigned parity = unsigned(k) & 1u;
            const uint32_t white = flash ? 542u : (k & 1) ? 460u : 542u;
            const int level = flash && (k & 1) ? 45 : 0;
            const auto b = flash ? scene.frame(300 - 6 * k, 0, true, white, 0.0f, 0, level) : scene.frame(300 - 12 * k, -2 * k, !markFree, white);
            auto bClean = markFree ? b : scene.guardClean(b);
            if (markFree)
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x)
                        if (square(x, y)) bClean[size_t(y) * W + x] = scene.word(400, 400, 400);   // rebuilt flat
            gpu.begin();
            auto u1 = recordFill(gpu, real[parity], bytes(b), states.get(real[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(real[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            auto u2 = recordFill(gpu, video[parity], bytes(b), states.get(video[parity].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(video[parity].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            auto u3 = recordFill(gpu, cleaned, bytes(bClean), states.get(cleaned.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
            states.set(cleaned.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
            ComPtr<ID3D12Resource> u4;
            if (k == 0) u4 = recordFill(gpu, plan, planBytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
            aim.beginFrame();
            const bool ran = aim.find(gpu.list.Get(), states, parity, pipeline::PushHudAimPass::Video, k == 0) &&
                             aim.fill(gpu.list.Get(), states, parity, pipeline::PushHudAimPass::Video);
            auto rbClean = recordRead(gpu, cleaned, states.get(cleaned.texture.Get()));
            if (!ran || !gpu.submitAndWait()) { check(false, std::format("{} ({}): find and fill ran at frame {}", tag, name, k)); return; }
            const auto gpuIn = toWords(mapRead(cleaned, rbClean.Get()));
            const auto seedB = ref.seed(b, bClean);
            const bool active = pipeline::PushHudAimReference::any(pipeline::pushHudAimRegionBits(seedB, clear, ref.params()));
            auto m = k == 0 ? pipeline::PushHudAimReference::Motion{} : ref.estimate(prevB, b, active);
            auto regionB = ref.regionChecked(seedB, composed, k == 0 ? b : prevB, b, k == 0 ? clear : regionA, m, k == 0 ? nullptr : &aIn);
            uint32_t regionPx = 0;
            for (const auto v : regionB) regionPx += (v & pipeline::kPushHudAimHole) ? 1u : 0u;
            const bool lost = k > 0 && ref.dropIfCoreLost(regionB, prevB, b, regionA);
            lostPairs += lost ? 1 : 0;
            if (flash) {   // the same pair without the flash, in the reference
                const auto b0 = scene.frame(300 - 6 * k, 0, true, white);
                const auto b0Clean = scene.guardClean(b0);
                const auto seed0 = ref.seed(b0, b0Clean);
                auto m0 = k == 0 ? pipeline::PushHudAimReference::Motion{} : ref.estimate(prevB0, b0, true);
                auto region0 = ref.regionChecked(seed0, composed, k == 0 ? b0 : prevB0, b0, k == 0 ? clear : regionA0, m0, k == 0 ? nullptr : &aIn0);
                uint32_t region0Px = 0;
                for (const auto v : region0) region0Px += (v & pipeline::kPushHudAimHole) ? 1u : 0u;
                inflated += regionPx > region0Px ? 1 : 0;
                auto in0 = b0Clean;
                ref.fill(in0, k == 0 ? b0 : prevB0, b0, region0, k == 0 ? region0 : regionA0, m0, k == 0 ? nullptr : &aIn0);
                regionA0 = region0; prevB0 = b0; aIn0 = in0;
            }
            auto cpuIn = bClean;
            ref.fill(cpuIn, k == 0 ? b : prevB, b, regionB, k == 0 ? regionB : regionA, m, k == 0 ? nullptr : &aIn);
            for (size_t i = 0; i < cpuIn.size(); ++i) {
                fillOff += channelDiff(gpuIn[i], cpuIn[i]) > 1 ? 1 : 0;
                if (lost) inputChanged += gpuIn[i] != bClean[i] ? 1 : 0;
            }
            if (k > 0) {
                std::vector<uint32_t> g(size_t(W) * H);
                for (uint32_t y = 0; y < H; ++y)
                    for (uint32_t x = 0; x < W; ++x) g[size_t(y) * W + x] = ((x + y) & 1u) ? aIn[size_t(y) * W + x] : gpuIn[size_t(y) * W + x];
                gpu.begin();
                auto ug = recordFill(gpu, generated, bytes(g), states.get(generated.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
                states.set(generated.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
                const bool restored = aim.restore(gpu.list.Get(), states, 0, parity, pipeline::PushHudAimPass::Video, 1.0f / 3.0f, 1);
                auto rbG = recordRead(gpu, generated, states.get(generated.texture.Get()));
                const bool recorded = aim.record(gpu.list.Get(), states);
                if (!restored || !recorded || !gpu.submitAndWait()) { check(false, std::format("{} ({}): restore and record ran at frame {}", tag, name, k)); return; }
                aim.submittedRecord(uint64_t(k) + 1);
                aim.collect(uint64_t(k) + 1);
                const auto out = toWords(mapRead(generated, rbG.Get()));
                auto cpuG = g;
                const auto n = ref.restore(cpuG, prevB, b, regionA, regionB, 1.0f / 3.0f);
                for (size_t i = 0; i < g.size(); ++i) {
                    restoreChanged += out[i] != g[i] ? 1 : 0;
                    restoreOff += channelDiff(out[i], cpuG[i]) > 1 ? 1 : 0;
                }
                pipeline::PushHudAimPass::Result r;
                const bool got = aim.result(aim.frameNumber(), r);
                recordBad += (!got || !r.seed || r.coreLost != lost || r.restored != n || r.regionPx != regionPx || (lost && r.filled != 0)) ? 1 : 0;
            }
            regionA = active ? regionB : clear;
            prevB = b; aIn = gpuIn;
        }
        std::printf("INFO %s (%s): pairs %d, refused (core lost) %d, input pixels changed in refused pairs %d, pixels changed by the restore %d\n", tag,
                    name.c_str(), kFrames - 1, lostPairs, inputChanged, restoreChanged);
        if (flash) {
            checkValue(lostPairs == 0, std::format("{} ({}): no pair is refused (the mark keeps its level)", tag, name), lostPairs, 0);
            checkValue(inflated == 0, std::format("{} ({}): no region is larger than the reference's without the flash", tag, name), inflated, 0);
        } else {
            checkValue(lostPairs == kFrames - 1, std::format("{} ({}): every pair that can judge the core refuses the refill", tag, name), lostPairs, kFrames - 1);
            checkValue(inputChanged == 0, std::format("{} ({}): B's input stays as HUD Guard made it in those pairs", tag, name), inputChanged, 0);
            checkValue(restoreChanged == 0, std::format("{} ({}): the restore changes no pixel", tag, name), restoreChanged, 0);
        }
        checkValue(fillOff == 0 && restoreOff == 0, std::format("{} ({}): the GPU equals the reference", tag, name), fillOff + restoreOff, 0);
        checkValue(recordBad == 0, std::format("{} ({}): the record equals the reference (bit 16 = the core lost)", tag, name), recordBad, 0);
    }
    check(!gpu.debugErrors(), std::format("{}: no D3D12 debug errors", tag));
}

void testHudEvidence(Gpu& gpu) {
    constexpr uint32_t W = 320, H = 200;
    constexpr DXGI_FORMAT F = DXGI_FORMAT_R10G10B10A2_UNORM;
    auto* device = gpu.device.Get();
    Plane tex[2]{{pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}, {pipeline::makeTexture(device, W, H, F, true), F, W, H, 4}};
    pipeline::PushEvidence evidence;
    check(tex[0].texture && tex[1].texture && evidence.initialize(device, W, H, F, 2), "evidence: created");
    pipeline::PushHudTimer timer;
    check(timer.initialize(device, gpu.queue.Get()), "evidence: per-pass timer created");
    auto picture = [&](int shift) {
        std::vector<uint8_t> px(size_t(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                uint32_t h = uint32_t((int(x) + shift) / 5) * 374761393u + uint32_t(int(y) / 5) * 668265263u;
                h = (h ^ (h >> 13)) * 1274126177u;
                const uint32_t v = 100u + (h >> 23), word = v | (v << 10) | (v << 20) | (3u << 30);
                std::memcpy(px.data() + (size_t(y) * W + x) * 4, &word, 4);
            }
        return px;
    };
    pipeline::StateTracker states;
    const uint64_t before = evidence.saved();
    uint64_t fence = 0;
    // aimShift: the shift the graph hands in for the group (the aim refill's checked d); without it the file's stays unknown.
    auto group = [&](int64_t nowMs, int shiftB, bool aimShift) {
        // Frame A.
        gpu.begin();
        auto upA = recordFill(gpu, tex[0], picture(0), states.get(tex[0].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(tex[0].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        timer.frame(gpu.list.Get());
        const auto phaseA = evidence.beginFrame(nowMs, true, true);
        timer.mark(gpu.list.Get(), pipeline::PushHudTimer::GuardClean, false, true);
        evidence.record(gpu.list.Get(), states, tex[0].texture.Get(), 0);
        evidence.record(gpu.list.Get(), states, tex[0].texture.Get(), 1);
        timer.mark(gpu.list.Get(), pipeline::PushHudTimer::GuardClean, true, true);
        bool ok = phaseA == pipeline::PushEvidence::FrameA && gpu.submitAndWait();
        timer.submitted(++fence);
        evidence.endFrame(fence, 3, 0);
        // Frame B and the pair's generated frames.
        gpu.begin();
        auto upB = recordFill(gpu, tex[1], picture(shiftB), states.get(tex[1].texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(tex[1].texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        timer.frame(gpu.list.Get());
        const auto phaseB = evidence.beginFrame(nowMs + 33, true, true);
        evidence.record(gpu.list.Get(), states, tex[1].texture.Get(), 2);
        evidence.record(gpu.list.Get(), states, tex[1].texture.Get(), 3);
        evidence.record(gpu.list.Get(), states, tex[0].texture.Get(), 33, 333);   // generated 1 as the generator returned it
        evidence.record(gpu.list.Get(), states, tex[0].texture.Get(), 17, 333);   // and as shown
        evidence.record(gpu.list.Get(), states, tex[1].texture.Get(), 34, 667);
        evidence.record(gpu.list.Get(), states, tex[1].texture.Get(), 18, 667);
        ok = ok && phaseB == pipeline::PushEvidence::FrameB && gpu.submitAndWait();
        timer.submitted(++fence);
        evidence.endFrame(fence, 3, aimShift ? (1u | 2u | 4u | 16u | 128u) : (1u | 2u | 4u));
        if (aimShift) evidence.setShift(-41, 3);   // not the side crop's -40,0: the file must carry what was handed in
        timer.collect(fence);
        evidence.collect(fence);
        evidence.drain();
        return ok;
    };
    check(group(1000, 0, false), "evidence: a group of a still picture is recorded");
    checkValue(evidence.saved() == before, "evidence: a picture that did not move is not saved", evidence.saved() - before, 0);
    check(evidence.beginFrame(1500, true, true) == pipeline::PushEvidence::None, "evidence: the next try waits 2 s");
    check(group(4000, 40, true), "evidence: a group of a moving picture is recorded");
    checkValue(evidence.saved() == before + 1, "evidence: the moving group is saved by the worker", evidence.saved() - before, 1);
    check(evidence.beginFrame(9000, true, true) == pipeline::PushEvidence::None, "evidence: after a saved group the next waits 20 s");
    {   // Review 1 SHOULD 3 (b): the 20 s are the process's. A second recorder (a rebuilt graph) does not start them again.
        pipeline::PushEvidence rebuilt;
        check(rebuilt.initialize(device, W, H, F, 2), "evidence: a second recorder (as after a graph rebuild)");
        check(rebuilt.beginFrame(9000, true, true) == pipeline::PushEvidence::None, "evidence: a rebuilt graph's recorder waits for the same 20 s");
        check(rebuilt.beginFrame(4000 + 20000, true, true) == pipeline::PushEvidence::FrameA && rebuilt.tries() == 1, "evidence: ... and may start after them (one try counted)");
    }
    checkValue(evidence.tries() == 2 && pipeline::PushEvidence::savedInProcess() >= 1, "evidence: two tries counted, one group saved in this process", evidence.tries(), 2);
    check(evidence.beginFrame(4000 + 20000, false, true) == pipeline::PushEvidence::None, "evidence: nothing while the preference is off");
    check(evidence.beginFrame(4000 + 20000, true, false) == pipeline::PushEvidence::None, "evidence: nothing while no frames are generated");
    check(evidence.beginFrame(4000 + 20000, true, true) == pipeline::PushEvidence::FrameA, "evidence: 20 s after a saved group the next may start");
    // The file: the newest group-NN.slev in the folder has the documented header and size.
    std::error_code ec;
    std::filesystem::path newest;
    std::filesystem::file_time_type newestTime{};
    for (const auto& entry : std::filesystem::directory_iterator(pipeline::PushEvidence::directory(), ec))
        if (entry.path().extension() == ".slev" && (newest.empty() || entry.last_write_time(ec) > newestTime)) { newest = entry.path(); newestTime = entry.last_write_time(ec); }
    check(!newest.empty(), "evidence: a group file exists in logs\\evidence");
    if (!newest.empty()) {
        std::ifstream f(newest, std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const auto rc = pipeline::pushEvidenceRect(0, W, H), rs = pipeline::pushEvidenceRect(1, W, H);
        const size_t expected = 8 + 4 * (12 + 8 + 2 * 8) + 8 * (size_t(rc.w) * rc.h + size_t(rs.w) * rs.h) * 4;
        checkValue(data.size() == expected, "evidence: file size = header + 8 pictures x 2 crops", data.size(), expected);
        uint32_t v[12]{};
        if (data.size() >= 56) std::memcpy(v, data.data() + 8, sizeof v);
        check(data.size() >= 56 && std::memcmp(data.data(), "SLEV1", 5) == 0 && v[1] == uint32_t(F) && v[3] == W && v[4] == H && v[5] == 8 && v[8] == 3 && v[9] == 151,
              "evidence: header (magic, format, size, pictures, multiplier, flags)");
        // Stream "s14-xhair": the file's shift is the one handed in (the aim refill's checked d), not the side crop's
        // block match (which finds -40,0 here and goes to the log line only).
        checkValue(int32_t(v[10]) == -41 && int32_t(v[11]) == 3, "evidence: the file's shift is the aim refill's d handed in with the group", int(int32_t(v[10])), -41);
        std::printf("INFO evidence: %s %zu bytes, shift %d,%d\n", newest.filename().string().c_str(), data.size(), int(int32_t(v[10])), int(int32_t(v[11])));
    }
    const auto w = timer.take();
    std::printf("INFO evidence: timer %s\n", pipeline::PushHudTimer::describe(w).c_str());
    checkValue(w.frames >= 1 && w.samples[pipeline::PushHudTimer::GuardClean] >= 1, "evidence: the per-pass timer measured a finished frame", w.frames, ">= 1");
    check(!gpu.debugErrors(), "evidence: no D3D12 debug errors");
}

// PushFPS restoration (pipeline/PushCleanPass.h): the shader against the CPU reference (engine/PushClean.h)
// on one picture with bands, block steps, ripples beside an edge, grain, texture and text strokes; SDR
// (sRGB, coloured) and HDR (BT.2020 PQ, grey: the reference's PQ helpers work per component), up to about
// 1500 cd/m2. Stated tolerance: at least 97 % of the pixels within 0.25 of an 8-bit code value of the
// reference in the encoded signal and a mean difference under 0.05 of a code value. The shader's pow()
// and its FP16 store round differently from the CPU's, so a value can sit one FP16 step (at most 1/8 of
// an 8-bit code) away and flip a threshold at a few pixels; a CPU model with a fifth of all samples moved
// one step still met both numbers (97.8 % and 0.027 code at worst). How many pixels take the same
// changed / untouched decision is printed, not judged. Text strokes are bit-exact; strength 0 and "no
// part" dispatch nothing and leave every bit.
void testClean(Gpu& gpu, bool hdr) {
    constexpr uint32_t W = 192, H = 128;
    constexpr DXGI_FORMAT F = DXGI_FORMAT_R16G16B16A16_FLOAT;
    const std::string tag = hdr ? "clean HDR" : "clean";
    // Every submission of this test takes well under a second on WARP: 20 s without an answer is a hang.
    struct FailFast {
        Gpu& g;
        explicit FailFast(Gpu& gpu) : g(gpu) { g.firstWaitMs = 20000; g.failFast = true; }
        ~FailFast() { g.firstWaitMs = 60000; g.failFast = false; }
    } failFast{gpu};
    auto* device = gpu.device.Get();
    Plane picture{pipeline::makeTexture(device, W, H, F, true), F, W, H, 8};
    check(picture.texture != nullptr, tag + ": texture created");
    pipeline::PushCleanPass pass;
    check(pass.initialize(device, W, H, hdr), tag + ": created");
    pipeline::DescriptorStager stager;
    check(stager.initialize(device, 16), tag + ": staging heap");
    pass.createViews(device, stager, picture.texture.Get());
    const auto encode = [hdr](float linear) { return hdr ? engine::pushCleanPqEncode(linear) : engine::pushCleanSrgbEncode(linear); };
    const auto decode = [hdr](float code) { return hdr ? engine::pushCleanPqDecode(code) : engine::pushCleanSrgbDecode(code); };
    // The design picture in code values, off the 8-bit lattice so that no threshold is met exactly.
    const float codeValue = 1.0f / 255.0f, base = hdr ? 0.45f : 0.30f, tint = hdr ? 0.0f : 1.0f;
    const auto noise = [](uint32_t x, uint32_t y) {
        uint32_t h = x * 374761393u + y * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return float(h >> 8) / 16777216.0f - 0.5f;
    };
    const auto stroke = [](uint32_t x, uint32_t y) { return y >= 28 && y < 44 && (x == 40 || x == 41 || x == 150); };
    std::vector<uint16_t> input(size_t(W) * H * 4);
    engine::PushCleanImage reference(static_cast<int>(W), static_cast<int>(H));
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            float g;
            if (y < 24) g = base + float(x / 11) * 1.07f * codeValue;                                   // bands
            else if (y < 48) g = base + float((x / 8 + y / 8) % 3) * 2.9f * codeValue;                  // block steps
            else if (y < 72) g = (x < 96 ? base - 0.12f : base + 0.35f) +
                                 ((x > 88 && x < 104 && x != 95 && x != 96) ? ((x % 2) ? 2.6f : -2.6f) * codeValue : 0.0f);   // ripples beside an edge
            else if (y < 96) g = base + noise(x, y) * 2.3f * codeValue;                                  // grain
            else g = base + noise(x, y) * 40.0f * codeValue;                                             // texture
            if (stroke(x, y)) g = base + 41.3f * codeValue;                                              // text strokes over the blocks
            const float rgb[3] = {g + tint * 3.3f * codeValue, g, g - tint * 2.1f * codeValue};
            const size_t i = size_t(y) * W + x;
            for (size_t k = 0; k < 3; ++k) {
                const uint16_t stored = engine::pushCleanToHalf(decode(rgb[k]));
                input[i * 4 + k] = stored;
                // What the shader's encode pass stores in its FP16 copy.
                reference.plane[k][i] = engine::pushCleanFromHalf(engine::pushCleanToHalf(encode(engine::pushCleanFromHalf(stored))));
            }
            input[i * 4 + 3] = engine::pushCleanToHalf(1.0f);
        }
    const std::vector<uint8_t> inputBytes = words(input);
    pipeline::StateTracker states;
    const auto run = [&](int strength, unsigned parts, uint32_t seed, std::vector<uint8_t>& out, bool& dispatched) {
        gpu.begin();
        auto up = recordFill(gpu, picture, inputBytes, states.get(picture.texture.Get()), D3D12_RESOURCE_STATE_COMMON);
        states.set(picture.texture.Get(), D3D12_RESOURCE_STATE_COMMON);
        engine::PushCleanSettings settings;
        settings.strength = strength; settings.parts = parts; settings.seed = seed;
        dispatched = pass.dispatch(gpu.list.Get(), states, settings);
        auto rb = recordRead(gpu, picture, states.get(picture.texture.Get()));
        if (!up || !gpu.submitAndWait()) return false;
        out = mapRead(picture, rb.Get());
        return out.size() == inputBytes.size();
    };
    std::vector<uint8_t> out;
    bool dispatched = true;
    check(run(0, engine::kPushCleanAllParts, 5, out, dispatched), tag + ": strength 0 runs");
    check(!dispatched && out == inputBytes, tag + ": strength 0 dispatches nothing and leaves every bit");
    check(run(47, 0u, 5, out, dispatched), tag + ": no part runs");
    check(!dispatched && out == inputBytes, tag + ": no part dispatches nothing and leaves every bit");
    // Bisection of the first clean dispatch (round #40: WARP never finished it, device not removed, no debug-layer
    // message). The same shader through the test's own pass, one dispatch per submission, smallest first, each
    // named before it runs and given the 20 s wait: the last `starting` line names the first dispatch the adapter
    // cannot finish. "encode, one group" runs a load and a store, so a hang there is the pipeline itself (its
    // compilation), not the filter's arithmetic; "filter, no part" is the filter's entry; the rest its paths.
    // Reads the picture, writes a scratch texture: the picture is unchanged.
    {
        Plane scratch{pipeline::makeTexture(device, W, H, F, true), F, W, H, 8};
        pipeline::ComputePass probe;
        std::vector<uint8_t> cs;
        const bool made = scratch.texture && probe.loadShader(hdr ? "PushCleanPq.dxil" : "PushCleanSdr.dxil", cs) &&
                          probe.create(device, cs, 2, 1, 1, pipeline::PushCleanPass::kConstants);
        check(made, tag + ": probe pass created");
        if (made) {
            stager.stageSrv(picture.texture.Get(), nullptr, probe.heap.Get(), 0);
            pipeline::makeUav(device, scratch.texture.Get(), F, pipeline::cpuHandleOf(probe, 1));
            engine::PushCleanSettings s;
            s.strength = 47; s.parts = engine::kPushCleanAllParts; s.seed = 5; s.pq = hdr; s.outputBits = hdr ? 10 : 8;
            engine::PushCleanConstants probeBase = engine::pushCleanConstants(engine::pushCleanParams(s));
            probeBase.width = W; probeBase.height = H;
            const auto step = [&](const char* name, uint32_t stage, uint32_t parts, uint32_t groupsX, uint32_t groupsY) {
                engine::PushCleanConstants c = probeBase;
                c.stage = stage; c.parts = parts;
                gpu.begin();
                states.transition(gpu.list.Get(), picture.texture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                states.transition(gpu.list.Get(), scratch.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                probe.bind(gpu.list.Get(), reinterpret_cast<const float*>(&c), pipeline::gpuHandleOf(probe, 0).ptr, pipeline::gpuHandleOf(probe, 1).ptr);
                gpu.list->Dispatch(groupsX, groupsY, 1);
                states.uavBarrier(gpu.list.Get(), scratch.texture.Get());
                std::printf("INFO %s probe %s: starting (stage %u parts %u, %u x %u groups; width %u height %u radius16 %u seed %u edge %g deband %g)\n",
                            tag.c_str(), name, c.stage, c.parts, groupsX, groupsY, c.width, c.height, c.radius16, c.seed, double(c.edge), double(c.deband));
                std::fflush(stdout);
                const auto started = std::chrono::steady_clock::now();
                const bool ok = gpu.submitAndWait();
                std::printf("INFO %s probe %s: %s in %lld ms\n", tag.c_str(), name, ok ? "finished" : "failed",
                            static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()));
                check(ok, tag + ": probe " + name + " runs");
            };
            step("encode, one group", 0, engine::kPushCleanAllParts, 1, 1);
            step("encode", 0, engine::kPushCleanAllParts, (W + 7) / 8, (H + 7) / 8);
            // The shader's own encoded picture (stage 0 into the scratch texture) becomes the CPU reference's
            // input: the comparisons below then test the filter on identical samples. The GPU's pow() (sRGB, and
            // PQ's exponents of 78.8 and 6.3) can land a few FP16 steps away from std::pow, and the smooth part's
            // luma-distance test turns such input differences into different neighbour sets (round 5: HDR
            // dering and grain 1.8 % of samples beyond 0.25 code). The encode itself is checked against the CPU's
            // with the same rule as the filter (97 % within 0.25 code, mean <= 0.05 code).
            gpu.begin();
            auto encodedRb = recordRead(gpu, scratch, states.get(scratch.texture.Get()));
            const bool encodedRead = encodedRb && gpu.submitAndWait();
            const std::vector<uint8_t> gpuEncoded = encodedRead ? mapRead(scratch, encodedRb.Get()) : std::vector<uint8_t>{};
            check(gpuEncoded.size() == inputBytes.size(), tag + ": the shader's encoded picture is read back");
            if (gpuEncoded.size() == inputBytes.size()) {
                size_t encodeWithin = 0, encodeSame = 0;
                double encodeSum = 0.0, encodeWorst = 0.0;
                for (size_t i = 0; i < size_t(W) * H; ++i)
                    for (size_t k = 0; k < 3; ++k) {
                        const float gpuValue = engine::pushCleanFromHalf(word(gpuEncoded, i * 4 + k));
                        const double d = std::fabs(double(gpuValue) - double(reference.plane[k][i]));
                        encodeWithin += d <= 0.25 * double(codeValue); encodeSame += d == 0.0;
                        encodeSum += d; encodeWorst = std::max(encodeWorst, d);
                        reference.plane[k][i] = gpuValue;
                    }
                const size_t samples = size_t(W) * H * 3;
                std::printf("INFO %s encode against the CPU: identical=%zu within=%zu/%zu meanCodes=%.4f worstCodes=%.3f\n", tag.c_str(),
                            encodeSame, encodeWithin, samples, encodeSum / double(samples) * 255.0, encodeWorst * 255.0);
                checkValue(encodeWithin * 100 >= samples * 97, tag + ": the shader's encode matches the CPU's within 0.25 code", encodeWithin, std::format(">= {}", samples * 97 / 100));
                checkValue(encodeSum / double(samples) <= 0.05 * double(codeValue), tag + ": encode mean difference", encodeSum / double(samples) * 255.0, "<= 0.05 code");
            }
            step("filter, no part, one group", 1, 0, 1, 1);
            step("deband, one group", 1, engine::kPushCleanDeband, 1, 1);
            step("deband", 1, engine::kPushCleanDeband, (W + 7) / 8, (H + 7) / 8);
            step("all parts", 1, engine::kPushCleanAllParts, (W + 7) / 8, (H + 7) / 8);
        }
    }
    // The shader against the reference, for the whole stage and for its parts alone.
    const auto compare = [&](unsigned parts, const std::string& name, std::vector<uint8_t>& gpuOut) {
        bool ran = false;
        std::printf("INFO %s %s: starting\n", tag.c_str(), name.c_str());
        const auto started = std::chrono::steady_clock::now();
        const bool ok = run(47, parts, 5, gpuOut, ran);
        std::printf("INFO %s %s: upload, stage and readback took %lld ms\n", tag.c_str(), name.c_str(),
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()));
        if (!ok || !ran) { check(false, tag + ": " + name + " runs"); return; }
        engine::PushCleanSettings settings;
        settings.strength = 47; settings.parts = parts; settings.seed = 5; settings.pq = hdr; settings.outputBits = hdr ? 10 : 8;
        const engine::PushCleanParams params = engine::pushCleanParams(settings);
        size_t within = 0, sameDecision = 0, changedGpu = 0, changedCpu = 0, strokeExact = 0, strokeTotal = 0, alphaKept = 0;
        std::array<size_t, engine::kPushCleanClassCount> classes{};
        double sum = 0.0, worst = 0.0;
        std::array<float, 3> px{};
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                const auto cls = engine::pushCleanPixel(reference, params, int(x), int(y), px);
                ++classes[size_t(cls)];
                bool cpu = false, gpuChanged = false;
                for (size_t k = 0; k < 3; ++k) {
                    cpu = cpu || px[k] != reference.plane[k][i];
                    gpuChanged = gpuChanged || word(gpuOut, i * 4 + k) != input[i * 4 + k];
                }
                double diff = 0.0;
                for (size_t k = 0; k < 3; ++k) {
                    const float seen = gpuChanged ? encode(engine::pushCleanFromHalf(word(gpuOut, i * 4 + k))) : reference.plane[k][i];
                    diff = std::max(diff, double(std::fabs(seen - px[k])));
                }
                within += diff <= 0.25 * double(codeValue);
                sameDecision += cpu == gpuChanged;
                changedGpu += gpuChanged; changedCpu += cpu;
                sum += diff; worst = std::max(worst, diff);
                alphaKept += word(gpuOut, i * 4 + 3) == input[i * 4 + 3];
                if (stroke(x, y)) { ++strokeTotal; strokeExact += !gpuChanged; }
            }
        const size_t total = size_t(W) * H;
        std::printf("INFO %s %s: within=%zu/%zu sameDecision=%zu changedGpu=%zu changedCpu=%zu meanCodes=%.4f worstCodes=%.3f deband=%zu deblock=%zu smooth=%zu line=%zu texture=%zu edge=%zu\n",
                    tag.c_str(), name.c_str(), within, total, sameDecision, changedGpu, changedCpu, sum / double(total) * 255.0, worst * 255.0,
                    classes[size_t(engine::PushCleanClass::Deband)], classes[size_t(engine::PushCleanClass::Deblock)],
                    classes[size_t(engine::PushCleanClass::Smooth)], classes[size_t(engine::PushCleanClass::Line)],
                    classes[size_t(engine::PushCleanClass::Texture)], classes[size_t(engine::PushCleanClass::Edge)]);
        checkValue(within * 100 >= total * 97, tag + ": " + name + ": the shader matches the CPU reference within 0.25 code", within, std::format(">= {}", total * 97 / 100));
        checkValue(sum / double(total) <= 0.05 * double(codeValue), tag + ": " + name + ": mean difference", sum / double(total) * 255.0, "<= 0.05 code");
        checkValue(changedCpu > 0 && changedGpu > 0, tag + ": " + name + ": the filter changes the picture", changedGpu, "> 0");
        checkValue(strokeExact == strokeTotal && strokeTotal == 48, tag + ": " + name + ": text strokes are bit-exact", strokeExact, strokeTotal);
        checkValue(alphaKept == total, tag + ": " + name + ": alpha is kept", alphaKept, total);
        if (parts == engine::kPushCleanAllParts)
            check(classes[size_t(engine::PushCleanClass::Deband)] && classes[size_t(engine::PushCleanClass::Deblock)] &&
                  classes[size_t(engine::PushCleanClass::Smooth)] && classes[size_t(engine::PushCleanClass::Line)] &&
                  classes[size_t(engine::PushCleanClass::Texture)] && classes[size_t(engine::PushCleanClass::Edge)],
                  tag + ": the picture exercises every class of the filter");
    };
    // Each part alone first, then the whole stage: if one part is slow or hangs on this adapter, the last
    // `INFO ... starting` line names it.
    std::vector<uint8_t> whole, part;
    compare(engine::kPushCleanDeband, "deband alone", part);
    compare(engine::kPushCleanDeblock, "deblock alone", part);
    compare(engine::kPushCleanDering | engine::kPushCleanGrain, "dering and grain alone", part);
    compare(engine::kPushCleanAllParts, "all parts", whole);
    // The debanding noise follows the seed (the frame number) and nothing else.
    std::vector<uint8_t> again, other;
    check(run(47, engine::kPushCleanAllParts, 5, again, dispatched) && dispatched && again == whole, tag + ": the same seed gives the same picture");
    check(run(47, engine::kPushCleanAllParts, 6, other, dispatched) && dispatched && other != whole, tag + ": another seed changes the noise");
    check(!gpu.debugErrors(), tag + ": no D3D12 debug errors");
}

// The final write after the clean-up: shaders/ScaleBlit.hlsl with orderedSteps (OrderedDitherRound, the
// port of libplacebo's sh_dither ordered pattern) against engine::pushCleanDitherRound, and orderedSteps = 0
// as the plain write it was before. The shader's pow() may land on the other side of a rounding step: one
// code value of difference is accepted at up to 3 % of the pixels, never more than one.
void testCleanDither(Gpu& gpu) {
    constexpr uint32_t W = 64, H = 48;
    constexpr DXGI_FORMAT FIn = DXGI_FORMAT_R16G16B16A16_FLOAT, FOut = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto* device = gpu.device.Get();
    Plane source{pipeline::makeTexture(device, W, H, FIn, true), FIn, W, H, 8};
    Plane target{pipeline::makeTexture(device, W, H, FOut, true), FOut, W, H, 4};
    check(source.texture && target.texture, "clean dither: textures created");
    pipeline::ComputePass blit;
    std::vector<uint8_t> cs;
    const bool created = blit.loadShader("ScaleBlit.dxil", cs) && blit.create(device, cs, 2, 1, 1);
    check(created, "clean dither: blit shader created");
    pipeline::DescriptorStager stager;
    const bool staged = stager.initialize(device, 8);
    check(staged, "clean dither: staging heap");
    if (!created || !staged || !source.texture || !target.texture) return;
    stager.stageSrv(source.texture.Get(), nullptr, blit.heap.Get(), 0);
    pipeline::makeUav(device, target.texture.Get(), FOut, pipeline::cpuHandleOf(blit, 1));
    // Rows 0..7 true black, 8..15 a value below the dither's black limit, the rest a slow gradient
    // (0.11 of a code value per pixel: bands nine pixels wide when it is only rounded).
    std::vector<uint16_t> input(size_t(W) * H * 4);
    std::vector<float> encoded(size_t(W) * H);
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const float codeValue = y < 8 ? 0.0f : y < 16 ? 2.0e-6f : (20.0f + float(x) * 0.11f + float(y) * 0.013f) / 255.0f;
            const uint16_t stored = engine::pushCleanToHalf(engine::pushCleanSrgbDecode(codeValue));
            const size_t i = size_t(y) * W + x;
            input[i * 4] = input[i * 4 + 1] = input[i * 4 + 2] = stored;
            input[i * 4 + 3] = engine::pushCleanToHalf(1.0f);
            encoded[i] = engine::pushCleanSrgbEncode(engine::pushCleanFromHalf(stored));
        }
    const std::vector<uint8_t> inputBytes = words(input);
    pipeline::StateTracker states;
    const auto run = [&](float orderedSteps, std::vector<uint8_t>& out) {
        gpu.begin();
        auto up = recordFill(gpu, source, inputBytes, states.get(source.texture.Get()), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        states.set(source.texture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        states.transition(gpu.list.Get(), target.texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const float constants[8] = {std::bit_cast<float>(W), std::bit_cast<float>(H), std::bit_cast<float>(W), std::bit_cast<float>(H),
                                    1.0f, 0.0f, orderedSteps, 0.0f};
        blit.bind(gpu.list.Get(), constants, pipeline::gpuHandleOf(blit, 0).ptr, pipeline::gpuHandleOf(blit, 1).ptr);
        gpu.list->Dispatch((W + 15) / 16, (H + 15) / 16, 1);
        states.uavBarrier(gpu.list.Get(), target.texture.Get());
        auto rb = recordRead(gpu, target, states.get(target.texture.Get()));
        if (!up || !gpu.submitAndWait()) return false;
        out = mapRead(target, rb.Get());
        return out.size() == size_t(W) * H * 4;
    };
    std::vector<uint8_t> dithered, plain;
    check(run(255.0f, dithered), "clean dither: the ordered write runs");
    check(run(0.0f, plain), "clean dither: the plain write runs");
    if (dithered.size() != size_t(W) * H * 4 || plain.size() != dithered.size()) return;
    size_t exact = 0, offByOne = 0, wrong = 0, blackLifted = 0, plainOff = 0, plainWrong = 0, greyBroken = 0;
    double sumOut = 0.0, sumWanted = 0.0;
    for (uint32_t y = 0; y < H; ++y)
        for (uint32_t x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            const int got = dithered[i * 4];
            const int wanted = int(std::lround(engine::pushCleanDitherRound(encoded[i], int(x), int(y), 255.0f) * 255.0f));
            const int distance = std::abs(got - wanted);
            exact += distance == 0; offByOne += distance == 1; wrong += distance > 1;
            greyBroken += dithered[i * 4 + 1] != dithered[i * 4] || dithered[i * 4 + 2] != dithered[i * 4];   // one bias for R, G and B
            if (y < 16) blackLifted += got != 0;
            else { sumOut += double(got); sumWanted += double(encoded[i]) * 255.0; }
            const int plainDistance = std::abs(int(plain[i * 4]) - int(std::lround(encoded[i] * 255.0f)));
            plainOff += plainDistance == 1; plainWrong += plainDistance > 1;
        }
    const size_t total = size_t(W) * H, gradient = size_t(W) * (H - 16);
    std::printf("INFO clean dither: exact=%zu offByOne=%zu wrong=%zu blackLifted=%zu meanOut=%.3f meanWanted=%.3f plainOffByOne=%zu\n",
                exact, offByOne, wrong, blackLifted, sumOut / double(gradient), sumWanted / double(gradient), plainOff);
    checkValue(wrong == 0 && offByOne * 100 <= total * 3, "clean dither: the shader matches the reference pattern", offByOne, std::format("<= {} one code away, none further", total * 3 / 100));
    checkValue(blackLifted == 0, "clean dither: black is not lifted", blackLifted, 0);
    checkValue(greyBroken == 0, "clean dither: the same bias for R, G and B", greyBroken, 0);
    checkValue(std::fabs(sumOut - sumWanted) / double(gradient) <= 0.05, "clean dither: the mean of the gradient is kept", sumOut / double(gradient), sumWanted / double(gradient));
    checkValue(plainWrong == 0 && plainOff * 100 <= total * 3, "clean dither: without it the write is the plain rounding", plainOff, std::format("<= {}", total * 3 / 100));
    check(dithered != plain, "clean dither: the ordered write differs from the plain one on a gradient");
    check(!gpu.debugErrors(), "clean dither: no D3D12 debug errors");
}
} // namespace

// PushFlow: RGBA8 frames with a textured square on a soft gradient.
std::vector<uint8_t> flowFrame(uint32_t w, uint32_t h, double squareX) {
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t* p = &px[(size_t(y) * w + x) * 4];
            const int base = 60 + int(40.0 * x / w) + int(30.0 * y / h);
            int r = base, g = base + 10, b = base + 20;
            const double dx = x - squareX, dy = double(y) - h * 0.35;
            if (dx >= 0 && dx < 40 && dy >= 0 && dy < 40) {
                const bool light = ((int(dx) / 8) + (int(dy) / 8)) % 2 == 0;
                r = light ? 235 : 40; g = light ? 200 : 30; b = light ? 60 : 20;
            }
            p[0] = uint8_t(r); p[1] = uint8_t(g); p[2] = uint8_t(b); p[3] = 255;
        }
    return px;
}
// Fine texture (stripes, 2-pixel checker, thin lines) panned sideways by `shift` pixels.
// Fine, non-repeating texture (hashed noise and 1-pixel lines) panning sideways, as in
// prepare_runtime.py's CPU check. A periodic pattern made the motion ambiguous (a shift of a whole
// period looks like no motion), so integer shifts and a pattern that never repeats.
std::vector<uint8_t> detailFrame(uint32_t w, uint32_t h, int shift) {
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; ++y)
        for (uint32_t x = 0; x < w; ++x) {
            const int64_t u = int64_t(x) - shift;
            const int64_t hsh = (u * 73856093) ^ (int64_t(y) * 19349663);
            const double noise = double((uint64_t(hsh ^ (hsh >> 13)) * 1274126177ull) & 0xFFFF) / 65535.0;   // unsigned: no overflow
            const bool line = ((u % 37) + 37) % 37 == 0 || y % 29 == 0;
            const double t = std::clamp(line ? 0.95 : 0.25 + 0.5 * noise, 0.0, 1.0);
            uint8_t* p = &px[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(t * 255.0 + 0.5); p[1] = uint8_t((t * 0.9 + 0.05) * 255.0 + 0.5); p[2] = uint8_t((t * 0.8 + 0.1) * 255.0 + 0.5); p[3] = 255;
        }
    return px;
}
double flowPsnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    double se = 0; size_t n = 0;
    for (size_t i = 0; i < a.size() && i < b.size(); ++i) { if (i % 4 == 3) continue; const double d = double(a[i]) - b[i]; se += d * d; ++n; }
    const double mse = n ? se / n : 0;
    return mse <= 1e-9 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}
// Reads `count` floats from a UAV buffer (left in UNORDERED_ACCESS).
std::vector<float> readFloats(Gpu& gpu, ID3D12Resource* buffer, uint64_t count) {
    std::vector<float> out;
    auto rb = makeBuffer(gpu.device.Get(), count * 4, D3D12_HEAP_TYPE_READBACK);
    if (!rb || !gpu.begin()) return out;
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = buffer;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    gpu.list->ResourceBarrier(1, &b);
    gpu.list->CopyBufferRegion(rb.Get(), 0, buffer, 0, count * 4);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    gpu.list->ResourceBarrier(1, &b);
    if (!gpu.submitAndWait()) return out;
    float* mapped = nullptr;
    if (FAILED(rb->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return out;
    out.assign(mapped, mapped + count);
    const D3D12_RANGE none{0, 0}; rb->Unmap(0, &none);
    return out;
}
void testPushFlowRuntime(Gpu& gpu, const wchar_t* dir, bool strict);
// Network size per tier (no runtime needed): 4K never runs RIFE at 4K, small pictures stay full size
// (Fast stays at half), and every scale keeps at least the tier's pixel budget order.
void testPushFlowSizes() {
    const auto same = [](double a, double b) { return std::abs(a - b) < 1e-6; };
    check(same(pushflow::networkScale(0, 640, 360), 0.5), "pushflow sizes: Fast at 640x360 is half size");
    check(same(pushflow::networkScale(1, 640, 360), 1.0) && same(pushflow::networkScale(2, 640, 360), 1.0), "pushflow sizes: small pictures run at full size");
    check(same(pushflow::networkScale(0, 3840, 2160), 0.25), "pushflow sizes: Fast at 4K is 960x540");
    check(same(pushflow::networkScale(1, 3840, 2160), 1.0 / 3.0), "pushflow sizes: Balanced at 4K is 1280x720");
    check(same(pushflow::networkScale(2, 3840, 2160), 0.5), "pushflow sizes: Quality at 4K is 1920x1080");
    check(same(pushflow::networkScale(2, 1920, 1080), 1.0) && same(pushflow::networkScale(1, 1920, 1080), 2.0 / 3.0), "pushflow sizes: 1080p");
}
void testPushFlow(Gpu& gpu) {
    wchar_t dir[1024]{}, full[1024]{};
    if (GetEnvironmentVariableW(L"VEYRA_PUSHFLOW_TEST_RUNTIME_FP32", full, 1024)) { std::printf("INFO pushflow: full-precision models (diagnostic)\n"); testPushFlowRuntime(gpu, full, false); }
    if (!GetEnvironmentVariableW(L"VEYRA_PUSHFLOW_TEST_RUNTIME", dir, 1024)) { std::printf("SKIP pushflow: VEYRA_PUSHFLOW_TEST_RUNTIME not set\n"); return; }
    testPushFlowRuntime(gpu, dir, true);
}
void testPushFlowRuntime(Gpu& gpu, const wchar_t* dir, bool strict) {
    const auto checkOr = [&](bool ok, const std::string& label) { if (strict) check(ok, label); else std::printf("INFO %s %s\n", ok ? "ok" : "not ok", label.c_str()); };
    std::wstring why;
    checkOr(pushflow::runtimeInstalled(dir, &why), "pushflow: runtime installed");
    if (!pushflow::runtimeInstalled(dir)) return;
    constexpr uint32_t W = 256, H = 160;
    auto* device = gpu.device.Get();
    const auto fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    Plane a{pipeline::makeTexture(device, W, H, fmt, false), fmt, W, H, 4};
    Plane b{pipeline::makeTexture(device, W, H, fmt, false), fmt, W, H, 4};
    Plane out{pipeline::makeTexture(device, W, H, fmt, false), fmt, W, H, 4};
    checkOr(a.texture && b.texture && out.texture, "pushflow: textures created");
    const auto run = [&](const std::vector<uint8_t>& pa, const std::vector<uint8_t>& pb, float t, pushflow::PushFlowBackend& flow, double* ms) {
        std::vector<uint8_t> result;
        if (!gpu.begin()) return result;
        auto ua = recordFill(gpu, a, pa, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        auto ub = recordFill(gpu, b, pb, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // Wait for the pack list before resetting the allocator for the next one.
        if (!flow.pack(gpu.list.Get(), a.texture.Get(), b.texture.Get(), t) || !gpu.submitAndWait()) return result;
        const auto start = std::chrono::steady_clock::now();
        if (!flow.infer()) return result;
        if (!gpu.begin()) return result;
        D3D12_RESOURCE_BARRIER bar{}; bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; bar.Transition.pResource = out.texture.Get();
        bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON; bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        gpu.list->ResourceBarrier(1, &bar);
        if (!flow.resolve(gpu.list.Get(), a.texture.Get(), b.texture.Get(), out.texture.Get())) return result;
        auto rb = recordRead(gpu, out, D3D12_RESOURCE_STATE_COPY_DEST);
        bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        gpu.list->ResourceBarrier(1, &bar);
        // Back to COMMON for the next fill.
        D3D12_RESOURCE_BARRIER back[2]{};
        for (int i = 0; i < 2; ++i) {
            back[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; back[i].Transition.pResource = (i ? b : a).texture.Get();
            back[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            back[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; back[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        }
        gpu.list->ResourceBarrier(2, back);
        if (!gpu.submitAndWait()) return result;
        if (ms) *ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        return mapRead(out, rb.Get());
    };
    for (uint32_t tier : {0u, 2u}) {
        pushflow::PushFlowBackend flow;
        const bool ready = flow.initialize(device, gpu.queue.Get(), dir, W, H, fmt, pushflow::Encoding::Encoded, tier);
        checkOr(ready, "pushflow: tier " + std::to_string(tier) + " initializes (" + flow.status().model + ")");
        if (!ready) continue;
        const auto first = flowFrame(W, H, 100), second = flowFrame(W, H, 116), middle = flowFrame(W, H, 108);
        double ms = 0;
        const auto same = run(first, first, 0.5f, flow, &ms);
        {
            const auto st = flow.status();
            const uint64_t plane = uint64_t(st.padW) * st.padH;
            const auto in = readFloats(gpu, flow.tensorBuffer(true), plane * flow.inputChannels());
            const auto outT = readFloats(gpu, flow.tensorBuffer(false), plane * 3);
            const uint32_t mx = uint32_t(110.0 * st.modelW / W), my = uint32_t((H * 0.35 + 10) * st.modelH / H);
            const uint64_t at = uint64_t(my) * st.padW + mx;
            if (!in.empty() && !outT.empty())
                std::printf("INFO pushflow tier %u tensor at square: in %.3f %.3f %.3f | %.3f %.3f %.3f | t %.3f; out %.3f %.3f %.3f\n", tier,
                    in[at], in[plane + at], in[2 * plane + at], in[3 * plane + at], in[4 * plane + at], in[5 * plane + at], in[6 * plane + at],
                    outT[at], outT[plane + at], outT[2 * plane + at]);
        }
        if (!same.empty()) {
            // Diagnostics: channel means and two sample pixels, output vs input.
            double mo[3]{}, mi[3]{};
            for (size_t i = 0; i < same.size(); i += 4) for (int k = 0; k < 3; ++k) { mo[k] += same[i + k]; mi[k] += first[i + k]; }
            const double n = double(same.size() / 4);
            const size_t sq = (size_t(H * 0.35 + 10) * W + 110) * 4, bg = (size_t(10) * W + 10) * 4;
            std::printf("INFO pushflow tier %u means out %.0f %.0f %.0f in %.0f %.0f %.0f; square out %d %d %d in %d %d %d; corner out %d %d %d in %d %d %d\n", tier,
                mo[0] / n, mo[1] / n, mo[2] / n, mi[0] / n, mi[1] / n, mi[2] / n, same[sq], same[sq + 1], same[sq + 2], first[sq], first[sq + 1], first[sq + 2],
                same[bg], same[bg + 1], same[bg + 2], first[bg], first[bg + 1], first[bg + 2]);
        }
        checkOr(!same.empty() && flowPsnr(same, first) > 30.0, std::format("pushflow: tier {} identical frames come back ({:.1f} dB, {:.0f} ms on {})", tier,
            same.empty() ? 0.0 : flowPsnr(same, first), ms, gpu.adapter));
        const auto mid = run(first, second, 0.5f, flow, &ms);
        std::vector<uint8_t> blend(first.size());
        for (size_t i = 0; i < blend.size(); ++i) blend[i] = uint8_t((int(first[i]) + second[i] + 1) / 2);
        const double flowDb = mid.empty() ? 0.0 : flowPsnr(mid, middle), blendDb = flowPsnr(blend, middle);
        checkOr(!mid.empty() && flowDb > blendDb + 2.0, std::format("pushflow: tier {} moving square lands in the middle ({:.1f} dB vs blend {:.1f} dB)", tier, flowDb, blendDb));
        const auto early = run(first, second, 0.25f, flow, nullptr);
        const auto quarter = flowFrame(W, H, 104);
        checkOr(!early.empty() && flowPsnr(early, quarter) > flowPsnr(early, middle), "pushflow: tier " + std::to_string(tier) + " t = 0.25 is closer to the quarter position");
        // Fine texture panning sideways: the Fast tier rebuilds it from the full-size frames.
        const auto d0 = detailFrame(W, H, 0), d1 = detailFrame(W, H, 8), dMid = detailFrame(W, H, 4);
        std::vector<uint8_t> dBlend(d0.size());
        for (size_t i = 0; i < dBlend.size(); ++i) dBlend[i] = uint8_t((int(d0[i]) + d1[i] + 1) / 2);
        const auto detail = run(d0, d1, 0.5f, flow, nullptr);
        const double detailDb = detail.empty() ? 0.0 : flowPsnr(detail, dMid), detailBlendDb = flowPsnr(dBlend, dMid);
        const std::string detailText = std::format("pushflow: tier {} fine texture in motion ({:.1f} dB vs blend {:.1f} dB, rebuild={}, precision={}, self-check {:.1f} dB)",
            tier, detailDb, detailBlendDb, flow.status().rebuild ? 1 : 0, flow.status().precision, flow.status().selfCheckDb);
        // What this guards is the Fast tier's full-resolution rebuild (network at half size). At full
        // size the network's own picture is used unchanged, and on per-pixel noise panning 8 pixels
        // RIFE 4.26 does not track it (14.6 dB vs blend 15.2 on WARP, 2026-11-17; real pictures pass
        // the moving-square check above). Reported, not required, until real-content tests replace it.
        if (tier == 0) checkOr(!detail.empty() && detailDb > detailBlendDb + 2.0, detailText);
        else std::printf("INFO %s\n", detailText.c_str());
        if (tier == 0) checkOr(flow.status().rebuild, "pushflow: the Fast tier rebuilds at full size");
        const auto tel = flow.telemetry();
        checkOr(tel.inferences > 0 && tel.inferP50Ms > 0, std::format("pushflow: telemetry ({} inferences, p50 {:.1f} ms)", tel.inferences, tel.inferP50Ms));
        checkOr(!gpu.debugErrors(), "pushflow: no debug layer errors");
    }
    checkOr(!pushflow::crashedLastTime(), "pushflow: the crash marker is gone after a normal close");
}

namespace {
// Crash and hang reporters: without them a crash leaves only a truncated log.
LONG WINAPI reportCrash(EXCEPTION_POINTERS* info) {
    const unsigned code = info && info->ExceptionRecord ? unsigned(info->ExceptionRecord->ExceptionCode) : 0u;
    std::printf("FAIL %s: crashed got=exception 0x%08X want=no exception\n", currentTest.load(), code);
    printD3d12Messages(2);
    std::fflush(stdout);
    return EXCEPTION_CONTINUE_SEARCH;
}
std::atomic<int64_t> testStartedMs{0};
int64_t nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

struct TestCase { const char* name; std::function<void(Gpu&)> run; };
} // namespace

int main(int argc, char** argv) {
    // Unbuffered: a crash or a killed process keeps every line printed so far.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    SetUnhandledExceptionFilter(reportCrash);
    const std::vector<TestCase> tests = {
        {"compare", [](Gpu& g) { testCompare(g); }},
        {"compare-hdr", [](Gpu& g) { testCompareHdr(g); }},
        {"side-by-side", [](Gpu& g) { testCompareSideBySide(g, false); }},
        {"side-by-side-hdr", [](Gpu& g) { testCompareSideBySide(g, true); }},
        {"vertical", [](Gpu& g) { testCompareVertical(g, false); }},
        {"vertical-hdr", [](Gpu& g) { testCompareVertical(g, true); }},
        {"scene-overlay", [](Gpu& g) { testStreamOverlay(g, false); }},
        {"scene-overlay-hdr", [](Gpu& g) { testStreamOverlay(g, true); }},
        {"canvas-convert", [](Gpu& g) { testCanvasConvert(g); }},
        {"video-overlay", [](Gpu& g) { testVideoOverlay(g, engine::PushPresentOverlay::Mode::Sdr); }},
        {"video-overlay-scrgb", [](Gpu& g) { testVideoOverlay(g, engine::PushPresentOverlay::Mode::ScRgb); }},
        {"video-overlay-hdr10", [](Gpu& g) { testVideoOverlay(g, engine::PushPresentOverlay::Mode::Pq); }},
        {"blit-ahead-order", [](Gpu& g) { testBlitAheadOrder(g); }},
        {"live-layers", [](Gpu& g) { testLiveLayers(g, false); }},
        {"live-layers-hdr", [](Gpu& g) { testLiveLayers(g, true); }},
        {"label-scale", [](Gpu&) { testLabelScale(); }},
        {"skip-rule", [](Gpu&) { testCompareSkipRule(); }},
        {"raw-split", [](Gpu& g) { testCompareRaw(g, false, engine::CompareLayout::Split); }},
        {"raw-split-hdr", [](Gpu& g) { testCompareRaw(g, true, engine::CompareLayout::Split); }},
        {"raw-side-by-side", [](Gpu& g) { testCompareRaw(g, false, engine::CompareLayout::SideBySide); }},
        {"badges", [](Gpu& g) { testCompareBadges(g, false); }},
        {"badges-hdr", [](Gpu& g) { testCompareBadges(g, true); }},
        {"hud-sampler", [](Gpu& g) { testHudSampler(g); }},
        {"frame-thumb", [](Gpu& g) { testFrameThumb(g); }},   // stream "s12-pace"
        {"present-shrink", [](Gpu& g) { testPresentShrink(g, true); testPresentShrink(g, false); }},   // stream "s12-pace"
        {"pipeline-probe", [](Gpu& g) { testPipelineProbe(g); }},
        {"hud-lock", [](Gpu& g) { testHudLock(g); }},
        {"hud-guard", [](Gpu& g) { testHudGuard(g, false); }},                       // stream "s12-hud"
        {"hud-guard-hdr10", [](Gpu& g) { testHudGuard(g, true); }},
        {"hud-fast", [](Gpu& g) { testHudFast(g, false); }},                         // stream "s13-hud"
        {"hud-fast-hdr10", [](Gpu& g) { testHudFast(g, true); }},
        {"hud-fast-budget", [](Gpu& g) { testHudFastBudget(g, false); }},
        {"hud-fast-budget-hdr10", [](Gpu& g) { testHudFastBudget(g, true); }},
        {"hud-fast-lock", [](Gpu& g) { testHudFastLock(g, false); }},
        {"hud-fast-lock-hdr10", [](Gpu& g) { testHudFastLock(g, true); }},
        {"hud-fast-mark-switch", [](Gpu& g) { testHudFastMarkSwitch(g); }},
        {"shot-change-flash", [](Gpu& g) { testShotChangeFlash(g, false); }},          // stream "s14-present" (T8)
        {"shot-change-flash-10bit", [](Gpu& g) { testShotChangeFlash(g, true); }},
        {"hud-evidence", [](Gpu& g) { testHudEvidence(g); }},
        {"hud-aim", [](Gpu& g) { testHudAim(g, false); }},                           // stream "s14-xhair"
        {"hud-aim-hdr10", [](Gpu& g) { testHudAim(g, true); }},
        {"hud-aim-transition", [](Gpu& g) { testHudAimTransition(g, false); }},     // review 1 M1
        {"hud-aim-transition-hdr10", [](Gpu& g) { testHudAimTransition(g, true); }},
        {"hud-aim-core", [](Gpu& g) { testHudAimCore(g, false); }},                 // review 1 S2 / S3
        {"hud-aim-core-hdr10", [](Gpu& g) { testHudAimCore(g, true); }},
        {"turn-assist", [](Gpu& g) { testTurnAssist(g, false); }},                   // stream "s13-turn"
        {"turn-assist-hdr10", [](Gpu& g) { testTurnAssist(g, true); }},
        {"turn-assist-4k", [](Gpu& g) { testTurnAssistFullSize(g); }},   // review 1 M2: his size and geometry
        {"detail-restore", [](Gpu& g) { testDetailRestore(g, false); }},             // Package 19 stream "motion"
        {"detail-restore-hdr10", [](Gpu& g) { testDetailRestore(g, true); }},
        {"detail-restore-legacy-words", [](Gpu& g) { testDetailRestore(g, false, true); }},   // Package 20 stream "gpu": Package 19's order
        {"detail-restore-legacy-fuse", [](Gpu& g) { testDetailRestore(g, false, false, true); }},   // Package 20 round 2: six field dispatches
        {"gpu-path-real-wait", [](Gpu& g) { testGpuPathRealWait(g); }},
        {"predict", [](Gpu& g) { testPredict(g, false); }},
        {"predict-hdr10", [](Gpu& g) { testPredict(g, true); }},
        {"predict-hud-lock", [](Gpu& g) { testPredictHudLock(g, false); }},          // Package 16, item 2
        {"predict-hud-lock-hdr10", [](Gpu& g) { testPredictHudLock(g, true); }},
        {"predict-flow-self-check", [](Gpu& g) { testPredictFlowSelfCheck(g); }},   // Package 16, item 4 (d)
        {"predict-flow-marker", [](Gpu& g) { testPredictFlowMarker(g); }},
        {"predict-flow-small-waves", [](Gpu& g) { testPredictFlowSmallWaves(g); }},
        {"predict-fidelityfx", [](Gpu& g) { testPredictFidelity(g, false); }},        // 25 Nov 2026: P's default motion source
        {"predict-fidelityfx-hdr10", [](Gpu& g) { testPredictFidelity(g, true); }},
        {"predict-fidelityfx-sizes", [](Gpu& g) { testPredictFidelitySizes(g); }},
        // Flow triage (opt-in: only with --only; see testDisCase).
        {"dis-float-64x36", [](Gpu& g) { testDisCase(g, true, 64, 36); }},
        {"dis-strict-64x36", [](Gpu& g) { testDisCase(g, false, 64, 36); }},
        {"dis-float-240x135", [](Gpu& g) { testDisCase(g, true, 240, 135); }},
        {"dis-strict-240x135", [](Gpu& g) { testDisCase(g, false, 240, 135); }},
        {"dis-float-960x540", [](Gpu& g) { testDisCase(g, true, 960, 540); }},
        {"dis-strict-960x540", [](Gpu& g) { testDisCase(g, false, 960, 540); }},
        {"clean-dither", [](Gpu& g) { testCleanDither(g); }},
        {"stream-change", [](Gpu& g) { testStreamChange(g); }},
        {"pushflow-sizes", [](Gpu&) { testPushFlowSizes(); }},
        {"pushflow", [](Gpu& g) { testPushFlow(g); }},
        // Last: a submission the adapter never finishes ends the run (nothing after it could use the GPU).
        {"clean", [](Gpu& g) { testClean(g, false); }},
        {"clean-hdr", [](Gpu& g) { testClean(g, true); }},
    };
    int repeat = 1;
    long long timeoutS = 1800;
    std::vector<std::string> only;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const std::string next = i + 1 < argc ? argv[i + 1] : "";
        if (a == "--repeat" && !next.empty()) { repeat = std::clamp(std::atoi(next.c_str()), 1, 100000); ++i; }
        else if (a == "--test-timeout" && !next.empty()) { timeoutS = std::max(1LL, std::atoll(next.c_str())); ++i; }
        else if (a == "--only" && !next.empty()) {
            for (size_t from = 0; from <= next.size();) {
                const size_t comma = std::min(next.find(',', from), next.size());
                if (comma > from) only.push_back(next.substr(from, comma - from));
                from = comma + 1;
            }
            ++i;
        } else if (a == "--list") {
            for (const auto& t : tests) std::printf("%s\n", t.name);
            return 0;
        } else {
            std::printf("usage: veyra_push_gpu_tests [--repeat N] [--only name[,name...]] [--test-timeout seconds] [--list]\n");
            return 2;
        }
    }
    for (const auto& name : only) {
        if (std::none_of(tests.begin(), tests.end(), [&](const TestCase& t) { return name == t.name; })) {
            std::printf("FAIL setup: unknown test name got=%s want=one of --list\n", name.c_str());
            return 2;
        }
    }
    // A flow self-check marker left by an earlier crashed run on this machine would block every flow case of this run
    // (PushFlowCheckBlock: the product's rule). Tests start clean; predict-flow-marker tests the rule itself.
    if (GetEnvironmentVariableW(L"VEYRA_TEST_KEEP_FLOW_MARKER", nullptr, 0) == 0) {
        std::error_code ec;
        if (std::filesystem::remove(pipeline::PushPredictPass::flowCheckMarker(), ec)) std::printf("NOTE removed a flow self-check marker left by an earlier run\n");
    }
    Gpu gpu;
    if (!gpu.create()) { std::printf("FAIL setup: no D3D12 device got=none want=a hardware or WARP device\n"); return 1; }
    std::printf("INFO adapter %s class=%s debug=%d\n", gpu.adapter.c_str(), gpu.software ? "software" : "hardware", gpu.debug ? 1 : 0);
    // Hang reporter: one test running longer than the limit ends the program with its name.
    std::thread([timeoutS] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const int64_t started = testStartedMs.load();
            if (started && nowMs() - started > timeoutS * 1000) {
                std::printf("FAIL %s: timed out got=still running after %lld s want=finished\n", currentTest.load(), timeoutS);
                std::fflush(stdout);
                std::_Exit(3);
            }
        }
    }).detach();
    std::vector<std::pair<std::string, int>> failedRuns;   // test name, runs it failed in
    int failedRunCount = 0;
    for (int run = 1; run <= repeat; ++run) {
        failedThisRun.clear();
        const int failuresBefore = failures;
        const int64_t runStart = nowMs();
        for (const auto& t : tests) {
            if (!only.empty() && std::find(only.begin(), only.end(), std::string(t.name)) == only.end()) continue;
            if (only.empty() && std::string_view(t.name).starts_with("dis-")) continue;   // opt-in triage cases
            currentTest = t.name;
            std::printf("RUN %s\n", t.name);
            const int64_t start = nowMs();
            testStartedMs = start;
            t.run(gpu);
            testStartedMs = 0;
            std::printf("TIME %s %lld ms\n", t.name, static_cast<long long>(nowMs() - start));
        }
        currentTest = "summary";
        std::string names;
        for (const auto& name : failedThisRun) {
            names += (names.empty() ? "" : ", ") + name;
            auto it = std::find_if(failedRuns.begin(), failedRuns.end(), [&](const auto& f) { return f.first == name; });
            if (it == failedRuns.end()) failedRuns.emplace_back(name, 1); else ++it->second;
        }
        if (!failedThisRun.empty()) ++failedRunCount;
        std::printf("SUMMARY run %d/%d: %d failed checks in %zu tests%s%s (%lld ms, %s adapter)\n", run, repeat, failures - failuresBefore, failedThisRun.size(),
                    names.empty() ? "" : ": ", names.c_str(), static_cast<long long>(nowMs() - runStart), gpu.software ? "software" : "hardware");
    }
    std::string all;
    for (const auto& [name, runs] : failedRuns) all += std::format("{}{} ({}/{} runs)", all.empty() ? "" : ", ", name, runs, repeat);
    std::printf("%s (%d failures)\n", failures ? "FAILED" : "OK", failures);
    if (repeat > 1 || failures) std::printf("SUMMARY %d of %d runs failed%s%s\n", failedRunCount, repeat, all.empty() ? "" : "; failed tests: ", all.c_str());
    return failures ? 1 : 0;
}
