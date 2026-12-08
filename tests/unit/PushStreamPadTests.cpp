// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.5.9: the Xbox stream's controller timer (remoteplay/PushStreamPad.h), with the bridge's timing
// simulated: its copy of the engine's state is refreshed every 16 ms, the controller timer ticks every 4 ms
// and is started right after the stream is opened. The old rule (the timer stops itself when that copy says
// no Xbox session) is kept here as `before` to show the fault this fixes: mouse and keyboard, and a real
// controller, that never reached an Xbox stream. Then what reaches the console: the keys and the mouse turned
// into the Xbox report by the same code the stream uses, and (4.6) what that report tells the console is in use.
// Also builds with g++.
#include "veyra/remoteplay/PushStreamPad.h"
#include "veyra/remoteplay/PushKbm.h"
#include "veyra/xbox/Protocol.h"

#include <cstdint>
#include <cstdio>
#include <vector>

using namespace veyra::remoteplay;
namespace kbm = veyra::remoteplay::kbm;
namespace xbox = veyra::xbox;

static int failures = 0;
static void check(bool ok, const char* label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }

namespace {

// A small fixed generator, so every run sees the same timings.
struct Lcg {
    std::uint64_t s;
    std::uint32_t next() { s = s * 6364136223846793005ull + 1442695040888963407ull; return std::uint32_t(s >> 33); }
    std::int64_t range(std::int64_t lo, std::int64_t hi) { return lo + std::int64_t(next() % std::uint32_t(hi - lo + 1)); }
};

struct State { std::uint64_t session = 0; bool xboxActive = false, running = false, opening = false; };

enum class Rule { Before, Now };
enum class Ending { Stopped, Failed, OtherSource };

struct Trial {
    bool padAtStart = false;        // the timer runs when the stream starts playing
    bool padThroughout = false;     // ... and through the whole stream
    std::int64_t stoppedAfterUs = -1;   // how long after the stream ended the timer stopped (-1: never)
    bool keysReached = false;       // W pressed while playing reached the console as the stick pushed up
};

// One stream from open to end, at microsecond resolution, with the bridge's two timers.
Trial run(Rule rule, Lcg& rnd, bool previousXbox, Ending ending) {
    State engine, copy;
    engine.session = copy.session = 41;
    engine.xboxActive = copy.xboxActive = previousXbox;   // what played before
    const std::int64_t openAt = rnd.range(0, 16000);
    std::int64_t nextPoll = rnd.range(0, 63) * 250;       // the bridge's 16 ms poll, at any phase to the open
    const std::int64_t startAt = openAt + rnd.range(1500000, 4000000);   // the console's picture arrives
    const std::int64_t endAt = startAt + rnd.range(1000000, 2500000);
    const std::int64_t pressAt = startAt + 400000, releaseAt = pressAt + 100000;
    const std::int64_t stopAt = endAt + 300000;
    const std::uint64_t padSession = 42;

    kbm::Settings settings; settings.on = true; settings.map = kbm::presetMap(kbm::Preset::Gta6);
    kbm::Mixer mixer; mixer.configure(settings);

    bool timer = false, opened = false, started = false, ended = false, pressed = false, released = false;
    std::int64_t nextTick = 0, stoppedAt = -1;
    Trial t;
    t.padThroughout = true;
    for (std::int64_t now = 0; now <= stopAt; now += 250) {
        // The engine: open (synchronous in openXbox), start, end.
        if (!opened && now >= openAt) {
            opened = true;
            engine = {padSession, true, false, true};
            timer = true;                  // started in the open's own lambda, right after openXbox
            nextTick = now + 4000;
        }
        if (opened && !started && now >= startAt) { started = true; engine.running = true; engine.opening = false; t.padAtStart = timer; }
        if (started && !ended && now >= endAt) {
            ended = true;
            if (ending == Ending::Stopped || ending == Ending::Failed) { engine.running = false; engine.opening = false; }
            else engine = {padSession + 1, false, false, true};   // a PS5 stream or a capture card opened instead
        }
        if (started && !ended && !timer) t.padThroughout = false;
        if (!pressed && now >= pressAt) { pressed = true; mixer.press('W', true); }
        if (!released && now >= releaseAt) { released = true; mixer.press('W', false); }

        // The bridge's poll (a coarse timer: up to 0.75 ms late), refreshing the copy, then tickXbox.
        if (now >= nextPoll) {
            nextPoll += 16000 + rnd.range(0, 3) * 250;
            copy = engine;
            if (rule == Rule::Now && timer &&
                xboxPadStops({copy.session, padSession, copy.xboxActive, copy.running, copy.opening})) {
                timer = false;
                if (stoppedAt < 0) stoppedAt = now;
            }
        }
        // The controller timer.
        if (timer && now >= nextTick) {
            nextTick = now + 4000;
            if (rule == Rule::Before && !copy.xboxActive) { timer = false; if (stoppedAt < 0) stoppedAt = now; continue; }
            // What the stream sends: the controller (none here) with the keys, as the Xbox report.
            ControllerState pad;   // no controller connected: inputActive false
            const ControllerState mixed = mixer.apply(pad, now, kbm::Console::Xbox);
            const xbox::GamepadFrame frame = xbox::gamepadFromController(mixed);
            if (engine.xboxActive && engine.running && frame.leftY == 32767) t.keysReached = true;
        }
    }
    if (ended && stoppedAt >= endAt) t.stoppedAfterUs = stoppedAt - endAt;
    return t;
}

} // namespace

