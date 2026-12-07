// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6: the controller's buttons put on other buttons (remoteplay/PushPadRemap.h, issue 47).
// Also builds with g++.
#include "veyra/remoteplay/PushPadRemap.h"
#include "veyra/xbox/Protocol.h"

#include <cstdio>
#include <cstring>

using namespace veyra::remoteplay;
namespace pr = veyra::remoteplay::padremap;

static int failures = 0;
static void check(bool ok, const char* label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }

static bool same(const ControllerState& a, const ControllerState& b) {
    return a.inputActive == b.inputActive && a.buttons == b.buttons && a.leftX == b.leftX && a.leftY == b.leftY &&
           a.rightX == b.rightX && a.rightY == b.rightY && a.l2 == b.l2 && a.r2 == b.r2 && a.touches == b.touches &&
           a.gyro == b.gyro && a.accel == b.accel && a.motionTimestampUs == b.motionTimestampUs;
}

int main() {
    ControllerState s;
    s.inputActive = true;
    s.buttons = ControllerState::Cross | ControllerState::L1 | ControllerState::PS | ControllerState::Touchpad;
    s.leftX = 1200; s.leftY = -800; s.rightX = 30000; s.rightY = -32768; s.l2 = 90; s.r2 = 255;
    s.touches[0] = {0, 400, 300};

    pr::Map m;
    check(m.identity() && !m.on, "a new map moves nothing and is off");
    check(same(pr::apply(m, s), s), "switched off: the state passes bit for bit");
    m.on = true;
    check(same(pr::apply(m, s), s), "switched on with nothing moved: the state passes bit for bit");

    // Every control on itself, from every single press and trigger level: unchanged.
    bool unchanged = true;
    for (int c = 0; c < pr::kCount; ++c) {
        ControllerState one; one.inputActive = true;
        if (pr::isTrigger(c)) { (c == pr::L2 ? one.l2 : one.r2) = 37; }
        else one.buttons = pr::bitOf(c);
        unchanged = unchanged && same(pr::apply(m, one), one);
    }
    check(unchanged, "each control alone, on itself, is unchanged");

    // Cross and Circle swapped (the common request for games that confirm with Circle).
    m.to[pr::Cross] = pr::Circle; m.to[pr::Circle] = pr::Cross;
    ControllerState press; press.inputActive = true; press.buttons = ControllerState::Cross;
    check(pr::apply(m, press).buttons == ControllerState::Circle, "swapped: Cross presses Circle");
    press.buttons = ControllerState::Circle;
    check(pr::apply(m, press).buttons == ControllerState::Cross, "swapped: Circle presses Cross");
    press.buttons = ControllerState::Cross | ControllerState::Circle;
    check(pr::apply(m, press).buttons == (ControllerState::Cross | ControllerState::Circle), "swapped: both pressed, both pressed");
    const auto moved = pr::apply(m, s);
    check((moved.buttons & ControllerState::PS) && (moved.buttons & ControllerState::L1) && (moved.buttons & ControllerState::Touchpad),
          "the PS button and the controls not moved pass");
    check(moved.leftX == s.leftX && moved.leftY == s.leftY && moved.rightX == s.rightX && moved.rightY == s.rightY &&
              moved.touches == s.touches && moved.l2 == s.l2 && moved.r2 == s.r2,
          "the sticks, the touchpad's fingers and the triggers pass");
    m = pr::Map(); m.on = true;

    // The triggers swapped keep their travel.
    m.to[pr::L2] = pr::R2; m.to[pr::R2] = pr::L2;
    ControllerState trig; trig.inputActive = true; trig.l2 = 90; trig.r2 = 12;
    const auto t = pr::apply(m, trig);
    check(t.l2 == 12 && t.r2 == 90, "the triggers swapped keep their travel");
    m = pr::Map(); m.on = true;

    // A trigger on a button counts as pressed from kTriggerPress; a button on a trigger presses it fully.
    m.to[pr::L2] = pr::Square; m.to[pr::Square] = pr::L2;
    trig = {}; trig.inputActive = true; trig.l2 = pr::kTriggerPress - 1;
    check(pr::apply(m, trig).buttons == 0 && pr::apply(m, trig).l2 == 0, "a trigger below a fifth of its travel presses nothing");
    trig.l2 = pr::kTriggerPress;
    check(pr::apply(m, trig).buttons == ControllerState::Square && pr::apply(m, trig).l2 == 0, "from a fifth of its travel it presses the button");
    trig = {}; trig.inputActive = true; trig.buttons = ControllerState::Square;
    check(pr::apply(m, trig).l2 == 255 && pr::apply(m, trig).buttons == 0, "a button put on a trigger presses it fully");
    m = pr::Map(); m.on = true;

    // Nothing, and two controls on one target.
    m.to[pr::Create] = pr::kNothing;
    press = {}; press.inputActive = true; press.buttons = ControllerState::Share;
    check(pr::apply(m, press).buttons == 0, "a control put on nothing presses nothing");
    m.to[pr::R1] = pr::Triangle;
    press.buttons = ControllerState::R1 | ControllerState::Triangle;
    check(pr::apply(m, press).buttons == ControllerState::Triangle, "two controls on one target: either presses it");
    press.buttons = ControllerState::R1;
    check(pr::apply(m, press).buttons == ControllerState::Triangle, "and the first alone presses it");

    // A damaged value is put back.
    pr::Map bad; bad.on = true; bad.to[pr::Up] = 200; bad.to[pr::Down] = pr::kNothing; bad.clean();
    check(bad.to[pr::Up] == pr::Up && bad.to[pr::Down] == pr::kNothing, "a target out of range goes back to the control itself; nothing stays nothing");

    // Names: every control has one, found again by it.
    bool names = true;
    for (int c = 0; c < pr::kCount; ++c) names = names && pr::indexOf(pr::kIds[std::size_t(c)]) == c;
    check(names && pr::indexOf("ps") < 0 && pr::indexOf("") < 0, "every control is found by its name; the PS button is not one");
    check((pr::kMovable & ControllerState::PS) == 0, "the PS button can never be moved");

    // On an Xbox stream the same map acts on the Xbox report: Cross on Circle is A on B.
    m = pr::Map(); m.on = true; m.to[pr::Cross] = pr::Circle;
    press = {}; press.inputActive = true; press.buttons = ControllerState::Cross;
    const auto frame = veyra::xbox::gamepadFromController(pr::apply(m, press));
    check((frame.buttons & veyra::xbox::BtnB) && !(frame.buttons & veyra::xbox::BtnA), "on Xbox: Cross on Circle presses B, not A");

    std::printf("%s (%d failed)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
