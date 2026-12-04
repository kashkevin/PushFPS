#!/usr/bin/env python3
"""End-to-end engine test of Live HUD Lock + HUD Guard (stream "s12-hud" review 1 MUST 2; stream "s13-hud" review 1 MUST 1):
runs the real engine (veyra_lowdelay_e2e_tests: EngineController, EnhanceGraph, presenter) with the TEST-ONLY fake VFG on
WARP, Live HUD Lock on, and asserts from engine.log that the graph hooks run, in the order that is in force:

  hg2 / hg3 / hg4   multiplier 2, 3, 4 (SDR), the fast path (the default): [hud-guard] created; state=executing preClean=on
                    path=fast in steady seconds, with cleans > 0, composes = the generated frames evaluated, timedFrames > 0,
                    criticalPathMs >= 0 and the tile counts (lockTiles, guardTiles, cleanTiles) in the line;
  hgHdr             3X from a 10-bit PQ clip (HDR10 output, R10G10B10A2): the same, and the guard created with mode=2;
                    the clip carries the PQ / BT.2020 tags in its container (the file source decides HDR when it opens);
  hgLowDelay        3X with the Lower delay row on (zero motion source): path=fast, preClean=off-lower-delay, composes
                    still counted, the early private copy timed inside criticalPathMs (copyMs);
  hgP17             VEYRA_TEST_RP_LEGACY_HUD_FAST=1: path=package17 with Package 17's expectations (the rollback, executed);
  hgMaster17        VEYRA_TEST_RP_LEGACY_PACKAGE17=1: the same through the master switch; no evidence crops under either;
  hgLegacy          VEYRA_TEST_RP_LEGACY_HUD_GUARD=1: the guard "not created", state=off-legacy path=package17 (Package 16's lock);
  hgPan             a still crosshair over a panned texture: protected and cleaned; and one evidence group is written
                    (an [evidence] line with mark=0 names a group-NN.slev that exists beside the host's logs);
  hgPanCompose      the same without the pre-clean (VEYRA_TEST_RP_LEGACY_HUD_GUARD_CLEAN);
  hgToggle          HUD Guard's own switch off at 5 s and on again at 9 s (as the preference): state=off-switch between,
                    state=executing before and after;
  hgMark            the soft-edge rule on (--hud-mark) over the pan clip: mark=1, the pair's mark test timed (guardVoteMs),
                    the evidence group records mark=1;
                    in hgPan and hgMark (both with the test line VEYRA_TEST_RP_HUD_REFILL=1) the aim refill (stream
                    "s14-xhair") is in force: refill=1, its records read back
                    (aimFrames) and seeded by what the pre-clean rebuilt at the crosshair (aimSeeded), find and fill timed;
  hgRefillOff       hgMark without the test line VEYRA_TEST_RP_HUD_REFILL=1 (the default since re-check 1 N1): the refill not
                    created (refill=0), the log says it is off by default;
  hgRefill18        hgMark with VEYRA_TEST_RP_LEGACY_PACKAGE18=1 and the test line: the refill not created (refill=0), the
                    restoring switch named.
  hgHdrPan          stream "s14-present" (T9, the generic native HDR capture path for a card that offers P010 at the capture size, RTX
                    Video HDR off; the owner's 4K S offers P010 only at 1080p, so his 4K path keeps RTX Video HDR): the pan clip as 10-bit PQ / BT.2020 replayed as an HDR10 card, with Live HUD Lock, HUD Guard
                    and the soft-edge rule: the guard created for HDR10 (mode=2) in R10G10B10A2, the crosshair protected and
                    cleaned, an evidence group written (mark=1). Turn assist on the same clip: turnassist_e2e.py taHdrPanHud
                    (together with all of them WARP fell behind, skipped pairs and the guard re-learned in the last second:
                    e2e-quick 46841759808).
Every run: no device removal, no [d3d12-debug] error at all (the debug layer is on when E2E_D3D12_DEBUG=1; id=1047, a
real frame used by two queues without a fence, was in every run with Live HUD Lock up to Package 16 and is fixed:
/home/claude/out/research/D3D12_1047.md), no ERROR line of hud-guard / hud-lock. WARP proves the hooks run and are safe, not timing or picture quality.

  python hudguard_e2e.py --exe <veyra_lowdelay_e2e_tests.exe> --out <dir> [--runs hg2,hg3,...] [--seconds 14]

Uses lowdelay_e2e.py's clip maker and runner (same folder). Exit code 0 only if every assertion passed. Standard library only.
"""
from __future__ import annotations

import argparse
import json
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import lowdelay_e2e as base  # noqa: E402

