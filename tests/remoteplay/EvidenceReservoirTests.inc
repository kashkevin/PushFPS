// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19, stream "s14-present" B3: evidence groups scored and kept by quarter hour within 200 MB
// (pipeline/PushEvidenceRules.h). Synthetic pictures only (a 12 px disc with a dark ring over moving texture).
#include "veyra/pipeline/PushEvidenceRules.h"
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace evidence_tests {
using namespace veyra::pipeline;
inline std::uint32_t word(unsigned v) { return v | (v << 10) | (v << 20); }
// A 192 x 192 centre crop: noise texture shifted by `shift` px, and (mark) a 12 px white disc with a 2 px black ring at the
// exact centre that does not move.
inline std::vector<std::uint32_t> centre(int shift, bool mark) {
    std::vector<std::uint32_t> p(192u * 192u);
    for (int y = 0; y < 192; ++y)
        for (int x = 0; x < 192; ++x) {
            unsigned h = unsigned((x + shift) / 3) * 374761393u + unsigned(y / 3) * 668265263u;
            h = (h ^ (h >> 13)) * 1274126177u;
            unsigned v = 200 + ((h >> 22) & 511u);
            const int dx = x - 96, dy = y - 96, r2 = dx * dx + dy * dy;
            if (mark && r2 <= 36) v = 1000;
            else if (mark && r2 <= 64) v = 20;
            p[std::size_t(y) * 192 + std::size_t(x)] = word(v);
        }
    return p;
}
inline PushEvidenceKept kept(const char* name, int block, unsigned score, std::uint64_t seq, std::uint64_t bytes = 6000000) {
    return PushEvidenceKept{name, block, score, bytes, seq};
}
}  // namespace evidence_tests

TEST(evidence_still_mark_and_score) {
    using namespace evidence_tests;
    const auto a = centre(0, true), b = centre(24, true), c = centre(0, false), d = centre(24, false);
    CHECK(pushEvidenceStillMark(a.data(), b.data(), 192, 192, true));       // his crosshair while the camera turns
    CHECK(!pushEvidenceStillMark(c.data(), d.data(), 192, 192, true));      // no mark
    CHECK(!pushEvidenceStillMark(a.data(), a.data(), 192, 192, true));      // nothing moves: not "still while moving"
    CHECK(!pushEvidenceStillMark(nullptr, b.data(), 192, 192, true) && !pushEvidenceStillMark(a.data(), b.data(), 100, 100, true));
    PushEvidenceShift slow, mid, fast, none;
    slow.found = mid.found = fast.found = true;
    slow.dx = 12; mid.dx = -48; mid.dy = 8; fast.dx = 120;
    CHECK(pushEvidenceScore(5, slow, false) == 1u && pushEvidenceScore(5, mid, false) == 2u && pushEvidenceScore(5, fast, false) == 3u);
    CHECK(pushEvidenceScore(5, fast, true) == 5u && pushEvidenceScore(30, none, false) == 2u && pushEvidenceScore(10, none, true) == 3u);
    CHECK(pushEvidenceBlock(1000, 1000) == 0 && pushEvidenceBlock(1000 + 15 * 60 * 1000 - 1, 1000) == 0 && pushEvidenceBlock(1000 + 15 * 60 * 1000, 1000) == 1);
    // The shift search reaches a fast turn on the 384 px side crop: 120 px found (Package 18: +-96 px on 256 px).
    const std::uint32_t W = 384, H = 384;
    std::vector<std::uint32_t> sa(std::size_t(W) * H), sb(sa.size());
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x) {
            const auto tex = [](int px, int py) { unsigned h = unsigned(px / 3) * 374761393u + unsigned(py / 3) * 668265263u; h = (h ^ (h >> 13)) * 1274126177u; return (h >> 22) & 1023u; };
            sa[std::size_t(y) * W + x] = word(tex(int(x) + 2000, int(y)));
            sb[std::size_t(y) * W + x] = word(tex(int(x) + 2000 - 120, int(y)));
        }
    const auto sh = pushEvidenceShift(sa.data(), sb.data(), W, H, true, kPushEvidenceShiftRange);
    CHECK(sh.found && sh.dx == 120 && sh.dy == 0);
}

