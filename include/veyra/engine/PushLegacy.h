// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// Package 14's rollback switches (review of Package 14, 24 Nov 2026). Every change that is ON by default in Package 14
// can be undone with one line in slipstream.ini (the file accepts the VEYRA_TEST_RP_LEGACY_* family, written as "1"), or
// all of them with ONE line:
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE13 = 1          every part below as Package 13 (the inert switches stay inert)
//   VEYRA_TEST_RP_LEGACY_ROBUST_ADMIT = 1       capture-card admission: the budget's P95 rule alone
//   VEYRA_TEST_RP_LEGACY_GRID_EARLY = 1         a skipped pair's real frame at the full phase
//   VEYRA_TEST_RP_LEGACY_DEDUP_CADENCE = 1      ContentDedup's old cadence fit
//   VEYRA_TEST_RP_LEGACY_GPU_REAL_WAITS = 1     a real frame's presentation waits for the whole pair's lists
//   VEYRA_TEST_RP_LEGACY_UPLOAD_RELEASE = 1     the capture upload buffer is released after the pair's last list
//   VEYRA_TEST_RP_LEGACY_NR_HOLD = 1            the neural layer's saved state is kept as it is (no hold marker)
//
// Since Package 14 (stream "present", 24 Nov 2026), restored together by ONE line:
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE14 = 1          every part below as Package 14 (PACKAGE13 = 1 restores these too)
//   VEYRA_TEST_RP_LEGACY_VIDEO_OVERLAY = 1      the delay badge and the statistics overlay are cut out of the video
//                                               window again (a complex window region) instead of drawn in the picture
//   VEYRA_TEST_RP_LEGACY_REFLEX_SLEEP = 1       NVIDIA low latency's per-frame Sleep on a capture card with frame
//                                               generation is not watched for sleeping past the sample's arrival
//
// Since Package 15 (stream "s10-display", 24 Nov 2026), restored together by ONE line (PACKAGE14 = 1 and PACKAGE13 = 1
// restore these too; later streams of the same package append their parts after these, before Count, and are covered):
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE15 = 1          every part below as Package 15
//   VEYRA_TEST_RP_LEGACY_DISPLAY_UI = 1         no "to screen" line in the delay badge's tooltip and the quick setup
//   VEYRA_TEST_RP_LEGACY_GSYNC_RESTART = 1      no "restart PushFPS to finish" G-SYNC row (and no pending flag)
//   VEYRA_TEST_RP_LEGACY_STALL_WITNESS = 1      no capture-stall witness (stream "s10-stall": no sampler threads, no
//                                               [stall-witness] / [capture-stall-cause] lines, no cycle counts in the callback)
//   VEYRA_TEST_RP_LEGACY_LOWDELAY_SCHEDULE = 1  "Lower delay" with the row ON runs Package 15's schedule: the strict rule
//                                               (any interruption leaves), no capture-stall ride or engine-stall handling,
//                                               no stop for the playback after three sustained exits, the grid exit at a
//                                               fixed 98 % (when interpolation's own median is at 98 % or better), no
//                                               entry guard for a motion source too slow at its self-check. The motion
//                                               source is NOT rolled back (Package 15's strict GPU DIS removed the device)
//   VEYRA_TEST_RP_LEGACY_LOWDELAY_MIGRATE = 1   no one-time switch-off of a saved "Lower delay" on (pushLowDelayMigrate)
//
// Since Package 17 (streams "s12-hud" and "s12-pace", 25 Nov 2026), restored together by ONE line (every earlier master restores these too):
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE16 = 1          every part below as Package 16
//   VEYRA_TEST_RP_LEGACY_HUD_GUARD = 1          Live HUD Lock without HUD Guard (no crosshair pre-clean, no compose of
//                                               protected pixels from the real frames: Package 16's lock alone)
//   VEYRA_TEST_RP_LEGACY_HUD_GUARD_CLEAN = 1    HUD Guard composes but does not pre-clean the generator's input (O1 only)
//   VEYRA_TEST_RP_LEGACY_HUD_PRIVATE_COPIES = 1 Live HUD Lock / HUD Guard read the real frames themselves (Package 16), no
//                                               private copies; D3D12 debug-layer id=1047 returns (D3D12_1047.md)
//   VEYRA_TEST_RP_LEGACY_FRAME_PROBE = 1        no frame probe (no thumbnail list after each Present, no [frame-probe] line)
//   VEYRA_TEST_RP_LEGACY_PRESENT_DOWNSCALE = 1  the present blit shrinks a larger picture with one bilinear tap (Package 16)
//                                               instead of the area filter in linear light
//   VEYRA_TEST_RP_LEGACY_DEDUP_ADMISSION = 1    with duplicate removal, FG admission judges a pair against the callback, not
//                                               the content anchor its deadlines count from (PushAdmissionAnchor.h)
//   VEYRA_TEST_RP_LEGACY_STATS_READINGS = 1     no extra frame-statistics reading between Presents (one per Present, as
//                                               Package 16; [cadence]'s even-share range is then wide). The reading is on by
//                                               default; VEYRA_EXP_RP_STATS_READINGS = 0 also turns it off
//
// Since Package 18 (stream "s13-lat", 30 Nov 2026; stream "s13-hud" adds its parts under the SAME master), restored together
// by ONE line (every earlier master restores these too):
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE17 = 1          every part below as Package 17
//   VEYRA_TEST_RP_LEGACY_BASE_COPY = 1          with a source-size pass (anti-aliasing) and no upscaler, its result is copied
//                                               1:1 into a separate work texture again (one 3840x2160 pass per real frame)
//                                               instead of being read where it is
//   VEYRA_TEST_RP_LEGACY_WORK_FLOW = 1          the enhancement's motion is adapted to the full picture size on every real
//                                               frame even when nothing reads that field (Package 17)
//   VEYRA_TEST_RP_LEGACY_SMOOTH_MODEL = 1       Smoothness Mode's model as Package 17: a level's generation cost is kept for ever
//                                               while another level runs, and a capture stall's rejected pairs and slow GPU
//                                               spans count as trouble for the multiplier
//   VEYRA_TEST_RP_LEGACY_STAGE_COST = 1         no [base-cost] / [enhance-cost] lines and none of their extra GPU timestamps
// Not restored by any of these, and harmless (review 1 S9): the one [base-path] line per graph build, the extra fields of
// the [slipstream-smooth] change line, and the longer list of GPU timestamp stages (unused ones cost nothing).
//
//   VEYRA_TEST_RP_LEGACY_HUD_FAST = 1           Live HUD Lock and HUD Guard in Package 17's order: learning and the whole-picture
//                                               pre-clean in front of the generated frames, three whole-picture passes per
//                                               generated frame (pipeline/PushHudFastPass.h says what the fast path does instead)
//
// Since Package 19 (streams "s14-xhair" and "s14-present", 2-3 Dec 2026), restored together by ONE line (every earlier
// master restores these too):
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE18 = 1          every part below as Package 18
//   VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT = 1   "Soft-edged crosshair" (preference pushHudGuardMark) is off while the
//                                               preference is unset, as in Package 18 (Package 19: on)
//   VEYRA_TEST_RP_LEGACY_HUD_REFILL = 1         no aim refill (pipeline/PushHudAimPass.h): what HUD Guard rebuilds in the aim
//                                               window keeps its own fill, as in Package 18. Since re-check 1 (N1) the
//                                               refill is off by default anyway and created only with the test line
//                                               VEYRA_TEST_RP_HUD_REFILL=1; this line (or PACKAGE18) keeps it off even then
//   VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD = 1      no hold on a composed fixed refresh (PushFPS not in front): every frame
//                                               presented at its deadline with sync interval 1, as Package 18
//                                               (engine/PushComposedHold.h says what the hold does instead)
//   VEYRA_TEST_RP_LEGACY_DEADLINE_MARGIN = 1    a capture-card pair's extra deadline margin stays capped at 1 ms (Package 19's
//                                               default too) even when the test line VEYRA_TEST_RP_DEADLINE_MARGIN_15 = 1
//                                               asks for 1.5 ms (LiveDeadlineMargin)
//   VEYRA_TEST_RP_LEGACY_STALL_CLOCK = 1        a capture stall's pairs move the presentation line and teach the phase
//                                               learners again (Package 18; VEYRA_EXP_RP_STALL_CLOCK = 1 still turns the
//                                               stall clock on, as it did in Packages 16-18)
//   VEYRA_TEST_RP_LEGACY_SCENE_FLASH = 1        every cut-like change is a scene cut again, the end of a flash included
//                                               (core/SceneFlash.h; the CPU analyser and the GPU pair test)
//
// Since Package 20 (performance round, 3-4 Dec 2026), restored together by ONE line (every earlier master restores these
// too):
//
//   VEYRA_TEST_RP_LEGACY_PACKAGE19 = 1          every part below as Package 19
//   VEYRA_TEST_RP_LEGACY_DETAIL_WORDS = 1       Detail restore makes a real frame's two words per pixel with a second
//                                               whole-picture blur, in the list of the pair's first generated frame that
//                                               takes detail from B (Package 19), instead of from the blur that makes its
//                                               16-bit plane in the pair's preparation (pipeline/PushDetailPass.h; the same
//                                               words either way)
//   VEYRA_TEST_RP_LEGACY_DETAIL_CREATE = 1      Detail restore's passes and buffers are made on the engine thread when they
//                                               are first needed, in the middle of a pair, and the aligned frame's buffers at
//                                               the first pair Turn assist aligns (Package 19), instead of beside the engine
//                                               (EnhanceGraph::ensureDetail)
//   VEYRA_TEST_RP_LEGACY_TURN_DECIDE = 1        Turn assist's estimate makes its decision on one GPU thread (Package 19)
//                                               instead of the 64 threads of its group (shaders/PushTurnEstimate.hlsl; the
//                                               same header words either way)
//   VEYRA_TEST_RP_LEGACY_FEATURE_BUDGET = 1     Detail restore and Turn assist run on every pair they can (Package 19)
//                                               instead of sitting a pair out while the pairs would not keep their
//                                               deadlines (pipeline/PushFeatureBudget.h)
//   VEYRA_TEST_RP_LEGACY_TURN_LIVE = 1          switching Turn assist rebuilds the graph (Package 19) instead of being
//                                               read per pair like Detail restore (EnhanceGraph::setTurnAssist)
//   VEYRA_TEST_RP_LEGACY_DETAIL_FUSE = 1        Detail restore's field in six dispatches (Package 19) instead of three
//                                               (PushDetailPass::fuseField; every vector the same)
//   VEYRA_TEST_RP_LEGACY_DETAIL_AHEAD = 1       after a Turn assist pair the next pair makes its A's Detail restore layer
//                                               in front of its first generated frame (Package 19) instead of a list
//                                               after the pair (PushDetailPass::prepareAhead; every word the same)
//   VEYRA_TEST_RP_LEGACY_DEDUP_REPEAT = 1       with duplicate removal on a capture card, the picture after the game's own
//                                               repeat is dated a whole sample early again and the content clock stays there
//                                               (Package 19) instead of keeping the game's frame grid (ContentDedup::setLegacyRepeat)
//   VEYRA_TEST_RP_LEGACY_SMOOTH_TROUBLE = 1     Smoothness Mode steps back up 10 s after a step down (Package 19; now 60 s) and
//                                               counts pairs rejected with their deadline already past as GPU trouble
//                                               (PushSmoothHook.h, EngineController.cpp)
//   VEYRA_TEST_RP_LEGACY_LATE_SPREAD = 1        a pair's later generated frames keep their deadlines when its first one went
//                                               out late (Package 19) instead of moving by a share of that lateness on a refresh
//                                               that follows the frames (engine/PushLateSpread.h; stream "s15-time")
//   VEYRA_TEST_RP_LEGACY_RIDE_THROUGH = 1       under Vsync a real frame waits for display capacity however long Windows
//                                               retires nothing (Package 19) instead of giving way, after 20 ms or more, to a
//                                               ready pair behind it (engine/PushRideThrough.h; stream "s15-time")
//   VEYRA_TEST_RP_LEGACY_WIDE_PAIR = 1          a pair across a frame the game skipped keeps its generated frames on their content
//                                               times and is judged by them, its rejection counted as Smoothness trouble, instead
//                                               of going out on a one-period pair's slots (engine/PushWidePair.h; stream "s15-time")
//
// Each value is exactly "1" (anything else, "0" included, restores nothing). The earlier names keep working from the
// environment as aliases: VEYRA_TEST_RP_FG_SCHED_LEGACY=<parts> (robustAdmit, gridEarly), VEYRA_TEST_RP_DEDUP_LEGACY_CADENCE,
// VEYRA_TEST_GPU_REAL_WAITS_GROUP, VEYRA_TEST_UPLOAD_LATE_RELEASE, VEYRA_TEST_NR_KEEP_SAVED_ON (each "1"; the
// FG_SCHED one keeps its part list). Portable: the caller passes how to read a variable (PushLegacyEnv.h on Windows).
#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace veyra::engine {

