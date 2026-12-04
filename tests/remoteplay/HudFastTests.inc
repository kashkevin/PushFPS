// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-hud": the pure parts beside the fast path - HUD Guard's switch state (pipeline/PushHudSwitches.h) and the
// evidence crops' rules (pipeline/PushEvidenceRules.h): where the crops lie, when a group may start, the motion
// measures the worker decides with, the file's header.
#include "veyra/engine/LivePairLatency.h"
#include "veyra/pipeline/PushEvidenceRules.h"
#include "veyra/pipeline/PushHudGuard.h"
#include "veyra/pipeline/PushHudSwitches.h"
#include <cstring>
#include <string_view>
#include <vector>

TEST(hud_switch_defaults) {
    using namespace veyra::pipeline;
    // The defaults: the guard on, the soft-edge rule on (stream "s14-xhair": the owner's choice after Package 18), the
    // evidence crops on but only once the engine has said that a capture card or a console stream plays (review 1 SHOULD 3
    // c: never a piece of a captured screen, a window or a file).
    PushHudSwitches fresh;
    CHECK(fresh.guard.load() && fresh.mark.load() && fresh.evidence.load() && !fresh.evidenceSource.load());
}

TEST(evidence_crops_lie_at_the_centre_and_at_a_quarter_of_the_width) {
    using namespace veyra::pipeline;
    const auto c = pushEvidenceRect(0, 3840, 2160), s = pushEvidenceRect(1, 3840, 2160);
    CHECK(c.w == 192 && c.h == 192 && c.x == 1920 - 96 && c.y == 1080 - 96);
    CHECK(s.w == 384 && s.h == 384 && s.x == 960 - 192 && s.y == 1080 - 192);   // Package 19 (stream "s14-present" B3): 384 px
    // A picture smaller than a crop: the whole picture, never outside it.
    const auto small1 = pushEvidenceRect(1, 160, 112), small0 = pushEvidenceRect(0, 160, 112);
    CHECK(small1.x == 0 && small1.y == 0 && small1.w == 160 && small1.h == 112 && small0.w == 160 && small0.h == 112);
    for (const unsigned w : {200u, 320u, 1920u, 2560u})
        for (unsigned crop = 0; crop < 2; ++crop) {
            const auto r = pushEvidenceRect(crop, w, w * 9 / 16);
            CHECK(r.x + r.w <= w && r.y + r.h <= w * 9 / 16 && r.w > 0 && r.h > 0);
        }
}

TEST(evidence_group_starts_only_while_generating_every_2s_and_20s_after_a_saved_one) {
    using namespace veyra::pipeline;
    CHECK(pushEvidenceDue(true, true, false, 5000, 0, 0));
    CHECK(!pushEvidenceDue(false, true, false, 5000, 0, 0));    // the preference off
    CHECK(!pushEvidenceDue(true, false, false, 5000, 0, 0));    // no generated frames
    CHECK(!pushEvidenceDue(true, true, true, 5000, 0, 0));      // one in flight
    CHECK(!pushEvidenceDue(true, true, false, 5000, 3500, 0) && pushEvidenceDue(true, true, false, 5500, 3500, 0));
    CHECK(!pushEvidenceDue(true, true, false, 20000, 3500, 3500) && pushEvidenceDue(true, true, false, 23500, 3500, 3500));
}

