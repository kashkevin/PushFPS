// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// The measurement clock (off unless asked for): a millisecond clock PushFPS draws into its own frame,
// so a delay can be filmed with a phone in full screen without a window on top. A second window over
// a full-screen picture makes the desktop compose it again, which adds the refresh being measured.
//
// What it draws is the native clock of the lowlat-capture phone test: a black panel of 10 x 3 digit
// widths with 7 seven-segment digits (QPC milliseconds, modulo 10^7), white on black. It stands to
// the left of the clock a test generator draws into the captured picture, on the same rows, so a tear
// line cuts both the same way and a phone video reads delay = this clock - the captured clock. The
// generator's clock is centred, 9/16 of the picture wide, with its top at 30 % of the height and digit
// width = picture width / 16; this panel's digit width is the picture width / 64.
//
// The value is the time the panel's row is predicted to reach the screen: with tearing the new frame
// starts at the current raster line, so the row shows when the raster next passes it; otherwise it
// shows in the refresh after the next vertical blank. That is a model: check it once against a phone.
//
// Pure: no Windows header, builds anywhere (tests/unit/PushMeasureClockTests.cpp).
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <vector>

namespace veyra::engine {

inline std::atomic<bool>& pushMeasureClockFlag() { static std::atomic<bool> on{false}; return on; }
inline void setPushMeasureClock(bool on) { pushMeasureClockFlag().store(on, std::memory_order_relaxed); }
inline bool pushMeasureClock() { return pushMeasureClockFlag().load(std::memory_order_relaxed); }

struct PushClockRect { long left = 0, top = 0, right = 0, bottom = 0; };

constexpr int kPushClockDigits = 7;
constexpr std::uint64_t kPushClockModulo = 10'000'000;  // 7 digits of milliseconds

// The panel for a picture drawn at (left, top) with size (width, height) in buffer pixels.
// sourceAspect is the captured picture's width / height (the generator's clock is placed relative
// to its own width, also vertically). Returns an empty rectangle when the picture is too small.
struct PushClockPanel { PushClockRect panel; long digitWidth = 0; };
inline PushClockPanel pushClockPanel(long left, long top, long width, long height, double sourceAspect) {
    PushClockPanel out;
    if (width < 64 || height < 36 || !(sourceAspect > 0.1)) return out;
    const long dw = std::max(8L, width / 64);
    // The captured clock: its panel starts half a generator digit left of its first digit.
    const double genDw = double(width) / 16.0;
    const long genPanelLeft = left + long((double(width) - 9.0 * genDw) / 2.0 - genDw / 2.0);
    const long genMid = top + long(height * 0.30 + genDw * (double(height) / double(width)) * sourceAspect);
    const long right = std::max(left + 10 * dw, genPanelLeft - dw);       // one digit width of gap
    const long cl = right - 9 * dw - dw / 2;
    const long ct = genMid - dw;
    out.panel = {cl - dw / 2, ct - dw / 2, cl + 9 * dw + dw / 2, ct + 2 * dw + dw / 2};
    out.digitWidth = dw;
    return out;
}

// The lit segments of `value` (7 digits, most significant first) inside the panel.
// Segment layout: digit width w, height 2w, stroke w/6 (at least 1), gap w/3 between digits.
inline void pushClockDigits(std::uint64_t value, const PushClockPanel& p, std::vector<PushClockRect>& lit) {
    static constexpr std::uint8_t kSegments[10] = {   // a b c d e f g (a top, then clockwise, g middle)
        0b1111110, 0b0110000, 0b1101101, 0b1111001, 0b0110011,
        0b1011011, 0b1011111, 0b1110000, 0b1111111, 0b1111011,
    };
    const long w = p.digitWidth;
    if (w <= 0) return;
    const long h = w * 2, t = std::max(1L, w / 6), gap = w / 3;
    const long left = p.panel.left + w / 2, top = p.panel.top + w / 2;
    value %= kPushClockModulo;
    for (int d = kPushClockDigits - 1; d >= 0; --d) {
        const int digit = int(value % 10);
        value /= 10;
        const long x = left + d * (w + gap), y = top;
        const std::uint8_t s = kSegments[digit];
        if (s & 0b1000000) lit.push_back({x, y, x + w, y + t});
        if (s & 0b0100000) lit.push_back({x + w - t, y, x + w, y + h / 2});
        if (s & 0b0010000) lit.push_back({x + w - t, y + h / 2, x + w, y + h});
        if (s & 0b0001000) lit.push_back({x, y + h - t, x + w, y + h});
        if (s & 0b0000100) lit.push_back({x, y + h / 2, x + t, y + h});
        if (s & 0b0000010) lit.push_back({x, y, x + t, y + h / 2});
        if (s & 0b0000001) lit.push_back({x, y + h / 2 - t / 2, x + w, y + h / 2 + t - t / 2});
    }
}

// When the panel's row reaches the screen, in the caller's 100 ns clock.
// row: the panel's middle in output lines; scanline / inVerticalBlank / totalLines: the raster now
// (totalLines includes the vertical blank; 0 = unknown); periodHns: one refresh.
inline std::int64_t pushClockShownAt(std::int64_t nowHns, std::int64_t periodHns, long row, long scanline,
                                     bool inVerticalBlank, long totalLines, bool tearing) {
    if (periodHns <= 0) return nowHns;
    if (totalLines <= 0) return tearing ? nowHns : nowHns + periodHns;
    const double lineHns = double(periodHns) / double(totalLines);
    const long current = inVerticalBlank ? totalLines - 1 : std::clamp(scanline, 0L, totalLines - 1);
    const long r = std::clamp(row, 0L, totalLines - 1);
    const long lines = tearing ? (r > current ? r - current : totalLines - current + r)
                               : (totalLines - current) + r;
    return nowHns + std::int64_t(double(lines) * lineHns);
}

// The 7-digit value drawn for a time in 100 ns units.
constexpr std::uint64_t pushClockValue(std::int64_t hns) {
    return hns <= 0 ? 0 : std::uint64_t(hns / 10'000) % kPushClockModulo;
}

} // namespace veyra::engine