// Parts are appended in package order (a later package's parts after an earlier one's, always before Count).
enum class PushLegacyPart : unsigned {
    RobustAdmit, GridEarly, DedupCadence, GpuRealWaits, UploadRelease, NrHold, VideoOverlay, ReflexSleep,
    // Package 16 (after Package 15): restored by PACKAGE15 = 1 and by the earlier masters.
    DisplayUi, GsyncRestart, StallWitness,
    LowDelaySchedule16, LowDelayMigrate16,   // stream "s10-lowdelay2" (row-ON schedule; the one-time preference reset)
    // Package 17 (after Package 16): restored by PACKAGE16 = 1 and by the earlier masters.
    HudGuard17, HudGuardClean17, HudPrivateCopies17,   // stream "s12-hud" (D3D12_1047.md: the lock's private copies)
    FrameProbe17, PresentDownscale17, DedupAdmission17, StatsReadings17,   // stream "s12-pace"
    // Package 18 (after Package 17): restored by PACKAGE17 = 1 and by the earlier masters.
    HudFast18,   // stream "s13-hud": Live HUD Lock / HUD Guard learn after the generated frames, sparse passes (PushHudFastPass.h)
    BaseCopy18, WorkFlow18, SmoothModel18, StageCost18,   // stream "s13-lat"
    // Package 19 (after Package 18): restored by PACKAGE18 = 1 and by the earlier masters.
    HudMarkDefault19, HudRefill19,   // stream "s14-xhair": the soft-edge rule on by default; the aim refill (PushHudAimPass.h)
    ComposedHold19, DeadlineMargin19, StallClock19, SceneFlash19,   // stream "s14-present"
    // Package 20 (after Package 19): restored by PACKAGE19 = 1 and by the earlier masters.
    DetailWords20, DetailCreate20,   // stream "gpu": Detail restore's layer from one blur; its passes made beside the engine
    TurnDecide20,                    // stream "gpu": Turn assist's decision on 64 threads
    FeatureBudget20,                 // stream "gpu" round 2: Detail restore and Turn assist within the pairs' deadlines
    TurnLive20,                      // stream "gpu" round 2: Turn assist switched live (no graph rebuild)
    DetailFuse20,                    // stream "gpu" round 2: Detail restore's field in three dispatches
    DetailAhead20,                   // stream "gpu" round 2: the next pair's A layer made after a Turn assist pair
    LateSpread20,                    // stream "s15-time": a late first generated frame spread over its pair (PushLateSpread.h)
    DedupRepeat20,                   // stream "s15-time": a picture after a game repeat keeps the game's frame grid (ContentDedup.h)
    SmoothTrouble20,                 // stream "s15-time": Smoothness Mode's minute of hold; past-deadline rejections not trouble
    RideThrough20,                   // stream "s15-time": a real frame without display capacity gives way (PushRideThrough.h)
    WidePair20,                      // stream "s15-time": a pair across a skipped game frame on a one-period pair's slots (PushWidePair.h)
    Count
};
// The first part that Package 14 did not have: PACKAGE14 = 1 restores this one and every later one.
inline constexpr PushLegacyPart kPushLegacyFirstAfter14 = PushLegacyPart::VideoOverlay;
// The first part that Package 15 did not have: PACKAGE15 = 1 restores this one and every later one.
inline constexpr PushLegacyPart kPushLegacyFirstAfter15 = PushLegacyPart::DisplayUi;
// The first part that Package 16 did not have: PACKAGE16 = 1 restores this one and every later one.
inline constexpr PushLegacyPart kPushLegacyFirstAfter16 = PushLegacyPart::HudGuard17;
// The first part that Package 17 did not have: PACKAGE17 = 1 restores this one and every later one.
inline constexpr PushLegacyPart kPushLegacyFirstAfter17 = PushLegacyPart::HudFast18;
// The first part that Package 18 did not have: PACKAGE18 = 1 restores this one and every later one. Written as "the part
// after StageCost18" so that it stays right whichever Package 19 stream's parts come first after a merge.
inline constexpr PushLegacyPart kPushLegacyFirstAfter18 = static_cast<PushLegacyPart>(static_cast<unsigned>(PushLegacyPart::StageCost18) + 1u);
// The first part that Package 19 did not have: PACKAGE19 = 1 restores this one and every later one (written as "the part
// after SceneFlash19", as above, so that it stays right whichever Package 20 stream's parts come first after a merge).
inline constexpr PushLegacyPart kPushLegacyFirstAfter19 = static_cast<PushLegacyPart>(static_cast<unsigned>(PushLegacyPart::SceneFlash19) + 1u);
struct PushLegacyName {
    std::string_view part, name, alias;
};
inline constexpr std::string_view kPushLegacyMaster = "VEYRA_TEST_RP_LEGACY_PACKAGE13";
inline constexpr std::string_view kPushLegacyMaster14 = "VEYRA_TEST_RP_LEGACY_PACKAGE14";
inline constexpr std::string_view kPushLegacyMaster15 = "VEYRA_TEST_RP_LEGACY_PACKAGE15";
inline constexpr std::string_view kPushLegacyMaster16 = "VEYRA_TEST_RP_LEGACY_PACKAGE16";
inline constexpr std::string_view kPushLegacyMaster17 = "VEYRA_TEST_RP_LEGACY_PACKAGE17";
inline constexpr std::string_view kPushLegacyMaster18 = "VEYRA_TEST_RP_LEGACY_PACKAGE18";
inline constexpr std::string_view kPushLegacyMaster19 = "VEYRA_TEST_RP_LEGACY_PACKAGE19";
inline constexpr std::array<PushLegacyName, static_cast<std::size_t>(PushLegacyPart::Count)> kPushLegacyNames{{
    {"robustAdmit", "VEYRA_TEST_RP_LEGACY_ROBUST_ADMIT", ""},
    {"gridEarly", "VEYRA_TEST_RP_LEGACY_GRID_EARLY", ""},
    {"dedupCadence", "VEYRA_TEST_RP_LEGACY_DEDUP_CADENCE", "VEYRA_TEST_RP_DEDUP_LEGACY_CADENCE"},
    {"gpuRealWaits", "VEYRA_TEST_RP_LEGACY_GPU_REAL_WAITS", "VEYRA_TEST_GPU_REAL_WAITS_GROUP"},
    {"uploadRelease", "VEYRA_TEST_RP_LEGACY_UPLOAD_RELEASE", "VEYRA_TEST_UPLOAD_LATE_RELEASE"},
    {"nrHold", "VEYRA_TEST_RP_LEGACY_NR_HOLD", "VEYRA_TEST_NR_KEEP_SAVED_ON"},
    {"videoOverlay", "VEYRA_TEST_RP_LEGACY_VIDEO_OVERLAY", ""},
    {"reflexSleep", "VEYRA_TEST_RP_LEGACY_REFLEX_SLEEP", ""},
    {"displayUi", "VEYRA_TEST_RP_LEGACY_DISPLAY_UI", ""},
    {"gsyncRestart", "VEYRA_TEST_RP_LEGACY_GSYNC_RESTART", ""},
    {"stallWitness", "VEYRA_TEST_RP_LEGACY_STALL_WITNESS", ""},
    {"lowDelaySchedule", "VEYRA_TEST_RP_LEGACY_LOWDELAY_SCHEDULE", ""},
    {"lowDelayMigrate", "VEYRA_TEST_RP_LEGACY_LOWDELAY_MIGRATE", ""},
    {"hudGuard", "VEYRA_TEST_RP_LEGACY_HUD_GUARD", ""},
    {"hudGuardClean", "VEYRA_TEST_RP_LEGACY_HUD_GUARD_CLEAN", ""},
    {"hudPrivateCopies", "VEYRA_TEST_RP_LEGACY_HUD_PRIVATE_COPIES", ""},
    {"frameProbe", "VEYRA_TEST_RP_LEGACY_FRAME_PROBE", ""},
    {"presentDownscale", "VEYRA_TEST_RP_LEGACY_PRESENT_DOWNSCALE", ""},
    {"dedupAdmission", "VEYRA_TEST_RP_LEGACY_DEDUP_ADMISSION", ""},
    {"statsReadings", "VEYRA_TEST_RP_LEGACY_STATS_READINGS", ""},
    {"hudFast", "VEYRA_TEST_RP_LEGACY_HUD_FAST", ""},
    {"baseCopy", "VEYRA_TEST_RP_LEGACY_BASE_COPY", ""},
    {"workFlow", "VEYRA_TEST_RP_LEGACY_WORK_FLOW", ""},
    {"smoothModel", "VEYRA_TEST_RP_LEGACY_SMOOTH_MODEL", ""},
    {"stageCost", "VEYRA_TEST_RP_LEGACY_STAGE_COST", ""},
    {"hudMarkDefault", "VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT", ""},
    {"hudRefill", "VEYRA_TEST_RP_LEGACY_HUD_REFILL", ""},
    {"composedHold", "VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD", ""},
    {"deadlineMargin", "VEYRA_TEST_RP_LEGACY_DEADLINE_MARGIN", ""},
    {"stallClock", "VEYRA_TEST_RP_LEGACY_STALL_CLOCK", ""},
    {"sceneFlash", "VEYRA_TEST_RP_LEGACY_SCENE_FLASH", ""},
    {"detailWords", "VEYRA_TEST_RP_LEGACY_DETAIL_WORDS", ""},
    {"detailCreate", "VEYRA_TEST_RP_LEGACY_DETAIL_CREATE", ""},
    {"turnDecide", "VEYRA_TEST_RP_LEGACY_TURN_DECIDE", ""},
    {"featureBudget", "VEYRA_TEST_RP_LEGACY_FEATURE_BUDGET", ""},
    {"turnLive", "VEYRA_TEST_RP_LEGACY_TURN_LIVE", ""},
    {"detailFuse", "VEYRA_TEST_RP_LEGACY_DETAIL_FUSE", ""},
    {"detailAhead", "VEYRA_TEST_RP_LEGACY_DETAIL_AHEAD", ""},
    {"lateSpread", "VEYRA_TEST_RP_LEGACY_LATE_SPREAD", ""},
    {"dedupRepeat", "VEYRA_TEST_RP_LEGACY_DEDUP_REPEAT", ""},
    {"smoothTrouble", "VEYRA_TEST_RP_LEGACY_SMOOTH_TROUBLE", ""},
    {"rideThrough", "VEYRA_TEST_RP_LEGACY_RIDE_THROUGH", ""},
    {"widePair", "VEYRA_TEST_RP_LEGACY_WIDE_PAIR", ""},
}};
// Reads one variable: its value, or nothing when it is not set.
using PushEnvLookup = std::function<std::optional<std::string>(std::string_view)>;