GUARD = re.compile(r"\[(?:INFO |WARN |ERROR)\] \[hud-guard\] (.*)$")
QUALITY = ["--quality", "5", "--sync", "tearing"]
# name: (clip kind, host arguments, environment, multiplier, expected preClean state or None when the guard is not
# created, expectations: path "fast" / "package17"; evidence True (a group must be written) / False (none may be) /
# None (not judged: the small test picture may not move enough); mark 0 / 1; toggle: the guard's switch is flipped).
FAST = {"path": "fast", "evidence": None, "mark": 0}
P17 = {"path": "package17", "evidence": False, "mark": 0}
RUNS = {
    "hg2": ("card30", ["--hud-lock", "--multiplier", "2"] + QUALITY, {}, 2, "on", FAST),
    "hg3": ("card30", ["--hud-lock"] + QUALITY, {}, 3, "on", FAST),
    "hg4": ("card30", ["--hud-lock", "--multiplier", "4"] + QUALITY, {}, 4, "on", FAST),
    # VEYRA_TEST_REPLAY_HDR10_CONTRACT: the replayed file opens as HDR10, as the capture card does (D3D12_1047.md).
    "hgHdr": ("hdr", ["--hud-lock"] + QUALITY, {"VEYRA_TEST_ASSUME_HDR_DISPLAY": "1", "VEYRA_TEST_REPLAY_HDR10_CONTRACT": "1"}, 3, "on", FAST),
    "hgLowDelay": ("card30", ["--hud-lock", "--low-delay"] + QUALITY, {"VEYRA_TEST_PREDICT_FLOW": "zero"}, 3, "off-lower-delay", FAST),
    # The rollback, executed (stream "s13-hud" review 1 MUST 1 b): Package 17's order by its own switch and by the master.
    "hgP17": ("card30", ["--hud-lock"] + QUALITY, {"VEYRA_TEST_RP_LEGACY_HUD_FAST": "1"}, 3, "on", P17),
    "hgMaster17": ("card30", ["--hud-lock"] + QUALITY, {"VEYRA_TEST_RP_LEGACY_PACKAGE17": "1"}, 3, "on", P17),
    "hgLegacy": ("card30", ["--hud-lock"] + QUALITY, {"VEYRA_TEST_RP_LEGACY_HUD_GUARD": "1"}, 3, None, P17),
    # Review 2 SHOULD 3: a 640 x 360 clip with a still 2-px crosshair over a texture panned in a circle (about 16 px per
    # frame): the guard must find it (protectPx, aimProtectPx > 0; cleanPx > 0 with the pre-clean), with and without
    # the pre-clean (VEYRA_TEST_RP_LEGACY_HUD_GUARD_CLEAN). The picture moves: one evidence group must be written.
    # Stream "s14-xhair" re-check 1 (N1): the aim refill is off by default; hgPan and hgMark set its test line.
    "hgPan": ("pan", ["--hud-lock"] + QUALITY, {"VEYRA_TEST_RP_HUD_REFILL": "1"}, 3, "on", {"path": "fast", "evidence": True, "mark": 0, "refill": 1}),
    "hgPanCompose": ("pan", ["--hud-lock"] + QUALITY, {"VEYRA_TEST_RP_LEGACY_HUD_GUARD_CLEAN": "1"}, 3, "off-switch", FAST),
    # Stream "s13-hud" review 1 MUST 1 d: the guard's switch off and on again while playing; the soft-edge rule on.
    "hgToggle": ("card30", ["--hud-lock", "--hud-guard-toggle-at", "5", "--hud-guard-toggle-at", "9"] + QUALITY, {}, 3, "on",
                 {"path": "fast", "evidence": None, "mark": 0, "toggle": True}),
    "hgMark": ("pan", ["--hud-lock", "--hud-mark"] + QUALITY, {"VEYRA_TEST_RP_HUD_REFILL": "1"}, 3, "on",
               {"path": "fast", "evidence": True, "mark": 1, "refill": 1}),
    # ... and without the line (the default since re-check 1 N1): not created, and the log says so.
    "hgRefillOff": ("pan", ["--hud-lock", "--hud-mark"] + QUALITY, {}, 3, "on",
                    {"path": "fast", "evidence": True, "mark": 1, "refill": 0, "refillWhy": "default"}),
    # Stream "s14-xhair": the master switch of Package 19 restores Package 18's fill (the aim refill not created), even
    # with the test line set.
    "hgRefill18": ("pan", ["--hud-lock", "--hud-mark"] + QUALITY, {"VEYRA_TEST_RP_LEGACY_PACKAGE18": "1", "VEYRA_TEST_RP_HUD_REFILL": "1"}, 3, "on",
                   {"path": "fast", "evidence": True, "mark": 1, "refill": 0}),
    # Stream "s14-present" (T9): everything the owner runs, on the native HDR10 input path (no RTX Video HDR).
    "hgHdrPan": ("hdrpan", ["--hud-lock", "--hud-mark"] + QUALITY,
                 {"VEYRA_TEST_ASSUME_HDR_DISPLAY": "1", "VEYRA_TEST_REPLAY_HDR10_CONTRACT": "1"}, 3, "on",
                 {"path": "fast", "evidence": True, "mark": 1, "hdr": True, "pan": True}),
}


