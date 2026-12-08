#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Evidence crops (stream "s13-hud"; pipeline/PushEvidence.h says what they are): the pure parts - where the crops lie,
// when a group may start, the motion measures the worker decides with, the file's header. No D3D12; unit-tested.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace veyra::pipeline {

struct PushEvidenceRect { std::uint32_t x = 0, y = 0, w = 0, h = 0; };
// Package 19 (stream "s14-present", B3): the side crop is 384 x 384 (was 256): room for a fast turn (> 100 px per real
// frame) inside the crop, for the motion bench.
inline constexpr std::uint32_t kPushEvidenceCentre = 192, kPushEvidenceSide = 384, kPushEvidenceRing = 24, kPushEvidenceMaxGenerated = 4;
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
// Review 1 M5 (3 Dec): the files a session may adopt from earlier sessions, and so ever delete: PushFPS's own names only,
// Package 18's "group-NN.slev" and Package 19's "gNNNNN-bNN-sN.slev" (at least 5, 2 and 1 digits). Never another *.slev
// ("group-08 - Copy.slev", a renamed one he kept) and never any other file.
inline bool pushEvidenceOwnFile(std::string_view name) {
    if (pushEvidenceFileIndex(name) >= 0) return true;
    std::size_t i = 0;
    const auto digits = [&](std::size_t least) {
        std::size_t n = 0;
        while (i < name.size() && name[i] >= '0' && name[i] <= '9') { ++i; ++n; }
        return n >= least;
    };
    const auto literal = [&](std::string_view text) {
        if (name.size() - i < text.size() || name.substr(i, text.size()) != text) return false;
        i += text.size();
        return true;
    };
    return literal("g") && digits(5) && literal("-b") && digits(2) && literal("-s") && digits(1) && literal(".slev") && i == name.size();
}
// The files of earlier sessions in the evidence folder that PushFPS wrote (pushEvidenceOwnFile), with size and time.
struct PushEvidenceFound {
    std::string name;
    std::uint64_t bytes = 0;
    std::filesystem::file_time_type time{};
};
inline std::vector<PushEvidenceFound> pushEvidenceFindOwn(const std::filesystem::path& dir) {
    std::vector<PushEvidenceFound> found;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (!pushEvidenceOwnFile(name)) continue;
        std::error_code fec;
        if (!it->is_regular_file(fec) || fec) continue;
        const auto size = it->file_size(fec);
        if (fec) continue;
        const auto time = it->last_write_time(fec);
        if (fec) continue;
        found.push_back(PushEvidenceFound{name, size, time});
    }
    std::sort(found.begin(), found.end(), [](const PushEvidenceFound& a, const PushEvidenceFound& b) { return a.time < b.time; });
    return found;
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

// Package 19: the worker searches +-kPushEvidenceShiftRange px (was 96), so a fast turn's shift can be measured.
inline constexpr int kPushEvidenceShiftRange = 160;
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

