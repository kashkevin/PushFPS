#pragma once
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// Stream "s13-hud": the live choices under Live HUD Lock, set from the preferences (ui/bridge/Preferences.cpp) and read
// by the graph for every real frame (no rebuild; the pattern of pipeline/NisSettings.h and engine/PushDownscale.h).
//   guard     preference pushHudGuard (unset = on): HUD Guard, the crosshair-copy part of Live HUD Lock. Off: the lock
//             alone (nothing of the guard is recorded for a frame; its textures stay allocated with the lock).
//   mark      preference pushHudGuardMark (unset = on since stream "s14-xhair"; VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT or
//             _PACKAGE18 = 1: unset = off, ui/bridge/Preferences.cpp): the soft-edge rule for the mark at the aim point
//             (PushHudGuardParams::mark). Only with the guard and the fast path.
//   evidence  preference pushEvidence (unset = on): the evidence crops (pipeline/PushEvidence.h).
//   evidenceSource  set by the engine when a source opens: true only for a capture card or a console stream (PS5 Remote
//             Play, Xbox). Crops are never taken from a screen or window capture, a PC stream, a file or the frame input
//             API (review 1 SHOULD 3 c).
// What the graph did with them is in snapshots the engine and the interface read: guardState (0 lock not running,
// 1 guard executing, 2 could not start, 3 restored by the legacy switch, 4 switched off), fastPath, markApplied.
#include <atomic>

namespace veyra::pipeline {

struct PushHudSwitches {
    std::atomic<bool> guard{true}, mark{true}, evidence{true}, evidenceSource{false};
};
inline PushHudSwitches& pushHudSwitches() {
    static PushHudSwitches value;
    return value;
}

}  // namespace veyra::pipeline