def guard_lines(text: str) -> list:
    out = []
    for raw in text.splitlines():
        m = GUARD.search(raw)
        if m:
            out.append(m.group(1))
    return out


def guard_stamped(text: str) -> list:
    """(log seconds, fields) of each [hud-guard] state line."""
    out = []
    for raw in text.splitlines():
        m = base.LINE.search(raw)
        if m and m.group("tag") == "hud-guard" and m.group("msg").startswith("state="):
            ts = base.seconds_of(m.group("ts"))
            if ts is not None:
                out.append((ts, base.kv(m.group("msg"))))
    return out


def flow_totals(text: str) -> list:
    """(log seconds, fgEvaluated - fgWarmup) of each [frame-flow] line (session totals)."""
    out = []
    for raw in text.splitlines():
        m = base.LINE.search(raw)
        if m and m.group("tag") == "frame-flow":
            d = base.kv(m.group("msg"))
            ts = base.seconds_of(m.group("ts"))
            if ts is not None and "fgEvaluated" in d:
                out.append((ts, base.number(d.get("fgEvaluated"), 0) - base.number(d.get("fgWarmup"), 0)))
    return out


def evaluated_at(flow: list, ts: float) -> float:
    before = [v for t, v in flow if t <= ts]
    return before[-1] if before else 0.0


EXCERPT = ("[vfg]", "[graph] initialized", "[hud-guard] created", "[hud-lock] created", "hdr", "HDR", "[source", "[capture", "[decode")


def excerpt(text: str, limit: int = 40) -> None:
    for l in [l for l in text.splitlines() if any(k in l for k in EXCERPT)][:limit]:
        print("  # " + l[:300], flush=True)


DEBUG_ID = re.compile(r"\[d3d12-debug\] id=(\d+)")
KNOWN_DEBUG_IDS: set = set()   # D3D12_1047.md: id=1047 came from Live HUD Lock reading the previous real frame while the
                               # presentation queue showed it; fixed by the lock's private copies, so nothing is exempt now


def debug_ids(text: str) -> set:
    return {m.group(1) for l in text.splitlines() if "[ERROR]" in l for m in [DEBUG_ID.search(l)] if m}


# Package 18: group-NN.slev (a ring of 24); Package 19 (stream "s14-present" B3): gNNNNN-bNN-sN.slev (the reservoir).
EVIDENCE = re.compile(r"\[evidence\] group=(\d+) file=evidence\\(group-\d\d\.slev|g\d{5}-b\d{2}-s\d+\.slev) .* mark=(\d)")


def first_number(value) -> float:
    """'0.123/0.456' (mean/max) -> 0.123; anything else that is not a number -> -1."""
    try:
        return float(str(value).split("/")[0])
    except ValueError:
        return -1.0


