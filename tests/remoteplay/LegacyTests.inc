// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 14's rollback switches (veyra/engine/PushLegacy.h): each alone, the master, the aliases, from the file.
#include "veyra/engine/PushLegacy.h"
#include "veyra/engine/PushFgSchedule.h"
#include "veyra/engine/SlipstreamSettings.h"
#include <map>
#include <string>

namespace legacy_tests {
using veyra::engine::PushLegacyPart;
inline veyra::engine::PushEnvLookup env(std::map<std::string, std::string> vars) {
    return [vars](std::string_view name) -> std::optional<std::string> {
        const auto it = vars.find(std::string(name));
        if (it == vars.end()) return std::nullopt;
        return it->second;
    };
}
inline std::uint64_t restoredMask(const veyra::engine::PushEnvLookup& e) {
    std::uint64_t m = 0;
    for (unsigned i = 0; i < static_cast<unsigned>(PushLegacyPart::Count); ++i)
        if (veyra::engine::pushLegacyRestored(static_cast<PushLegacyPart>(i), e)) m |= std::uint64_t(1) << i;
    return m;
}
// The environment a plain install has after slipstream.ini (what applySlipstreamSettingsFile would set).
inline veyra::engine::PushEnvLookup fromFile(std::string_view text) {
    std::map<std::string, std::string> vars;
    for (const auto& s : veyra::engine::splitSlipstreamForFile(veyra::engine::parseSlipstreamSettings(text)).apply) vars[s.name] = s.value;
    return env(vars);
}
}  // namespace legacy_tests

TEST(legacy_each_switch_alone_the_master_and_the_aliases) {
    using namespace legacy_tests;
    CHECK(restoredMask(env({})) == 0);
    for (unsigned i = 0; i < static_cast<unsigned>(PushLegacyPart::Count); ++i) {
        const auto& n = veyra::engine::kPushLegacyNames[i];
        CHECK(restoredMask(env({{std::string(n.name), "1"}})) == (std::uint64_t(1) << i));
        for (const char* not1 : {"0", "", "yes", "true", "2", "1 "}) CHECK(restoredMask(env({{std::string(n.name), not1}})) == 0);
        if (!n.alias.empty()) {
            CHECK(restoredMask(env({{std::string(n.alias), "1"}})) == (std::uint64_t(1) << i));
            CHECK(restoredMask(env({{std::string(n.alias), "0"}})) == 0);
        }
    }
    const std::uint64_t all = (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::Count)) - 1;
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}})) == all);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "0"}})) == 0);
    // The earlier part list keeps working for the two scheduling parts.
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_FG_SCHED_LEGACY", "gridEarly"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::GridEarly)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_FG_SCHED_LEGACY", "all"}})) == 3u);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}})) ==
          "package13=1 package14=0 package15=0 package16=0 package17=0 package18=0 package19=0 restored=[robustAdmit gridEarly dedupCadence gpuRealWaits uploadRelease nrHold videoOverlay reflexSleep displayUi gsyncRestart stallWitness lowDelaySchedule lowDelayMigrate hudGuard hudGuardClean hudPrivateCopies frameProbe presentDownscale dedupAdmission statsReadings hudFast baseCopy workFlow smoothModel stageCost hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]");
    CHECK(veyra::engine::pushLegacyDescribe(env({})) == "package13=0 package14=0 package15=0 package16=0 package17=0 package18=0 package19=0 restored=[]");
}

TEST(legacy_package14_master_restores_only_what_came_after_package14) {
    using namespace legacy_tests;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter14);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    const std::uint64_t after14 = ((std::uint64_t(1) << count) - 1) & ~((std::uint64_t(1) << first) - 1);
    // Package 14's own parts, and every part of a later package (PACKAGE14 = 1 means "as Package 14").
    CHECK((after14 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::VideoOverlay))) && (after14 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::ReflexSleep))));
    CHECK(!(after14 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::NrHold))));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE14", "1"}})) == after14);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE14", "0"}})) == 0);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE14 = 1\n")) == after14);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE14", "1"}})) ==
          "package13=0 package14=1 package15=0 package16=0 package17=0 package18=0 package19=0 restored=[videoOverlay reflexSleep displayUi gsyncRestart stallWitness lowDelaySchedule lowDelayMigrate hudGuard hudGuardClean hudPrivateCopies frameProbe presentDownscale dedupAdmission statsReadings hudFast baseCopy workFlow smoothModel stageCost hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]");
    // Package 13's master still restores everything, the parts after Package 14 included.
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}})) == (std::uint64_t(1) << count) - 1);
}

