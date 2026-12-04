// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 19 (stream "s14-present", B4 evidence; the owner, 2 Dec 2026: "Missing frames at the capture interface do
// not necessarily establish whether the capture card, USB controller, driver or capture software is responsible. Preserve
// evidence that allows us to identify the actual cause."). Pure and portable; the Windows half is the stall witness's
// sampler (source/PushStallWitnessWin.cpp), which writes one [capture-gap-cause] line per capture gap (beside its
// [capture-stall-cause] line, same stall=N) and one [capture-gap-summary] line when the capture card stops.
//
// What separates the parts (all local, cheap, numbers only, no process names, no change to the system):
//   (a) the card's own audio (the same USB device's HDMI audio, PushFPS's capture-audio session): did its blocks stop
//       during the video gap too (also-stalled -> the card or the USB link), or keep coming every ~10 ms (video-only -> the
//       video path: the card's video engine, the video class driver, the capture filter or our reader)?
//   (b) picture continuity: the global motion of the picture step by step (64 x 36 luma thumbnails the capture callback
//       already samples); the step across the gap against the steps around it: about N times -> about N - 1 pictures never
//       delivered; about 1 time -> the next picture arrived late and nothing was lost. A still or slow picture cannot tell
//       (confidence=none, said so).
//   (c) the sample's own flags at the gap (discontinuity, IMediaSample2 flags); the driver's own dropped-frame count over the
//       connect (IAMDroppedFrames, read by the capture source on its own thread at start and close: review 1 S2) goes into
//       the summary;
//   (d) system notifications counted in the same seconds: device-node changes, other device broadcasts, display changes,
//       power broadcasts, session changes (a devnode change at every quarter hour would point at software that touches
//       devices);
//   (e) our own side: the capture thread's cycles between callbacks across the gap against normal (it waited like always
//       or it ran), next to the witness's hard faults, engine wake and copy figures in [capture-stall-cause].
// Cost: the capture callback stores 2304 bytes + 4 numbers per frame into a fixed ring of 1.2 MB (no allocation, no lock);
// the audio thread one 64-bit word per block; the analysis runs on the sampler thread (lowest priority) 0.45-1.45 s after a
// gap, the line 3 s after it.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace veyra::engine {

// The clock of every time here: the steady clock in ms (the stall witness's monoMs).
inline double pushGapClockMs() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---- (a) the card's audio blocks --------------------------------------------------------------------------------------
// One writer (the capture-audio thread), readers take a snapshot. 1024 blocks = 10 s of 10 ms blocks.
class PushAudioArrivalRing {
public:
    static constexpr std::size_t kSize = 1024;
    void push(double arrivalMs, bool discontinuity) noexcept {
        if (!(arrivalMs > 0)) return;
        const auto us = static_cast<std::uint64_t>(arrivalMs * 1000.0);
        const std::uint64_t n = written_.load(std::memory_order_relaxed);
        slots_[n % kSize].store((us << 1) | (discontinuity ? 1u : 0u), std::memory_order_relaxed);
        written_.store(n + 1, std::memory_order_release);
    }
    // Oldest first: (arrival ms, discontinuity). Allocates (reader only).
    std::vector<std::pair<double, bool>> snapshot() const {
        std::vector<std::pair<double, bool>> out;
        const std::uint64_t n = written_.load(std::memory_order_acquire);
        const std::uint64_t first = n > kSize ? n - kSize + 1 : 0;   // one slot of margin against the writer
        out.reserve(std::size_t(n - first));
        for (std::uint64_t i = first; i < n; ++i) {
            const std::uint64_t v = slots_[i % kSize].load(std::memory_order_relaxed);
            out.emplace_back(double(v >> 1) / 1000.0, (v & 1u) != 0);
        }
        std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        return out;
    }
    std::uint64_t written() const { return written_.load(std::memory_order_relaxed); }

private:
    std::array<std::atomic<std::uint64_t>, kSize> slots_{};
    std::atomic<std::uint64_t> written_{0};
};
// The process's ring (the capture-audio session writes, the stall witness reads).
inline PushAudioArrivalRing& pushCardAudioArrivals() {
    static PushAudioArrivalRing ring;
    return ring;
}

