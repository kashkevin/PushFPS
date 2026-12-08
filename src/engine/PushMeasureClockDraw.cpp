// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Draws the measurement clock (engine/PushMeasureClock.h) into the frame VideoPresenter is about to
// present: a black panel and white segments, each a cleared rectangle of the render target (no shader,
// no state, nothing sampled), as the comparison line is drawn. The value is the predicted time the
// panel's row reaches the screen, from the output's raster position (D3DKMTGetScanLine, gdi32).
// Only runs while the clock is switched on; nothing here is called otherwise.
#include "veyra/engine/VideoPresenter.h"
#include "veyra/engine/PushMeasureClock.h"
#include "veyra/engine/PushCompareLine.h"
#include "veyra/pipeline/EnhanceGraph.h"
#include "veyra/Log.h"
#include <winternl.h>  // NTSTATUS for d3dkmthk.h
#include <d3dkmthk.h>
#include <algorithm>
#include <format>
#include <vector>

namespace veyra::engine {
namespace {
using OpenFromGdiName = NTSTATUS(APIENTRY*)(D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME*);
using GetScanLine = NTSTATUS(APIENTRY*)(D3DKMT_GETSCANLINE*);
using CloseAdapter = NTSTATUS(APIENTRY*)(const D3DKMT_CLOSEADAPTER*);
struct Kmt {
    OpenFromGdiName open = nullptr; GetScanLine scan = nullptr; CloseAdapter close = nullptr;
    Kmt() {
        if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
            open = reinterpret_cast<OpenFromGdiName>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"));
            scan = reinterpret_cast<GetScanLine>(GetProcAddress(gdi, "D3DKMTGetScanLine"));
            close = reinterpret_cast<CloseAdapter>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
        }
    }
};
const Kmt& kmt() { static const Kmt k; return k; }
int64_t qpcNowHns() {
    static const int64_t frequency = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (t.QuadPart / frequency) * 10'000'000 + (t.QuadPart % frequency) * 10'000'000 / frequency;
}
} // namespace

void VideoPresenter::closeMeasureClock() {
    if (clockAdapter_ && kmt().close) { D3DKMT_CLOSEADAPTER c{}; c.hAdapter = clockAdapter_; kmt().close(&c); }
    clockMonitor_ = nullptr; clockAdapter_ = clockSource_ = clockMaxLine_ = 0; clockMonitorTop_ = clockOutputLines_ = 0; clockScanline_ = false;
}

void VideoPresenter::drawMeasureClock(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, pipeline::EnhanceGraph& graph,
                                      const PreviewView& view, const RECT& rc, float renderW, float renderH) {
    const float bufferW = float(sink_.bufferWidth()), bufferH = float(sink_.bufferHeight());
    if (bufferW < 1 || bufferH < 1 || renderW < 1 || renderH < 1 || graph.workWidth() == 0 || graph.workHeight() == 0) return;
    // The whole picture (not the crop's kept part) in buffer pixels: the captured clock is placed relative to it.
    const float scaleX = bufferW / float(rc.right), scaleY = bufferH / float(rc.bottom);
    const float left = (rc.right * .5f - view.centerX * renderW) * scaleX, top = (rc.bottom * .5f - view.centerY * renderH) * scaleY;
    const auto panel = pushClockPanel(long(left), long(top), long(renderW * scaleX), long(renderH * scaleY),
                                      double(graph.workWidth()) / double(graph.workHeight()));
    if (panel.digitWidth <= 0) return;

    // The output the window is on: its first line and the adapter whose raster is read.
    const HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    if (monitor != clockMonitor_) {
        closeMeasureClock();
        clockMonitor_ = monitor;
        MONITORINFOEXW info{}; info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info)) {
            clockMonitorTop_ = info.rcMonitor.top;
            clockOutputLines_ = info.rcMonitor.bottom - info.rcMonitor.top;
            D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME open{};
            wcsncpy_s(open.DeviceName, info.szDevice, _TRUNCATE);
            if (kmt().open && kmt().scan && kmt().open(&open) == 0) { clockAdapter_ = open.hAdapter; clockSource_ = open.VidPnSourceId; clockScanline_ = true; }
        }
        veyra::log::info("measure-clock", std::format("output lines={} raster={} tearing={} digit={}px", clockOutputLines_, clockScanline_, sink_.presentsTearing(), panel.digitWidth));
    }
    POINT origin{0, 0}; ClientToScreen(window_, &origin);
    const float panelMid = float(panel.panel.top + panel.panel.bottom) * .5f;
    const long row = long(origin.y - clockMonitorTop_ + panelMid / scaleY);

    const int64_t now = qpcNowHns();
    const double hz = refreshHz_ > 1 ? refreshHz_ : sink_.displayRefreshHz();
    const int64_t period = hz > 1 ? int64_t(10'000'000.0 / hz) : 0;
    long scanline = 0, total = 0; bool blank = false;
    if (clockScanline_) {
        D3DKMT_GETSCANLINE s{}; s.hAdapter = clockAdapter_; s.VidPnSourceId = clockSource_;
        if (kmt().scan(&s) == 0) {
            clockMaxLine_ = std::max(clockMaxLine_, unsigned(s.ScanLine));
            total = std::max(clockOutputLines_, long(clockMaxLine_) + 1);   // includes the vertical blank once seen
            scanline = long(s.ScanLine); blank = s.InVerticalBlank != FALSE;
        }
    }
    const int64_t shown = pushClockShownAt(now, period, row, scanline, blank, total, sink_.presentsTearing());

    std::vector<PushClockRect> lit;
    pushClockDigits(pushClockValue(shown), panel, lit);
    const auto toD3d = [](const PushClockRect& r) { return D3D12_RECT{LONG(r.left), LONG(r.top), LONG(r.right), LONG(r.bottom)}; };
    const D3D12_RECT back = toD3d(panel.panel);
    std::vector<D3D12_RECT> segments; segments.reserve(lit.size());
    for (const auto& r : lit) segments.push_back(toD3d(r));
    const float white = graph.hdr10Output() ? kPushCompareWhitePq : graph.hdrOutput() ? kPushCompareWhiteScRgb : 1.0f;
    const float dark[4] = {0, 0, 0, 1}, bright[4] = {white, white, white, 1};
    list->ClearRenderTargetView(rtv, dark, 1, &back);
    if (!segments.empty()) list->ClearRenderTargetView(rtv, bright, UINT(segments.size()), segments.data());
}

} // namespace veyra::engine