TEST(evidence_motion_measures_and_header) {
    using namespace veyra::pipeline;
    const std::uint32_t W = 256, H = 200;
    std::vector<std::uint32_t> a(std::size_t(W) * H), b(a.size());
    const auto tex = [](int x, int y) {
        unsigned h = unsigned(x / 3) * 374761393u + unsigned(y / 3) * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return (h >> 22) & 1023u;
    };
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x) {
            const unsigned va = tex(int(x) + 1000, int(y) + 1000), vb = tex(int(x) + 1000 - 24, int(y) + 1000 + 8);
            a[std::size_t(y) * W + x] = va | (va << 10) | (va << 20);
            b[std::size_t(y) * W + x] = vb | (vb << 10) | (vb << 20);
        }
    // The content moved by (+24, -8): found, in steps of 4 px; a still pair is "not found" and its change is 0.
    const auto moved = pushEvidenceShift(a.data(), b.data(), W, H, true);
    CHECK(moved.found && moved.dx == 24 && moved.dy == -8 && moved.error < 0.1 * moved.errorStill);
    CHECK(pushEvidenceChange(a.data(), b.data(), a.size(), true) > 50.0);
    const auto still = pushEvidenceShift(a.data(), a.data(), W, H, true);
    CHECK(!still.found && still.dx == 0 && still.dy == 0);
    CHECK(pushEvidenceChange(a.data(), a.data(), a.size(), true) == 0.0);
    CHECK(pushEvidenceGrey(0x3fffffffu, true) == 1023u && pushEvidenceGrey(0x00ffffffu, false) == 1023u && pushEvidenceGrey(0u, true) == 0u);
    // The header: magic, 12 values, 2 crops, 2 values per picture.
    PushEvidenceHeader h;
    h.format = 24; h.width = 3840; h.height = 2160; h.multiplier = 3; h.flags = 7; h.dx = -40; h.dy = 0;
    h.crops = {pushEvidenceRect(0, 3840, 2160), pushEvidenceRect(1, 3840, 2160)};
    h.images = {{0, 0}, {1, 0}, {2, 0}, {3, 0}, {17, 333}, {18, 667}};
    const auto bytes = pushEvidenceHeaderBytes(h);
    CHECK(bytes.size() == 8 + 4 * (12 + 8 + 12) && std::memcmp(bytes.data(), "SLEV1\0\0\0", 8) == 0);
    std::uint32_t v[12];
    std::memcpy(v, bytes.data() + 8, sizeof v);
    CHECK(v[0] == bytes.size() && v[1] == 24 && v[3] == 3840 && v[4] == 2160 && v[5] == 6 && v[6] == 2 && v[8] == 3 && v[9] == 7 && std::int32_t(v[10]) == -40);
    std::uint32_t last[2];
    std::memcpy(last, bytes.data() + bytes.size() - 8, sizeof last);
    CHECK(last[0] == 18 && last[1] == 667);
    // Stream "s14-xhair": the shift's source. A fresh header's shift is unknown; known with the refill's flags 16 and 128
    // it is the aim refill's checked d; known without them (files before that stream) the side crop's estimate.
    PushEvidenceHeader fresh;
    std::memcpy(v, pushEvidenceHeaderBytes(fresh).data() + 8, sizeof v);
    CHECK(std::int32_t(v[10]) == kPushEvidenceShiftUnknown && std::int32_t(v[11]) == kPushEvidenceShiftUnknown);
    CHECK(std::string(pushEvidenceShiftSource(1u | 2u | 4u | 16u | 128u, kPushEvidenceShiftUnknown)) == "none");
    CHECK(std::string(pushEvidenceShiftSource(1u | 2u | 4u | 16u | 128u, -48)) == "aim");
    CHECK(std::string(pushEvidenceShiftSource(1u | 2u | 4u | 16u, -48)) == "crop");
    CHECK(std::string(pushEvidenceShiftSource(7u, -40)) == "crop");
}

// Review 1 SHOULD 3 (b): the ring of evidence files goes on after the newest file an earlier session left.
TEST(evidence_ring_continues_after_the_newest_file_of_an_earlier_session) {
    using namespace veyra::pipeline;
    CHECK(pushEvidenceFileIndex("group-00.slev") == 0 && pushEvidenceFileIndex("group-07.slev") == 7 && pushEvidenceFileIndex("group-23.slev") == 23);
    CHECK(pushEvidenceFileIndex("group-24.slev") == -1 && pushEvidenceFileIndex("group-7.slev") == -1 && pushEvidenceFileIndex("group-0a.slev") == -1);
    CHECK(pushEvidenceFileIndex("group-07.png") == -1 && pushEvidenceFileIndex("xgroup-07.slev") == -1 && pushEvidenceFileIndex("") == -1);
    CHECK(pushEvidenceNextIndex(-1) == 0 && pushEvidenceNextIndex(0) == 1 && pushEvidenceNextIndex(7) == 8 && pushEvidenceNextIndex(23) == 0);
    // Never more than the ring's files, whatever the folder held.
    for (int newest = -1; newest < int(kPushEvidenceRing); ++newest) CHECK(pushEvidenceNextIndex(newest) < kPushEvidenceRing);
}