TEST(legacy_package15_master_restores_only_what_came_after_package15) {
    using namespace legacy_tests;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter15);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    const std::uint64_t after15 = ((std::uint64_t(1) << count) - 1) & ~((std::uint64_t(1) << first) - 1);
    CHECK(after15 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DisplayUi)));
    CHECK(after15 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::GsyncRestart)));
    CHECK(after15 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StallWitness)));   // stream "s10-stall"
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_STALL_WITNESS", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StallWitness)));
    CHECK(after15 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::LowDelaySchedule16)));   // stream "s10-lowdelay2"
    CHECK(after15 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::LowDelayMigrate16)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_LOWDELAY_SCHEDULE", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::LowDelaySchedule16)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_LOWDELAY_MIGRATE", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::LowDelayMigrate16)));
    CHECK(!(after15 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::ReflexSleep))));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE15", "1"}})) == after15);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE15", "0"}})) == 0);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE15 = 1\n")) == after15);
    // The earlier masters imply it.
    CHECK((restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE14", "1"}})) & after15) == after15);
    CHECK((restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}})) & after15) == after15);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE15", "1"}})).rfind("package13=0 package14=0 package15=1 package16=0 package17=0 package18=0 package19=0 restored=[displayUi gsyncRestart stallWitness lowDelaySchedule lowDelayMigrate hudGuard hudGuardClean hudPrivateCopies frameProbe presentDownscale dedupAdmission statsReadings hudFast baseCopy workFlow smoothModel stageCost hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]", 0) == 0);
}

TEST(legacy_package16_master_restores_only_what_came_after_package16) {
    using namespace legacy_tests;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter16);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    const std::uint64_t after16 = ((std::uint64_t(1) << count) - 1) & ~((std::uint64_t(1) << first) - 1);
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudGuard17)));   // stream "s12-hud"
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudGuardClean17)));
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudPrivateCopies17)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_HUD_PRIVATE_COPIES", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudPrivateCopies17)));
    CHECK(!(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::LowDelayMigrate16))));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_HUD_GUARD", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudGuard17)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_HUD_GUARD_CLEAN", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudGuardClean17)));
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::FrameProbe17)));   // stream "s12-pace"
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::PresentDownscale17)));
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DedupAdmission17)));
    CHECK(after16 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StatsReadings17)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DEDUP_ADMISSION", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DedupAdmission17)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_FRAME_PROBE", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::FrameProbe17)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PRESENT_DOWNSCALE", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::PresentDownscale17)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE16", "1"}})) == after16);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE16", "0"}})) == 0);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE16 = 1\n")) == after16);
    CHECK((restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE15", "1"}})) & after16) == after16);
    CHECK((restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}})) & after16) == after16);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE16", "1"}})) ==
          "package13=0 package14=0 package15=0 package16=1 package17=0 package18=0 package19=0 restored=[hudGuard hudGuardClean hudPrivateCopies frameProbe presentDownscale dedupAdmission statsReadings hudFast baseCopy workFlow smoothModel stageCost hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]");
}

TEST(legacy_package17_master_restores_the_s13_lat_parts) {
    using namespace legacy_tests;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter17);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    const std::uint64_t after17 = ((std::uint64_t(1) << count) - 1) & ~((std::uint64_t(1) << first) - 1);
    CHECK(after17 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::BaseCopy18)));   // stream "s13-lat"
    CHECK(after17 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::WorkFlow18)));
    CHECK(after17 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::SmoothModel18)));
    CHECK(after17 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StageCost18)));
    CHECK(!(after17 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StatsReadings17))));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_BASE_COPY", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::BaseCopy18)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_WORK_FLOW", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::WorkFlow18)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_SMOOTH_MODEL", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::SmoothModel18)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_STAGE_COST", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StageCost18)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE17", "1"}})) == after17);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE17", "0"}})) == 0);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE17 = 1\n")) == after17);
    // The earlier masters imply it.
    CHECK((restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE16", "1"}})) & after17) == after17);
    CHECK((restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}})) & after17) == after17);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE17", "1"}})) ==
          "package13=0 package14=0 package15=0 package16=0 package17=1 package18=0 package19=0 restored=[hudFast baseCopy workFlow smoothModel stageCost hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]");
}

TEST(legacy_switches_work_from_slipstream_ini) {
    using namespace legacy_tests;
    // One line for everything; "on" and "1" are both written as 1 by the file (presence switches).
    const std::uint64_t all = (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::Count)) - 1;
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE13 = 1\n")) == all);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE13 = on\n")) == all);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE13 = 0\n")) == 0);
    for (unsigned i = 0; i < static_cast<unsigned>(PushLegacyPart::Count); ++i) {
        const auto& n = veyra::engine::kPushLegacyNames[i];
        CHECK(restoredMask(fromFile(std::string(n.name) + " = 1\n")) == (std::uint64_t(1) << i));
    }
    // The earlier names are environment-only aliases: the file does not take them.
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_DEDUP_LEGACY_CADENCE = 1\nVEYRA_TEST_RP_FG_SCHED_LEGACY = all\n")) == 0);
}