struct PushAudioWindow {
    bool covered = false;        // the audio ring reaches back to before the gap
    int blocks = 0;              // audio blocks that arrived inside the video gap
    double maxGapMs = -1;        // the longest step between audio arrivals that overlaps the video gap
    double normalMs = -1;        // the median step between audio arrivals in the ring
    int discontinuities = 0;     // audio blocks flagged discontinuous within 100 ms before .. 200 ms after the gap
};
// The audio around a video gap [fromMs, toMs] (the previous video callback, the late one). nowMs: an audio stall still open
// at the time of the analysis counts up to now.
inline PushAudioWindow pushAudioDuring(const std::vector<std::pair<double, bool>>& arrivals, double fromMs, double toMs, double nowMs) {
    PushAudioWindow w;
    if (arrivals.size() < 3 || !(toMs > fromMs)) return w;
    w.covered = arrivals.front().first <= fromMs - 100.0;
    std::vector<double> steps;
    steps.reserve(arrivals.size());
    for (std::size_t i = 1; i < arrivals.size(); ++i) steps.push_back(arrivals[i].first - arrivals[i - 1].first);
    std::vector<double> sorted = steps;
    std::nth_element(sorted.begin(), sorted.begin() + std::ptrdiff_t(sorted.size() / 2), sorted.end());
    w.normalMs = sorted[sorted.size() / 2];
    double maxGap = 0;
    for (std::size_t i = 0; i < arrivals.size(); ++i) {
        const double t = arrivals[i].first;
        if (t > fromMs && t <= toMs) ++w.blocks;
        if (arrivals[i].second && t >= fromMs - 100.0 && t <= toMs + 200.0) ++w.discontinuities;
        if (i + 1 < arrivals.size()) {
            const double next = arrivals[i + 1].first;
            if (t < toMs && next > fromMs) maxGap = std::max(maxGap, next - t);
        }
    }
    if (arrivals.back().first < toMs) maxGap = std::max(maxGap, nowMs - arrivals.back().first);   // still silent
    w.maxGapMs = maxGap;
    return w;
}
enum class PushAudioVerdict : std::uint8_t { NoAudio, AlsoStalled, VideoOnly, Unclear };
inline const char* pushAudioVerdictName(PushAudioVerdict v) {
    switch (v) {
    case PushAudioVerdict::NoAudio: return "none";
    case PushAudioVerdict::AlsoStalled: return "also-stalled";
    case PushAudioVerdict::VideoOnly: return "video-only";
    case PushAudioVerdict::Unclear: return "unclear";
    }
    return "?";
}
// also-stalled: the audio stopped too, for at least half the video gap (and 40 ms, and three of its own blocks);
// video-only: the audio kept arriving through the gap (no step longer than 30 ms or two blocks); unclear in between, or
// when the audio's own blocks are too long to tell (a quarter of the gap or more).
inline PushAudioVerdict pushAudioVerdict(const PushAudioWindow& w, double videoGapMs) {
    if (!w.covered || w.normalMs <= 0 || w.maxGapMs < 0) return PushAudioVerdict::NoAudio;
    if (w.normalMs >= 0.25 * videoGapMs) return PushAudioVerdict::Unclear;
    if (w.maxGapMs >= std::max({40.0, 0.5 * videoGapMs, 3.0 * w.normalMs})) return PushAudioVerdict::AlsoStalled;
    if (w.maxGapMs <= std::max(30.0, 2.0 * w.normalMs)) return PushAudioVerdict::VideoOnly;
    return PushAudioVerdict::Unclear;
}

// What the capture audio is (the capture source says once per connect): the video device's own audio pin (the card's own
// audio), a sound endpoint chosen in PushFPS (the card's own endpoint or another device: not told apart here, no names), a
// loopback of the PC's speakers, another capture device. Only "card" (and an endpoint that is the card's) compares the
// card's audio with its picture.
inline const char* pushGapAudioSourceName(int code) {
    switch (code) {
    case 0: return "none";
    case 1: return "card";
    case 2: return "endpoint";
    case 3: return "loopback";
    case 4: return "other-device";
    default: return "unknown";
    }
}