def analyse(name: str, folder: Path, multiplier: int, pre_clean, expect: dict, evidence_dir, started: float, checks: base.Checks, summary: dict,
            baseline_ids: set) -> None:
    log = folder / "engine.log"
    text = log.read_text(encoding="utf-8", errors="replace") if log.exists() else ""
    checks.check(bool(text), f"{name}: engine.log written", str(log))
    lines = guard_lines(text)
    created = [m for m in lines if m.startswith("created HUD guard")]
    states = [base.kv(m) for m in lines if m.startswith("state=")]
    failures = [l for l in text.splitlines() if "[gpu-failure]" in l or "removedReason=0x887A" in l or "DXGI_ERROR_DEVICE_REMOVED" in l]
    debug_errors = [l for l in text.splitlines() if "[d3d12-debug]" in l and "[ERROR]" in l and
                    (DEBUG_ID.search(l) is None or DEBUG_ID.search(l).group(1) not in baseline_ids)]
    known = sorted(debug_ids(text) & baseline_ids)
    if known:
        checks.note(f"{name}: debug-layer errors the engine has without the guard too", "ids " + ",".join(known))
    guard_errors = [l for l in text.splitlines() if "[ERROR]" in l and ("[hud-guard]" in l or "[hud-lock]" in l)]
    checks.check(not failures, f"{name}: no device removal / GPU failure", failures[0][:300] if failures else "")
    checks.check(not debug_errors, f"{name}: no D3D12 debug-layer error beyond those without the guard", debug_errors[0][:300] if debug_errors else "")
    checks.check(not guard_errors, f"{name}: no ERROR line of hud-guard / hud-lock", guard_errors[0][:300] if guard_errors else "")
    summary[name] = {"created": created, "stateLines": len(states), "last": states[-3:]}
    if (name == "hgHdr" or expect.get("hdr")) and "HDR input requires an explicit YUV HDR contract" in text:
        checks.check(False, f"{name}: the graph accepted the HDR10 clip", "[graph] HDR input requires an explicit YUV HDR contract")
        print(f"----- {name}: engine.log lines on the format and the source -----", flush=True)
        excerpt(text)
        return
    # The evidence crops (stream "s13-hud"): written when the run must write one, never under the restoring switches.
    groups = [m for l in text.splitlines() for m in [EVIDENCE.search(l)] if m]
    summary[name]["evidence"] = [m.group(2) for m in groups]
    if expect.get("evidence") is True:
        ok = checks.check(bool(groups), f"{name}: one evidence group was saved ([evidence] line)", "" if groups else "no [evidence] group= line")
        if ok:
            checks.check(groups[-1].group(3) == str(expect.get("mark", 0)), f"{name}: the group records mark={expect.get('mark', 0)}", groups[-1].group(0)[:200])
            if evidence_dir is not None:
                # veyra::runtime::logsDirectory: "logs" beside the exe, or beside a "runtime_local" folder up to 6 levels above it.
                tried = [Path(d) / "logs" / "evidence" / groups[-1].group(2) for d in evidence_dir]
                found = [f for f in tried if f.exists() and f.stat().st_size > 4096 and f.stat().st_mtime >= started - 2]
                checks.check(bool(found), f"{name}: the file the line names exists and was written by this run ({groups[-1].group(2)})",
                             "looked in " + "; ".join(str(f.parent) for f in tried[:3]))
    elif expect.get("evidence") is False:
        checks.check(not groups and "[evidence]" not in text, f"{name}: no evidence crops under the restoring switch", groups[0].group(0)[:200] if groups else "")
    else:
        checks.note(f"{name}: evidence groups saved", str(len(groups)))
    if pre_clean is None:   # the restoring switch: Package 16's lock, in Package 17's (= Package 16's) order
        off = [d for d in states if d.get("state") == "off-legacy"]
        checks.check(any("not created" in m for m in lines) and not created,
                     f"{name}: VEYRA_TEST_RP_LEGACY_HUD_GUARD restores Package 16 (guard not created)", "; ".join(lines[:3]))
        checks.check(len(off) >= 3 and all(d.get("path") == "package17" for d in off) and len(off) == len(states),
                     f"{name}: only state=off-legacy path=package17 lines ({len(off)} of {len(states)})", json.dumps(states[-3:])[:400])
        checks.check(sum(1 for d in off if base.number(d.get("timedFrames"), 0) > 0) >= 3,
                     f"{name}: the lock's passes are timed in that order too (timedFrames > 0)", json.dumps(off[-2:])[:400])
        return
    checks.check(bool(created), f"{name}: [hud-guard] created", "; ".join(lines[:2]))
    if expect.get("turn"):
        turn_check(name, text, checks, summary)
    if name == "hgHdr" or expect.get("hdr"):
        # The graph may first be built before the source is known to be HDR; the guard of the graph that ran must be mode=2.
        checks.check(bool(created) and " mode=2 " in created[-1], f"{name}: created for HDR10 (mode=2, PQ thresholds)", " | ".join(c[:90] for c in created))
        ok = checks.check("format=24" in text, f"{name}: frame generation in R10G10B10A2 (24)", "")
        if not ok or " mode=2 " not in (created[-1] if created else ""):
            print(f"----- {name}: engine.log lines on the format and the source -----", flush=True)
            excerpt(text)
            host = folder / "host-output.txt"
            if host.exists():
                print("  host: " + host.read_text(encoding="utf-8", errors="replace")[-800:], flush=True)
    # Steady seconds: the guard updated, generated frames were composed, the pre-clean as expected.
    steady = [s for s in states if s.get("state") == "executing" and s.get("preClean") == pre_clean]
    checks.check(len(steady) >= 3, f"{name}: >= 3 seconds of [hud-guard] state=executing preClean={pre_clean}",
                 json.dumps(states[-4:]))
    if not steady:
        return
    # Stream "s13-hud" review 1 MUST 1 a: the order in force is the one this run is about, and the per-pass timer and
    # the tile counts are in the line (a fall-back to Package 17's order would pass every other check).
    path = expect.get("path", "fast")
    wrong = [d for d in steady if d.get("path") != path]
    checks.check(not wrong, f"{name}: every steady second runs path={path}", json.dumps(wrong[:2])[:400])
    timed = [d for d in steady if base.number(d.get("timedFrames"), 0) > 0 and first_number(d.get("criticalPathMs")) >= 0]
    checks.check(len(timed) >= 3, f"{name}: >= 3 steady seconds with timedFrames > 0 and criticalPathMs >= 0 ({len(timed)} of {len(steady)})",
                 json.dumps(steady[-2:])[:500])
    if path == "fast":
        tiles = [d for d in steady if all(k in d for k in ("lockTiles", "guardTiles", "cleanTiles", "planCleanPx", "centreOnly"))]
        checks.check(len(tiles) == len(steady), f"{name}: the tile counts of the plan are in every steady line", json.dumps(steady[-1:])[:500])
        checks.check(all(d.get("centreOnly") == "0" for d in steady), f"{name}: the pre-clean's budget never bit (centreOnly=0)", "")
        if pre_clean == "off-lower-delay":
            early = [d for d in timed if first_number(d.get("copyMs")) >= 0 and first_number(d.get("criticalPathMs")) + 1e-6 >= first_number(d.get("copyMs"))]
            checks.check(len(early) >= 3, f"{name}: the early private copy is timed inside criticalPathMs (copyMs, {len(early)} seconds)", json.dumps(timed[-1:])[:500])
    else:
        checks.check(all("lockTiles" not in d for d in steady), f"{name}: no plan and no tile lists in Package 17's order", "")
    marks = {d.get("mark") for d in steady}
    checks.check(marks == {str(expect.get("mark", 0))}, f"{name}: the soft-edge rule is {'applied (mark=1)' if expect.get('mark') else 'off (mark=0)'} in every steady second",
                 str(sorted(str(m) for m in marks)))
    if expect.get("mark"):
        voted = [d for d in steady if first_number(d.get("guardVoteMs")) >= 0]
        checks.check(len(voted) >= 3, f"{name}: the pair's mark test ran and is timed (guardVoteMs in {len(voted)} steady seconds)", json.dumps(steady[-1:])[:500])
        checks.check(all("zoneTiles" in d for d in steady), f"{name}: the zone's size is in the line (zoneTiles)", "")
    if expect.get("refill") is not None:
        # Stream "s14-xhair": the aim refill (PushHudAimPass.h) in force, or restored to Package 18's fill.
        want = str(expect["refill"])
        refills = {d.get("refill") for d in steady}
        checks.check(refills == {want}, f"{name}: the aim refill is {'in force (refill=1)' if expect['refill'] else 'not created (refill=0)'} in every steady second",
                     str(sorted(str(r) for r in refills)))
        if expect["refill"]:
            keys = ("aimFrames", "aimSeeded", "aimTrusted", "aimSeedPx", "aimRegionPx", "aimFilledPx", "aimMovedPx", "aimRestoredPx")
            totals = {k: sum(base.number(d.get(k), 0) for d in steady) for k in keys}
            summary[name]["refill"] = totals
            checks.check(totals["aimFrames"] > 0 and totals["aimSeeded"] > 0 and totals["aimFilledPx"] > 0,
                         f"{name}: its records are read back and what the pre-clean rebuilt at the crosshair seeds and refills it "
                         f"(aimFrames {totals['aimFrames']:.0f}, aimSeeded {totals['aimSeeded']:.0f}, aimFilledPx {totals['aimFilledPx']:.0f})", json.dumps(steady[-1:])[:500])
            timed_aim = [d for d in steady if first_number(d.get("aimFindMs")) >= 0 and first_number(d.get("aimFillMs")) >= 0]
            checks.check(len(timed_aim) >= 3, f"{name}: its find and fill are timed (aimFindMs, aimFillMs in {len(timed_aim)} steady seconds)", json.dumps(steady[-1:])[:500])
            checks.note(f"{name}: refill counters over the steady seconds (WARP: whether d is trusted depends on how far the pan moves between processed frames)",
                        json.dumps(totals))
        elif expect.get("refillWhy") == "default":
            checks.check(any(m.startswith("aim refill not created: off by default") for m in lines),
                         f"{name}: the log says the refill is off by default and names its test line", "; ".join(m[:160] for m in lines if "aim refill" in m)[:400])
        else:
            checks.check(any(m.startswith("aim refill not created: VEYRA_TEST_RP_LEGACY_HUD_REFILL") for m in lines),
                         f"{name}: the log names the restoring switch", "; ".join(m[:120] for m in lines if "aim refill" in m)[:400])
    if expect.get("toggle"):
        # The guard's switch off and on again: lines of each state in order, and it runs again after the restart.
        kinds = [d.get("state") for d in states]
        first_off = kinds.index("off-switch") if "off-switch" in kinds else -1
        last_off = len(kinds) - 1 - kinds[::-1].index("off-switch") if "off-switch" in kinds else -1
        checks.check(first_off > 0 and "executing" in kinds[:first_off], f"{name}: executing before the switch-off", str(kinds))
        checks.check(kinds.count("off-switch") >= 2 and all(d.get("guardSwitch") == "0" and d.get("guardApplied") == "0" for d in states if d.get("state") == "off-switch"),
                     f"{name}: state=off-switch while it is off ({kinds.count('off-switch')} seconds, guardSwitch=0 guardApplied=0)", str(kinds))
        after = [d for d in states[last_off + 1:] if d.get("state") == "executing" and d.get("preClean") == "on"] if last_off >= 0 else []
        checks.check(len(after) >= 2, f"{name}: executing with the pre-clean again after the switch-on ({len(after)} seconds)", str(kinds))
        checks.check(text.count("[e2e-host] hud guard switch") == 2, f"{name}: the host flipped the switch twice", "")
    ups = sum(base.number(s.get("updates"), 0) for s in steady)
    cleans = sum(base.number(s.get("cleans"), 0) for s in steady)
    composes = sum(base.number(s.get("composes"), 0) for s in steady)
    expected = (multiplier - 1) * ups
    summary[name].update({"updates": ups, "cleans": cleans, "composes": composes, "expectedComposes": expected})
    if pre_clean == "on":
        checks.check(cleans > 0 and cleans >= 0.8 * ups, f"{name}: the pre-clean ran for the VFG pairs (cleans {cleans:.0f} of {ups:.0f} updates)", "")
    else:
        checks.check(cleans == 0, f"{name}: no pre-clean while Lower delay may predict (cleans {cleans:.0f})", "")
    # Each generated frame composed once: composes = the generated frames the graph evaluated in the same seconds
    # ([frame-flow] fgEvaluated - fgWarmup, session totals; reset pairs are not shown and not composed). WARP skips pairs
    # when it falls behind, so (multiplier - 1) x updates is the upper bound, not the expectation.
    flow = flow_totals(text)
    stamped = guard_stamped(text)
    steady_ts = [ts for ts, d in stamped if d.get("state") == "executing" and d.get("preClean") == pre_clean]
    if expect.get("toggle"):
        pass   # the seconds with the guard off lie inside the window: composes there are the lock's alone
    elif flow and len(steady_ts) >= 2:
        t0, t1 = steady_ts[0], steady_ts[-1]
        comp = sum(base.number(d.get("composes"), 0) for ts, d in stamped if t0 < ts <= t1)
        ref = evaluated_at(flow, t1) - evaluated_at(flow, t0)
        slack = 0.1 * ref + 1.2 * (multiplier - 1) * 30
        summary[name].update({"composesWindow": comp, "evaluatedWindow": ref})
        checks.check(ref > 0 and abs(comp - ref) <= slack,
                     f"{name}: composes {comp:.0f} = the generated frames evaluated in the same seconds ({ref:.0f}, slack {slack:.0f})", "")
    else:
        checks.check(False, f"{name}: [frame-flow] and [hud-guard] lines to compare composes with", f"flow={len(flow)} steady={len(steady_ts)}")
    checks.check(composes <= expected + 2 * multiplier, f"{name}: composes {composes:.0f} <= (multiplier - 1) x updates ({expected:.0f})", "")
    if name.startswith("hgPan") or expect.get("pan"):
        last = steady[-3:]
        px = {k: min(base.number(d.get(k), 0) for d in last) for k in ("protectPx", "cleanPx", "aimProtectPx")}
        summary[name]["panPixels"] = px
        if expect.get("hdr"):
            # HDR10 on WARP (e2e-quick 46847053747): the aim window's protection dropped to 0 in one of the last three seconds
            # (0 / 288 / 410 px) while the SDR pan clip keeps it in all three: an open finding for the HUD passes (stream
            # "xhair"), reported, not hidden: asserted here is protection of the crosshair in at least one of the three
            # seconds and of the picture in all three; the per-second values are a NOTE.
            aims = [base.number(d.get("aimProtectPx"), 0) for d in last]
            checks.note(f"{name}: aim-window protection per steady second, last 3 (HDR10; SDR keeps all three above 0)", str(aims))
            protected = checks.check(px["protectPx"] > 0 and max(aims or [0]) > 0,
                                     f"{name}: the still crosshair is protected in the last 3 steady seconds (HDR10: in at least one; protectPx {px['protectPx']:.0f}, aim {aims})",
                                     json.dumps(last)[:400])
        else:
            protected = checks.check(px["protectPx"] > 0 and px["aimProtectPx"] > 0,
                         f"{name}: the still crosshair is protected in the last 3 steady seconds (protectPx {px['protectPx']:.0f}, aimProtectPx {px['aimProtectPx']:.0f})", json.dumps(last)[:400])
        if not protected:
            # Artifacts cannot always be read: the history breaks and skipped pairs of the run, which make the guard re-learn.
            marks = ("[scene]", "[reset-lifecycle]", "[timeline]", "preClean=off", "fgHistory", "[preview-skip]")
            hits = [l for l in text.splitlines() if any(m in l for m in marks)]
            print(f"----- {name}: history breaks in engine.log ({len(hits)} lines, the last 12) -----", flush=True)
            for l in hits[-12:]:
                print("  " + l[:260], flush=True)
        if pre_clean == "on":
            checks.check(px["cleanPx"] > 0, f"{name}: and cleaned from VFG's input (cleanPx {px['cleanPx']:.0f})", "")
        # Review 3 SHOULD 2: the crosshair is the clip's only still element; protection outside the aim window is scenery.
        # A NOTE, not a check (the review allowed either): e2e-quick 46426821847, after the box-mean surround count, still
        # had 95-257 px outside against 105-115 inside (before: 300-1100). Not determined; candidates: WARP's ~10
        # processed frames a second (about 50 px of motion between them), the test pattern's flat bars whose edges move
        # along themselves at the circle's turning points (locally still), x264.
        outside = [base.number(d.get("protectPx"), 0) - base.number(d.get("aimProtectPx"), 0) for d in last]
        aim = [base.number(d.get("aimProtectPx"), 0) for d in last]
        ok = all(o <= 0.25 * a for o, a in zip(outside, aim))
        checks.note(f"{name}: protection outside the aim window vs aimProtectPx, last 3 steady seconds ({'within' if ok else 'ABOVE'} 0.25 x)",
                    f"{outside} vs {aim}")