TEST(legacy_master_gives_package13_rows_in_the_simulator) {
    namespace F = fgsim;
    // The card defaults through the master switch, in the simulator's terms.
    const auto master = legacy_tests::env({{"VEYRA_TEST_RP_LEGACY_PACKAGE13", "1"}});
    const auto s = veyra::engine::pushFgSchedApplyLegacy(veyra::engine::pushFgSchedResolve(L"", L"", veyra::engine::kPushFgSchedCardDefault), master);
    CHECK(!s.robustAdmit && !s.gridEarly && !s.phaseBehindWarmup && !s.streamSmooth && !s.holdCardsOnly);
    F::Fixes f;
    f.admit = s.robustAdmit ? 1 : 0;
    f.gridEarly = s.gridEarly;
    f.phaseBehindWarmup = s.phaseBehindWarmup;
    for (const F::Costs& c : F::costSets())
        for (const F::Source src : {F::Source::Card, F::Source::Stream})
            CHECK(fgsim_tests::same(F::simulate(c, src, F::Config{"master", F::parts(false, false, false, false), false, false, f}, 7, 60),
                                    F::simulate(c, src, F::Config{"package13", F::parts(false, false, false, false), false, true}, 7, 60)));
    // The dedup cadence: the master gives the old fit (setLegacyCadence(true) is what the engine passes).
    CHECK(veyra::engine::pushLegacyRestored(veyra::engine::PushLegacyPart::DedupCadence, master));
}

TEST(legacy_package17_master_restores_only_what_came_after_package17) {
    using namespace legacy_tests;
    using veyra::engine::PushLegacyPart;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter17);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    CHECK(first == static_cast<unsigned>(PushLegacyPart::HudFast18) && first < count);
    std::uint64_t after17 = 0;
    for (unsigned i = first; i < count; ++i) after17 |= std::uint64_t(1) << i;
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE17", "1"}})) == after17);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE17", "0"}})) == 0);
    // Every earlier master restores Package 18's parts too; the part's own line restores it alone.
    for (const char* master : {"VEYRA_TEST_RP_LEGACY_PACKAGE13", "VEYRA_TEST_RP_LEGACY_PACKAGE14", "VEYRA_TEST_RP_LEGACY_PACKAGE15", "VEYRA_TEST_RP_LEGACY_PACKAGE16"})
        CHECK((restoredMask(env({{master, "1"}})) & after17) == after17);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_HUD_FAST", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudFast18)));
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE17", "1"}})) ==
          "package13=0 package14=0 package15=0 package16=0 package17=1 package18=0 package19=0 restored=[hudFast baseCopy workFlow smoothModel stageCost hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]");
}

// Streams "s14-xhair" and "s14-present": Package 18's master restores only what came after Package 18 (the soft-edge rule's
// default, the aim refill, the composed hold, the deadline margin, the stall clock, the flash rule); every earlier master
// restores those too; each part's own line restores it alone.
TEST(legacy_package18_master_restores_only_what_came_after_package18) {
    using namespace legacy_tests;
    using veyra::engine::PushLegacyPart;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter18);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    // The first part after Package 18's last one, whichever Package 19 stream merged first.
    CHECK(first == static_cast<unsigned>(PushLegacyPart::StageCost18) + 1u && first < count);
    std::uint64_t after18 = 0;
    for (unsigned i = first; i < count; ++i) after18 |= std::uint64_t(1) << i;
    std::uint64_t six = 0;
    for (const PushLegacyPart p : {PushLegacyPart::HudMarkDefault19, PushLegacyPart::HudRefill19,   // stream "s14-xhair"
                                   PushLegacyPart::ComposedHold19, PushLegacyPart::DeadlineMargin19, PushLegacyPart::StallClock19,
                                   PushLegacyPart::SceneFlash19})   // stream "s14-present"
        six |= std::uint64_t(1) << static_cast<unsigned>(p);
    // Package 20's parts come after them (PACKAGE18 restores those too, below).
    std::uint64_t after19 = 0;
    for (unsigned i = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter19); i < count; ++i) after19 |= std::uint64_t(1) << i;
    CHECK((after18 & ~after19) == six);
    CHECK(!(after18 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StageCost18))));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE18", "1"}})) == after18);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE18", "0"}})) == 0);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE18 = 1\n")) == after18);
    // Every earlier master restores Package 19's parts too; each part's own line restores it alone.
    for (const char* master : {"VEYRA_TEST_RP_LEGACY_PACKAGE13", "VEYRA_TEST_RP_LEGACY_PACKAGE14", "VEYRA_TEST_RP_LEGACY_PACKAGE15",
                               "VEYRA_TEST_RP_LEGACY_PACKAGE16", "VEYRA_TEST_RP_LEGACY_PACKAGE17"})
        CHECK((restoredMask(env({{master, "1"}})) & after18) == after18);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudMarkDefault19)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_HUD_REFILL", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::HudRefill19)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_COMPOSED_HOLD", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::ComposedHold19)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DEADLINE_MARGIN", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DeadlineMargin19)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_STALL_CLOCK", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::StallClock19)));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_SCENE_FLASH", "1"}})) == (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::SceneFlash19)));
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE18", "1"}})) ==
          "package13=0 package14=0 package15=0 package16=0 package17=0 package18=1 package19=0 restored=[hudMarkDefault hudRefill composedHold deadlineMargin stallClock sceneFlash detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]");
}

