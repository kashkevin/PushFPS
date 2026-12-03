// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-hud": the soft-edge rule for the mark at the aim point (preference pushHudGuardMark, unset = on since stream
// "s14-xhair", the owner's choice after Package 18; PushHudGuardParams::mark), as one row for the quick setup and for Professional mode. Review 1 MUST 3 / SHOULD 4 (c):
// one label, and "on" only beside a switch that is on; when the engine reports that the rule cannot apply (Package 17's
// order runs: the test switch, or the fast path could not be created) the hint says so. Stream "s14-xhair" review 1 S7:
// with the preference unset the switch shows the engine's default (pushLiveStats().hudMarkDefault: off under
// VEYRA_TEST_RP_LEGACY_HUD_MARK_DEFAULT or _PACKAGE18), and the hint names the test switch.
import QtQuick
VRow {
    id: row
    // Live HUD Lock runs and HUD Guard is switched on (PushHudGuardRow's lockOn && guardOn).
    property bool possible: false
    // What the engine reports while playing: hudGuardState, hudFastPath. Empty while nothing plays.
    property var live: ({})
    property string switchName: ""
    readonly property bool markDefault: {
        const s = typeof veyra.pushLiveStats === "function" ? veyra.pushLiveStats() : null
        return !s || s.hudMarkDefault !== false
    }
    readonly property bool unset: veyra.preferences.pushHudGuardMark === undefined || veyra.preferences.pushHudGuardMark === null
    readonly property bool wanted: row.unset ? row.markDefault : veyra.preferences.pushHudGuardMark !== false
    readonly property bool oldOrder: Number((row.live || {}).hudGuardState || 0) === 1 && (row.live || {}).hudFastPath === false
    label: qsTr("准星柔边处理")
    help: qsTr("很多游戏的准星带有柔和的边缘、描边或光晕，或者不是完全不透明：转动镜头时这些像素会跟着背景变化，准星残影保护只认得出中间不变的部分，副本可能仍然留着。开启后，画面正中间变化明显比周围小的像素也算作准星：补帧之前一起拿掉，补完一起放回。限制：只作用于画面正中间 256×256 像素；整个准星都是半透明的（中间没有接近不透明的部分）时不在其内；准星周围的画面动起来一会儿后才起作用；对边缘清晰、完全不透明的准星，以及在细节很多的背景上，准星周围几个像素可能比关闭时略差。默认开启")
    hint: !row.possible ? qsTr("需要先开启准星残影保护")
        : !row.wanted && row.unset ? qsTr("已被测试开关关闭（恢复旧版行为）")
        : !row.wanted ? qsTr("准星有柔边、描边或光晕，副本去不掉时开启")
        : row.oldOrder ? qsTr("已开启，但没有生效：现在按旧的处理顺序运行")
        : qsTr("已开启：柔边、描边和光晕也算作准星")
    VSwitch {
        objectName: row.switchName
        enabled: row.possible
        opacity: enabled ? 1 : 0.4
        checked: row.wanted
        onToggled: checked => veyra.setPreference("pushHudGuardMark", checked)
    }
}
