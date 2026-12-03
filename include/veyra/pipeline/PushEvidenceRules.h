#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Evidence crops (stream "s13-hud"; pipeline/PushEvidence.h says what they are): the pure parts - where the crops lie,
// when a group may start, the motion measures the worker decides with, the file's header. No D3D12; unit-tested.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

namespace veyra::pipeline {

struct PushEvidenceRect { std::uint32_t x = 0, y = 0, w = 0, h = 0; };
inline constexpr std::uint32_t kPushEvidenceCentre = 192, kPushEvidenceSide = 256, kPushEvidenceRing = 24, kPushEvidenceMaxGenerated = 4;
inline constexpr std::int64_t kPushEvidenceTryMs = 2000, kPushEvidenceSpacingMs = 20000;
// Crop 0: the exact centre. Crop 1: centred at (width / 4, height / 2). Both clipped to the picture.
inline PushEvidenceRect pushEvidenceRect(unsigned crop, std::uint32_t width, std::uint32_t height) {
    const std::uint32_t size = crop == 0 ? kPushEvidenceCentre : kPushEvidenceSide, w = size < width ? size : width, h = size < height ? size : height;
    const std::uint32_t cx = crop == 0 ? width / 2 : width / 4, cy = height / 2;
    PushEvidenceRect r;
    r.w = w; r.h = h;
    r.x = cx > w / 2 ? cx - w / 2 : 0; r.y = cy > h / 2 ? cy - h / 2 : 0;
    if (r.x + w > width) r.x = width - w;
    if (r.y + h > height) r.y = height - h;
    return r;
}
// Whether a new group may start now: the switch, frame generation running, nothing in flight, 2 s since the last try
// and 20 s since the last SAVED group (a try whose picture did not move saves nothing).
inline bool pushEvidenceDue(bool enabled, bool generating, bool inFlight, std::int64_t nowMs, std::int64_t lastTryMs, std::int64_t lastSavedMs) {
    if (!enabled || !generating || inFlight) return false;
    if (lastTryMs && nowMs - lastTryMs < kPushEvidenceTryMs) return false;
    return !lastSavedMs || nowMs - lastSavedMs >= kPushEvidenceSpacingMs;
}
// The ring across sessions (review 1 SHOULD 3 b): the index in "group-NN.slev" (-1: not such a name), and the file to
// write next given the newest one found in the folder (-1: none).
inline int pushEvidenceFileIndex(std::string_view name) {
    constexpr std::string_view head = "group-", tail = ".slev";
    if (name.size() != head.size() + 2 + tail.size() || name.substr(0, head.size()) != head || name.substr(head.size() + 2) != tail) return -1;
    const char a = name[head.size()], b = name[head.size() + 1];
    if (a < '0' || a > '9' || b < '0' || b > '9') return -1;
    const int index = (a - '0') * 10 + (b - '0');
    return index < int(kPushEvidenceRing) ? index : -1;
}
constexpr std::uint32_t pushEvidenceNextIndex(int newestIndex) {
    return newestIndex < 0 ? 0u : (std::uint32_t(newestIndex) + 1u) % kPushEvidenceRing;
}
// The grey (0..1023) of a pixel word, for the motion measures only.
inline std::uint32_t pushEvidenceGrey(std::uint32_t word, bool tenBit) {
    if (tenBit) return ((word & 1023u) + ((word >> 10) & 1023u) * 2u + ((word >> 20) & 1023u)) / 4u;
    return ((word & 255u) + ((word >> 8) & 255u) * 2u + ((word >> 16) & 255u)) * 1023u / 1020u;
}
// Mean absolute change of two crops (0..1023 units).
inline double pushEvidenceChange(const std::uint32_t* a, const std::uint32_t* b, std::size_t pixels, bool tenBit) {
    if (!a || !b || !pixels) return 0.0;
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < pixels; ++i) {
        const std::uint32_t ga = pushEvidenceGrey(a[i], tenBit), gb = pushEvidenceGrey(b[i], tenBit);
        sum += ga > gb ? ga - gb : gb - ga;
    }
    return double(sum) / double(pixels);
}
// The picture's shift from A to B (content at (x, y) in A is at (x + dx, y + dy) in B), by exhaustive block matching of
// the crops reduced 4 x: steps of 4 px, at most +-range px each way. found: the best match is clearly better than no shift.
struct PushEvidenceShift { int dx = 0, dy = 0; double error = 0, errorStill = 0; bool found = false; };
// The file: "SLEV1\0\0\0", then uint32 values (little endian): headerBytes, format (DXGI), outputMode, frame width,
// frame height, images, crops (2), group, multiplier, flags (1 the generator's input was pre-cleaned, 2 fast path,
// 4 guard on, 8 mark rule; stream "s14-xhair", the aim refill of B: 16 ran, 32 HUD Guard had rebuilt pixels in the aim
// window, 64 the region grew beyond them, 128 the motion was trusted, 256 pixels were refilled, 512 pixels were restored
// in a generated frame, 4096 the mark's core did not agree across the pair, so nothing was refilled or restored and the
// input stayed as HUD Guard made it: review 1 S3), dx, dy (int32; 0x7fffffff unknown; pushEvidenceShiftSource says where they come from), then per
// crop x, y, w, h, then per image kind (0 real A,
// 1 input A, 2 real B, 3 input B, 16 + n generated frame n as shown, 32 + n the same frame as the generator returned
// it, before the lock and the guard) and its time in thousandths of the pair; then the pixel
// words (uint32, row by row), image by image, crop by crop.
// The header's shift (stream "s14-xhair", 3 Dec 2026: the owner's research needs one camera vector per group, and the
// 256 px side crop's block matching gives false matches): the aim refill's motion d of B (PushHudAim.h: the scenery 40-72
// px around the aim point, searched over +-320 px, then checked around the refilled region) when the refill ran and d
// passed its local check (flags 16 and 128 set), else unknown. Earlier files carry the side crop's estimate ("crop"); the
// [evidence] line still gives that estimate as cropShiftPx, for the log only.
inline constexpr std::int32_t kPushEvidenceShiftUnknown = 0x7fffffff;
inline const char* pushEvidenceShiftSource(std::uint32_t flags, std::int32_t dx) {
    if (dx == kPushEvidenceShiftUnknown) return "none";
    return (flags & (16u | 128u)) == (16u | 128u) ? "aim" : "crop";
}
struct PushEvidenceHeader {
    std::uint32_t format = 0, outputMode = 0, width = 0, height = 0, group = 0, multiplier = 0, flags = 0;
    std::int32_t dx = kPushEvidenceShiftUnknown, dy = kPushEvidenceShiftUnknown;
    std::array<PushEvidenceRect, 2> crops{};
    std::vector<std::pair<std::uint32_t, std::uint32_t>> images;   // kind, time (thousandths)
};