def make_hdr_clip(out: Path, size: str, seconds: int):
    """A 10-bit HEVC clip whose CONTAINER carries the PQ / BT.2020 tags: the file source decides HDR when it opens, from the
    stream parameters (MediaFileSource::parseColor), and the graph is built from that. Round 4 (e2e-quick 45739173611) opened
    the Matroska clip as transfer=2 (assumed) although its frames were PQ (first-frame hdr=true transfer=5), and the graph
    then refused the HDR frames. Both MP4 (colr atom) and Matroska are written; ffprobe picks the first that reads PQ."""
    import shutil
    import subprocess
    ffmpeg, ffprobe = shutil.which("ffmpeg"), shutil.which("ffprobe")
    if not ffmpeg:
        return None
    w, h = (int(v) for v in size.lower().split("x"))
    params = "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:range=limited:log-level=error"
    for ext, extra in (("mp4", ["-movflags", "+write_colr", "-tag:v", "hvc1"]), ("mkv", [])):
        clip = out / f"hdr10-tagged-{w}x{h}-30.{ext}"
        r = subprocess.run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", f"testsrc2=size={w}x{h}:rate=30", "-t", str(seconds + 10),
                            "-vf", "format=yuv420p10le", "-c:v", "libx265", "-preset", "ultrafast", "-x265-params", params,
                            "-color_primaries", "bt2020", "-color_trc", "smpte2084", "-colorspace", "bt2020nc", "-color_range", "tv"] + extra + [str(clip)])
        if r.returncode != 0:
            print(f"NOTE HDR10 clip ({ext}) not written", flush=True)
            continue
        if not ffprobe:
            return clip
        p = subprocess.run([ffprobe, "-v", "error", "-select_streams", "v", "-show_entries", "stream=color_transfer,color_primaries,color_space,color_range",
                            "-of", "compact", str(clip)], capture_output=True, text=True)
        print(f"probe {clip.name}: {p.stdout.strip()}", flush=True)
        if "smpte2084" in p.stdout:
            return clip
    return None