// ---- (b) picture continuity -------------------------------------------------------------------------------------------
inline constexpr int kPushThumbW = 64, kPushThumbH = 36, kPushThumbBytes = kPushThumbW * kPushThumbH;
struct PushThumb {
    double arrivalMs = -1;               // the capture callback's time
    std::uint64_t number = 0;            // the card's callback count
    std::uint32_t flags = 0;             // bit 0: the sample said discontinuity; bits 8..: IMediaSample2 dwSampleFlags << 8
    std::uint64_t betweenCycles = 0;     // the capture thread's cycles between the previous callback's end and this one
    std::array<std::uint8_t, kPushThumbBytes> luma{};
};
// One writer (the capture callback), readers copy whole slots (a sequence number per slot, the data in atomic words: no
// data race). 512 slots (1.2 MB): 8.5 s at 60 Hz, 4.3 s at 120 Hz, 2.1 s at 240 Hz; the sampler reads a gap's pictures
// 0.45-1.45 s after it, and needs them from 0.4 s before the gap began.
class PushThumbRing {
public:
    static constexpr std::size_t kSlots = 512, kWords = kPushThumbBytes / 8;
    void push(double arrivalMs, std::uint64_t number, std::uint32_t flags, std::uint64_t betweenCycles, const std::uint8_t* luma, std::size_t pitch,
              std::size_t step) noexcept {
        const std::uint64_t n = written_.load(std::memory_order_relaxed);
        Slot& s = slots_[n % kSlots];
        const std::uint64_t seq = s.seq.load(std::memory_order_relaxed);
        s.seq.store(seq + 1, std::memory_order_relaxed);   // odd: being written
        std::atomic_thread_fence(std::memory_order_release);
        s.arrivalUs.store(static_cast<std::int64_t>(arrivalMs * 1000.0), std::memory_order_relaxed);
        s.number.store(number, std::memory_order_relaxed);
        s.flags.store(flags, std::memory_order_relaxed);
        s.cycles.store(betweenCycles, std::memory_order_relaxed);
        for (std::size_t w = 0; w < kWords; ++w) {
            std::uint64_t word = 0;
            for (std::size_t b = 0; b < 8; ++b) {
                const std::size_t i = w * 8 + b, x = i % kPushThumbW, y = i / kPushThumbW;
                word |= std::uint64_t(luma[y * pitch + x * step]) << (8 * b);
            }
            s.words[w].store(word, std::memory_order_relaxed);
        }
        s.seq.store(seq + 2, std::memory_order_release);
        written_.store(n + 1, std::memory_order_release);
    }
    // The slots whose arrival lies in [fromMs, toMs], oldest first (consistent copies only).
    std::vector<PushThumb> between(double fromMs, double toMs) const {
        std::vector<PushThumb> out;
        const std::uint64_t n = written_.load(std::memory_order_acquire);
        const std::uint64_t first = n > kSlots ? n - kSlots + 2 : 0;   // two slots of margin against the writer
        for (std::uint64_t i = first; i < n; ++i) {
            const Slot& s = slots_[i % kSlots];
            PushThumb t;
            const std::uint64_t a = s.seq.load(std::memory_order_acquire);
            if (a & 1u) continue;
            t.arrivalMs = double(s.arrivalUs.load(std::memory_order_relaxed)) / 1000.0;
            if (t.arrivalMs < fromMs || t.arrivalMs > toMs) continue;
            t.number = s.number.load(std::memory_order_relaxed);
            t.flags = s.flags.load(std::memory_order_relaxed);
            t.betweenCycles = s.cycles.load(std::memory_order_relaxed);
            for (std::size_t w = 0; w < kWords; ++w) {
                const std::uint64_t word = s.words[w].load(std::memory_order_relaxed);
                for (std::size_t b = 0; b < 8; ++b) t.luma[w * 8 + b] = std::uint8_t(word >> (8 * b));
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (s.seq.load(std::memory_order_relaxed) != a) continue;   // overwritten meanwhile
            out.push_back(t);
        }
        std::sort(out.begin(), out.end(), [](const PushThumb& x, const PushThumb& y) { return x.arrivalMs < y.arrivalMs; });
        return out;
    }

private:
    struct Slot {
        std::atomic<std::uint64_t> seq{0};
        std::atomic<std::int64_t> arrivalUs{-1000};
        std::atomic<std::uint64_t> number{0}, cycles{0};
        std::atomic<std::uint32_t> flags{0};
        std::array<std::atomic<std::uint64_t>, kWords> words{};
    };
    std::array<Slot, kSlots> slots_{};
    std::atomic<std::uint64_t> written_{0};
};
inline PushThumbRing& pushCaptureThumbs() {
    static PushThumbRing ring;
    return ring;
}

// The global shift of the picture from a to b, in thumbnail points (b(x, y) ~ a(x - dx, y - dy)), over the overlap. Both
// pictures are smoothed by [1 2 1] each way first (the thumbnails are point samples: smoothing makes the error surface
// round enough for the sub-point parabola), compared by mean squared difference. valid: a clear minimum (at most 0.5 of the
// median over all shifts) on a picture with texture (mean deviation >= 3 levels).
struct PushThumbShift {
    double dx = 0, dy = 0;
    double cost = -1;            // mean squared difference at the minimum (levels^2, smoothed pictures)
    double texture = 0;          // mean |luma - mean| of b
    bool valid = false, atBorder = false;
};
inline std::array<float, kPushThumbBytes> pushThumbSmooth(const std::uint8_t* p) {
    std::array<float, kPushThumbBytes> h{}, out{};
    for (int y = 0; y < kPushThumbH; ++y)
        for (int x = 0; x < kPushThumbW; ++x) {
            const int l = std::max(0, x - 1), r = std::min(kPushThumbW - 1, x + 1);
            h[std::size_t(y * kPushThumbW + x)] = 0.25f * float(p[y * kPushThumbW + l]) + 0.5f * float(p[y * kPushThumbW + x]) + 0.25f * float(p[y * kPushThumbW + r]);
        }
    for (int y = 0; y < kPushThumbH; ++y)
        for (int x = 0; x < kPushThumbW; ++x) {
            const int u = std::max(0, y - 1), d = std::min(kPushThumbH - 1, y + 1);
            out[std::size_t(y * kPushThumbW + x)] = 0.25f * h[std::size_t(u * kPushThumbW + x)] + 0.5f * h[std::size_t(y * kPushThumbW + x)] + 0.25f * h[std::size_t(d * kPushThumbW + x)];
        }
    return out;
}
inline PushThumbShift pushThumbShift(const std::uint8_t* a, const std::uint8_t* b, int range = 16, int rangeY = 6) {
    PushThumbShift r;
    double mean = 0;
    for (int i = 0; i < kPushThumbBytes; ++i) mean += b[i];
    mean /= kPushThumbBytes;
    for (int i = 0; i < kPushThumbBytes; ++i) r.texture += std::fabs(double(b[i]) - mean);
    r.texture /= kPushThumbBytes;
    const auto sa = pushThumbSmooth(a), sb = pushThumbSmooth(b);
    const int nx = 2 * range + 1, ny = 2 * rangeY + 1;
    std::vector<double> cost(std::size_t(nx * ny), 1e18);
    for (int dy = -rangeY; dy <= rangeY; ++dy)
        for (int dx = -range; dx <= range; ++dx) {
            // One point of margin inside the picture (the smoothing's edge rows and columns are not compared).
            const int x0 = std::max(1, 1 + dx), x1 = std::min(kPushThumbW - 1, kPushThumbW - 1 + dx);
            const int y0 = std::max(1, 1 + dy), y1 = std::min(kPushThumbH - 1, kPushThumbH - 1 + dy);
            double sum = 0;
            long long count = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const double d = double(sb[std::size_t(y * kPushThumbW + x)]) - double(sa[std::size_t((y - dy) * kPushThumbW + (x - dx))]);
                    sum += d * d;
                    ++count;
                }
            if (count * 2 >= kPushThumbBytes) cost[std::size_t((dy + rangeY) * nx + (dx + range))] = sum / double(count);
        }
    std::size_t best = 0;
    for (std::size_t i = 1; i < cost.size(); ++i)
        if (cost[i] < cost[best]) best = i;
    std::vector<double> sorted;
    for (const double c : cost)
        if (c < 1e17) sorted.push_back(c);
    if (sorted.empty()) return r;
    std::nth_element(sorted.begin(), sorted.begin() + std::ptrdiff_t(sorted.size() / 2), sorted.end());
    const double median = sorted[sorted.size() / 2];
    const int bx = int(best % std::size_t(nx)) - range, by = int(best / std::size_t(nx)) - rangeY;
    r.cost = cost[best];
    const auto at = [&](int dx, int dy) { return cost[std::size_t((dy + rangeY) * nx + (dx + range))]; };
    // Sub-point: a quadratic surface through the 3 x 3 costs around the minimum (a diagonal valley included), its lowest
    // point within one point; at the search border, the integer shift.
    double fx = 0, fy = 0;
    if (bx > -range && bx < range && by > -rangeY && by < rangeY) {
        double c[3][3] = {};
        bool ok = true;
        for (int j = -1; j <= 1; ++j)
            for (int i = -1; i <= 1; ++i) {
                c[j + 1][i + 1] = at(bx + i, by + j);
                ok = ok && c[j + 1][i + 1] < 1e17;
            }
        if (ok) {
            double gx = 0, gy = 0, xx = 0, yy = 0;
            for (int k = 0; k < 3; ++k) {
                gx += (c[k][2] - c[k][0]) / 6.0;
                gy += (c[2][k] - c[0][k]) / 6.0;
                xx += (c[k][2] + c[k][0] - 2 * c[k][1]) / 6.0;
                yy += (c[2][k] + c[0][k] - 2 * c[1][k]) / 6.0;
            }
            const double xy = (c[2][2] + c[0][0] - c[0][2] - c[2][0]) / 4.0;
            const double det = 4 * xx * yy - xy * xy;
            if (xx > 1e-9 && yy > 1e-9 && det > 1e-9) {
                fx = std::clamp((-2 * yy * gx + xy * gy) / det, -1.0, 1.0);
                fy = std::clamp((-2 * xx * gy + xy * gx) / det, -1.0, 1.0);
            }
        }
    }
    r.dx = bx + fx;
    r.dy = by + fy;
    r.atBorder = std::abs(bx) >= range || std::abs(by) >= rangeY;
    r.valid = r.texture >= 3.0 && r.cost <= 0.5 * median;
    return r;
}