TEST(evidence_reservoir_keeps_the_best_two_per_quarter_hour_within_the_budget) {
    using namespace evidence_tests;
    std::vector<PushEvidenceKept> k;
    // An empty folder: kept.
    auto c = pushEvidenceChoose(k, 0, 1, 6000000);
    CHECK(c.keep && c.remove.empty());
    k = {kept("a", 0, 1, 1), kept("b", 0, 3, 2)};
    // Block 0 full: a weaker or equal candidate is not written; a better one replaces the weakest (oldest on a tie).
    CHECK(!pushEvidenceChoose(k, 0, 1, 6000000).keep);
    c = pushEvidenceChoose(k, 0, 5, 6000000);
    CHECK(c.keep && c.remove.size() == 1u && c.remove[0] == "a");
    // Another block: kept beside them.
    c = pushEvidenceChoose(k, 1, 1, 6000000);
    CHECK(c.keep && c.remove.empty());
    // Over the budget: earlier sessions' files first (oldest first) ...
    k = {kept("old1", -1, 0, 1, 50), kept("old0", -1, 0, 0, 50), kept("x", 0, 2, 5, 100), kept("y", 1, 2, 6, 100)};
    c = pushEvidenceChoose(k, 2, 1, 100, 300);
    CHECK(c.keep && c.remove.size() == 2u && ((c.remove[0] == "old0" && c.remove[1] == "old1") || (c.remove[0] == "old1" && c.remove[1] == "old0")));
    // ... then the weakest of the fullest other block, so blocks thin to one before any block loses its last.
    k = {kept("p", 0, 3, 1, 100), kept("q", 0, 1, 2, 100), kept("r", 1, 2, 3, 100)};
    c = pushEvidenceChoose(k, 2, 1, 100, 300);
    CHECK(c.keep && c.remove.size() == 1u && c.remove[0] == "q");
    // Nothing else to give: the candidate is not written (its own block is never emptied for it).
    k = {kept("s", 2, 3, 1, 250)};
    CHECK(!pushEvidenceChoose(k, 2, 4, 100, 300).keep);
    CHECK(!pushEvidenceChoose({}, 0, 5, 400, 300).keep);   // larger than the whole budget
    // His 8 hours at 3X (5.9 MB a group, a candidate every 20 s, the best of each quarter hour kept): the folder never
    // passes 200 MB and every quarter hour of the session still has a group at the end.
    std::vector<PushEvidenceKept> folder;
    std::uint64_t seq = 0, bytes = 0;
    for (int block = 0; block < 32; ++block)
        for (int i = 0; i < 45; ++i) {
            const unsigned score = 1u + unsigned((block * 7 + i * 13) % 5);
            const auto choice = pushEvidenceChoose(folder, block, score, 5900000);
            if (!choice.keep) continue;
            for (const auto& gone : choice.remove)
                for (std::size_t j = 0; j < folder.size(); ++j)
                    if (folder[j].name == gone) { folder.erase(folder.begin() + std::ptrdiff_t(j)); break; }
            folder.push_back(kept("", block, score, seq, 5900000));
            folder.back().name = std::to_string(seq++);
            bytes = 0;
            for (const auto& f : folder) bytes += f.bytes;
            CHECK(bytes <= kPushEvidenceBudgetBytes);
        }
    std::vector<int> perBlock(32, 0);
    for (const auto& f : folder) ++perBlock[std::size_t(f.block)];
    unsigned covered = 0;
    for (int n : perBlock) covered += n > 0 ? 1u : 0u;
    CHECK(covered >= 30u && folder.size() >= 32u);
}

// Review 1 M5 (3 Dec): only PushFPS's own files are adopted and deleted; a failed deletion keeps the file counted and
// stops new groups (the 200 MB bound holds whatever made it fail).
TEST(evidence_deletes_only_its_own_files_and_a_failed_delete_still_counts) {
    using namespace evidence_tests;
    CHECK(pushEvidenceOwnFile("group-08.slev") && pushEvidenceOwnFile("g00012-b03-s4.slev") && pushEvidenceOwnFile("g123456-b120-s2.slev"));
    for (const char* foreign : {"group-08 - Copy.slev", "mine.slev", "g0012-b03-s4.slev", "g00012-b3-s4.slev", "g00012-b03-s.slev",
                                "g00012-b03-s4.slev.bak", "G00012-b03-s4.slev", "group-8.slev", "notes.txt", "", "g", "g00012-b03-s4.slevx"})
        CHECK(!pushEvidenceOwnFile(foreign));
    // A scan of a real folder: his own copy and other files stay out of the list (so they can never be chosen for deletion).
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("pushfps-evidence-test-" + std::to_string(reinterpret_cast<std::uintptr_t>(&dir) & 0xffffff));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    for (const char* name : {"group-03.slev", "g00001-b00-s1.slev", "group-03 - Copy.slev", "other.slev", "readme.txt"}) {
        std::ofstream f(dir / name, std::ios::binary);
        CHECK(bool(f));
        f << 'x';
    }
    std::vector<std::string> names;
    for (const auto& f : pushEvidenceFindOwn(dir)) names.push_back(f.name);
    std::sort(names.begin(), names.end());
    CHECK((names == std::vector<std::string>{"g00001-b00-s1.slev", "group-03.slev"}));
    fs::remove_all(dir, ec);
    // The removals: one file cannot be deleted (held open): its entry stays, and nothing new may be written.
    std::vector<PushEvidenceKept> list{kept("g00001-b00-s1.slev", -1, 1, 1), kept("g00002-b00-s1.slev", -1, 1, 2), kept("g00003-b01-s3.slev", 1, 3, 3)};
    std::vector<std::string> tried;
    const bool all = pushEvidenceApplyRemovals(list, {"g00001-b00-s1.slev", "g00002-b00-s1.slev"}, [&](const std::string& n) {
        tried.push_back(n);
        return n != "g00002-b00-s1.slev";
    });
    CHECK(!all && tried.size() == 2u && list.size() == 2u && list[0].name == "g00002-b00-s1.slev");
    // A foreign name is never handed to the deleter, even if asked.
    std::vector<PushEvidenceKept> mixed{kept("group-08 - Copy.slev", -1, 1, 1)};
    tried.clear();
    CHECK(!pushEvidenceApplyRemovals(mixed, {"group-08 - Copy.slev"}, [&](const std::string& n) { tried.push_back(n); return true; }));
    CHECK(tried.empty() && mixed.size() == 1u);
}
