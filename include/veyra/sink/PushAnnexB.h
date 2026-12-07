// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6.1: reading an encoded H.264 / HEVC access unit in Annex-B form (start codes 00 00 01 or
// 00 00 00 01), for a Media Foundation encoder that does not say what the recording needs. Intel's Quick Sync
// encoder publishes no sequence header (MF_MT_MPEG_SEQUENCE_HEADER) when it is opened, so a recording or an
// export on an Intel graphics card was refused before its first frame; the parameter sets are in the first
// keyframe itself. Some encoders also leave out the clean-point flag on a keyframe.
//   parameterSets: the SPS and PPS (and VPS for HEVC) of one access unit, each once, in their order, each
//     behind a 4-byte start code: what a container takes as its codec data. Empty unless every one is there.
//   containsIdr: whether the unit holds an IDR slice (H.264 type 5, HEVC types 19 and 20).
// Pure, no Windows.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace veyra::sink::annexb {

struct Nal { const uint8_t* data; size_t size; };

// Every NAL unit of an Annex-B buffer, in order, without its start code. Bytes before the first start code
// are skipped; trailing zero bytes of a unit (the leading zero of the next 4-byte start code) are not part
// of it. f(Nal) returns false to stop.
template <class F>
inline void forEachNal(const uint8_t* data, size_t size, F&& f) {
    if (!data || size < 3) return;
    size_t i = 0, start = 0;
    bool inUnit = false;
    while (i + 2 < size) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            if (inUnit) {
                size_t end = i;
                while (end > start && data[end - 1] == 0) --end;
                if (end > start && !f(Nal{data + start, end - start})) return;
            }
            i += 3;
            start = i;
            inUnit = true;
            continue;
        }
        ++i;
    }
    if (inUnit && start < size) {
        size_t end = size;
        while (end > start && data[end - 1] == 0) --end;
        if (end > start) f(Nal{data + start, end - start});
    }
}

inline int nalType(const Nal& n, bool hevc) {
    if (n.size < (hevc ? 2u : 1u) || (n.data[0] & 0x80u)) return -1;   // forbidden_zero_bit set: not a NAL
    return hevc ? int((n.data[0] >> 1) & 0x3Fu) : int(n.data[0] & 0x1Fu);
}

inline std::vector<uint8_t> parameterSets(const uint8_t* data, size_t size, bool hevc) {
    std::vector<Nal> kept;
    bool vps = false, sps = false, pps = false;
    forEachNal(data, size, [&](Nal n) {
        const int t = nalType(n, hevc);
        bool keep = false;
        if (hevc) {
            if (t == 32) vps = keep = true;
            else if (t == 33) sps = keep = true;
            else if (t == 34) pps = keep = true;
        } else {
            if (t == 7) sps = keep = true;
            else if (t == 8) pps = keep = true;
        }
        if (!keep) return true;
        for (const auto& k : kept)
            if (k.size == n.size && std::memcmp(k.data, n.data, n.size) == 0) return true;
        kept.push_back(n);
        return true;
    });
    if (!sps || !pps || (hevc && !vps)) return {};
    std::vector<uint8_t> out;
    size_t total = 0;
    for (const auto& k : kept) total += 4 + k.size;
    out.reserve(total);
    for (const auto& k : kept) {
        const uint8_t code[4] = {0, 0, 0, 1};
        out.insert(out.end(), code, code + 4);
        out.insert(out.end(), k.data, k.data + k.size);
    }
    return out;
}

inline bool containsIdr(const uint8_t* data, size_t size, bool hevc) {
    bool found = false;
    forEachNal(data, size, [&](Nal n) {
        const int t = nalType(n, hevc);
        if (hevc ? (t == 19 || t == 20) : t == 5) { found = true; return false; }
        return true;
    });
    return found;
}

} // namespace veyra::sink::annexb