struct PushContinuity {
    double stepPx = -1;          // the picture's motion per callback around the gap (the mean of the steps before and after)
    double acrossPx = -1;        // the motion from the last picture before the gap to the first after it, along that motion
    double ratio = -1;           // across / step: about 1 = the next picture came late; about N = N - 1 pictures missing
    int lostEstimate = -1;       // round(ratio) - 1, -1 unknown
    const char* verdict = "unknown";      // late | lost | unknown
    const char* confidence = "none";      // high | low | none (still or slow picture, no texture, too few steps)
};
// before / after: the shifts of consecutive pictures before and after the gap; across: last before -> first after.
// pxPerPoint: picture width / 64. A step below 0.3 point per callback (a still or slow picture) cannot tell.
inline PushContinuity pushGapContinuity(const std::vector<PushThumbShift>& before, const PushThumbShift& across, const std::vector<PushThumbShift>& after,
                                        double pxPerPoint) {
    PushContinuity c;
    double sx = 0, sy = 0;
    int n = 0;
    for (const auto* list : {&before, &after})
        for (const auto& s : *list)
            if (s.valid) { sx += s.dx; sy += s.dy; ++n; }
    if (n < 3 || !across.valid) return c;
    sx /= n;
    sy /= n;
    const double step = std::hypot(sx, sy);
    c.stepPx = step * pxPerPoint;
    if (step < 0.3) return c;   // still or slow: none, said so
    const double ux = sx / step, uy = sy / step;
    const double along = across.dx * ux + across.dy * uy;
    c.acrossPx = along * pxPerPoint;
    c.ratio = along / step;
    c.lostEstimate = std::max(0, int(std::lround(c.ratio)) - 1);
    c.verdict = c.ratio < 1.5 ? "late" : "lost";
    // Consistency of the steps along the motion.
    double spread = 0;
    for (const auto* list : {&before, &after})
        for (const auto& s : *list)
            if (s.valid) spread += std::fabs((s.dx * ux + s.dy * uy) - step);
    spread /= n;
    const bool consistent = spread <= 0.35 * step && int(before.size()) >= 3 && !across.atBorder && c.ratio > 0.5;
    c.confidence = consistent ? "high" : "low";
    return c;
}

