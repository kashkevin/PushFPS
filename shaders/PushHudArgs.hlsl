// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS Live HUD Lock + HUD Guard, fast path (stream "s13-hud"; pipeline/PushHudFastPass.h). One thread.
// counts: [0] lock tiles, [4] clean tiles (the pre-clean's list), [8] guard tiles (the guard compose's list), [12] the
// plan's cleaned pixels (what the budget is compared with), [16] restricted (kept from plan to plan), [20] tiles with a
// pixel of the mark's zone, [24] tiles with anything to rebuild before the budget, [32] / [48] / [64] the dispatch
// arguments of the lock's, the pre-clean's and the guard's sparse pass (one thread group per listed tile).
//   mode 0, before PushHudPlan: clears the counters (not [16]).
//   mode 1, after it: the restriction of THIS plan from this plan's own count (PushHudGuard.h pushHudGuardRestricted).
//   mode 2, after PushHudList: the dispatch arguments. No list is ever cut: the lists hold what the plan's rule kept.
RWByteAddressBuffer counts : register(u0);
cbuffer Constants : register(b0) {
    uint mode, maxGroups, budget, pad1;
    uint pad2, pad3, pad4, pad5;
};

[numthreads(1, 1, 1)]
void main() {
    if (mode == 0) {
        counts.Store4(0, uint4(0, 0, 0, 0));
        counts.Store2(20, uint2(0, 0));
        return;
    }
    if (mode == 1) {
        const uint wanted = counts.Load(12);
        uint restricted = counts.Load(16);
        if (wanted > budget) restricted = 1u;
        else if (wanted * 4u < budget * 3u) restricted = 0u;
        counts.Store(16, restricted);
        return;
    }
    const uint3 c = counts.Load3(0);
    counts.Store3(32, uint3(min(c.x, maxGroups), 1u, 1u));
    counts.Store3(48, uint3(min(c.y, maxGroups), 1u, 1u));
    counts.Store3(64, uint3(min(c.z, maxGroups), 1u, 1u));
}
