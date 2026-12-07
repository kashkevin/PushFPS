// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6.1: when the Xbox stream announces its controller (xbox/PushPadRegistration.h). Pure, g++.
#include "veyra/xbox/PushPadRegistration.h"

#include <cstdio>

using veyra::xbox::PushPadRegistration;
using namespace std::chrono_literals;

static int failures = 0;
static void check(bool ok, const char* label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }

int main() {
    const auto t0 = PushPadRegistration::Clock::time_point{} + 1h;
    {
        PushPadRegistration r;
        check(!r.pending() && !r.addDue(t0), "nothing to add before the handshake");
        r.removed(t0);
        check(r.pending(), "pending after the remove");
        check(!r.addDue(t0) && !r.addDue(t0 + 499ms), "not before the delay");
        check(r.addDue(t0 + 500ms), "due at the delay");
        check(!r.pending() && !r.addDue(t0 + 501ms) && !r.addDue(t0 + 10s), "sent exactly once");
    }
    {
        PushPadRegistration r; r.removed(t0);
        check(r.addDue(t0 + 3s), "a late ask still sends it (no report until then)");
    }
    {
        PushPadRegistration r; r.removed(t0); r.clear();
        check(!r.addDue(t0 + 1s), "a closed session never sends it");
    }
    {
        PushPadRegistration r; r.removed(t0); r.removed(t0 + 300ms);
        check(!r.addDue(t0 + 600ms) && r.addDue(t0 + 800ms), "a second handshake starts the delay again");
    }
    {
        // Reports every 4 ms (the controller timer) and frames every 16.7 ms: the add goes out within one tick.
        PushPadRegistration r; r.removed(t0);
        int sent = 0; auto when = PushPadRegistration::Clock::duration::zero();
        for (auto t = 0ms; t < 2s; t += 4ms) if (r.addDue(t0 + t)) { ++sent; when = t; }
        check(sent == 1 && when >= 500ms && when < 504ms, "with the controller timer: once, within 4 ms of the delay");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