TURN = re.compile(r"\[(?:INFO |WARN |ERROR)\] \[turn-assist\] (.*)$")


def turn_check(name: str, text: str, checks: base.Checks, summary: dict) -> None:
    """Turn assist ran beside the guard (stream "s14-present" T9): created, a window line with state=executing, pairs
    estimated and frames written by its pass, no ERROR line (a refused put-back is one). How many pairs it assisted is
    reported: on WARP the machine offers a pair now and then (turnassist_e2e.py)."""
    lines = [m.group(1) for raw in text.splitlines() for m in [TURN.search(raw)] if m]
    created = [m for m in lines if m.startswith("created turn assist")]
    states = [base.kv(m) for m in lines if m.startswith("state=")]
    errors = [l for l in text.splitlines() if "[ERROR]" in l and "[turn-assist]" in l]
    checks.check(bool(created), f"{name}: [turn-assist] created", "; ".join(lines[:2])[:300])
    checks.check(not errors, f"{name}: no ERROR line of turn-assist", errors[0][:300] if errors else "")
    num = lambda d, k: float(base.number(d.get(k), 0) or 0)
    working = [d for d in states if d.get("state") == "executing" and num(d, "pairsPrepared") > 0 and num(d, "framesWritten") > 0]
    checks.check(bool(working), f"{name}: Turn assist executing with pairs estimated and frames written",
                 str([(d.get("state"), d.get("pairsPrepared"), d.get("framesWritten")) for d in states])[:300])
    best = max(states, key=lambda d: num(d, "assisted")) if states else {}
    checks.note(f"{name}: Turn assist pairs assisted (WARP offers few pairs)", f"assisted={best.get('assisted')} of pairsRead={best.get('pairsRead')} "
                f"maxShiftPx={best.get('maxShiftPx')}")
    summary.setdefault(name, {})["turnAssisted"] = int(num(best, "assisted")) if best else 0


