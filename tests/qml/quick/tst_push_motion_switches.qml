// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Package 19 (the owner's test procedure): Detail restore, Turn assist and the NVIDIA VFG quality can each be judged on
// their own. What this proves (review 1 M2): each of these rows in Professional mode (and Detail restore in quick setup)
// calls ONE setter of the bridge and nothing else: against the fixture bridge of QuickSmokeTests.cpp (a QtObject whose
// properties are plain values and whose preferences are a fixed table), every other property is the same before and
// after. It does not run the real bridge: the real setters also write their own preference and go through commit(), and
// Turn assist and the quality rebuild the graph (VFG, Live HUD Lock and HUD Guard start again without a plan; the engine
// logs "[settings] graph rebuilt ..."), while Detail restore switches live without a rebuild. The engine side (one changed
// field per switch in [settings], each switch logged with its time) is tests/integration/turnassist_e2e.py run "isoSwitch".
import QtQuick
import QtTest
import Veyra
import VeyraTest 1.0
Item {
    id: root
    width: 1280; height: 2600
    ProPage { id: page; width: root.width; height: root.height; tab: "fg" }
    PushQuickSetup { id: quick; x: 0; y: 0; width: 560; visible: false }
    TestCase {
        name: "PushMotionSwitches"
        when: windowShown
        function init() {
            veyra.fgEnabled = true
            veyra.fgMultiplier = 3
            veyra.fgBackendName = "vfg"
            veyra.detailRestore = false
            veyra.turnAssist = false
            veyra.vfgQuality = 1
            wait(50)
        }
        function cleanup() {
            veyra.detailRestore = false; veyra.turnAssist = false; veyra.vfgQuality = 1
            veyra.fgBackendName = "dlss"; veyra.fgEnabled = false; veyra.fgMultiplier = 1
        }
        // Every property of the bridge that is not a function, and its preferences, as text.
        function snapshot() {
            const out = {}
            for (const k in veyra) {
                const v = veyra[k]
                if (typeof v === "function") continue
                try { out[k] = JSON.stringify(v) } catch (e) { out[k] = String(v) }
            }
            out["preferences"] = JSON.stringify(veyra.preferences)
            return out
        }
        function changed(before, after) {
            const keys = []
            for (const k in after) if (before[k] !== after[k]) keys.push(k)
            for (const k in before) if (!(k in after)) keys.push(k)
            return keys.sort()
        }
        function control(parentItem, name) { const c = findChild(parentItem, name); verify(c !== null, name); return c }
        function test_detail_restore_changes_only_its_own_setting() {
            const sw = control(page, "list-fg-detailrestore")
            let before = snapshot()
            sw.toggled(true)
            compare(changed(before, snapshot()), ["detailRestore"])
            before = snapshot()
            sw.toggled(false)
            compare(changed(before, snapshot()), ["detailRestore"])
            // The same switch in quick setup.
            const quickSwitch = control(quick, "pushfps-detail-restore")
            before = snapshot()
            quickSwitch.toggled(true)
            compare(changed(before, snapshot()), ["detailRestore"])
            verify(sw.checked, "both rows show the one setting")
        }
        function test_turn_assist_changes_only_its_own_setting() {
            const sw = control(page, "list-fg-turnassist")
            let before = snapshot()
            sw.toggled(true)
            compare(changed(before, snapshot()), ["turnAssist"])
            before = snapshot()
            sw.toggled(false)
            compare(changed(before, snapshot()), ["turnAssist"])
        }
        function test_vfg_quality_high_changes_only_its_own_setting() {
            const select = control(page, "list-vfg-quality")
            let before = snapshot()
            select.picked("2")
            compare(veyra.vfgQuality, 2)
            compare(changed(before, snapshot()), ["vfgQuality"])
            before = snapshot()
            select.picked("1")
            compare(changed(before, snapshot()), ["vfgQuality"])
        }
        function test_the_three_are_independent() {
            // Each on its own, then all three: none of them moves another.
            control(page, "list-fg-detailrestore").toggled(true)
            verify(veyra.detailRestore && !veyra.turnAssist && veyra.vfgQuality === 1)
            control(page, "list-fg-turnassist").toggled(true)
            verify(veyra.detailRestore && veyra.turnAssist && veyra.vfgQuality === 1)
            control(page, "list-vfg-quality").picked("2")
            verify(veyra.detailRestore && veyra.turnAssist && veyra.vfgQuality === 2)
            control(page, "list-fg-detailrestore").toggled(false)
            verify(!veyra.detailRestore && veyra.turnAssist && veyra.vfgQuality === 2)
        }
    }
}
