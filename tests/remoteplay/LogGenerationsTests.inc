// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19, stream "s14-present" B3: the names and order of a rotation that keeps several older log files.
#include "veyra/LogGenerations.h"
#include <map>
#include <set>
#include <string>

TEST(log_generations_keep_older_files_under_names_the_tools_already_read) {
    const std::filesystem::path current = std::filesystem::path("logs") / "veyra-qml.log";
    CHECK(veyra::logGenerationPath(current, 1) == std::filesystem::path("logs") / "veyra-qml.old.log");   // what every tool reads
    CHECK(veyra::logGenerationPath(current, 2) == std::filesystem::path("logs") / "veyra-qml.old2.log");
    CHECK(veyra::logGenerationPath(current, 4) == std::filesystem::path("logs") / "veyra-qml.old4.log");
    // Package 18 (keep 1): one move, the current file to .old.
    const auto one = veyra::logRotationMoves(current, 1);
    CHECK(one.size() == 1u && one[0].first == current && one[0].second == veyra::logGenerationPath(current, 1));
    CHECK(veyra::logRotationMoves(current, 0).size() == 1u);
    // Package 19 (keep 4): oldest first, so no file is overwritten before it has moved; the current file last.
    const auto four = veyra::logRotationMoves(current, 4);
    CHECK(four.size() == 4u);
    CHECK(four[0].first == veyra::logGenerationPath(current, 3) && four[0].second == veyra::logGenerationPath(current, 4));
    CHECK(four[1].first == veyra::logGenerationPath(current, 2) && four[1].second == veyra::logGenerationPath(current, 3));
    CHECK(four[2].first == veyra::logGenerationPath(current, 1) && four[2].second == veyra::logGenerationPath(current, 2));
    CHECK(four[3].first == current && four[3].second == veyra::logGenerationPath(current, 1));
    // Coverage at his rate (28.3 MB per hour, 64 MB per file): four older files and the current one hold over 9 hours even
    // when the current file has just started; disk at most 5 x 64 MB.
    CHECK(4.0 * 64.0 / 28.3 >= 9.0 && 5u * 64u == 320u);
}

// Review 1 S4 (3 Dec): a refused rename never loses a generation and never leaves .old.log missing.
TEST(log_rotation_refused_by_a_held_file_loses_nothing) {
    namespace fs = std::filesystem;
    const fs::path current = fs::path("logs") / "veyra-qml.log";
    // A fake folder: name -> contents; `held` names cannot be moved (a second process or another program has them open).
    struct Folder {
        std::map<fs::path, std::string> files;
        std::set<fs::path> held;
        bool move(const fs::path& from, const fs::path& to) {
            if (held.count(from) || held.count(to) || !files.count(from)) return false;
            files[to] = files[from];
            files.erase(from);
            return true;
        }
        bool exists(const fs::path& p) const { return files.count(p) > 0; }
    };
    const auto start = [&] {
        Folder f;
        f.files[current] = "now";
        for (unsigned n = 1; n <= 4; ++n) f.files[veyra::logGenerationPath(current, n)] = "old" + std::to_string(n);
        return f;
    };
    const auto rotate = [&](Folder& f) {
        return veyra::logRotate(current, 4, [&](const fs::path& a, const fs::path& b) { return f.move(a, b); },
                                [&](const fs::path& p) { return f.exists(p); }, [&](const fs::path& p) { f.files.erase(p); });
    };
    // Normal: one place down, the oldest dropped, the current file is .old.
    Folder ok = start();
    CHECK(rotate(ok) && !ok.exists(current) && ok.files[veyra::logGenerationPath(current, 1)] == "now" &&
          ok.files[veyra::logGenerationPath(current, 2)] == "old1" && ok.files[veyra::logGenerationPath(current, 4)] == "old3");
    // The current file is held: nothing at all changes (before the review, .old4 was lost and .old missing).
    Folder held = start();
    held.held.insert(current);
    const auto before = held.files;
    CHECK(!rotate(held) && held.files == before);
    // An older file is held (a viewer has .old2 open): the rotation is undone, every file where it was (the oldest too).
    Folder middle = start();
    middle.held.insert(veyra::logGenerationPath(current, 2));
    const auto beforeMiddle = middle.files;
    CHECK(!rotate(middle) && middle.files == beforeMiddle);
    // The oldest is held: the same.
    Folder oldest = start();
    oldest.held.insert(veyra::logGenerationPath(current, 4));
    const auto beforeOldest = oldest.files;
    CHECK(!rotate(oldest) && oldest.files == beforeOldest);
    // Fewer older files than kept: no hole, nothing dropped.
    Folder few;
    few.files[current] = "now";
    few.files[veyra::logGenerationPath(current, 1)] = "old1";
    CHECK(rotate(few) && few.files.size() == 2u && few.files[veyra::logGenerationPath(current, 2)] == "old1");
    // Every refused attempt in a row loses nothing more.
    for (int i = 0; i < 5; ++i) CHECK(!rotate(held) && held.files == before);
    // Re-check 1 N2: a rotation interrupted between its renames left <name>.rotating.log: the next rotation takes it in as
    // .old first and then rotates the current file; nothing is overwritten.
    Folder left = start();
    left.files[veyra::logRotatingPath(current)] = "interrupted";
    left.files.erase(veyra::logGenerationPath(current, 4));
    CHECK(rotate(left) && !left.exists(veyra::logRotatingPath(current)) && left.files[veyra::logGenerationPath(current, 1)] == "now" &&
          left.files[veyra::logGenerationPath(current, 2)] == "interrupted" && left.files[veyra::logGenerationPath(current, 3)] == "old1" &&
          left.files[veyra::logGenerationPath(current, 4)] == "old2");
    // ... and when it cannot be taken in (an older file held), it stays where it is and the current file is not moved.
    Folder stuck = start();
    stuck.files[veyra::logRotatingPath(current)] = "interrupted";
    stuck.held.insert(veyra::logGenerationPath(current, 1));
    const auto beforeStuck = stuck.files;
    CHECK(!rotate(stuck) && stuck.files == beforeStuck);
}