namespace push_legacy_detail {
inline bool one(const PushEnvLookup& env, std::string_view name) {
    if (name.empty()) return false;
    const auto v = env(name);
    return v && *v == "1";
}
// VEYRA_TEST_RP_FG_SCHED_LEGACY=<all | comma list>: does it name this part?
inline bool listed(const PushEnvLookup& env, std::string_view part) {
    const auto v = env("VEYRA_TEST_RP_FG_SCHED_LEGACY");
    if (!v || v->empty()) return false;
    if (*v == "all") return true;
    std::size_t start = 0;
    while (start <= v->size()) {
        const std::size_t comma = v->find(',', start);
        const std::string_view item = std::string_view(*v).substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (item == part) return true;
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return false;
}
}  // namespace push_legacy_detail

inline bool pushLegacyMaster(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster); }
inline bool pushLegacyMaster14(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster14); }
inline bool pushLegacyMaster15(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster15); }
inline bool pushLegacyMaster16(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster16); }
inline bool pushLegacyMaster17(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster17); }
inline bool pushLegacyMaster18(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster18); }
inline bool pushLegacyMaster19(const PushEnvLookup& env) { return push_legacy_detail::one(env, kPushLegacyMaster19); }
// True when this part runs as before its change (Package 13 for the first six, Package 14 for the later ones).
inline bool pushLegacyRestored(PushLegacyPart part, const PushEnvLookup& env) {
    const auto& n = kPushLegacyNames[static_cast<std::size_t>(part)];
    if (pushLegacyMaster(env) || push_legacy_detail::one(env, n.name) || push_legacy_detail::one(env, n.alias)) return true;
    if (static_cast<unsigned>(part) >= static_cast<unsigned>(kPushLegacyFirstAfter14) && pushLegacyMaster14(env)) return true;
    if (static_cast<unsigned>(part) >= static_cast<unsigned>(kPushLegacyFirstAfter15) && pushLegacyMaster15(env)) return true;
    if (static_cast<unsigned>(part) >= static_cast<unsigned>(kPushLegacyFirstAfter16) && pushLegacyMaster16(env)) return true;
    if (static_cast<unsigned>(part) >= static_cast<unsigned>(kPushLegacyFirstAfter17) && pushLegacyMaster17(env)) return true;
    if (static_cast<unsigned>(part) >= static_cast<unsigned>(kPushLegacyFirstAfter18) && pushLegacyMaster18(env)) return true;
    if (static_cast<unsigned>(part) >= static_cast<unsigned>(kPushLegacyFirstAfter19) && pushLegacyMaster19(env)) return true;
    return (part == PushLegacyPart::RobustAdmit || part == PushLegacyPart::GridEarly) && push_legacy_detail::listed(env, n.part);
}
// For the start-up lines: "package13=0 package14=0 package15=0 package16=0 package17=0 package18=0 package19=0 restored=[robustAdmit gridEarly]"
// ("restored=[]" without any).
inline std::string pushLegacyDescribe(const PushEnvLookup& env) {
    std::string t = pushLegacyMaster(env) ? "package13=1" : "package13=0";
    t += pushLegacyMaster14(env) ? " package14=1" : " package14=0";
    t += pushLegacyMaster15(env) ? " package15=1" : " package15=0";
    t += pushLegacyMaster16(env) ? " package16=1" : " package16=0";
    t += pushLegacyMaster17(env) ? " package17=1" : " package17=0";
    t += pushLegacyMaster18(env) ? " package18=1" : " package18=0";
    t += pushLegacyMaster19(env) ? " package19=1 restored=[" : " package19=0 restored=[";
    bool first = true;
    for (unsigned i = 0; i < static_cast<unsigned>(PushLegacyPart::Count); ++i)
        if (pushLegacyRestored(static_cast<PushLegacyPart>(i), env)) {
            if (!first) t += ' ';
            t += kPushLegacyNames[i].part;
            first = false;
        }
    return t + ']';
}

}  // namespace veyra::engine
