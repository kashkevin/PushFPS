// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS 4.6: the controller's buttons put on other buttons (dialog key "padremap", issue 47). One
// preference, "pushPadRemap" (PushPadRemap.js reads and writes it; bridge/PushKbm.cpp gives it to the program,
// remoteplay/PushPadRemap.h applies it to every poll of the controller). For PS5 Remote Play, a capture card
// with "Control the PS5 with Remote Play", and Xbox streaming; the PS button, the sticks and the touchpad's
// fingers stay as they are.
import QtQuick
import QtQuick.Layouts
import "PushPadRemap.js" as Remap

DialogLayer {
    id: remap
    objectName: "pushfps-padremap"
    key: "padremap"
    glyph: "gamepad"
    title: qsTr("手柄按键")
    sub: qsTr("把手柄上的按键换到别的按键上：主机收到的是换过的按键")
    dialogWidth: 560

    readonly property var cfg: Remap.config(String(veyra.preferences.pushPadRemap || ""))
    readonly property bool xbox: String(veyra.preferences.pushConsole || "") === "xbox"

    function save(next) { veyra.setPreference("pushPadRemap", Remap.text(next)) }
    function label(id) {
        const x = remap.xbox
        switch (id) {
        case "cross": return x ? "A" : "✕"
        case "circle": return x ? "B" : "○"
        case "square": return x ? "X" : "□"
        case "triangle": return x ? "Y" : "△"
        case "up": return qsTr("方向键 %1").arg("↑")
        case "down": return qsTr("方向键 %1").arg("↓")
        case "left": return qsTr("方向键 %1").arg("←")
        case "right": return qsTr("方向键 %1").arg("→")
        case "l1": return x ? "LB" : "L1"
        case "r1": return x ? "RB" : "R1"
        case "l2": return x ? "LT" : "L2"
        case "r2": return x ? "RT" : "R2"
        case "l3": return x ? "LS" : "L3"
        case "r3": return x ? "RS" : "R3"
        case "options": return x ? "Menu" : "Options"
        case "create": return x ? "View" : "Create"
        case "touchpad": return qsTr("触控板")
        case "none": return qsTr("无")
        }
        return id
    }
    readonly property var targetOptions: Remap.controls.map(id => ({ id: id, label: remap.label(id) }))
        .concat([{ id: "none", label: qsTr("无") }])

    DialogGroup {
        VRow {
            objectName: "pushfps-padremap-on-row"
            label: qsTr("使用自己的按键布局")
            hint: !remap.cfg.on ? qsTr("已关闭")
                 : Remap.moved(remap.cfg) > 0 ? qsTr("已换 %1 个按键").arg(Remap.moved(remap.cfg)) : qsTr("还没有换任何按键")
            hintBelow: true
            VSwitch {
                objectName: "pushfps-padremap-on"
                checked: remap.cfg.on
                onToggled: v => remap.save(Remap.withOn(remap.cfg, v))
            }
        }
        VRow {
            objectName: "pushfps-padremap-swap-row"
            label: qsTr("交换 %1 和 %2").arg(remap.label("cross")).arg(remap.label("circle"))
            hint: qsTr("一些游戏用 %1 确认、%2 返回").arg(remap.label("circle")).arg(remap.label("cross"))
            hintBelow: true
            VButton {
                objectName: "pushfps-padremap-swap"
                text: qsTr("交换")
                onClicked: remap.save(Remap.withOn(Remap.swapped(remap.cfg, "cross", "circle"), true))
            }
        }
        Text {
            Layout.fillWidth: true
            text: qsTr("PS 键、摇杆和触控板上的手指保持不变。用于 PS5 远程游玩、开着“用远程游玩控制 PS5”的采集卡，以及 Xbox 串流。")
            color: Theme.t3; font.family: Theme.fontUi; font.pixelSize: 12
            wrapMode: Text.WordWrap
        }
    }

    DialogGroup {
        Repeater {
            model: Remap.controls
            delegate: VRow {
                id: controlRow
                required property string modelData
                readonly property string target: Remap.targetOf(remap.cfg, modelData)
                objectName: "pushfps-padremap-row-" + modelData
                label: remap.label(modelData)
                VSelect {
                    objectName: "pushfps-padremap-" + controlRow.modelData
                    implicitWidth: 170
                    title: controlRow.label
                    value: remap.label(controlRow.target)
                    options: remap.targetOptions
                    // Choosing a button turns the layout on: a change that does nothing would read as broken.
                    onPicked: id => remap.save(Remap.withOn(Remap.withTarget(remap.cfg, controlRow.modelData, String(id)), true))
                }
            }
        }
    }

    actions: [{ label: qsTr("全部恢复") }, { label: qsTr("完成"), primary: true }]
    onActionTriggered: label => {
        if (label === qsTr("全部恢复")) remap.save(Remap.reset(remap.cfg))
        else remap.dialogHost.close()
    }
}