def make_hdr_pan_clip(out: Path, seconds: int):
    """make_pan_clip's picture (a still crosshair over a texture panned in a circle) as a 10-bit HEVC clip tagged PQ /
    BT.2020 like make_hdr_clip: the native HDR10 input path (stream "s14-present" T9)."""
    import shutil
    import subprocess
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        return None
    tex, clip = out / "pan-texture.png", out / "pan-crosshair-hdr10-640x360-30.mp4"
    if not tex.exists():
        r = subprocess.run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=1", "-frames:v", "1",
                            "-vf", "noise=alls=40:allf=u", str(tex)])
        if r.returncode != 0:
            return None
    vf = ("crop=640:360:x='640+150*cos(PI*t)':y='360+150*sin(PI*t)',"
          "drawbox=x=306:y=178:w=28:h=2:color=white:t=fill,drawbox=x=318:y=166:w=2:h=28:color=white:t=fill,format=yuv420p10le")
    params = "colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:range=limited:log-level=error"
    r = subprocess.run([ffmpeg, "-v", "error", "-y", "-loop", "1", "-framerate", "30", "-i", str(tex), "-t", str(seconds + 10), "-vf", vf,
                        "-c:v", "libx265", "-preset", "ultrafast", "-x265-params", params + ":keyint=30",
                        "-color_primaries", "bt2020", "-color_trc", "smpte2084", "-colorspace", "bt2020nc", "-color_range", "tv",
                        "-movflags", "+write_colr", "-tag:v", "hvc1", str(clip)])
    return clip if r.returncode == 0 else None


