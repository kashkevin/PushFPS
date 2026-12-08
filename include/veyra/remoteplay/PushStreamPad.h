// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#pragma once
// PushFPS 4.5.9: when the controller timer of an Xbox stream stops.
//
// The timer reads the controller (and, when switched on, the keyboard and mouse) every 4 ms and hands the
// state to the stream. Until 4.5.9 it stopped itself when the bridge's copy of the engine's state said no
// Xbox session was active. That copy is refreshed by the bridge's own poll every 16 ms, and the timer is
// started right after the stream is opened: its first tick, 4 ms later, usually came before the next poll
// and read the copy from before the open, so the timer stopped for good. The stream then got no controller
// and no keyboard and mouse at all, and the keyboard and mouse row said the stream had no controller.
//
// Now the decision is made after the bridge's poll (tickXbox), and only once that copy has caught up with
// the session the timer was started for. Session ids only grow, so a copy of a later session (another source
// opened since) is judged too.
#include <cstdint>

namespace veyra::remoteplay {

struct XboxPadFacts {
    std::uint64_t seenSession = 0;   // the session id in the bridge's copy of the engine's state
    std::uint64_t padSession = 0;    // the session the controller timer was started for
    bool xboxActive = false;         // that copy: an Xbox stream is the source
    bool running = false;            // ... and it plays
    bool opening = false;            // ... or it is still being opened
};

inline bool xboxPadStops(const XboxPadFacts& f) {
    if (f.seenSession < f.padSession) return false;   // the copy is older than the stream: judged at the next poll
    return !(f.xboxActive && (f.running || f.opening));
}

} // namespace veyra::remoteplay
