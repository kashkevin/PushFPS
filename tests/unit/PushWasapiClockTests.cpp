// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6: the time a WASAPI capture input gives its sound (source/WasapiPacketClock in
// WasapiAudioInput.h). USB capture cards report packet times that jump by milliseconds while the samples run
// on without a gap; each jump used to start a new clock epoch, which is a click or a short gap in the sound.
// The `before` class below is the rule until 4.5.9, kept to show that fault. Builds with MSVC; with g++ only
// against stand-ins for windows.h and mmreg.h (the class itself uses nothing of Windows).
#include "veyra/source/WasapiAudioInput.h"

#include <cmath>
#include <cstdint>
#include <cstdio>

using veyra::source::WasapiPacketClock;

static int failures = 0;
static void check(bool ok, const char* label) { std::printf("%s %s\n", ok ? "PASS" : "FAIL", label); if (!ok) ++failures; }

namespace before {
// The rule until 4.5.9: a packet's own QPC time, and a new epoch whenever it runs backwards.
struct Clock {
    struct Stamp { double ptsMs; bool discontinuity, estimated; };
    void reset(unsigned rate, double offset) { rate_ = rate; offset_ = offset; have_ = false; }
    Stamp stamp(uint64_t position, uint64_t qpc100ns, unsigned frames, bool discontinuity, bool timestampError, double nowMs) {
        const bool gap = have_ && !timestampError && position != nextPosition_;
        const double pts = timestampError ? (have_ ? nextPts_ : nowMs - 1000.0 * frames / rate_) : double(qpc100ns) / 10000.0 + offset_;
        const bool reset = !have_ || discontinuity || gap || (have_ && pts < lastPts_);
        lastPts_ = pts; nextPts_ = pts + 1000.0 * frames / rate_; nextPosition_ = (timestampError && have_ ? nextPosition_ : position) + frames; have_ = true;
        return {pts, reset, timestampError};
    }
    unsigned rate_ = 48000; double offset_ = 0, nextPts_ = 0, lastPts_ = 0; uint64_t nextPosition_ = 0; bool have_ = false;
};
}

namespace {
struct Replay { uint64_t resets = 0, backwards = 0; double finalErrorMs = 0, maxErrorMs = 0; };

// Thirty minutes of 10 ms packets from a device whose clock runs `ppm` off the host's. QPC carries a small
// jitter all the time and a sawtooth of up to 126 ms for 20 packets in every 3000, some of them flagged as a
// discontinuity, as a USB capture card's driver reports them.
template <class Clock>
Replay replay(Clock& clock, unsigned rate, int ppm) {
    constexpr int packets = 30 * 60 * 100;
    constexpr double originMs = 100000.0;
    const unsigned frames = rate / 100;
    Replay r;
    clock.reset(rate, 0);
    double previous = 0;
    for (int index = 0; index < packets; ++index) {
        const uint64_t position = uint64_t(index) * frames;
        const double actualMs = originMs + 1000.0 * double(position) / rate * (1.0 + ppm * 0.000001);
        const bool sawtooth = index % 3000 >= 2000 && index % 3000 < 2020;
        const double noise = index == 0 ? 0 : sawtooth ? -18.0 * (index % 8) : 0.04 * (index % 7 - 3);
        const double arrivalMs = actualMs + 3.0 + 0.15 * (index % 9);
        const auto s = clock.stamp(position, uint64_t(std::llround((actualMs + noise) * 10000)), frames, sawtooth && index % 4 == 0, false, arrivalMs);
        r.resets += s.discontinuity;
        r.backwards += index > 0 && s.ptsMs <= previous;
        previous = s.ptsMs;
        r.finalErrorMs = s.ptsMs - actualMs;
        r.maxErrorMs = std::max(r.maxErrorMs, std::abs(r.finalErrorMs));
    }
    return r;
}
}