inline PushEvidenceShift pushEvidenceShift(const std::uint32_t* a, const std::uint32_t* b, std::uint32_t w, std::uint32_t h, bool tenBit, int range = 96) {
    PushEvidenceShift out;
    const std::uint32_t sw = w / 4, sh = h / 4;
    if (!a || !b || sw < 16 || sh < 16) return out;
    std::vector<std::uint16_t> ga(std::size_t(sw) * sh), gb(ga.size());
    for (std::uint32_t y = 0; y < sh; ++y)
        for (std::uint32_t x = 0; x < sw; ++x) {
            std::uint32_t sa = 0, sb = 0;
            for (std::uint32_t j = 0; j < 4; ++j)
                for (std::uint32_t i = 0; i < 4; ++i) {
                    const std::size_t k = std::size_t(y * 4 + j) * w + (x * 4 + i);
                    sa += pushEvidenceGrey(a[k], tenBit); sb += pushEvidenceGrey(b[k], tenBit);
                }
            ga[std::size_t(y) * sw + x] = std::uint16_t(sa / 16u); gb[std::size_t(y) * sw + x] = std::uint16_t(sb / 16u);
        }
    const int r = std::min(range / 4, int(std::min(sw, sh)) / 3);
    double best = -1;
    for (int dy = -r; dy <= r; ++dy)
        for (int dx = -r; dx <= r; ++dx) {
            // The overlap of A shifted by (dx, dy) with B.
            const int x0 = std::max(0, -dx), x1 = std::min(int(sw), int(sw) - dx), y0 = std::max(0, -dy), y1 = std::min(int(sh), int(sh) - dy);
            std::uint64_t sum = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const int va = ga[std::size_t(y) * sw + std::size_t(x)], vb = gb[std::size_t(y + dy) * sw + std::size_t(x + dx)];
                    sum += std::uint64_t(va > vb ? va - vb : vb - va);
                }
            const double e = double(sum) / double(std::max(1, (x1 - x0) * (y1 - y0)));
            if (dx == 0 && dy == 0) out.errorStill = e;
            if (best < 0 || e < best) { best = e; out.dx = dx * 4; out.dy = dy * 4; }
        }
    out.error = best;
    out.found = (out.dx != 0 || out.dy != 0) && best >= 0 && best < 0.6 * out.errorStill;
    return out;
}

inline std::vector<std::uint8_t> pushEvidenceHeaderBytes(const PushEvidenceHeader& h) {
    std::vector<std::uint32_t> v;
    const std::uint32_t count = std::uint32_t(h.images.size());
    const std::uint32_t headerBytes = 8u + 4u * (12u + 8u + 2u * count);
    v.insert(v.end(), {headerBytes, h.format, h.outputMode, h.width, h.height, count, 2u, h.group, h.multiplier, h.flags, std::uint32_t(h.dx), std::uint32_t(h.dy)});
    for (const auto& c : h.crops) v.insert(v.end(), {c.x, c.y, c.w, c.h});
    for (const auto& image : h.images) { v.push_back(image.first); v.push_back(image.second); }
    std::vector<std::uint8_t> bytes(8 + v.size() * 4);
    std::memcpy(bytes.data(), "SLEV1\0\0\0", 8);
    std::memcpy(bytes.data() + 8, v.data(), v.size() * 4);
    return bytes;
}

}  // namespace veyra::pipeline

namespace veyra::pipeline {
// Worst-case disk use of the ring: every group with kPushEvidenceMaxGenerated generated frames (raw and as shown).
constexpr std::uint64_t pushEvidenceGroupBytes(unsigned generated) {
    return 8u + 4u * (12u + 8u + 2u * (4u + 2u * generated)) +
           std::uint64_t(4u + 2u * generated) * (std::uint64_t(kPushEvidenceCentre) * kPushEvidenceCentre + std::uint64_t(kPushEvidenceSide) * kPushEvidenceSide) * 4u;
}
constexpr std::uint64_t pushEvidenceRingBytes(unsigned generated) { return pushEvidenceGroupBytes(generated) * kPushEvidenceRing; }
}  // namespace veyra::pipeline
