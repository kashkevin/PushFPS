// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS 4.6: the controller's own buttons, put on other buttons (a user's request, issue 47: "PS5
// controller with customizable button mapping"). Off unless switched on. Applied to every poll of the
// controller before anything else sees it (QmlPlayerBridge_p.h kbmMix), so it works for PS5 Remote Play,
// PS5 controller control and Xbox streaming alike, and the mouse and keyboard mix with the result.
//
// Seventeen controls can be moved: the four face buttons, the D-pad, L1 / R1 / L2 / R2 / L3 / R3, Options,
// Create and the touchpad's click. The PS button stays where it is (the console's own menu must always be
// reachable), and the sticks, the touchpad's fingers and motion pass as they are. Each control goes to one
// control, or to nothing; two controls may share one target (either presses it). A trigger keeps its travel
// when it goes to the other trigger, counts as pressed from kTriggerPress when it goes to a button, and a
// button put on a trigger presses it fully.
//
// Pure: no Qt, no Windows (tests/unit/PushPadRemapTests.cpp, also g++).
#pragma once

#include "veyra/remoteplay/Types.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

namespace veyra::remoteplay::padremap {

enum Control : std::uint8_t {
    Cross, Circle, Square, Triangle, Up, Down, Left, Right, L1, R1, L2, R2, L3, R3, Options, Create, Touchpad,
    kCount
};
// The names the preference and the dialog use; never rename one that has shipped.
inline constexpr std::array<std::string_view, kCount> kIds{
    "cross", "circle", "square", "triangle", "up", "down", "left", "right",
    "l1", "r1", "l2", "r2", "l3", "r3", "options", "create", "touchpad"};
inline constexpr std::uint8_t kNothing = 0xFF;
// A trigger put on a button presses it from about a fifth of its travel.
inline constexpr std::uint8_t kTriggerPress = 48;

inline int indexOf(std::string_view id) {
    for (int c = 0; c < kCount; ++c) if (kIds[std::size_t(c)] == id) return c;
    return -1;
}
inline constexpr bool isTrigger(int c) { return c == L2 || c == R2; }
inline constexpr std::uint32_t bitOf(int c) {
    using B = ControllerState;
    switch (c) {
    case Cross: return B::Cross;     case Circle: return B::Circle;   case Square: return B::Square;
    case Triangle: return B::Triangle;
    case Up: return B::Up;           case Down: return B::Down;       case Left: return B::Left;
    case Right: return B::Right;     case L1: return B::L1;           case R1: return B::R1;
    case L3: return B::L3;           case R3: return B::R3;           case Options: return B::Options;
    case Create: return B::Share;    case Touchpad: return B::Touchpad;
    default: return 0;   // the triggers are levels, not bits
    }
}
// Every bit this can move; the PS button and anything else in the state are never touched.
inline constexpr std::uint32_t kMovable = [] {
    std::uint32_t bits = 0;
    for (int c = 0; c < kCount; ++c) bits |= bitOf(c);
    return bits;
}();

struct Map {
    bool on = false;
    std::array<std::uint8_t, kCount> to{};
    Map() { for (int c = 0; c < kCount; ++c) to[std::size_t(c)] = std::uint8_t(c); }
    bool identity() const {
        for (int c = 0; c < kCount; ++c) if (to[std::size_t(c)] != c) return false;
        return true;
    }
    // A target that is neither a control nor "nothing" is put back to the control itself.
    void clean() {
        for (int c = 0; c < kCount; ++c)
            if (to[std::size_t(c)] >= kCount && to[std::size_t(c)] != kNothing) to[std::size_t(c)] = std::uint8_t(c);
    }
};

inline std::uint8_t levelOf(const ControllerState& s, int c) {
    if (c == L2) return s.l2;
    if (c == R2) return s.r2;
    return (s.buttons & bitOf(c)) ? 0xFF : 0;
}

// The state as the console should see it. Switched off, or with nothing moved, the state is returned as it
// came, bit for bit.
inline ControllerState apply(const Map& m, const ControllerState& in) {
    if (!m.on || m.identity()) return in;
    ControllerState out = in;
    out.buttons &= ~kMovable;
    out.l2 = 0;
    out.r2 = 0;
    for (int c = 0; c < kCount; ++c) {
        const std::uint8_t level = levelOf(in, c);
        const std::uint8_t t = m.to[std::size_t(c)];
        if (!level || t >= kCount) continue;
        if (t == L2) out.l2 = std::max(out.l2, level);
        else if (t == R2) out.r2 = std::max(out.r2, level);
        else if (level >= (isTrigger(c) ? kTriggerPress : 1)) out.buttons |= bitOf(t);
    }
    return out;
}

} // namespace veyra::remoteplay::padremap