// ---- one gap, the line and the session's summary ----------------------------------------------------------------------
struct PushGapCause {
    std::uint64_t stall = 0;
    std::int64_t wallMs = -1;
    double gapMs = 0;
    PushAudioWindow audio;
    PushAudioVerdict audioVerdict = PushAudioVerdict::NoAudio;
    const char* audioSource = "unknown";  // pushGapAudioSourceName
    PushContinuity continuity;
    int thumbs = 0;                       // pictures found around the gap (0: no thumbnails for this format)
    int sampleDiscontinuity = -1;         // the late sample's discontinuity flag (-1 unknown)
    std::uint32_t sampleFlags = 0;        // its IMediaSample2 flags
    double threadRatio = -1;              // capture thread cycles between callbacks: the gap's against the median before
    double devnodes = -1, deviceOther = -1, display = -1, power = -1, session = -1;   // notifications in -1..+1.5 s
};
inline int pushGapMinute(std::int64_t wallMs) { return wallMs < 0 ? -1 : int((wallMs / 60000) % 60); }
inline std::string pushFormatGapCause(const PushGapCause& g) {
    char at[16] = "?";
    if (g.wallMs >= 0) {
        const std::int64_t s = (g.wallMs / 1000) % 86400;
        std::snprintf(at, sizeof at, "%02d:%02d:%02d", int(s / 3600), int(s / 60 % 60), int(s % 60));
    }
    char b[2100];
    std::snprintf(b, sizeof b,
                  "stall=%llu at=%s minute=%d gapMs=%.1f audio=%s audioSource=%s audioBlocks=%d audioMaxGapMs=%.1f audioNormalMs=%.1f audioDisc=%d continuity=%s "
                  "lostEstimate=%d ratio=%.2f stepPx=%.1f acrossPx=%.1f confidence=%s thumbs=%d sampleDisc=%d sampleFlags=0x%X "
                  "threadRatio=%.2f devnodes=%.0f deviceOther=%.0f display=%.0f power=%.0f session=%.0f "
                  "(stream s14-present, evidence for which part held the pictures back, not a verdict: audio = the card's own audio in the "
                  "same window (also-stalled: points at what audio and video share - the card, its USB link and controller, or the whole PC, "
                  "see the DPC and interrupt figures of [capture-stall-cause]; video-only: points at the video path - the card's video engine, "
                  "the video class driver, the capture filter or our reader; none: no audio from this session's capture audio; audioSource: "
                  "card = the video device's own audio pin, endpoint = a sound endpoint chosen in PushFPS, loopback or other-device = not the "
                  "card's audio, so no comparison); continuity = the picture's motion step across the gap against the steps "
                  "around it (ratio about 1: the next picture came late, nothing lost; about N: about N - 1 pictures never delivered; "
                  "confidence none: a still or slow picture cannot tell); sampleDisc / sampleFlags = the late sample's own flags; "
                  "threadRatio = the capture "
                  "thread's cycles between callbacks during the gap against normal (about 1: it waited for the driver as always; much more: "
                  "it ran); devnodes .. session = system notifications in -1..+1.5 s (-1 unknown); numbers only, no names)",
                  static_cast<unsigned long long>(g.stall), at, pushGapMinute(g.wallMs), g.gapMs, pushAudioVerdictName(g.audioVerdict), g.audioSource, g.audio.blocks,
                  g.audio.maxGapMs, g.audio.normalMs, g.audio.discontinuities, g.continuity.verdict, g.continuity.lostEstimate, g.continuity.ratio,
                  g.continuity.stepPx, g.continuity.acrossPx, g.continuity.confidence, g.thumbs, g.sampleDiscontinuity, g.sampleFlags,
                  g.threadRatio, g.devnodes, g.deviceOther, g.display, g.power, g.session);
    return b;
}
class PushGapSummary {
public:
    void add(const PushGapCause& g) {
        ++gaps_;
        audioSource_ = g.audioSource;
        if (const int m = pushGapMinute(g.wallMs); m >= 0) ++byMinute_[std::size_t(m)];
        switch (g.audioVerdict) {
        case PushAudioVerdict::AlsoStalled: ++audioAlso_; break;
        case PushAudioVerdict::VideoOnly: ++videoOnly_; break;
        case PushAudioVerdict::Unclear: ++audioUnclear_; break;
        case PushAudioVerdict::NoAudio: ++noAudio_; break;
        }
        if (std::string(g.continuity.verdict) == "lost") ++lost_;
        else if (std::string(g.continuity.verdict) == "late") ++late_;
        else ++unknown_;
        if (g.devnodes > 0) ++devnode_;
    }
    std::uint64_t gaps() const { return gaps_; }
    void setDriverDropped(long long overConnect) { driverDropped_ = overConnect; }
    std::string line() const {
        std::string minutes;
        for (std::size_t m = 0; m < byMinute_.size(); ++m)
            if (byMinute_[m]) minutes += (minutes.empty() ? "" : ",") + std::to_string(m) + ":" + std::to_string(byMinute_[m]);
        char b[1200];   // the text ~450 + up to 60 minutes ~400
        std::snprintf(b, sizeof b,
                      "gaps=%llu byMinute=%s audioAlsoStalled=%llu videoOnly=%llu audioUnclear=%llu noAudio=%llu audioSource=%s lost=%llu late=%llu "
                      "continuityUnknown=%llu devnodeCoincident=%llu driverDroppedOverConnect=%lld (stream s14-present: this capture session's gaps with "
                      "a [capture-gap-cause] line; byMinute = minute of the hour (UTC):count; lost / late from the picture's continuity, unknown "
                      "when the picture was still or slow)",
                      static_cast<unsigned long long>(gaps_), minutes.empty() ? "none" : minutes.c_str(), static_cast<unsigned long long>(audioAlso_),
                      static_cast<unsigned long long>(videoOnly_), static_cast<unsigned long long>(audioUnclear_), static_cast<unsigned long long>(noAudio_),
                      audioSource_, static_cast<unsigned long long>(lost_), static_cast<unsigned long long>(late_), static_cast<unsigned long long>(unknown_),
                      static_cast<unsigned long long>(devnode_), driverDropped_);
        return b;
    }

private:
    std::array<std::uint64_t, 60> byMinute_{};
    const char* audioSource_ = "unknown";   // the last gap's (one capture connect per witness run)
    std::uint64_t gaps_ = 0, audioAlso_ = 0, videoOnly_ = 0, audioUnclear_ = 0, noAudio_ = 0, lost_ = 0, late_ = 0, unknown_ = 0, devnode_ = 0;
    long long driverDropped_ = -1;   // the driver's own count over the connect (the capture source; -1 none)
};

