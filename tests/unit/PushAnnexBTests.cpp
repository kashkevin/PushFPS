// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6.1: reading parameter sets and IDR slices from an Annex-B access unit (sink/PushAnnexB.h), for
// a Media Foundation encoder (Intel Quick Sync) that publishes no sequence header. Pure, g++.
#include "veyra/sink/PushAnnexB.h"

#include <cstdio>
#include <vector>

using namespace veyra::sink::annexb;
using Bytes = std::vector<uint8_t>;

static int failures = 0;
static void check(bool ok, const char* label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }

static void add(Bytes& b, std::initializer_list<uint8_t> code, std::initializer_list<uint8_t> nal) {
    b.insert(b.end(), code); b.insert(b.end(), nal);
}
static Bytes four(std::initializer_list<uint8_t> nal) { Bytes b{0, 0, 0, 1}; b.insert(b.end(), nal); return b; }

int main() {
    // H.264: AUD (9), SPS (7), PPS (8), SEI (6), IDR slice (5); start codes of both lengths.
    const auto sps = {uint8_t(0x67), uint8_t(0x64), uint8_t(0x00), uint8_t(0x1f), uint8_t(0xac), uint8_t(0xd9)};
    const auto pps = {uint8_t(0x68), uint8_t(0xeb), uint8_t(0xe3), uint8_t(0xcb)};
    Bytes key;
    add(key, {0, 0, 0, 1}, {0x09, 0xf0});
    add(key, {0, 0, 0, 1}, sps);
    add(key, {0, 0, 1}, pps);
    add(key, {0, 0, 1}, {0x06, 0x05, 0x01, 0x80});
    add(key, {0, 0, 0, 1}, {0x65, 0x88, 0x84, 0x00, 0x33});
    {
        Bytes want = four(sps); const auto p = four(pps); want.insert(want.end(), p.begin(), p.end());
        const auto got = parameterSets(key.data(), key.size(), false);
        check(got == want, "H.264: SPS and PPS in order, each behind 00 00 00 01");
        check(containsIdr(key.data(), key.size(), false), "H.264: the IDR slice is found");
    }
    {
        Bytes p; add(p, {0, 0, 0, 1}, {0x41, 0x9a, 0x02, 0x10});
        check(parameterSets(p.data(), p.size(), false).empty() && !containsIdr(p.data(), p.size(), false), "H.264 P slice: nothing");
        Bytes spsOnly; add(spsOnly, {0, 0, 0, 1}, sps); add(spsOnly, {0, 0, 0, 1}, {0x65, 0x88});
        check(parameterSets(spsOnly.data(), spsOnly.size(), false).empty(), "H.264: an SPS without a PPS is not enough");
    }
    {
        Bytes twice = key; twice.insert(twice.end(), key.begin(), key.end());
        check(parameterSets(twice.data(), twice.size(), false) == parameterSets(key.data(), key.size(), false), "a repeated set is kept once");
        Bytes pps2; add(pps2, {0, 0, 0, 1}, sps); add(pps2, {0, 0, 1}, pps); add(pps2, {0, 0, 1}, {0x68, 0xee, 0x3c, 0x80});
        check(parameterSets(pps2.data(), pps2.size(), false).size() == 4 + 6 + 4 + 4 + 4 + 4, "two different PPS are both kept");
    }
    {
        // Trailing zero bytes belong to the byte stream, not to the parameter set.
        Bytes z; add(z, {0, 0, 0, 1}, sps); z.push_back(0); z.push_back(0); add(z, {0, 0, 0, 1}, pps); z.push_back(0);
        Bytes want = four(sps); const auto p = four(pps); want.insert(want.end(), p.begin(), p.end());
        check(parameterSets(z.data(), z.size(), false) == want, "trailing zero bytes are left out");
    }
    {
        // HEVC: VPS 32, SPS 33, PPS 34, IDR_W_RADL 19 / IDR_N_LP 20, CRA 21 (not IDR), TRAIL_R 1.
        Bytes h;
        add(h, {0, 0, 0, 1}, {0x40, 0x01, 0x0c, 0x01});
        add(h, {0, 0, 0, 1}, {0x42, 0x01, 0x01, 0x60});
        add(h, {0, 0, 0, 1}, {0x44, 0x01, 0xc1, 0x72});
        add(h, {0, 0, 0, 1}, {0x26, 0x01, 0xaf, 0x10});
        check(parameterSets(h.data(), h.size(), true).size() == 3 * 8, "HEVC: VPS, SPS and PPS");
        check(containsIdr(h.data(), h.size(), true), "HEVC: IDR_W_RADL is an IDR");
        Bytes n; add(n, {0, 0, 1}, {0x28, 0x01, 0xaf});
        check(containsIdr(n.data(), n.size(), true), "HEVC: IDR_N_LP is an IDR");
        Bytes cra; add(cra, {0, 0, 1}, {0x2a, 0x01, 0xaf});
        check(!containsIdr(cra.data(), cra.size(), true), "HEVC: a CRA is not taken for an IDR");
        Bytes noVps; add(noVps, {0, 0, 0, 1}, {0x42, 0x01, 0x01}); add(noVps, {0, 0, 0, 1}, {0x44, 0x01, 0xc1});
        check(parameterSets(noVps.data(), noVps.size(), true).empty(), "HEVC: no VPS, no parameter sets");
        check(!containsIdr(key.data(), key.size(), true), "H.264 bytes read as HEVC find no IDR here");
    }
    {
        const uint8_t junk[] = {0x12, 0x34, 0x00, 0x00, 0x00};
        check(parameterSets(junk, sizeof junk, false).empty() && !containsIdr(junk, sizeof junk, false), "no start code: nothing");
        check(parameterSets(nullptr, 0, false).empty() && !containsIdr(nullptr, 10, true), "empty input: nothing");
        const uint8_t forbidden[] = {0, 0, 1, 0xe5, 0x11};
        check(!containsIdr(forbidden, sizeof forbidden, false), "forbidden bit set: not a NAL");
        const uint8_t cut[] = {0, 0, 0, 1, 0x67};
        check(parameterSets(cut, sizeof cut, false).empty(), "a cut unit gives no sets");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
