// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 19 (stream "s14-present", B3; out/research/S14_PRESENT.md A6): more than one older log file.
//
// His Package 18 session wrote 28.3 MB of log per hour; the app log rotates at 64 MB and kept ONE older file, so 2.3-4.5 h
// survived and the first hours of the session were overwritten. Logger::setGenerations(keep) keeps `keep` older files:
//   <name>.log (current), <name>.old.log (the newest older part, the name every tool already reads), <name>.old2.log, ...,
//   <name>.old<keep>.log (the oldest; replaced at the next rotation).
// At a rotation (review 1 S4, 3 Dec: logRotate) the current file first moves to <name>.rotating.log; a refusal there (a
// second PushFPS process, another program holding the file) changes nothing at all. Then the oldest file moves to
// <name>.dropping.log, the others one place down, the temporary file becomes <name>.old.log, and only then is the dropped
// file deleted. If Windows refuses any rename, the renames before it are undone: nothing is lost and .old.log is never
// missing. A temporary file left by an interrupted rotation is taken in as .old first (re-check 1 N2). Only renames and
// one delete, on the logger's writer thread.
// Pure (std::filesystem paths only); tests: tests/remoteplay/LogGenerationsTests.inc.
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace veyra {

// The n-th older file of `current` (n >= 1): n = 1 is "<stem>.old<ext>", n >= 2 is "<stem>.old<n><ext>".
inline std::filesystem::path logGenerationPath(const std::filesystem::path& current, unsigned n) {
    std::wstring name = current.stem().wstring() + L".old";
    if (n >= 2) name += std::to_wstring(n);
    return current.parent_path() / (name + current.extension().wstring());
}

// The renames of one rotation, in the order they must run: (from, to). keep 0 is treated as 1.
inline std::vector<std::pair<std::filesystem::path, std::filesystem::path>> logRotationMoves(const std::filesystem::path& current, unsigned keep) {
    if (keep == 0) keep = 1;
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moves;
    for (unsigned n = keep; n >= 2; --n) moves.emplace_back(logGenerationPath(current, n - 1), logGenerationPath(current, n));
    moves.emplace_back(current, logGenerationPath(current, 1));
    return moves;
}

// The temporary names of a rotation: the current file, and the oldest file until the rest has moved.
inline std::filesystem::path logRotatingPath(const std::filesystem::path& current) {
    return current.parent_path() / (current.stem().wstring() + L".rotating" + current.extension().wstring());
}
inline std::filesystem::path logDroppingPath(const std::filesystem::path& current) {
    return current.parent_path() / (current.stem().wstring() + L".dropping" + current.extension().wstring());
}
// Moves `source` to the first older name as a transaction: the oldest file to its temporary name, the others one place
// down into free names (oldest first), `source` to .old, and only then the oldest file deleted. Any refused rename undoes
// the renames before it (in reverse order), the first one included when `undoSource` names where `source` came from.
template <class Move, class Exists, class Remove>
inline bool logShiftInto(const std::filesystem::path& source, const std::filesystem::path& current, unsigned keep, Move&& move, Exists&& exists,
                         Remove&& remove, const std::filesystem::path* undoSource) {
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> done;
    if (undoSource) done.emplace_back(*undoSource, source);
    const auto step = [&](const std::filesystem::path& from, const std::filesystem::path& to) {
        if (!move(from, to)) {
            for (auto it = done.rbegin(); it != done.rend(); ++it) move(it->second, it->first);   // undo, newest first
            return false;
        }
        done.emplace_back(from, to);
        return true;
    };
    const auto dropping = logDroppingPath(current);
    const auto oldest = logGenerationPath(current, keep);
    if (exists(oldest) && !step(oldest, dropping)) return false;
    for (unsigned n = keep; n >= 2; --n) {
        const auto from = logGenerationPath(current, n - 1);
        if (exists(from) && !step(from, logGenerationPath(current, n))) return false;
    }
    if (!step(source, logGenerationPath(current, 1))) return false;
    if (exists(dropping)) remove(dropping);   // the oldest part, dropped as at every rotation
    return true;
}
// One rotation (review 1 S4) as a transaction: the current file to its temporary name, then logShiftInto. A refused rename
// anywhere undoes the renames before it, so nothing is lost and .old is never missing. Re-check 1 N2: a temporary file left
// by an interrupted rotation (a crash between its renames) is first taken in as .old itself, never overwritten.
// move(from, to) renames, replacing `to` (false: refused); exists(path); remove(path) deletes. True when the current file
// became the first older file.
template <class Move, class Exists, class Remove>
inline bool logRotate(const std::filesystem::path& current, unsigned keep, Move&& move, Exists&& exists, Remove&& remove) {
    if (keep == 0) keep = 1;
    const auto rotating = logRotatingPath(current);
    if (exists(rotating) && !logShiftInto(rotating, current, keep, move, exists, remove, nullptr)) return false;   // N2: kept as it is
    if (!move(current, rotating)) return false;   // held: nothing changed
    return logShiftInto(rotating, current, keep, move, exists, remove, &current);
}

}  // namespace veyra
