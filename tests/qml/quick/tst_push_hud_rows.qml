// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-hud" review 1 MUST 3: the two rows under Live HUD Lock as Professional mode places them
// (ProPage.qml: list-fg-hudguard-row / list-fg-hudmark-row, live facts from [settings-effect]). The rows are the
// components the quick setup uses too (PushHudGuardRow / PushHudMarkRow). Label and hint in every state: the lock off,
// the lock on with the rule off, the lock on with the rule on; "on" is never said beside a switch that is off.
import QtQuick
import QtQuick.Layouts
import QtTest
import Veyra
Item {
    id: root
    width: 640; height: 400
    property var facts: ({})
    ColumnLayout {
        x: 10; y: 10; width: 560
        // As in ProPage.qml.
        PushHudGuardRow {
            id: listHudGuardRow
            objectName: "list-fg-hudguard-row"
            switchName: "list-fg-hudguard"
            visible: !veyra.presentationOwned
            fgOn: veyra.fgEnabled === true
            lockOn: veyra.fgEnabled === true && veyra.hudLock === true
            live: root.facts
            Layout.fillWidth: true
        }
        PushHudMarkRow {
            objectName: "list-fg-hudmark-row"
            switchName: "list-fg-hudmark"
            visible: !veyra.presentationOwned
            possible: listHudGuardRow.lockOn && listHudGuardRow.guardOn
            live: root.facts
            Layout.fillWidth: true
        }
    }
    TestCase {
        name: "PushHudRows"
        when: windowShown
        function init() {
            // The fixture bridge refuses push* keys it does not list, as the real validator does (Preferences.cpp
            // lists these three: stream "s13-hud"). Added here, as tst_push_lowdelay.qml does, so the shared list
            // in QuickSmokeTests.cpp is not edited by every stream.
            for (const k of ["pushHudGuard", "pushHudGuardMark", "pushEvidence"])
                if (veyra.pushKeys.indexOf(k) < 0) veyra.pushKeys = veyra.pushKeys.concat([k])
            veyra.preferences = ({}); veyra.hudLock = false; veyra.fgEnabled = true; veyra.presentationOwned = false; root.facts = ({})
            veyra.liveStats = ({ running: false })
        }
        function cleanup() { init() }
        function control(name) { const c = findChild(root, name); verify(c !== null, name); return c }

        function test_labels_are_short_names() {
            compare(control("list-fg-hudguard-row").label, qsTr("准星残影保护"))
            compare(control("list-fg-hudmark-row").label, qsTr("准星柔边处理"))
            verify(control("list-fg-hudmark-row").label.length < 12, "a name, not the help paragraph")
            verify(control("list-fg-hudmark-row").help.length > 60 && control("list-fg-hudguard-row").help.length > 60)
        }
        function test_lock_off_both_rows_are_disabled_and_say_what_they_need() {
            verify(!control("list-fg-hudguard").enabled)
            compare(control("list-fg-hudguard-row").hint, qsTr("需要先开启实时 HUD 锁定"))
            verify(!control("list-fg-hudmark").enabled)
            verify(control("list-fg-hudmark").checked, "unset = on (stream s14-xhair), disabled while nothing can run")
            compare(control("list-fg-hudmark-row").hint, qsTr("需要先开启准星残影保护"))
            // The rule's preference left on from before does not make a disabled row say "on".
            veyra.preferences = ({ pushHudGuardMark: true })
            compare(control("list-fg-hudmark-row").hint, qsTr("需要先开启准星残影保护"))
            verify(control("list-fg-hudmark-row").hint.indexOf("已开启") < 0)
        }
        function test_lock_on_rule_off() {
            veyra.hudLock = true
            // Unset = on (stream "s14-xhair"); switched off it stays off.
            verify(control("list-fg-hudmark").enabled && control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("已开启：柔边、描边和光晕也算作准星"))
            control("list-fg-hudmark").toggled(false)
            compare(veyra.preferences.pushHudGuardMark, false)
            verify(control("list-fg-hudguard").enabled && control("list-fg-hudguard").checked)
            compare(control("list-fg-hudguard-row").hint, qsTr("补帧之前拿掉静止、不透明的准星线条，补完放回原位（带柔边的准星见下一项）"))
            verify(control("list-fg-hudmark").enabled && !control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("准星有柔边、描边或光晕，副本去不掉时开启"))
            verify(control("list-fg-hudmark-row").hint.indexOf("已开启") < 0)
            // The guard switched off: the rule's row is disabled again.
            control("list-fg-hudguard").toggled(false)
            compare(veyra.preferences.pushHudGuard, false)
            compare(control("list-fg-hudguard-row").hint, qsTr("已关闭：只运行实时 HUD 锁定"))
            verify(!control("list-fg-hudmark").enabled)
            compare(control("list-fg-hudmark-row").hint, qsTr("需要先开启准星残影保护"))
        }
        function test_lock_on_rule_on() {
            veyra.hudLock = true
            control("list-fg-hudmark").toggled(true)
            compare(veyra.preferences.pushHudGuardMark, true)
            verify(control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("已开启：柔边、描边和光晕也算作准星"))
            // Playing with the fast path: the same. With Package 17's order the rule cannot apply, and the row says so.
            root.facts = ({ playing: true, hudGuardState: 1, hudFastPath: true, hudMark: true, hudPreCleaned: true })
            compare(control("list-fg-hudmark-row").hint, qsTr("已开启：柔边、描边和光晕也算作准星"))
            compare(control("list-fg-hudguard-row").hint, qsTr("正在运行：补帧之前拿掉它认出的静止细线条，补完放回原位"))
            root.facts = ({ playing: true, hudGuardState: 1, hudFastPath: false, hudMark: false, hudPreCleaned: true })
            compare(control("list-fg-hudmark-row").hint, qsTr("已开启，但没有生效：现在按旧的处理顺序运行"))
            // The guard's hint follows the pre-clean state and the centre restriction.
            root.facts = ({ playing: true, hudGuardState: 1, hudFastPath: true, hudPreCleaned: false })
            compare(control("list-fg-hudguard-row").hint, qsTr("正在运行：只把静止的像素放回原位（现在没有做补帧前的处理）"))
            root.facts = ({ playing: true, hudGuardState: 1, hudFastPath: true, hudPreCleaned: true, hudCentreOnly: true })
            compare(control("list-fg-hudguard-row").hint, qsTr("受保护的像素太多：现在只在画面正中间做补帧前的处理，其余位置只放回像素"))
            root.facts = ({ playing: true, hudGuardState: 2 })
            compare(control("list-fg-hudguard-row").hint, qsTr("准星残影保护没能启动，实时 HUD 锁定照常运行（原因见日志）"))
            root.facts = ({ playing: true, hudGuardState: 3 })
            compare(control("list-fg-hudguard-row").hint, qsTr("已被测试开关关闭（恢复旧版行为）"))
            control("list-fg-hudmark").toggled(false)
            compare(veyra.preferences.pushHudGuardMark, false)
        }
        // Review 2 SHOULD 2: frame generation off: nothing can run, both switches disabled, whatever the lock's row says.
        function test_frame_generation_off_disables_both_rows() {
            veyra.hudLock = true
            veyra.fgEnabled = false
            verify(!control("list-fg-hudguard").enabled)
            compare(control("list-fg-hudguard-row").hint, qsTr("补帧关闭时不运行"))
            verify(!control("list-fg-hudmark").enabled)
            compare(control("list-fg-hudmark-row").hint, qsTr("需要先开启准星残影保护"))
            veyra.fgEnabled = true
            verify(control("list-fg-hudguard").enabled && control("list-fg-hudmark").enabled)
        }
        // Stream "s14-xhair" review 1 S7: under VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT or _PACKAGE18 the engine leaves the
        // rule off while its preference is unset (pushLiveStats().hudMarkDefault false): the switch shows off and the hint
        // names the test switch; set explicitly, the preference wins either way.
        function test_rollback_line_default_shows_what_runs() {
            veyra.hudLock = true
            veyra.liveStats = ({ hudMarkDefault: false })
            verify(control("list-fg-hudmark").enabled && !control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("已被测试开关关闭（恢复旧版行为）"))
            verify(control("list-fg-hudmark-row").hint.indexOf("已开启") < 0)
            control("list-fg-hudmark").toggled(true)
            compare(veyra.preferences.pushHudGuardMark, true)
            verify(control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("已开启：柔边、描边和光晕也算作准星"))
            control("list-fg-hudmark").toggled(false)
            verify(!control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("准星有柔边、描边或光晕，副本去不掉时开启"))
            // Without the line (the default): unset = on.
            veyra.preferences = ({})
            veyra.liveStats = ({ hudMarkDefault: true })
            verify(control("list-fg-hudmark").checked)
            compare(control("list-fg-hudmark-row").hint, qsTr("已开启：柔边、描边和光晕也算作准星"))
        }
        function test_hidden_when_the_generator_owns_presentation() {
            veyra.presentationOwned = true
            verify(!control("list-fg-hudguard-row").visible && !control("list-fg-hudmark-row").visible)
        }
    }
}
