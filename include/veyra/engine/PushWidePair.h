// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS Package 20 (stream "s15-time", round 3): the pair across a frame the game skipped.
//
// With duplicate removal on his 30 Hz card, the picture after the game's own repeat keeps its sample time (Package 20,
// ContentDedup::setLegacyRepeat), so that pair spans two content periods. Its generated frames were timed on their content
// times: at 3X the first one 4T/3 before the real frame B, i.e. a slot before B had even arrived, and the pair was judged by
// its last generated frame 2T/3 before B (a normal pair: T/3). On the WARP runs (e2e-quick 47257708007) 25 of 118 such pairs
// were rejected with that deadline already past and 17 more as too close, and those 17 counted as Smoothness trouble (3X -> 2X
// at a load of 0.45-0.59). His PC (ESTIMATE from his phase of about 32.8 ms): the first generated frame's slot is always past;
// the pair fits only while the pair's GPU work stays under about 7 ms (Detail restore + Turn assist: 17.2 ms -> rejected).
//
// What this changes: such a "wide" pair (B - A at least 1.4 regular periods, the regular period named by duplicate removal for a
// picture after a game skip) is presented on the grid of a one-period pair ending at B: generated frame j of M at
// B - (M - j) x T / M, the slots a normal pair uses, which are ahead whenever a normal pair's are. Admission judges it by those
// slots, so it is admitted like any pair; a rejection of a wide pair is never Smoothness trouble. What each generated frame
// shows (its fraction between A and B) is unchanged; B keeps its own deadline and the schedule's line is not touched. The
// phase learner sees the slots the frames really had, so the delay does not grow with the game's hitches.
// Rollback: VEYRA_TEST_RP_LEGACY_WIDE_PAIR = 1 (or PACKAGE19 = 1). Pure and portable; tests: tests/remoteplay/DedupCadenceTests.inc.
#include <cstdint>

namespace veyra::engine {

struct PushWidePair {
    // A pair from a to b (content, 100 ns) is wide when duplicate removal named a regular period for b (regular > 0) and the
    // pair spans at least 1.4 of them.
    static bool wide(std::int64_t a, std::int64_t b, std::int64_t regular) {
        return regular > 0 && b > a && (b - a) * 10 >= regular * 14 && b - a <= 10000000;
    }
    // Where a generated frame at content pts (a < pts < b) of a wide pair is presented: the same share of one regular period
    // before b. Other times are returned as they are.
    static std::int64_t retimed(std::int64_t pts, std::int64_t a, std::int64_t b, std::int64_t regular) {
        if (!wide(a, b, regular) || pts <= a || pts >= b) return pts;
        const double share = double(b - pts) / double(b - a);
        return b - static_cast<std::int64_t>(share * double(regular) + 0.5);
    }
};

}  // namespace veyra::engine