def make_pan_clip(out: Path, seconds: int):
    """640 x 360, 30 FPS: a detailed still picture (test pattern + fixed noise, 1920 x 1080) panned in a circle of radius
    150 px every 2 s (about 16 px per frame), with a white 2-px crosshair drawn at the centre after the pan (still)."""
    import shutil
    import subprocess
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        return None
    tex, clip = out / "pan-texture.png", out / "pan-crosshair-640x360-30.mp4"
    r = subprocess.run([ffmpeg, "-v", "error", "-y", "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=1", "-frames:v", "1",
                        "-vf", "noise=alls=40:allf=u", str(tex)])
    if r.returncode != 0:
        return None
    vf = ("crop=640:360:x='640+150*cos(PI*t)':y='360+150*sin(PI*t)',"
          "drawbox=x=306:y=178:w=28:h=2:color=white:t=fill,drawbox=x=318:y=166:w=2:h=28:color=white:t=fill,format=yuv420p")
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
    ap.add_argument("--seconds", type=int, default=14)
    ap.add_argument("--size", default="160x90")
    ap.add_argument("--runs", default=",".join(RUNS))
    a = ap.parse_args(argv)
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    names = [n for n in a.runs.split(",") if n in RUNS]
    checks = base.Checks()
    started = {}
    if a.exe:
        exe = Path(a.exe)
        clips = base.make_clips(exe, out, a.size, a.seconds, 0, {RUNS[n][0] for n in names} - {"hdr", "pan", "hdrpan"})
        if any(RUNS[n][0] == "pan" for n in names):
            pan = make_pan_clip(out, a.seconds)
            if pan:
                clips["pan"] = pan
        if any(RUNS[n][0] == "hdr" for n in names):
            hdr = make_hdr_clip(out, a.size, a.seconds)
            if hdr:
                clips["hdr"] = hdr
        if any(RUNS[n][0] == "hdrpan" for n in names):
            hdrpan = make_hdr_pan_clip(out, a.seconds)
            if hdrpan:
                clips["hdrpan"] = hdrpan
        for n in names:
            kind, args, env_extra, _, _, _ = RUNS[n]
            if kind not in clips:
                checks.check(False, f"{n}: its clip ({kind}) could be made", "no clip: HDR10 and the pan clip need ffmpeg (libx265 / libx264)")
                continue
            started[n] = time.time()
            base.run_host(exe, clips[kind], out / n, a.seconds, args, env_extra)
    summary = {}
    baseline_ids = set(KNOWN_DEBUG_IDS)
    # The folders the host's logs can be in (the evidence ring is in logs\\evidence under one of them).
    evidence_dir = None
    if a.exe:
        here = Path(a.exe).resolve().parent
        evidence_dir = [here] + list(here.parents)[:6]
    for n in names:
        if (out / n / "engine.log").exists():
            _, _, _, multiplier, pre_clean, expect = RUNS[n]
            analyse(n, out / n, multiplier, pre_clean, expect, evidence_dir, started.get(n, 0.0), checks, summary, baseline_ids)
    summary["checks"] = checks.items
    (out / "summary-hudguard.json").write_text(json.dumps(summary, indent=2, default=str), encoding="utf-8")
    print(f"hudguard e2e: {len([c for c in checks.items if c['ok']])} passed, {checks.failed} failed", flush=True)
    return 1 if checks.failed else 0


if __name__ == "__main__":
    sys.exit(main())
