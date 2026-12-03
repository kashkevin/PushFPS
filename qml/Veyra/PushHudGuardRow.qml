// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// Stream "s13-hud": HUD Guard's own switch under Live HUD Lock (preference pushHudGuard, unset = on; live, no rebuild:
// pipeline/PushHudSwitches.h), as one row for the quick setup and for Professional mode, so both say the same.
// Review 1 MUST 4: the texts say what the guard does and where it stops, never a result; the "running" hint follows
// what the engine reports (the generator's input pre-cleaned or not, the pre-clean restricted to the centre).
import QtQuick
VRow {
    id: row
    // Frame generation is on (and possible) on this page; Live HUD Lock is switched on and can run (the caller knows both).
    property bool fgOn: true
    property bool lockOn: false
    // What the engine reports while playing: hudGuardState (EnhanceGraph: 1 running, 2 could not start, 3 kept off by a
    // VEYRA_TEST_RP_LEGACY_* switch, 4 switched off), hudPreCleaned, hudCentreOnly. Empty while nothing plays.
    property var live: ({})
    property string switchName: ""
    readonly property bool guardOn: veyra.preferences.pushHudGuard !== false
    readonly property int guardState: Number((row.live || {}).hudGuardState || 0)
    readonly property bool preCleaned: (row.live || {}).hudPreCleaned === true
    readonly property bool centreOnly: (row.live || {}).hudCentreOnly === true
    label: qsTr("准星残影保护")
    help: qsTr("转动镜头时，补出来的帧可能在准星周围留下淡淡的准星副本。开启后，PushFPS 在补帧之前把它认出的静止、不透明的细线条（准星中间的部分、细的 HUD 线条）从交给补帧的画面里拿掉，补完再把主机原来的像素放回原位。限制：只认得出静止且不透明的部分；带柔边、描边或光晕的准星需要再开启“准星柔边处理”，否则副本可能仍然留着；半透明的准星不在其内；背景和准星颜色接近时可能不起作用；周围画面动起来约 0.2 秒后才开始。开启“更低延迟”或使用 NVIDIA VFG 以外的补帧方式时只放回像素，不做补帧前的处理。它是实时 HUD 锁定的一部分，可以单独关闭来比较画面和延迟；关闭后只运行实时 HUD 锁定")
    hint: !row.fgOn ? qsTr("补帧关闭时不运行")
        : !row.lockOn ? qsTr("需要先开启实时 HUD 锁定")
        : !row.guardOn ? qsTr("已关闭：只运行实时 HUD 锁定")
        : row.guardState === 2 ? qsTr("准星残影保护没能启动，实时 HUD 锁定照常运行（原因见日志）")
        : row.guardState === 3 ? qsTr("已被测试开关关闭（恢复旧版行为）")
        : row.guardState === 1 && row.centreOnly ? qsTr("受保护的像素太多：现在只在画面正中间做补帧前的处理，其余位置只放回像素")
        : row.guardState === 1 && row.preCleaned ? qsTr("正在运行：补帧之前拿掉它认出的静止细线条，补完放回原位")
        : row.guardState === 1 ? qsTr("正在运行：只把静止的像素放回原位（现在没有做补帧前的处理）")
        : qsTr("补帧之前拿掉静止、不透明的准星线条，补完放回原位（带柔边的准星见下一项）")
    VSwitch {
        objectName: row.switchName
        enabled: row.fgOn && row.lockOn
        opacity: enabled ? 1 : 0.4
        checked: row.guardOn
        onToggled: checked => veyra.setPreference("pushHudGuard", checked)
    }
}