// The owner, 30 Nov: HUD Guard's cost must not grow without bound with the protected area. The pre-clean's budget of
// cleaned pixels and the centre square kept beyond it (pipeline/PushHudGuard.h; the shaders PushHudArgs / PushHudList
// decide the same).
TEST(hud_guard_clean_budget_restricts_to_the_centre_with_hysteresis) {
    using namespace veyra::pipeline;
    const std::uint32_t budget = kPushHudGuardCleanBudget;
    CHECK(!pushHudGuardRestricted(false, budget, budget));              // at the budget: everything is visited
    CHECK(pushHudGuardRestricted(false, budget + 1, budget));           // above it: the centre only, in the SAME plan
    CHECK(pushHudGuardRestricted(true, budget, budget) && pushHudGuardRestricted(true, budget * 3 / 4, budget));   // stays until clearly below
    CHECK(!pushHudGuardRestricted(true, budget * 3 / 4 - 1, budget));
    CHECK(!pushHudGuardRestricted(false, 0, budget) && !pushHudGuardRestricted(true, 0, budget));
    // 3840x2160: 240 x 135 tiles; the centre square holds 40 x 41 of them (the height is odd), around the picture's middle.
    std::uint32_t inside = 0;
    for (std::uint32_t ty = 0; ty < 135; ++ty)
        for (std::uint32_t tx = 0; tx < 240; ++tx) inside += pushHudGuardCentreTile(tx, ty, 240, 135, kPushHudGuardCentreTiles) ? 1u : 0u;
    CHECK(inside == 40 * 41);
    CHECK(pushHudGuardCentreTile(120, 67, 240, 135, kPushHudGuardCentreTiles) && pushHudGuardCentreTile(119, 67, 240, 135, kPushHudGuardCentreTiles));
    CHECK(pushHudGuardCentreTile(100, 67, 240, 135, kPushHudGuardCentreTiles) && !pushHudGuardCentreTile(99, 67, 240, 135, kPushHudGuardCentreTiles));
    CHECK(pushHudGuardCentreTile(139, 67, 240, 135, kPushHudGuardCentreTiles) && !pushHudGuardCentreTile(140, 67, 240, 135, kPushHudGuardCentreTiles));
    CHECK(!pushHudGuardCentreTile(0, 0, 240, 135, kPushHudGuardCentreTiles) && !pushHudGuardCentreTile(120, 0, 240, 135, kPushHudGuardCentreTiles));
    // A small picture lies inside the square as a whole.
    CHECK(pushHudGuardCentreTile(0, 0, 10, 7, kPushHudGuardCentreTiles) && pushHudGuardCentreTile(9, 6, 10, 7, kPushHudGuardCentreTiles));
    // The centre square holds the mark window of the soft-edge rule (256 px) and the aim window, with room to spare.
    CHECK(kPushHudGuardCentreTiles * kPushHudGuardTile >= PushHudGuardParams{}.markWindow + 2 * kPushHudGuardTile);
    // The value: a safety ceiling above anything the owner's Package 17 session held (cleanPx at most 417 208 in 1 673
    // lines), and the restriction ends above that maximum too (so a session like his never enters it and would leave it).
    CHECK(417208u < budget * 3 / 4 && budget < 3840u * 2160u / 10u);
}

// Review 1 SHOULD 1: the lock's and the guard's sparse composes are not flat: their tiles can jump in one real frame
// (every still pixel crosses the lock's threshold about 0.9 s after the camera stops; a plan becomes restricted or
// free). What a step of X ms in the first generated frame's readiness costs, by the pure schedule rule that places it
// (LivePairLatency: the 95th percentile of the last second + 0.5 ms; 30 pairs a second, 3X). MODEL: readiness without
// noise, and without LiveDeadlineMargin's extra (0.25 ms at start, up to 1 ms), which only adds slack.
//   a step of at most the 0.5 ms margin: no first frame is late;
//   a larger step: the first TWO pairs are late (the percentile needs two samples), then none;
//   the step back down gives the time back about a second later (the high samples age out), in 0.5 ms steps.
TEST(hud_cost_step_against_the_schedules_phase_two_late_pairs_at_most) {
    using veyra::engine::LivePairLatency;
    constexpr std::int64_t kInterval = 333333, kLegacy = 400000, kBase = 90000;   // 100 ns: 33.3 ms pairs, 9.0 ms readiness
    const auto run = [&](std::int64_t step100ns, int& lateUp, int& lateDown, int& pairsUntilBack) {
        LivePairLatency phase;
        lateUp = lateDown = 0; pairsUntilBack = -1;
        std::int64_t now = 0, settled = 0;
        for (int i = 0; i < 300; ++i, now += kInterval) {
            const bool high = i >= 100 && i < 200;
            const std::int64_t ready = kBase + (high ? step100ns : 0);
            const std::int64_t selected = phase.select(now, kLegacy, kInterval, 3, 0);   // chosen before this pair is known
            if (i == 99) settled = selected;
            if (i >= 100 && i < 200 && ready > selected) ++lateUp;
            if (i >= 200 && ready > selected) ++lateDown;
            if (i >= 200 && pairsUntilBack < 0 && selected == settled) pairsUntilBack = i - 200;
            phase.observe(now, ready);
        }
        return settled;
    };
    int up = 0, down = 0, back = 0;
    CHECK(run(0, up, down, back) == kBase + LivePairLatency::kMargin100ns && up == 0 && down == 0);
    run(4000, up, down, back);  CHECK(up == 0 && down == 0);                  // 0.4 ms: inside the margin
    run(5000, up, down, back);  CHECK(up == 0 && down == 0);                  // 0.5 ms: exactly the margin
    run(6000, up, down, back);  CHECK(up == 2 && down == 0);                  // 0.6 ms: two late pairs, then the phase holds it
    run(20000, up, down, back); CHECK(up == 2 && down == 0);                  // 2 ms (a whole-picture compose appearing at once): still two
    CHECK(back > 28 && back <= 40);                                           // and the delay it added is given back about a second after it ends
}
