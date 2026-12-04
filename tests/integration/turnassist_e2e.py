#!/usr/bin/env python3
"""End-to-end engine test of Turn assist (stream "s13-turn"): runs the real engine (veyra_lowdelay_e2e_tests:
EngineController, EnhanceGraph, presenter) with the TEST-ONLY fake VFG on WARP and asserts from engine.log that the
graph hooks run as the switch says:

  taPan        3X, a 640 x 360 picture panned in a circle (about 16 px a frame), Turn assist on: [turn-assist] created;
               a state=executing line with pairs prepared, frames written and pairs ASSISTED; [settings-effect] shows
               turnAssist=on/run:running with turnAssisted > 0;
  taPanHud     the same with Live HUD Lock (HUD Guard's pre-clean before the shift, its compose after);
  taPan4       4X;
  taLowDelay   with the Lower delay row on: pairs are kept from the estimate (notOffered ... lower-delay), nothing is
               assisted;
  taOff        the switch off (the default): no [turn-assist] line at all, turnAssist=off in [settings-effect];
  taSmall      320 x 180, blurred noise panned about 16 px a frame (review 1 S5): whether frames are presented while pairs
               are assisted on this machine (a NOTE);
  taRefuse     the same clip with VEYRA_TEST_TURN_FORCE_REFUSE=2 (Package 19 T7): refused put-backs before and after the
               generator run, then Turn assist off for the session; frame generation stays on and presents frames.
  drPan        Detail restore (Package 19 stream "motion", off by default) on the pan: [detail-restore] created, frames
               restored in [settings-effect] (detailFrames > 0), generated frames presented, its GPU stages reported;
  drPanHud     the same with Live HUD Lock (the pass reads the HUD plan);
  drTurn       Detail restore with Turn assist on the small clip (its B is the aligned copy, the put-back moves the
               restored frame);
  drHigh       Package 19 B4: VFG quality High (mode 2, both positions "H") at 3X with Live HUD Lock, Turn assist and
               Detail restore: the graph runs with the High level selected (the fake VFG has no models: this is the
               graph's logic with that level, nothing about NVIDIA's High model or its GPU time).
  drToggle     Detail restore switched while playing (off, on at 4 s, off at 14 s, on at 18 s): every switch logged with
               its time, a live settings change each time and no graph rebuild, the passes created once (at the first
               switch-on) and reused, nothing recorded while it is off, frames restored while it is on.
  drLegacyHud  Detail restore with Live HUD Lock in Package 17's order (VEYRA_TEST_RP_LEGACY_HUD_FAST=1, review 1 S2 b):
               no HUD plan exists there, so Detail restore is not used with that graph (one warning, state 2, no passes
               made) and frame generation runs on.
  isoSwitch    the owner's test procedure: Detail restore on at 4 s, Turn assist on at 10 s, VFG quality Medium -> High at
               16 s, one at a time: each switch's [settings] line (with its time) names that one field only, the
               switches before it stay as they were, Detail restore's and Turn assist's own lines say when they
               switched. Package 20 stream "gpu" round 2: Turn assist is switched live too: its switch rebuilds nothing,
               its passes are made beside the engine after it, Detail restore's passes are not made again; the quality
               switch's rebuilt graph makes both again.
  isoSwitchLegacy  the same with VEYRA_TEST_RP_LEGACY_TURN_LIVE=1 (Package 19): the Turn assist switch rebuilds the graph,
               whose passes (Detail restore's and Turn assist's) are made again.
  taToggle     Package 20 stream "gpu" round 2: Turn assist switched while playing (off, on at 4 s, off at 10 s, on at 14 s),
               as drToggle: every switch logged with its time, a live settings change each time and no graph rebuild, its
               passes made once (beside the engine, after the first switch-on) and reused, no pair offered while it is
               off, pairs offered while it is on.
  taHdrPanHud  stream "s14-present" (T9): taPanHud on the pan clip as 10-bit PQ / BT.2020 replayed as an HDR10 card (the
               native HDR capture path, RTX Video HDR off): the same checks, and frame generation in R10G10B10A2.
  budgetOn     Package 20 stream "gpu" round 2 (pipeline/PushFeatureBudget.h): Detail restore and Turn assist on the small
               clip with their budget (the default): a [feature-budget] line with its counts (and detailAhead: real frames
               whose Detail restore layer was made after a Turn assist pair), frame generation never switched off, no error. On WARP every pair is slow, so the features may sit pairs out: reported, not
               asserted. The runs above test what the features do and set VEYRA_TEST_RP_LEGACY_FEATURE_BUDGET=1 (every
               pair runs them, as in Package 19): on WARP the budget would otherwise sit most pairs out.
Every run: no device removal, no [d3d12-debug] error, no ERROR line of turn-assist; the turn-assist runs and taOff also
that generated frames were presented. With Detail restore on, whether WARP presents generated frames is its speed (its
passes run on the CPU there and admission skips most pairs): reported, not asserted, and no evidence either way; those
runs assert instead that frames were restored and frame generation was never switched off. WARP with the fake VFG
proves that the hooks run and are safe; it says nothing about timing, picture quality or NVIDIA's generator.

  python turnassist_e2e.py --exe <veyra_lowdelay_e2e_tests.exe> --out <dir> [--runs taPan,...] [--seconds 24]

Uses lowdelay_e2e.py's runner and hudguard_e2e.py's pan clip (same folder). Exit code 0 only if every assertion passed.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lowdelay_e2e as base  # noqa: E402
import hudguard_e2e as hud  # noqa: E402

TURN = re.compile(r"\[(?:INFO |WARN |ERROR)\] \[turn-assist\] (.*)$")
EFFECT = re.compile(r"\[settings-effect\] (.*)$")
QUALITY = ["--quality", "5", "--sync", "tearing"]
# Package 20 stream "gpu" round 2: the runs that test what Turn assist and Detail restore do run them on every pair (their
# budget restored to Package 19): WARP is far slower than a card, so the budget would sit most pairs out there.
EVERY = {"VEYRA_TEST_RP_LEGACY_FEATURE_BUDGET": "1"}
# name: (clip, host arguments, environment, expectation)
RUNS = {
    "taPan": ("pan", ["--turn-assist"] + QUALITY, dict(EVERY), "assists"),
    "taPanHud": ("pan", ["--turn-assist", "--hud-lock"] + QUALITY, dict(EVERY), "assists"),
    "taPan4": ("pan", ["--turn-assist", "--multiplier", "4"] + QUALITY, dict(EVERY), "assists"),
    "taLowDelay": ("pan", ["--turn-assist", "--low-delay"] + QUALITY, {"VEYRA_TEST_PREDICT_FLOW": "zero", **EVERY}, "kept"),
    "taOff": ("pan", QUALITY, dict(EVERY), "off"),
    # Review 1 S5: a smaller picture (320 x 180) of a smooth non-repeating texture panned about 16 px a frame, so the
    # software renderer may keep up and present frames of assisted pairs. Reported (NOTE), not asserted.
    "taSmall": ("small", ["--turn-assist"] + QUALITY, dict(EVERY), "assists"),
    # Package 19 T7: every 2nd offered pair refuses its put-back (TEST ONLY), alternately before and after its generator
    # run; frame generation must stay on, Turn assist must go off for the session at the third refusal.
    "taRefuse": ("small", ["--turn-assist"] + QUALITY, {"VEYRA_TEST_TURN_FORCE_REFUSE": "2", **EVERY}, "refuse"),
    # Package 19 stream "motion": Detail restore alone, with Live HUD Lock, and with Turn assist.
    "drPan": ("pan", ["--detail-restore"] + QUALITY, dict(EVERY), "detail"),
    "drPanHud": ("pan", ["--detail-restore", "--hud-lock"] + QUALITY, dict(EVERY), "detail"),
    "drTurn": ("small", ["--detail-restore", "--turn-assist"] + QUALITY, dict(EVERY), "detail"),
    "drHigh": ("pan", ["--detail-restore", "--turn-assist", "--hud-lock", "--quality", "2", "--sync", "tearing"], dict(EVERY), "detail"),
    # Review 1 S2 (b): with Live HUD Lock in Package 17's order there is no HUD plan: Detail restore stays off with the graph.
    "drLegacyHud": ("pan", ["--detail-restore", "--hud-lock"] + QUALITY, {"VEYRA_TEST_RP_LEGACY_HUD_FAST": "1", **EVERY}, "legacyhud"),
    # Detail restore switched while playing (off at the start): live, no rebuild, passes made once and kept.
    "drToggle": ("pan", ["--detail-toggle-at", "4", "--detail-toggle-at", "14", "--detail-toggle-at", "18"] + QUALITY, dict(EVERY), "toggle"),
    # The owner's test procedure: each of the three switched on its own, the others untouched.
    "isoSwitch": ("pan", ["--quality", "1", "--sync", "tearing", "--detail-toggle-at", "4", "--turn-toggle-at", "10", "--quality-at", "16", "2"], dict(EVERY), "iso"),
    "isoSwitchLegacy": ("pan", ["--quality", "1", "--sync", "tearing", "--detail-toggle-at", "4", "--turn-toggle-at", "10", "--quality-at", "16", "2"],
                        {"VEYRA_TEST_RP_LEGACY_TURN_LIVE": "1", **EVERY}, "isolegacy"),
    # Package 20 stream "gpu" round 2: Turn assist switched while playing (off at the start): live, no rebuild, passes made once.
    "taToggle": ("pan", ["--turn-toggle-at", "4", "--turn-toggle-at", "10", "--turn-toggle-at", "14"] + QUALITY, dict(EVERY), "turntoggle"),
    # Stream "s14-present" (T9): with Live HUD Lock on the native HDR10 input path.
    "taHdrPanHud": ("hdrpan", ["--turn-assist", "--hud-lock"] + QUALITY,
                    {"VEYRA_TEST_ASSUME_HDR_DISPLAY": "1", "VEYRA_TEST_REPLAY_HDR10_CONTRACT": "1", **EVERY}, "assists"),
    # Package 20 stream "gpu" round 2: both features with their budget (the default).
    "budgetOn": ("small", ["--detail-restore", "--turn-assist"] + QUALITY, {}, "budget"),
}


def analyse(name: str, folder: Path, expect: str, checks: base.Checks, summary: dict) -> None:
    log = folder / "engine.log"
    text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else ""
    checks.check(bool(text), f"{name}: engine.log written", str(log))
    lines = [m.group(1) for raw in text.splitlines() for m in [TURN.search(raw)] if m]
    created = [m for m in lines if m.startswith("created turn assist")]
    states = [base.kv(m) for m in lines if m.startswith("state=")]
    raw_states = [m for m in lines if m.startswith("state=")]
    effects = [m.group(1) for raw in text.splitlines() for m in [EFFECT.search(raw)] if m]
    failures = [l for l in text.splitlines() if "[gpu-failure]" in l or "removedReason=0x887A" in l or "DXGI_ERROR_DEVICE_REMOVED" in l]
    debug_errors = [l for l in text.splitlines() if "[d3d12-debug]" in l and "[ERROR]" in l]
    turn_errors = [l for l in text.splitlines() if "[ERROR]" in l and "[turn-assist]" in l]
    checks.check(not failures, f"{name}: no device removal / GPU failure", failures[0][:300] if failures else "")
    checks.check(not debug_errors, f"{name}: no D3D12 debug-layer error", debug_errors[0][:300] if debug_errors else "")
    checks.check(not turn_errors, f"{name}: no ERROR line of turn-assist", turn_errors[0][:300] if turn_errors else "")
    if RUNS.get(name, ("",))[0] == "hdrpan":   # stream "s14-present" T9: the HDR10 input path
        checks.check("HDR input requires an explicit YUV HDR contract" not in text, f"{name}: the graph accepted the HDR10 clip", "")
        checks.check("format=24" in text, f"{name}: frame generation in R10G10B10A2 (24)", "")
    generated = max([int(base.number(base.kv(e).get("generatedPresented"), 0) or 0) for e in effects] or [0])
    # Where the time went on this machine (WARP: no evidence of timing on a real card, but it says whether the engine kept
    # up): the GPU stages of [fg-health], admission's last count, and the capture stage as [turn-assist] read it.
    med = lambda v: sorted(v)[len(v) // 2] if v else -1.0
    health = [base.kv(l.split("[fg-health]", 1)[1]) for l in text.splitlines() if "] [fg-health] " in l]
    admission = [base.kv(l.split("[live-fg-admission]", 1)[1]) for l in text.splitlines() if "] [live-fg-admission] " in l]
    stage = lambda key: med([float(base.number(h.get(key), -1.0)) for h in health if base.number(h.get(key), -1.0) is not None and float(base.number(h.get(key), -1.0)) >= 0])
    last = admission[-1] if admission else {}
    timing = (f"gpu_vfgCaptureP50Ms={stage('gpu_vfgCaptureP50Ms'):.2f} gpu_fg1P50Ms={stage('gpu_fg1P50Ms'):.2f} gpu_fg1P95Ms={stage('gpu_fg1P95Ms'):.2f} "
              f"gpu_baseTailP50Ms={stage('gpu_baseTailP50Ms'):.2f} admittedPairs={last.get('admittedPairs')} rejectedPairs={last.get('rejectedPairs')} "
              f"predictedMs(median)={med([float(base.number(a.get('predictedMs'), -1.0) or -1.0) for a in admission]):.2f} "
              f"turnAssistCaptureMs={[s.get('gpuVfgCaptureMs') for s in states]} generatedPresentedMax={generated}")
    checks.note(f"{name}: timing on this machine", timing)
    summary[name] = {"created": created, "states": states[-3:], "effect": effects[-1][:600] if effects else "", "timing": timing}
    fg_off = [l for l in text.splitlines() if "[backend-recovery]" in l and "disabled" in l]
    if expect == "legacyhud":
        lines_all = text.splitlines()
        refused = [l for l in lines_all if "[detail-restore] not used with this graph: Live HUD Lock runs in Package 17's order" in l]
        made = [l for l in lines_all if "[detail-restore] created" in l or "[detail-restore] passes ready" in l]
        legacy = [l for l in lines_all if "[hud-lock] Package 17's order" in l]
        detail_errors = [l for l in lines_all if "[ERROR]" in l and "[detail-restore]" in l]
        checks.check(bool(legacy), f"{name}: Live HUD Lock ran in Package 17's order", "")
        checks.check(bool(refused), f"{name}: Detail restore not used with that graph (one warning per graph)", f"{len(refused)} lines")
        checks.check(not made, f"{name}: no Detail restore passes made", made[0][:200] if made else "")
        checks.check(not detail_errors, f"{name}: no ERROR line of detail-restore", detail_errors[0][:300] if detail_errors else "")
        checks.check(not fg_off, f"{name}: frame generation was never switched off", fg_off[0][:200] if fg_off else "")
        checks.check(bool(effects) and "detailRestoreState=2" in effects[-1] and "detailFrames=0" in effects[-1],
                     f"{name}: [settings-effect] says detailRestoreState=2 and restored nothing", effects[-1][-300:] if effects else "no line")
        checks.note(f"{name}: generated frames presented (WARP's speed decides)", str(generated))
        return
    if expect in ("iso", "isolegacy"):
        lines_all = text.splitlines()
        detail_errors = [l for l in lines_all if "[ERROR]" in l and "[detail-restore]" in l]
        checks.check(not detail_errors, f"{name}: no ERROR line of detail-restore", detail_errors[0][:300] if detail_errors else "")
        checks.check(not fg_off, f"{name}: frame generation was never switched off", fg_off[0][:200] if fg_off else "")
        steps = [("detail restore switch", "detailRestore=1"), ("turn assist switch", "turnAssist=1"), ("quality switch", "vfgQuality=2")]
        at = []
        for host_text, field in steps:
            hosts = [i for i, l in enumerate(lines_all) if f"[e2e-host] {host_text}" in l]
            checks.check(len(hosts) == 1, f"{name}: the host switched {field.split('=')[0]} once", str(len(hosts)))
            if len(hosts) != 1:
                return
            at.append(hosts[0])
            after = [l for l in lines_all[hosts[0]:] if "] [settings] " in l and "changed=[" in l]
            first = after[0] if after else ""
            listed = re.search(r"changed=\[([^\]]*)\]", first).group(1) if first else None
            checks.check(listed == field, f"{name}: the [settings] line after the {field.split('=')[0]} switch names that field only",
                         first[-260:] if first else "no [settings] line after it")
            # engine.log lines begin with their UTC time, then the thread: "2026-12-03T04:15:07.340Z t=2964 [INFO ] ..."
            checks.check(bool(re.match(r"\s*\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d+)?Z\s", first)), f"{name}: that line carries its time", first[:40])
        # Detail restore's own line, with the time of the switch.
        dr_on = [i for i, l in enumerate(lines_all) if "[detail-restore] switched on live at" in l]
        checks.check(bool(dr_on) and dr_on[0] > at[0], f"{name}: Detail restore's switch logged with its time", lines_all[dr_on[0]][-200:] if dr_on else "no line")
        between = lambda a, b, key: any(key in l for l in lines_all[a:b])
        if expect == "isolegacy":
            # Package 19 (VEYRA_TEST_RP_LEGACY_TURN_LIVE=1): the rebuild for Turn assist kept Detail restore on: both passes made again.
            checks.check(between(at[1], at[2], "[detail-restore] created") and between(at[1], at[2], "[turn-assist] created"),
                         f"{name}: after the Turn assist switch the new graph has both Detail restore and Turn assist", "")
            rebuilt_by_ta = [l for l in lines_all[at[1]:at[2]] if "[settings] Applied revision=" in l]
            checks.check(bool(rebuilt_by_ta), f"{name}: the Turn assist switch rebuilt the graph (Package 19)", "")
        else:
            # Package 20 stream "gpu" round 2: switched live: no rebuild, its passes made beside the engine, Detail restore's kept.
            ta_on = [i for i, l in enumerate(lines_all) if "[turn-assist] switched on live at" in l]
            checks.check(bool(ta_on) and at[1] < ta_on[0] < at[2], f"{name}: Turn assist's switch logged with its time",
                         lines_all[ta_on[0]][-200:] if ta_on else "no line")
            checks.check(between(at[1], at[2], "[turn-assist] created") and between(at[1], at[2], "[turn-assist] passes ready for this graph"),
                         f"{name}: after the Turn assist switch its passes were made (beside the engine) and taken", "")
            checks.check(not between(at[1], at[2], "[detail-restore] created"), f"{name}: Detail restore's passes were not made again", "")
            # Round 3 (review 1 D3): Detail restore's aligned frame made with Turn assist's build, never inside a pair.
            checks.check(between(at[1], at[2], "[detail-restore] the aligned frame's pyramid and layer created (made beside the engine"),
                         f"{name}: Detail restore's aligned frame made beside the engine with Turn assist's passes", "")
            checks.check(not between(at[1], at[2], "first pair Turn assist aligned"), f"{name}: no buffer made at the first aligned pair", "")
            rebuilt_by_ta = [l for l in lines_all[at[1]:at[2]] if "[settings] Applied revision=" in l]
            checks.check(not rebuilt_by_ta, f"{name}: Turn assist's switch rebuilt nothing", rebuilt_by_ta[0][:200] if rebuilt_by_ta else "")
            live = [l for l in lines_all[at[1]:at[2]] if "[settings] live switch (read by the graph once per pair; no rebuild)" in l]
            checks.check(bool(live), f"{name}: Turn assist's switch was a live settings change", "")
        checks.check(between(at[2], len(lines_all), "[detail-restore] created") and between(at[2], len(lines_all), "[turn-assist] created"),
                     f"{name}: after the quality switch the new graph still has both", "")
        quality = [l for l in lines_all[at[2]:] if "[settings-effect]" in l]
        checks.note(f"{name}: [settings-effect] after the quality switch", quality[-1][-300:] if quality else "no window after it (about 10 s each)")
        rebuilt_by_dr = [l for l in lines_all[at[0]:at[1]] if "[settings] Applied revision=" in l]
        checks.check(not rebuilt_by_dr, f"{name}: Detail restore's switch rebuilt nothing", rebuilt_by_dr[0][:200] if rebuilt_by_dr else "")
        return
    if expect == "turntoggle":
        lines_all = text.splitlines()
        hosts = [i for i, l in enumerate(lines_all) if "[e2e-host] turn assist switch" in l]
        ons = [i for i, l in enumerate(lines_all) if "[turn-assist] switched on live at" in l]
        offs = [i for i, l in enumerate(lines_all) if "[turn-assist] switched off live at" in l]
        made = [i for i, l in enumerate(lines_all) if "[turn-assist] created" in l]
        ready = [i for i, l in enumerate(lines_all) if "[turn-assist] passes ready for this graph" in l]
        checks.check(not fg_off, f"{name}: frame generation was never switched off", fg_off[0][:200] if fg_off else "")
        checks.check(len(hosts) == 3, f"{name}: the host switched it three times", str(len(hosts)))
        checks.check(len(ons) == 2 and len(offs) == 1 and ons[0] < offs[0] < ons[1],
                     f"{name}: every switch logged by the graph with its time (on, off, on)", "; ".join(lines_all[i][-160:] for i in ons + offs)[:600])
        checks.check(len(made) == 1 and len(ready) == 1 and bool(ons) and ons[0] < made[0] and ons[0] < ready[0],
                     f"{name}: its passes were made once (beside the engine), after the first switch-on", f"created={len(made)} ready={len(ready)}")
        checks.check(len(ons) == 2 and "offered to the passes made before" in lines_all[ons[1]], f"{name}: switched on again, the passes made before are used",
                     lines_all[ons[1]][-200:] if len(ons) == 2 else "")
        offered_at = lambda i: int(re.search(r" offered=(\d+)", lines_all[i]).group(1)) if re.search(r" offered=(\d+)", lines_all[i]) else -1
        if len(ons) == 2 and offs:
            checks.check(offered_at(offs[0]) == offered_at(ons[1]), f"{name}: no pair offered while it was off (offered at the off and the next on switch)",
                         f"{offered_at(offs[0])} / {offered_at(ons[1])}")
            checks.check(offered_at(offs[0]) > 0, f"{name}: pairs were offered while it was on (offered at the off switch)", str(offered_at(offs[0])))
        live = [l for l in lines_all if "[settings] live switch (read by the graph once per pair; no rebuild)" in l]
        rebuilt = [l for l in lines_all[hosts[0]:] if "[settings] Applied revision=" in l] if hosts else []
        checks.check(len(live) == 3, f"{name}: each switch was a live settings change", str(len(live)))
        checks.check(not rebuilt, f"{name}: no graph rebuild after the first switch", rebuilt[0][:200] if rebuilt else "")
        switched_off = [s for s in raw_states if "switched-off:" in s]
        checks.note(f"{name}: [turn-assist] windows that counted pairs kept from it while switched off", str(len(switched_off)))
        checks.note(f"{name}: [settings-effect] windows (about 10 s each; a live switch starts no window of its own)",
                    str([m.group(1) for e in effects for m in [re.search(r"turnAssist=(\S+)", e)] if m]))
        # A 10-s window may end before the last switch-on (14 s) when the start is slow: reported, as in drToggle.
        checks.note(f"{name}: the last [settings-effect] line's turnAssist field", (re.search(r"turnAssist=\S+", effects[-1]) or [""])[0] if effects else "no line")
        return
    if expect == "budget":
        lines_all = text.splitlines()
        budget = [base.kv(l.split("[feature-budget]", 1)[1]) for l in lines_all if "] [feature-budget] " in l]
        errors = [l for l in lines_all if "[ERROR]" in l and ("[detail-restore]" in l or "[turn-assist]" in l)]
        checks.check(bool(budget), f"{name}: a [feature-budget] line (the budget of Detail restore and Turn assist ran)", str(len(budget)))
        checks.check(not errors, f"{name}: no ERROR line of detail-restore or turn-assist", errors[0][:300] if errors else "")
        checks.check(not fg_off, f"{name}: frame generation was never switched off", fg_off[0][:200] if fg_off else "")
        if budget:
            last = budget[-1]
            num = lambda k: int(float(base.number(last.get(k), 0) or 0))
            checks.check(num("detailRan") + num("detailAside") + num("turnRan") + num("turnAside") > 0,
                         f"{name}: the budget chose for pairs (ran + aside > 0)", json.dumps(last)[:300])
            checks.note(f"{name}: the budget's counts on this machine (WARP is slow: sitting pairs out is expected, not evidence)",
                        " ".join(f"{k}={last.get(k)}" for k in ("detailRan", "detailAside", "turnRan", "turnAside", "steppedAside", "cameBack",
                                                                 "tightMargins", "tightTails", "tightSlacks", "aside", "holdScale",
                                                                 "detailAhead", "detailAheadDropped", "detailAheadNoSlot")))
            checks.check(all(k in last for k in ("detailAhead", "detailAheadDropped", "detailAheadNoSlot")),
                         f"{name}: the line counts the layers made after a Turn assist pair (detailAhead, Dropped, NoSlot)", json.dumps(last)[:300])
        return
    if expect in ("detail", "toggle"):
        detail = [l for l in text.splitlines() if "[detail-restore]" in l]
        detail_errors = [l for l in detail if "[ERROR]" in l]
        checks.check(not detail_errors, f"{name}: no ERROR line of detail-restore", detail_errors[0][:300] if detail_errors else "")
        checks.check(not fg_off, f"{name}: frame generation was never switched off", fg_off[0][:200] if fg_off else "")
        # WARP's speed (its passes run on the CPU there; admission skips most pairs): reported, not asserted, no evidence.
        checks.note(f"{name}: generated frames presented with Detail restore on (WARP's speed decides; not evidence either way)",
                    f"largest generatedPresented in a [settings-effect] window: {generated}")
        checks.note(f"{name}: its GPU stages on this machine (WARP: logic, not timing)",
                    f"gpu_detailFirstP50Ms={stage('gpu_detailFirstP50Ms'):.2f} gpu_detailPairP50Ms={stage('gpu_detailPairP50Ms'):.2f} "
                    f"gpu_detail1P50Ms={stage('gpu_detail1P50Ms'):.2f} gpu_detail2P50Ms={stage('gpu_detail2P50Ms'):.2f} gpu_fg1P50Ms={stage('gpu_fg1P50Ms'):.2f}")
        if expect == "detail":
            # Review 1 M1: the readout covers everything in front of the first generated frame. detailFirst is one GPU span
            # from the pair's preparation to frame 1's end, so in every [fg-health] window its P50 is at least frame 1's.
            pairs = [(float(base.number(h.get("gpu_detailFirstP50Ms"), -1.0) or -1.0), float(base.number(h.get("gpu_detail1P50Ms"), -1.0) or -1.0))
                     for h in health]
            pairs = [(f, d) for f, d in pairs if f >= 0 and d >= 0]
            checks.check(bool(pairs) and all(f >= d for f, d in pairs), f"{name}: [fg-health] gpu_detailFirstP50Ms >= gpu_detail1P50Ms in every window",
                         str(pairs[:6]))
            fields = [e for e in effects if "detailRestore=on/" in e]
            checks.check(bool(fields) and all(" detailFirstGpuP95Ms=" in e and " detailSecondGpuP95Ms=" in e for e in fields),
                         f"{name}: [settings-effect] reports detailFirstGpuP95Ms (the first frame's whole span) and detailSecondGpuP95Ms",
                         fields[-1][-300:] if fields else "no line with the switch on")
    if expect == "toggle":
        lines_all = text.splitlines()
        hosts = [i for i, l in enumerate(lines_all) if "[e2e-host] detail restore switch" in l]
        ons = [i for i, l in enumerate(lines_all) if "[detail-restore] switched on live at" in l]
        offs = [i for i, l in enumerate(lines_all) if "[detail-restore] switched off live at" in l]
        created = [i for i, l in enumerate(lines_all) if "[detail-restore] created" in l]
        checks.check(len(hosts) == 3, f"{name}: the host switched it three times", str(len(hosts)))
        checks.check(len(ons) == 2 and len(offs) == 1 and ons[0] < offs[0] < ons[1],
                     f"{name}: every switch logged by the graph with its time (on, off, on)", "; ".join(lines_all[i][-160:] for i in ons + offs)[:600])
        checks.check(len(created) == 1 and bool(ons) and created[0] > ons[0], f"{name}: the passes were created once, after the first switch-on",
                     f"created lines={len(created)}")
        checks.check(len(ons) == 2 and "uses the passes made before" in lines_all[ons[1]], f"{name}: switched on again, the passes made before are used",
                     lines_all[ons[1]][-200:] if len(ons) == 2 else "")
        frames_at = lambda i: int(re.search(r" frames=(\d+)", lines_all[i]).group(1)) if re.search(r" frames=(\d+)", lines_all[i]) else -1
        if len(ons) == 2 and offs:
            checks.check(frames_at(offs[0]) == frames_at(ons[1]), f"{name}: nothing recorded while it was off (frames at the off and the next on switch)",
                         f"{frames_at(offs[0])} / {frames_at(ons[1])}")
            checks.check(frames_at(offs[0]) > 0, f"{name}: generated frames were restored while it was on (frames at the off switch)", str(frames_at(offs[0])))
        live = [l for l in lines_all if "[settings] live switch (read by the graph once per pair; no rebuild)" in l]
        rebuilt = [l for l in lines_all[hosts[0]:] if "[settings] Applied revision=" in l] if hosts else []
        checks.check(len(live) == 3, f"{name}: each switch was a live settings change", str(len(live)))
        checks.check(not rebuilt, f"{name}: no graph rebuild after the first switch", rebuilt[0][:200] if rebuilt else "")
        checks.note(f"{name}: [settings-effect] windows (about 10 s each; a live switch starts no window of its own)",
                    str([m.group(1) for e in effects for m in [re.search(r"detailRestore=(\S+)", e)] if m]))
        return
    if expect == "detail":
        checks.check(any("[detail-restore] created" in l for l in detail), f"{name}: [detail-restore] created", detail[0][:300] if detail else "no line")
        restored = max([int(base.number(base.kv(e).get("detailFrames"), 0) or 0) for e in effects] or [0])
        checks.check(restored > 0, f"{name}: [settings-effect] counts generated frames restored (detailFrames > 0)", str(restored))
        checks.check(bool(effects) and "detailRestore=on/" in effects[-1], f"{name}: the last [settings-effect] line says the switch is on",
                     effects[-1][:200] if effects else "no line")
        running = [e for e in effects if "detailRestore=on/run:running" in e]
        checks.note(f"{name}: windows with detailRestore=on/run:running (GPU samples of its stage)", f"{len(running)} of {len(effects)}")
        if "--turn-assist" in RUNS[name][1]:
            checks.check(bool(created), f"{name}: [turn-assist] created beside it", "; ".join(lines[:2])[:300])
        if "--quality" in RUNS[name][1] and RUNS[name][1][RUNS[name][1].index("--quality") + 1] == "2":
            checks.check(any("vfgQuality=2 vfgModelsAsSet=H" in e for e in effects), f"{name}: VFG quality High ([settings-effect] vfgQuality=2, models H)",
                         effects[-1][-400:] if effects else "no line")
            checks.note(f"{name}: models per position in the windows", str(sorted({m.group(1) for e in effects for m in [re.search(r"vfgModelsAsSet=(\S+)", e)] if m})))
        return
    if expect == "refuse":
        refused_before = [l for l in text.splitlines() if "[turn-assist] put-back refused before the generator run" in l]
        refused_after = [l for l in text.splitlines() if "[turn-assist] put-back refused after the generator run" in l]
        session_off = [i for i, l in enumerate(text.splitlines()) if "[turn-assist] off for the rest of this session" in l]
        fg_off = [l for l in text.splitlines() if "[backend-recovery]" in l and "disabled" in l]
        checks.check(bool(refused_before), f"{name}: a pair refused before its generator run ran without Turn assist", f"{len(refused_before)} lines")
        checks.check(bool(refused_after), f"{name}: a frame refused after the generator run was replaced by the real frame", f"{len(refused_after)} lines")
        checks.check(bool(session_off), f"{name}: Turn assist off for the session after the third refusal", f"{len(session_off)} lines")
        checks.check(not fg_off, f"{name}: frame generation was never switched off", fg_off[0][:200] if fg_off else "")
        lines_all = text.splitlines()
        after_off = [l for l in lines_all[session_off[0]:] if "[settings-effect]" in l] if session_off else []
        presented_after = max([int(base.number(base.kv(l.split("[settings-effect]", 1)[1]).get("generatedPresented"), 0) or 0) for l in after_off] or [0])
        checks.check(presented_after > 0, f"{name}: generated frames presented after Turn assist went off", f"largest generatedPresented after: {presented_after}")
        checks.check(any("turnAssistState=4" in l for l in after_off), f"{name}: [settings-effect] reports turnAssistState=4 (off for the session)",
                     after_off[-1][-300:] if after_off else "no line after")
        return
    if expect == "assists":
        # With the assist on WARP may not keep up (its passes run on the CPU there): the engine then offers a pair now and
        # then (budget probes) and shows few generated frames. That is this machine's speed, reported, not asserted.
        checks.note(f"{name}: generated frames presented with the assist on (largest window)", str(generated))
        summary.setdefault(name, {})["presented"] = generated
    else:
        checks.check(generated > 0, f"{name}: generated frames were presented", f"largest generatedPresented in a [settings-effect] window: {generated}")
    if expect == "off":
        checks.check(not lines, f"{name}: the switch off leaves no [turn-assist] line", "; ".join(lines[:2])[:200])
        checks.check(any("turnAssist=off/idle:off" in e for e in effects) and not any("turnAssist=on" in e for e in effects),
                     f"{name}: [settings-effect] says turnAssist=off", effects[-1][:200] if effects else "no line")
        return
    checks.check(bool(created), f"{name}: [turn-assist] created", "; ".join(lines[:2])[:300])
    checks.check(bool(states), f"{name}: a [turn-assist] window line was written", f"{len(lines)} lines")
    if not states:
        hud.excerpt(text)
        return
    num = lambda s, k: float(base.number(s.get(k), 0) or 0)
    best = max(states, key=lambda s: num(s, "assisted"))
    if expect == "assists":
        checks.check(any(s.get("state") == "executing" for s in states), f"{name}: state=executing in a window", str([s.get("state") for s in states]))
        checks.check(num(best, "pairsPrepared") > 0 and num(best, "framesWritten") > 0, f"{name}: pairs were estimated and frames written by the pass",
                     f"pairsPrepared={best.get('pairsPrepared')} framesWritten={best.get('framesWritten')}")
        # How many of the offered pairs the estimate assisted depends on how many the machine got to offer (on WARP a
        # pair now and then) and on the clip: reported per run, asserted over the pan runs together (main).
        reasons = [m.group(1) for raw in raw_states for m in [re.search(r"declined=(\S+)", raw)] if m]
        assisted = max([int(base.number(base.kv(e).get("turnAssisted"), 0) or 0) for e in effects] or [0])
        checks.note(f"{name}: pairs assisted", f"assisted={best.get('assisted')} of pairsRead={best.get('pairsRead')} medianShiftPx={best.get('medianShiftPx')} "
                    f"maxShiftPx={best.get('maxShiftPx')} declined per window={reasons} settings-effect turnAssisted(max)={assisted}")
        summary[name]["assisted"] = int(num(best, "assisted"))
        summary[name]["maxShiftPx"] = num(best, "maxShiftPx")
        # Review 1 S7: "running" only in a window that assisted a pair (asserted over the pan runs together, main).
        ran = [e for e in effects if "turnAssist=on/run:running" in e]
        summary[name]["running"] = bool(ran)
        checks.check(all(int(base.number(base.kv(e).get("turnAssisted"), 0) or 0) > 0 for e in ran),
                     f"{name}: [settings-effect] says running only in windows that assisted a pair", str(len(ran)))
    else:   # kept from the estimate by the graph's rule
        checks.check(all(num(s, "assisted") == 0 and num(s, "framesWritten") == 0 for s in states), f"{name}: nothing assisted while Lower delay may run",
                     str([(s.get("assisted"), s.get("framesWritten")) for s in states]))
        checks.check(any("(lower-delay:" in m for m in raw_states), f"{name}: the line names the reason (notOffered=n(lower-delay:n))",
                     str([s.get("notOffered") for s in states]))
        checks.check(not any("turnAssist=on/run:" in e for e in effects), f"{name}: [settings-effect] never says running", "")


def make_small_pan_clip(out: Path, seconds: int):
    """320 x 180, 30 FPS: blurred random noise (no repeating pattern) cropped 640 x 360 from 1920 x 1080 along a circle of
    radius 300 px every 2 s and scaled by one half: about 16 px a frame at 320 wide."""
    import shutil
    import subprocess
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        return None
    tex, clip = out / "small-texture.png", out / "pan-small-320x180-30.mp4"
    r = subprocess.run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "nullsrc=s=1920x1080:r=1", "-frames:v", "1",
                        "-vf", "geq=lum='random(1)*255':cb=128:cr=128,gblur=sigma=4,eq=contrast=4", str(tex)])
    if r.returncode != 0:
        return None
    vf = "crop=640:360:x='640+300*cos(PI*t)':y='360+300*sin(PI*t)',scale=320:180,format=yuv420p"
    r = subprocess.run([ffmpeg, "-v", "error", "-y", "-loop", "1", "-framerate", "30", "-i", str(tex), "-t", str(seconds + 10), "-vf", vf,
                        "-c:v", "libx264", "-preset", "veryfast", "-crf", "10", "-g", "30", str(clip)])
    return clip if r.returncode == 0 else None


def main(argv=None) -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe")
    ap.add_argument("--out", required=True)
    ap.add_argument("--seconds", type=int, default=24)
    ap.add_argument("--runs", default=",".join(RUNS))
    a = ap.parse_args(argv)
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    names = [n for n in a.runs.split(",") if n in RUNS]
    checks = base.Checks()
    if a.exe:
        clips = {"pan": hud.make_pan_clip(out, a.seconds)}
        if any(RUNS[n][0] == "small" for n in names):
            clips["small"] = make_small_pan_clip(out, a.seconds)
        if any(RUNS[n][0] == "hdrpan" for n in names):
            clips["hdrpan"] = hud.make_hdr_pan_clip(out, a.seconds)
        for n in names:
            kind, args, env_extra, _ = RUNS[n]
            if not clips.get(kind):
                checks.check(False, f"{n}: the {kind} clip could be made", "needs ffmpeg (libx264)")
                continue
            base.run_host(Path(a.exe), clips[kind], out / n, a.seconds, args, env_extra)
    summary = {}
    for n in names:
        if (out / n / "engine.log").exists():
            analyse(n, out / n, RUNS[n][3], checks, summary)
    pans = [summary[n] for n in names if RUNS[n][3] == "assists" and n in summary and "assisted" in summary[n]]
    if pans:
        checks.check(any(p["assisted"] > 0 for p in pans), "pan runs together: pairs of the circular pan were assisted", str([p["assisted"] for p in pans]))
        checks.check(any(p.get("running") for p in pans), "pan runs together: [settings-effect] turnAssist=on/run:running", str([p.get("running") for p in pans]))
        checks.check(all(p["maxShiftPx"] <= 48 for p in pans) and any(12 <= p["maxShiftPx"] for p in pans),
                     "pan runs together: the shift found is the pan's (about 16 px a frame, multiples of 12)", str([p["maxShiftPx"] for p in pans]))
    for n in names:
        if RUNS[n][3] == "assists" and n in summary:
            checks.note(f"{n}: frames presented while pairs were assisted (review 1 S5)",
                        f"assisted={summary[n].get('assisted')} generatedPresentedMax={summary[n].get('presented')} "
                        f"(both above 0 in one run: generated frames of that run were presented while some of its pairs were assisted)")
    summary["checks"] = checks.items
    (out / "summary-turnassist.json").write_text(json.dumps(summary, indent=2, default=str), encoding="utf-8")
    print(f"turnassist e2e: {len([c for c in checks.items if c['ok']])} passed, {checks.failed} failed", flush=True)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
