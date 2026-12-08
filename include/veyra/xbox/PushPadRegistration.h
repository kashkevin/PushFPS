// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6.1: when the Xbox stream announces its controller. Until 4.6.0 the handshake sent "pad 0
// added", "removed" and "added" again in one burst, as the reference web client does; sent at once the
// console can still be registering the first pad when the remove arrives, and the stream then has no
// controller (buttons, sticks, and mouse and keyboard as a controller all do nothing). Now the handshake says
// "removed" and the add follows kDelay later, sent with the next report or presented frame after it is due.
// Pure: no Windows, no network; the session holds one under its gate's lock.
#pragma once
#include <chrono>

namespace veyra::xbox {

class PushPadRegistration {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kDelay{500};

    // The handshake has just sent "pad 0 removed".
    void removed(Clock::time_point now) { pending_ = true; due_ = now + kDelay; }
    // True exactly once, the first time it is asked at or after the due time: send "pad 0 added" now.
    bool addDue(Clock::time_point now) {
        if (!pending_ || now < due_) return false;
        pending_ = false;
        return true;
    }
    bool pending() const { return pending_; }
    void clear() { pending_ = false; }

private:
    bool pending_ = false;
    Clock::time_point due_{};
};

} // namespace veyra::xbox