// ---- Package 19 (stream "s14-present", B3; out/research/S14_PRESENT.md A6): groups spread over the whole session ----
// Package 18 kept the last 24 groups (about 8 minutes of a 3-hour session). Now every moving pair the recorder sees (at most
// one every 20 s, as before) is scored and kept by blocks of a quarter hour: at most kPushEvidencePerBlock groups per block,
// the best ones, and never more than kPushEvidenceBudgetBytes on disk (about 33 groups of 5.9 MB at 3X: one per quarter
// hour for 8 hours). Over the budget, groups of earlier sessions go first (oldest first), then the weakest group of the
// fullest other block (oldest on a tie): blocks thin to one group before any block loses its last.
inline constexpr std::int64_t kPushEvidenceBlockMs = 15 * 60 * 1000;
inline constexpr unsigned kPushEvidencePerBlock = 2;
inline constexpr std::uint64_t kPushEvidenceBudgetBytes = 200ull * 1024 * 1024;
inline int pushEvidenceBlock(std::int64_t nowMs, std::int64_t sessionStartMs) {
    return nowMs <= sessionStartMs ? 0 : int((nowMs - sessionStartMs) / kPushEvidenceBlockMs);
}
// A crosshair-like mark at the exact centre: a distinct small object that stays while the picture around it moves. The centre
// crop's core (10 x 10 px) changes A -> B by at most 0.45 x the change of the ring 32..96 px around (which moves: >= 8 of
// 1023), and the core differs from the 10..16 px annulus around it by >= 100 grey levels. Generic: bright or dark, no shape
// assumed. (Checked privately on his 24 Package 18 groups: 8 of the 11 with his crosshair flagged, 1 of the 13 without; the
// three missed are pairs whose mark changed between A and B. The score only orders groups: nothing depends on it being exact.)
inline bool pushEvidenceStillMark(const std::uint32_t* a, const std::uint32_t* b, std::uint32_t w, std::uint32_t h, bool tenBit) {
    if (!a || !b || w < 192 || h < 192) return false;
    const int cx = int(w / 2), cy = int(h / 2);
    std::uint64_t core = 0, coreN = 0, coreGrey = 0, annulusGrey = 0, annulusN = 0, ring = 0, ringN = 0;
    for (int y = cy - 96; y < cy + 96; ++y)
        for (int x = cx - 96; x < cx + 96; ++x) {
            const int dx = x - cx, dy = y - cy, d = std::max(dx < 0 ? -dx - 1 : dx, dy < 0 ? -dy - 1 : dy);
            if ((d >= 5 && d < 10) || (d >= 16 && d < 32)) continue;
            const std::size_t k = std::size_t(y) * w + std::size_t(x);
            const std::uint32_t ga = pushEvidenceGrey(a[k], tenBit), gb = pushEvidenceGrey(b[k], tenBit), diff = ga > gb ? ga - gb : gb - ga;
            if (d < 5) { core += diff; coreGrey += ga; ++coreN; }
            else if (d < 16) { annulusGrey += ga; ++annulusN; }
            else { ring += diff; ++ringN; }
        }
    if (!coreN || !annulusN || !ringN) return false;
    const double around = double(ring) / double(ringN), coreChange = double(core) / double(coreN);
    const double contrast = std::abs(double(coreGrey) / double(coreN) - double(annulusGrey) / double(annulusN));
    return around >= 8.0 && coreChange <= 0.45 * around && contrast >= 100.0;
}
// What a group is worth to the bench and the crosshair work: moving (1), the still mark at the centre (+2), a fast turn
// (shift >= 96 px per real frame: +2; 40..95: +1), motion too fast or complex to match with a large change (+1).
inline unsigned pushEvidenceScore(double centreChange, const PushEvidenceShift& shift, bool mark) {
    unsigned score = 1;
    if (mark) score += 2;
    if (shift.found) {
        const double d = std::sqrt(double(shift.dx) * shift.dx + double(shift.dy) * shift.dy);
        score += d >= 96.0 ? 2u : d >= 40.0 ? 1u : 0u;
    } else if (centreChange >= 20.0) {
        score += 1;
    }
    return score;
}
struct PushEvidenceKept {
    std::string name;
    int block = -1;            // -1: a file of an earlier session
    unsigned score = 0;
    std::uint64_t bytes = 0, seq = 0;   // seq: the order it was written (earlier sessions: by their file time)
};
struct PushEvidenceChoice {
    bool keep = false;
    std::vector<std::string> remove;   // files to delete before the new one is written
};
inline PushEvidenceChoice pushEvidenceChoose(const std::vector<PushEvidenceKept>& kept, int block, unsigned score, std::uint64_t bytes,
                                             std::uint64_t budget = kPushEvidenceBudgetBytes, unsigned perBlock = kPushEvidencePerBlock) {
    PushEvidenceChoice c;
    if (bytes > budget) return c;
    std::vector<bool> gone(kept.size(), false);
    // Is the candidate's block full of better (or as good) groups?
    unsigned inBlock = 0;
    std::size_t weakest = kept.size();
    for (std::size_t i = 0; i < kept.size(); ++i) {
        if (kept[i].block != block) continue;
        ++inBlock;
        if (weakest == kept.size() || kept[i].score < kept[weakest].score || (kept[i].score == kept[weakest].score && kept[i].seq < kept[weakest].seq)) weakest = i;
    }
    if (inBlock >= perBlock) {
        if (score <= kept[weakest].score) return c;
        gone[weakest] = true;
    }
    std::uint64_t total = bytes;
    for (std::size_t i = 0; i < kept.size(); ++i) if (!gone[i]) total += kept[i].bytes;
    while (total > budget) {
        std::size_t pick = kept.size();
        for (std::size_t i = 0; i < kept.size(); ++i)   // earlier sessions first, oldest first
            if (!gone[i] && kept[i].block < 0 && (pick == kept.size() || kept[i].seq < kept[pick].seq)) pick = i;
        if (pick == kept.size()) {   // then the fullest other block's weakest, oldest on a tie
            unsigned most = 0;
            for (std::size_t i = 0; i < kept.size(); ++i) {
                if (gone[i] || kept[i].block < 0 || kept[i].block == block) continue;
                unsigned n = 0;
                for (std::size_t j = 0; j < kept.size(); ++j) if (!gone[j] && kept[j].block == kept[i].block) ++n;
                const bool better = pick == kept.size() || n > most || (n == most && (kept[i].score < kept[pick].score ||
                                    (kept[i].score == kept[pick].score && kept[i].seq < kept[pick].seq)));
                if (better) { pick = i; most = n; }
            }
        }
        if (pick == kept.size()) return PushEvidenceChoice{};   // only the candidate's own block is left: not kept
        gone[pick] = true;
        total -= kept[pick].bytes;
    }
    c.keep = true;
    for (std::size_t i = 0; i < kept.size(); ++i) if (gone[i]) c.remove.push_back(kept[i].name);
    return c;
}
// Review 1 M5: delete what pushEvidenceChoose asked for. An entry whose file could not be deleted stays in `kept` (it is
// still on the disk and still counts toward the budget), and then the new group is not written (false): the folder never
// grows over the budget, whatever made a deletion fail. removeFile(name) returns true when the file is gone.
template <class RemoveFile>
inline bool pushEvidenceApplyRemovals(std::vector<PushEvidenceKept>& kept, const std::vector<std::string>& remove, RemoveFile&& removeFile) {
    bool all = true;
    for (const auto& gone : remove) {
        if (!pushEvidenceOwnFile(gone) || !removeFile(gone)) { all = false; continue; }
        kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const PushEvidenceKept& k) { return k.name == gone; }), kept.end());
    }
    return all;
}
}  // namespace veyra::pipeline