// Everything the sampler needs for one gap, from the rings (thumbnails around the late callback, audio around the gap).
// The witness's per-second samples add the notification counts before the line is written.
// lateNumber: the card's callback count of the late callback (the stall report's `received`, the thumbnail's `number`).
inline PushGapCause pushAnalyseGap(std::uint64_t stall, std::int64_t wallMs, double lateCallbackMs, std::uint64_t lateNumber, double gapMs,
                                   const PushThumbRing& thumbs, const std::vector<std::pair<double, bool>>& audio, double nowMs, double pxPerPoint) {
    PushGapCause g;
    g.stall = stall;
    g.wallMs = wallMs;
    g.gapMs = gapMs;
    g.audio = pushAudioDuring(audio, lateCallbackMs - gapMs, lateCallbackMs, nowMs);
    g.audioVerdict = pushAudioVerdict(g.audio, gapMs);
    const auto list = thumbs.between(lateCallbackMs - gapMs - 400.0, lateCallbackMs + 400.0);
    g.thumbs = int(list.size());
    std::size_t late = list.size();
    for (std::size_t i = 0; i < list.size(); ++i)
        if (list[i].number == lateNumber) late = i;
    if (late == list.size() || late == 0) return g;
    g.sampleDiscontinuity = int(list[late].flags & 1u);
    g.sampleFlags = list[late].flags >> 8;
    std::vector<double> normal;
    for (std::size_t i = late >= 8 ? late - 7 : 1; i < late; ++i)
        if (list[i].betweenCycles) normal.push_back(double(list[i].betweenCycles));
    if (!normal.empty() && list[late].betweenCycles) {
        std::nth_element(normal.begin(), normal.begin() + std::ptrdiff_t(normal.size() / 2), normal.end());
        const double median = normal[normal.size() / 2];
        if (median > 0) g.threadRatio = double(list[late].betweenCycles) / median;
    }
    std::vector<PushThumbShift> before, after;
    for (std::size_t i = late >= 7 ? late - 6 : 1; i < late; ++i)   // pairs (i - 1, i) wholly before the gap
        before.push_back(pushThumbShift(list[i - 1].luma.data(), list[i].luma.data()));
    const PushThumbShift across = pushThumbShift(list[late - 1].luma.data(), list[late].luma.data());
    for (std::size_t i = late + 1; i < list.size() && i <= late + 3; ++i)
        after.push_back(pushThumbShift(list[i - 1].luma.data(), list[i].luma.data()));
    g.continuity = pushGapContinuity(before, across, after, pxPerPoint);
    return g;
}

}  // namespace veyra::engine