// Package 20 stream "gpu": Package 19's master restores only what came after Package 19 (Detail restore's layer from one
// blur, its passes made beside the engine); every earlier master restores those too; each part's own line restores it alone.
TEST(legacy_package19_master_restores_only_what_came_after_package19) {
    using namespace legacy_tests;
    using veyra::engine::PushLegacyPart;
    const unsigned first = static_cast<unsigned>(veyra::engine::kPushLegacyFirstAfter19);
    const unsigned count = static_cast<unsigned>(PushLegacyPart::Count);
    // The first part after Package 19's last one, whichever Package 20 stream merged first.
    CHECK(first == static_cast<unsigned>(PushLegacyPart::SceneFlash19) + 1u && first < count);
    std::uint64_t after19 = 0;
    for (unsigned i = first; i < count; ++i) after19 |= std::uint64_t(1) << i;
    const std::uint64_t words = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DetailWords20);
    const std::uint64_t create = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DetailCreate20);
    const std::uint64_t decide = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::TurnDecide20);
    const std::uint64_t budget = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::FeatureBudget20);
    const std::uint64_t live = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::TurnLive20);
    const std::uint64_t fuse = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DetailFuse20);
    const std::uint64_t ahead = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DetailAhead20);
    const std::uint64_t gpu = words | create | decide | budget | live | fuse | ahead;
    CHECK((after19 & gpu) == gpu);   // stream "gpu"'s parts are Package 20's
    CHECK(!(after19 & (std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::SceneFlash19))));
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE19", "1"}})) == after19);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE19", "0"}})) == 0);
    CHECK(restoredMask(fromFile("VEYRA_TEST_RP_LEGACY_PACKAGE19 = 1\n")) == after19);
    for (const char* master : {"VEYRA_TEST_RP_LEGACY_PACKAGE13", "VEYRA_TEST_RP_LEGACY_PACKAGE14", "VEYRA_TEST_RP_LEGACY_PACKAGE15",
                               "VEYRA_TEST_RP_LEGACY_PACKAGE16", "VEYRA_TEST_RP_LEGACY_PACKAGE17", "VEYRA_TEST_RP_LEGACY_PACKAGE18"})
        CHECK((restoredMask(env({{master, "1"}})) & after19) == after19);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DETAIL_WORDS", "1"}})) == words);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DETAIL_CREATE", "1"}})) == create);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_TURN_DECIDE", "1"}})) == decide);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_FEATURE_BUDGET", "1"}})) == budget);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_TURN_LIVE", "1"}})) == live);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DETAIL_FUSE", "1"}})) == fuse);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DETAIL_AHEAD", "1"}})) == ahead);
    // Stream "s15-time"'s parts are Package 20's too, each with its own line.
    const std::uint64_t spread = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::LateSpread20);
    CHECK((after19 & spread) == spread);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_LATE_SPREAD", "1"}})) == spread);
    const std::uint64_t repeat = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::DedupRepeat20);
    CHECK((after19 & repeat) == repeat);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_DEDUP_REPEAT", "1"}})) == repeat);
    const std::uint64_t trouble = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::SmoothTrouble20);
    CHECK((after19 & trouble) == trouble);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_SMOOTH_TROUBLE", "1"}})) == trouble);
    const std::uint64_t ride = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::RideThrough20);
    CHECK((after19 & ride) == ride);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_RIDE_THROUGH", "1"}})) == ride);
    const std::uint64_t wide = std::uint64_t(1) << static_cast<unsigned>(PushLegacyPart::WidePair20);
    CHECK((after19 & wide) == wide);
    CHECK(restoredMask(env({{"VEYRA_TEST_RP_LEGACY_WIDE_PAIR", "1"}})) == wide);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE19", "1"}})).rfind(
              "package13=0 package14=0 package15=0 package16=0 package17=0 package18=0 package19=1 restored=[", 0) == 0);
    CHECK(veyra::engine::pushLegacyDescribe(env({{"VEYRA_TEST_RP_LEGACY_PACKAGE19", "1"}})).find("detailWords detailCreate turnDecide featureBudget turnLive detailFuse detailAhead lateSpread dedupRepeat smoothTrouble rideThrough widePair]") != std::string::npos);
}
