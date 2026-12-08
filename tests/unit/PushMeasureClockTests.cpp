// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// The measurement clock (engine/PushMeasureClock.h): the digits drawn read back as the value with the
// seven-segment reading the phone reader uses, the panel stands left of the captured clock on its rows
// and inside the picture, and the predicted scan-out time follows the raster. Pure: builds anywhere.
#include "veyra/engine/PushMeasureClock.h"
#include <cstdio>
#include <optional>
#include <string>
#include <vector>
using namespace veyra::engine;
static int failures = 0;
static void check(bool ok, const std::string& label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label.c_str()); if (!ok) ++failures; }

// A small luma canvas the lit rectangles are painted into.
struct Canvas {
    long w, h; std::vector<unsigned char> px;
    Canvas(long w_, long h_) : w(w_), h(h_), px(size_t(w_ * h_), 0) {}
    void fill(const PushClockRect& r, unsigned char v) {
        for (long y = std::max(0L, r.top); y < std::min(h, r.bottom); ++y)
            for (long x = std::max(0L, r.left); x < std::min(w, r.right); ++x) px[size_t(y * w + x)] = v;
    }
    int at(long x, long y) const { return (x < 0 || y < 0 || x >= w || y >= h) ? 0 : px[size_t(y * w + x)]; }
};

// The reading of lowlat-capture's stamp.h readDigits: the middle of every segment, the two holes dark.
static std::optional<std::uint64_t> readDigits(const Canvas& c, long left, long top, long w) {
    static constexpr unsigned char kSegments[10] = {0b1111110, 0b0110000, 0b1101101, 0b1111001, 0b0110011,
                                                    0b1011011, 0b1011111, 0b1110000, 0b1111111, 0b1111011};
    const long h = w * 2, t = std::max(1L, w / 6), gap = w / 3;
    std::uint64_t value = 0;
    for (int d = 0; d < kPushClockDigits; ++d) {
        const long x = left + d * (w + gap), y = top;
        const long cx[7] = {x + w / 2, x + w - t / 2 - 1, x + w - t / 2 - 1, x + w / 2, x + t / 2, x + t / 2, x + w / 2};
        const long cy[7] = {y + t / 2, y + h / 4, y + 3 * h / 4, y + h - t / 2 - 1, y + 3 * h / 4, y + h / 4, y + h / 2};
        if (c.at(x + w / 2, y + h / 4) >= 128 || c.at(x + w / 2, y + 3 * h / 4) >= 128) return std::nullopt;
        unsigned bits = 0;
        for (int s = 0; s < 7; ++s) bits = (bits << 1) | (c.at(cx[s], cy[s]) >= 128 ? 1u : 0u);
        int digit = -1;
        for (int k = 0; k < 10; ++k) if (kSegments[k] == bits) digit = k;
        if (digit < 0) return std::nullopt;
        value = value * 10 + std::uint64_t(digit);
    }
    return value;
}

static bool roundTrip(long width, long height, std::uint64_t value) {
    Canvas c(width, height);
    const auto p = pushClockPanel(0, 0, width, height, double(width) / double(height));
    if (p.digitWidth <= 0) return false;
    c.fill(p.panel, 0);
    std::vector<PushClockRect> lit;
    pushClockDigits(value, p, lit);
    for (const auto& r : lit) c.fill(r, 255);
    const auto read = readDigits(c, p.panel.left + p.digitWidth / 2, p.panel.top + p.digitWidth / 2, p.digitWidth);
    return read && *read == value % kPushClockModulo;
}

int main() {
    check(!pushMeasureClock(), "off unless asked for");
    setPushMeasureClock(true); check(pushMeasureClock(), "switched on");
    setPushMeasureClock(false); check(!pushMeasureClock(), "and off again");

    for (const auto size : {std::pair{1280L, 720L}, std::pair{1920L, 1080L}, std::pair{2560L, 1440L}, std::pair{3840L, 2160L}}) {
        bool all = true;
        for (const std::uint64_t v : {0ull, 1234567ull, 9876543ull, 8888888ull, 1111111ull, 5050505ull, 31415926ull})
            all = all && roundTrip(size.first, size.second, v);
        check(all, "digits read back at " + std::to_string(size.first) + "x" + std::to_string(size.second) + " (also a value past 7 digits, modulo 10^7)");
    }

    {   // 3840 x 2160, 16:9: the generator's clock panel starts at 6/32 of the width, its middle at 30 % + 1/9.
        const auto p = pushClockPanel(0, 0, 3840, 2160, 16.0 / 9.0);
        const long genPanelLeft = 720, genMid = 648 + 240;
        check(p.digitWidth == 60, "digit width = picture width / 64");
        check(p.panel.right - p.panel.left == 600 && p.panel.bottom - p.panel.top == 180, "panel 10 x 3 digit widths");
        check(p.panel.right <= genPanelLeft - p.digitWidth / 2, "left of the captured clock, not touching it");
        check(p.panel.left >= 0, "inside the picture");
        check(p.panel.top < genMid && p.panel.bottom > genMid, "on the rows of the captured clock");
    }
    {   // A picture with bars beside it: placed relative to the picture, not the buffer.
        const auto p = pushClockPanel(240, 0, 1440, 1080, 4.0 / 3.0), q = pushClockPanel(0, 0, 1440, 1080, 4.0 / 3.0);
        check(p.panel.left - q.panel.left == 240 && p.panel.top == q.panel.top, "moved with the picture");
    }
    check(pushClockPanel(0, 0, 32, 18, 16.0 / 9.0).digitWidth == 0, "nothing for a picture too small to read");

    {   // Prediction, 1125 lines a refresh of 6 ms (60000 hns): 53.3 hns a line.
        const std::int64_t period = 60000;
        check(pushClockShownAt(1000, period, 500, 100, false, 1125, true) == 1000 + std::int64_t(400 * (60000.0 / 1125)), "tearing, row below the raster: shown when the raster reaches it");
        check(pushClockShownAt(1000, period, 100, 500, false, 1125, true) == 1000 + std::int64_t((1125 - 500 + 100) * (60000.0 / 1125)), "tearing, row above the raster: in the next refresh");
        check(pushClockShownAt(1000, period, 500, 100, false, 1125, false) == 1000 + std::int64_t((1125 - 100 + 500) * (60000.0 / 1125)), "vsync: after the next vertical blank");
        check(pushClockShownAt(1000, period, 500, 0, true, 1125, false) == 1000 + std::int64_t((1 + 500) * (60000.0 / 1125)), "in the vertical blank: counted from its end");
        check(pushClockShownAt(1000, period, 500, 0, false, 0, true) == 1000, "raster unknown, tearing: now");
        check(pushClockShownAt(1000, period, 500, 0, false, 0, false) == 1000 + period, "raster unknown, vsync: one refresh");
    }
    check(pushClockValue(123'456'789'012) == 2'345'678, "milliseconds modulo 10^7 from 100 ns units");
    check(pushClockValue(-5) == 0, "a negative time is 0");

    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