int main() {
    // ---- the rule ----
    check(!xboxPadStops({41, 42, false, false, false}), "a copy older than the stream is not judged (the timer keeps running)");
    check(!xboxPadStops({42, 42, true, false, true}), "a stream being opened keeps its controller");
    check(!xboxPadStops({42, 42, true, true, false}), "a stream that plays keeps its controller");
    check(xboxPadStops({42, 42, true, false, false}), "a stream that ended or failed stops it");
    check(xboxPadStops({42, 42, false, false, false}), "no Xbox session in a copy of the stream's own session stops it");
    check(xboxPadStops({43, 42, false, true, false}), "another source opened since stops it");
    check(!xboxPadStops({43, 42, true, false, true}), "a newer Xbox stream being opened keeps it");

    // ---- the bridge's timing ----
    Lcg rnd{20261128};
    const int trials = 4000;
    int beforeLost = 0, beforeLostAfterOther = 0, otherTrials = 0;
    int nowLost = 0, nowGaps = 0, nowKeysMissed = 0, nowLate = 0, nowNeverStopped = 0;
    std::int64_t nowWorstStop = 0;
    for (int i = 0; i < trials; ++i) {
        const bool previousXbox = (i % 5) == 0;      // one stream in five follows another Xbox stream
        const Ending ending = Ending(i % 3);
        Lcg a{rnd.s}, b{rnd.s};
        rnd.next();
        const Trial old = run(Rule::Before, a, previousXbox, ending);
        const Trial now = run(Rule::Now, b, previousXbox, ending);
        if (!old.padAtStart) { ++beforeLost; if (!previousXbox) ++beforeLostAfterOther; }
        if (!previousXbox) ++otherTrials;
        if (!now.padAtStart) ++nowLost;
        if (!now.padThroughout) ++nowGaps;
        if (!now.keysReached) ++nowKeysMissed;
        if (now.stoppedAfterUs < 0) ++nowNeverStopped;
        else { if (now.stoppedAfterUs > nowWorstStop) nowWorstStop = now.stoppedAfterUs; if (now.stoppedAfterUs > 17000) ++nowLate; }
    }
    std::printf("before 4.5.9: controller lost at the start in %d of %d streams (%d of %d after another source)\n",
                beforeLost, trials, beforeLostAfterOther, otherTrials);
    std::printf("now: lost %d, gaps %d, keys missed %d, stopped late %d, never stopped %d, worst stop %.1f ms after the end\n",
                nowLost, nowGaps, nowKeysMissed, nowLate, nowNeverStopped, double(nowWorstStop) / 1000.0);
    check(beforeLostAfterOther * 2 > otherTrials, "the old rule loses the controller in most streams opened after another source (the reported fault)");
    check(nowLost == 0, "now the controller runs when every stream starts");
    check(nowGaps == 0, "... and through the whole stream");
    check(nowKeysMissed == 0, "W pressed while playing reaches the console in every stream");
    check(nowNeverStopped == 0 && nowLate == 0, "and the timer stops within one poll after the stream ends, fails or another source opens");

    // ---- what reaches the console ----
    {
        kbm::Settings s; s.on = true; s.map = kbm::presetMap(kbm::Preset::Gta6);
        kbm::Mixer m; m.configure(s);
        const ControllerState none;   // no controller
        auto frame = [&](std::int64_t t) { return xbox::gamepadFromController(m.apply(none, t, kbm::Console::Xbox)); };
        check(frame(1000).buttons == 0 && frame(1000).leftX == 0 && frame(1000).leftY == 0, "nothing pressed: a neutral report");
        m.press('W', true);
        check(frame(2000).leftY == 32767, "W: the left stick up (the report's up is positive)");
        m.press('W', false); m.press('A', true);
        check(frame(3000).leftX == -32767, "A: the left stick left");
        m.press('A', false);
        m.press(kbm::vk::Space, true);
        check((frame(4000).buttons & xbox::BtnA) != 0, "Space: A");
        m.press(kbm::vk::Space, false);
        m.press(kbm::kMouseLeft, true); m.press(kbm::kMouseRight, true);
        const auto shoot = frame(5000);
        check(shoot.rightTrigger == 65535 && shoot.leftTrigger == 65535, "the mouse buttons: both triggers fully");
        m.press(kbm::kMouseLeft, false); m.press(kbm::kMouseRight, false);
        m.press(kbm::vk::Tab, true);
        check((frame(6000).buttons & xbox::BtnLeftShoulder) != 0, "Tab: the left bumper");
        m.press(kbm::vk::Tab, false);
        m.press('M', true);
        check((frame(7000).buttons & xbox::BtnView) != 0, "M (the touchpad on PS5): View");
        m.press('M', false);
        for (int k = 0; k < 6; ++k) m.move(40, 25, 8000 + k * 4000);
        const auto look = frame(30000);
        check(look.rightX > 0 && look.rightY < 0, "the mouse right and down: the right stick right and down");
    }

    // ---- what the console is told is in use (4.6) ----
    // Games that read input through GameInput ignore a button or stick whose physicality bit is clear. Until
    // 4.6 the field was a fixed 1 (the D-pad up bit), so in those games only the Xbox button worked, from a
    // controller and from the mouse and keyboard alike.
    {
        kbm::Settings s; s.on = true; s.map = kbm::presetMap(kbm::Preset::Gta6);
        kbm::Mixer m; m.configure(s);
        const ControllerState none;
        auto report = [&](std::int64_t t) {
            return xbox::gamepadReport(1, 0, {xbox::gamepadFromController(m.apply(none, t, kbm::Console::Xbox))});
        };
        auto phys = [](const std::vector<std::uint8_t>& r) {
            return std::uint32_t(r[30]) | std::uint32_t(r[31]) << 8 | std::uint32_t(r[32]) << 16 | std::uint32_t(r[33]) << 24;
        };
        auto virt = [](const std::vector<std::uint8_t>& r) { return r[34] | r[35] | r[36] | r[37]; };
        check(phys(report(1000)) == 0 && virt(report(1000)) == 0, "nothing pressed: nothing in use, virtual physicality 0");
        m.press('W', true);
        const auto walk = phys(report(2000));
        check((walk & xbox::PhysLeftThumbX) && (walk & xbox::PhysLeftThumbY) && !(walk & xbox::PhysA), "W: the left stick is in use, nothing else");
        m.press('W', false);
        m.press(kbm::kMouseLeft, true);
        check(phys(report(3000)) == xbox::PhysRightTrigger, "the left mouse button: the right trigger in use");
        m.press(kbm::kMouseLeft, false);
        m.press(kbm::vk::Space, true);
        check(phys(report(4000)) == xbox::PhysA, "Space: A in use");
        m.press(kbm::vk::Space, false);
        for (int k = 0; k < 6; ++k) m.move(40, 25, 5000 + k * 4000);
        const auto look = phys(report(28000));
        check((look & xbox::PhysRightThumbX) && (look & xbox::PhysRightThumbY), "the mouse moving: the right stick in use");
        // Every button has its own bit.
        const std::uint16_t buttons[] = {xbox::BtnUp, xbox::BtnDown, xbox::BtnLeft, xbox::BtnRight, xbox::BtnMenu, xbox::BtnView,
                                         xbox::BtnLeftThumb, xbox::BtnRightThumb, xbox::BtnLeftShoulder, xbox::BtnRightShoulder,
                                         xbox::BtnNexus, xbox::BtnA, xbox::BtnB, xbox::BtnX, xbox::BtnY};
        std::uint32_t seen = 0; bool distinct = true;
        for (auto b : buttons) {
            xbox::GamepadFrame f; f.buttons = b;
            const auto bit = xbox::gamepadPhysicality(f);
            distinct = distinct && bit && (bit & (bit - 1)) == 0 && !(seen & bit);
            seen |= bit;
        }
        check(distinct, "each button sets one bit of its own");
        check(xbox::clientMetadataReport(0, 0)[14] == 0, "the client says it has no touch points (touch layouts are not offered)");
    }

    std::printf("%s (%d failed)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
