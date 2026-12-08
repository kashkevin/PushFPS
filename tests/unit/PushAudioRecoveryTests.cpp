// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6.1: when a capture card's DirectShow audio input stalls (source/AudioInputRecovery.h). Every
// attempt stops the capture graph the picture shares with the sound, so a stall that never ends used to stop
// the picture every five seconds for good: an input that never connected, a receiver passthrough (no PCM
// session, so no packet ever counted) or a device that answers but never sends. The `before` class is the
// rule until 4.6.0, kept to show that. Pure, builds with g++.
#include "veyra/source/AudioInputRecovery.h"

#include <cstdint>
#include <cstdio>

using veyra::source::AudioInputRecovery;

static int failures = 0;
static void check(bool ok, const char* label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }

namespace before {
class AudioInputRecovery {
    uint64_t blocks_ = 0, progressAt_ = 0, retryAt_ = 0; unsigned attempts_ = 0;
public:
    void reset(uint64_t now) { blocks_ = 0; progressAt_ = now; retryAt_ = 0; attempts_ = 0; }
    bool due(uint64_t blocks, uint64_t now) {
        if (blocks != blocks_) { blocks_ = blocks; progressAt_ = now; attempts_ = 0; retryAt_ = 0; return false; }
        if (now < progressAt_ || now - progressAt_ < 3000 || now < retryAt_) return false;
        attempts_ = attempts_ + 1 < 5u ? attempts_ + 1 : 5u; retryAt_ = now + attempts_ * 1000; return true;
    }
};
}

// The capture source's decision as it is written in recoverAudio: no session or switched off -> nothing;
// not due and given up -> switched off. Returns how often the graph was stopped over `seconds`, polled
// every 16 ms like the engine's loop.
template <class Recovery>
static unsigned graphStops(Recovery& r, bool session, unsigned seconds, uint64_t (*blocksAt)(uint64_t), bool bounded) {
    unsigned stops = 0;
    for (uint64_t now = 1000; now < 1000 + seconds * 1000ull; now += 16) {
        if constexpr (requires { r.disabled(); }) {
            if (bounded && (r.disabled() || !session)) continue;
            if (!r.due(session ? blocksAt(now) : 0, now)) {
                if (bounded && r.exhausted()) r.disable();
                continue;
            }
        } else {
            if (!r.due(session ? blocksAt(now) : 0, now)) continue;
        }
        ++stops;
    }
    return stops;
}

static uint64_t never(uint64_t) { return 0; }
static uint64_t steady(uint64_t now) { return now / 10; }   // a packet every 10 ms, silence included
static uint64_t stallsAt20s(uint64_t now) { return now < 21000 ? now / 10 : 2100; }

int main() {
    {
        AudioInputRecovery r; r.reset(1000);
        check(!r.due(0, 3999) && r.due(0, 4000), "missing initial PCM retries after the start-up grace");
        check(!r.due(0, 4500) && r.due(0, 5000), "second attempt after a second");
        check(!r.due(0, 6999) && r.due(0, 7000), "third attempt after two more seconds");
        check(r.exhausted(), "three attempts without a packet give up");
        bool any = false; for (uint64_t t = 7000; t < 600000; t += 16) any |= r.due(0, t);
        check(!any, "nothing more for ten minutes once given up");
        r.reset(700000);
        check(!r.exhausted() && !r.disabled() && r.due(0, 703000), "reset starts again (a new connection)");
    }
    {
        AudioInputRecovery r; r.reset(1000);
        check(r.due(0, 4000) && r.due(0, 5000), "two attempts");
        check(!r.due(1, 5100), "a packet is progress");
        check(!r.exhausted() && !r.due(1, 8099) && r.due(1, 8100), "progress gives back every attempt");
        check(!r.due(2, 8200) && !r.due(3, 20000), "silent packets keep counting as progress");
    }
    {
        AudioInputRecovery r; r.reset(1000); r.disable();
        bool any = false; for (uint64_t t = 1000; t < 60000; t += 16) any |= r.due(0, t);
        check(!any && r.disabled(), "switched off: never due");
    }
    // Over one minute, polled like the engine.
    {
        before::AudioInputRecovery old; old.reset(1000);
        AudioInputRecovery now; now.reset(1000);
        const unsigned oldStops = graphStops(old, false, 60, never, false);
        const unsigned newStops = graphStops(now, false, 60, never, true);
        std::printf("no PCM session (passthrough or never connected): before %u stops a minute, now %u\n", oldStops, newStops);
        check(oldStops >= 10, "before: the picture was stopped again and again with no session");
        check(newStops == 0, "now: no session, the picture is never stopped");
    }
    {
        before::AudioInputRecovery old; old.reset(1000);
        AudioInputRecovery now; now.reset(1000);
        const unsigned oldStops = graphStops(old, true, 600, never, false);
        const unsigned newStops = graphStops(now, true, 600, never, true);
        std::printf("session that never sends, ten minutes: before %u stops, now %u\n", oldStops, newStops);
        check(oldStops >= 100, "before: a silent input stopped the picture every five seconds");
        check(newStops == AudioInputRecovery::kMaxAttempts, "now: three attempts, then never again");
    }
    {
        AudioInputRecovery now; now.reset(1000);
        check(graphStops(now, true, 600, steady, true) == 0, "a working input is never touched");
        AudioInputRecovery stall; stall.reset(1000);
        const unsigned stops = graphStops(stall, true, 120, stallsAt20s, true);
        check(stops == AudioInputRecovery::kMaxAttempts, "a stall after 20 s still gets its attempts");
    }
    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