int main() {
    WasapiPacketClock clock;
    clock.reset(48000, 50);
    auto a = clock.stamp(0, 10000000, 480, false, false, 2000);
    check(a.ptsMs == 1050 && a.discontinuity && !a.estimated, "QPC maps to the host's time and starts a new epoch");
    auto b = clock.stamp(480, 10100000, 480, false, false, 3000);
    check(b.ptsMs == 1060 && !b.discontinuity, "a late arrival leaves the sample's time alone");
    auto c = clock.stamp(960, 0, 480, false, true, 4000);
    check(c.ptsMs == 1070 && c.estimated && !c.discontinuity, "an uncertain timestamp carries on by the samples");
    auto d = clock.stamp(1920, 10400000, 480, false, false, 5000);
    check(d.ptsMs == 1090 && d.discontinuity, "a missing packet starts again");
    auto e = clock.stamp(2400, 10500000, 480, true, false, 5000);
    check(e.ptsMs == 1100 && !e.discontinuity, "a contiguous packet survives a discontinuity flag it does not need");
    auto f = clock.stamp(2880, 10000000, 480, false, false, 5000);
    check(f.ptsMs == 1110 && !f.discontinuity, "a contiguous packet whose QPC ran backwards carries on by the samples");
    clock.reset(48000, 50);
    for (uint64_t i = 0; i < 32; ++i) clock.stamp(i * 480, 10000000 + i * 100000, 480, false, false, 1800);
    auto g = clock.stamp(15360, 14700000, 480, true, false, 1800);
    check(g.ptsMs == 1520 && g.discontinuity, "a marked break of a trusted QPC starts again");

    clock.reset(48000, 0);
    clock.stamp(0, 10000000, 480, false, false, 1010);
    auto future = clock.stamp(480, 13000000, 480, true, false, 1020);
    check(future.ptsMs == 1010 && !future.discontinuity, "a QPC time in the future cannot start a new epoch");
    auto bad = clock.stamp(999999, 0, 480, false, true, 1030);
    check(!bad.discontinuity && bad.ptsMs == 1020, "an uncertain position makes up no lost sound");
    check(!clock.stamp(1440, 10300000, 480, false, false, 1040).discontinuity, "valid timing goes on at the predicted position");
    auto pause = clock.stamp(1920, 12800000, 480, false, false, 1290);
    check(pause.discontinuity && pause.ptsMs == 1280, "a pause the host saw too starts a new epoch");

    clock.reset(44100, 25);
    clock.stamp(500, 10000000, 220, false, false, 1030);
    auto shortBlock = clock.stamp(720, 10049887, 221, false, false, 1040);
    auto next = clock.stamp(941, 10100000, 441, false, false, 1050);
    check(!shortBlock.discontinuity && !next.discontinuity && std::abs(shortBlock.ptsMs - (1025.0 + 220000.0 / 44100)) < 0.00001 &&
              std::abs(next.ptsMs - 1035.0) < 0.00001,
          "uneven 44.1 kHz packets go on by their sample count, without rounding or new epochs");

    WasapiPacketClock loopback(WasapiPacketClock::Input::Loopback);
    loopback.reset(48000, 0);
    loopback.stamp(0, 10000000, 480, false, false, 1010);
    check(loopback.stamp(480, 10100000, 480, true, false, 1020).discontinuity, "the loopback input keeps its explicit discontinuities");
    check(loopback.stamp(960, 10050000, 480, false, false, 1030).discontinuity, "the loopback input keeps its rule for a QPC that runs backwards");

    for (unsigned rate : {44100u, 48000u}) {
        for (int ppm : {-300, 300}) {
            WasapiPacketClock now; before::Clock old;
            const auto n = replay(now, rate, ppm), o = replay(old, rate, ppm);
            std::printf("rate=%u ppm=%d  now: epochs=%llu backwards=%llu final=%.3f ms worst=%.3f ms   before: epochs=%llu backwards=%llu\n",
                        rate, ppm, (unsigned long long)n.resets, (unsigned long long)n.backwards, n.finalErrorMs, n.maxErrorMs,
                        (unsigned long long)o.resets, (unsigned long long)o.backwards);
            check(o.resets > 100, "before: the jitter of a USB card started a new epoch many times in thirty minutes (the fault)");
            check(n.resets == 1 && n.backwards == 0, "now: one epoch for thirty minutes, the time never runs backwards");
            check(std::abs(n.finalErrorMs) < 0.2 && n.maxErrorMs < 1.0, "and the device's drift is followed to within a millisecond");
        }
    }
    std::printf("%s (%d failed)\n", failures ? "FAILED" : "ALL PASSED", failures);
    return failures ? 1 : 0;
}
