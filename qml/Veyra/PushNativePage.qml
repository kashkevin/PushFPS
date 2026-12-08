// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS 4.7: Native mode (page "native"). PushFPS Native, the PC-game member of the family, set up from
// inside PushFPS: the games it is installed in, installing and removing it, and each game's settings.
// The page and its sidebar entry exist only while the package is installed (veyra.pushNative.installed:
// Settings -> Components and licences, or the installer's question). Everything that touches a game goes
// through PushFPS Native's own app (ui/PushNativeMode.h), so its safety rules are the same here; the list
// of games and the settings are its own files, so its app shows the same.
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

VPage {
    id: page
    signal requestPage(string page)
    readonly property var nm: veyra.pushNative
    readonly property bool wide: width >= 980
    readonly property int margin: 12
    readonly property int bodyTop: 56
    readonly property var games: nm ? (nm.games || []) : []
    property string selected: ""
    readonly property var game: {
        for (let i = 0; i < games.length; ++i)
            if (games[i].exe === selected) return games[i]
        return null
    }
    // The selected game's settings, read again when they change. Read by the selected name, never through `game`:
    // in a handler of `selected` the binding of `game` may not have followed yet, and the page then showed the
    // game chosen before (4.7.0).
    property var gs: ({})
    property bool playsOffline: false
    property bool keepOther: false

    function readSettings() { page.gs = (nm && page.selected.length > 0) ? nm.settings(page.selected) : ({}) }
    onSelectedChanged: { page.playsOffline = false; page.keepOther = false; readSettings() }
    onGamesChanged: {
        if (games.length > 0 && !game) page.selected = games[0].exe
        if (games.length === 0) page.selected = ""
    }
    onCurrentChanged: if (current && nm) nm.refresh()
    Connections {
        target: page.nm
        ignoreUnknownSignals: true
        function onSettingsChanged(exe) { if (exe === page.selected) page.readSettings() }
    }

    // Slider writes are gathered for a moment: a file per frame of a drag is not needed.
    property var pending: ({})
    Timer {
        id: flush
        interval: 150
        onTriggered: {
            const p = page.pending
            page.pending = ({})
            for (const exe in p)
                for (const key in p[exe]) page.nm.setSetting(exe, key, p[exe][key])
        }
    }
    function set(key, value) {
        if (!game) return
        const p = page.pending
        if (!p[game.exe]) p[game.exe] = {}
        p[game.exe][key] = value
        page.pending = p
        const g = Object.assign({}, page.gs)
        g[key] = value
        page.gs = g
        flush.restart()
    }

    // What PushFPS Native's app says, in the interface's language (its check answers in English).
    function steamReason(r) {
        const s = String(r || "")
        if (s.indexOf("Valve Anti-Cheat") >= 0) return qsTr("Steam 显示这个游戏使用 Valve 反作弊 (VAC)")
        if (s.indexOf("(MMO)") >= 0) return qsTr("Steam 把这个游戏列为在线游戏 (MMO)")
        if (s.indexOf("without a single-player") >= 0) return qsTr("Steam 把这个游戏列为没有单人模式的多人游戏")
        if (s.indexOf("as well as single-player") >= 0) return qsTr("Steam 显示这个游戏除了单人模式也能在线游玩")
        const m = s.match(/names an anti-cheat \((.*)\)$/)
        if (m) return qsTr("Steam 的游戏记录里写有反作弊：%1").arg(m[1])
        return s
    }
    function graphicsText(g) {
        switch (String(g || "")) {
        case "Vulkan or OpenGL": return qsTr("Vulkan 或 OpenGL")
        case "Vulkan or OpenGL, perhaps Direct3D too": return qsTr("Vulkan 或 OpenGL，可能也有 Direct3D")
        case "an older Direct3D (9 or 10)": return qsTr("较旧的 Direct3D（9 或 10）")
        case "Direct3D (loaded later)": return qsTr("Direct3D（稍后加载）")
        case "not shown in the program itself (loaded later)": return qsTr("程序本身没有写明（稍后加载）")
        default: return String(g || "")
        }
    }
    readonly property bool blocked: !!game && game.checked === true && (game.code === 3 || game.code === 4 || game.code === 7)
    readonly property bool ours: !!game && game.dxgi === "ours"
    readonly property bool other: !!game && game.dxgi === "other"
    readonly property bool needsOffline: !!game && game.onlineToo === true && !ours

    RowLayout {
        x: page.margin; y: 12; width: parent.width - 2 * page.margin; height: 32
        spacing: 12
        VH2 { text: qsTr("Native 模式") }
        Text {
            visible: page.wide
            text: qsTr("单人 PC 游戏的补帧、HDR 和游戏内菜单：PushFPS Native %1").arg(page.nm ? page.nm.version : "")
            color: Theme.t3; font.family: Theme.fontUi; font.pixelSize: 12
            elide: Text.ElideRight
            Layout.fillWidth: true
        }
        Item { Layout.fillWidth: !page.wide }
        VButton {
            objectName: "native-open-app"
            text: qsTr("打开 PushFPS Native 应用")
            iconName: "external"
            ghost: true
            enabled: page.nm && page.nm.installed
            onClicked: page.nm.openApp()
        }
        VButton {
            objectName: "native-website"
            text: qsTr("网站")
            iconName: "globe"
            ghost: true
            onClicked: page.nm.openWebsite()
        }
    }

    Rectangle {
        objectName: "native-panel"
        x: page.margin; y: page.bodyTop
        width: page.width - 2 * page.margin; height: page.height - page.bodyTop - page.margin
        radius: Theme.rCard; color: Theme.card; border.color: Theme.stroke
        clip: true
        Flickable {
            id: scroll
            anchors.fill: parent
            anchors.margins: 14
            contentWidth: width
            contentHeight: column.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: VScrollBar {}
            ColumnLayout {
                id: column
                width: scroll.width - 8
                spacing: 12

                // Not installed (taken out while the page was open).
                Text {
                    objectName: "native-missing"
                    visible: !!page.nm && !page.nm.installed
                    Layout.fillWidth: true
                    text: qsTr("PushFPS Native 没有安装。可以在 设置 → 组件与许可 中安装。")
                    color: Theme.t2; font.family: Theme.fontUi; font.pixelSize: Theme.fsBody
                    wrapMode: Text.WordWrap
                }

                // The safety notice: always on the page, and read once before anything can be installed.
                Rectangle {
                    objectName: "native-notice"
                    Layout.fillWidth: true
                    implicitHeight: notice.implicitHeight + 28
                    radius: Theme.rCard
                    color: Theme.ink(0.03)
                    border.color: Theme.warn
                    ColumnLayout {
                        id: notice
                        x: 14; y: 14; width: parent.width - 28
                        spacing: 8
                        Text {
                            Layout.fillWidth: true
                            text: qsTr("只用于没有反作弊的单人游戏")
                            color: Theme.warn; font.family: Theme.fontUi; font.pixelSize: 14
                            font.weight: Font.DemiBold; font.variableAxes: Theme.axesDemiBold
                            wrapMode: Text.WordWrap
                        }
                        Text {
                            Layout.fillWidth: true
                            text: qsTr("PushFPS Native 在游戏自己的进程里运行，并改变游戏绘制的画面。这正是反作弊软件要寻找的东西，它分不清帧率工具和作弊：在有反作弊的游戏或任何在线游戏中使用，账号可能被封禁，有些封禁是永久的。PushFPS Native 发现反作弊时会拒绝安装并自动关闭，Steam 游戏还会对照这台电脑上 Steam 的游戏记录检查，但它无法认识每一个游戏。拿不准时就不要用。")
                            color: Theme.t2; font.family: Theme.fontUi; font.pixelSize: Theme.fsBody
                            wrapMode: Text.WordWrap
                        }
                        VButton {
                            objectName: "native-accept"
                            visible: !!page.nm && !page.nm.accepted
                            primary: true
                            text: qsTr("我已了解")
                            onClicked: page.nm.acceptNotice()
                        }
                    }
                }

                // The games.
                RowLayout {
                    visible: !!page.nm && page.nm.installed && page.nm.accepted
                    Layout.fillWidth: true
                    spacing: 8
                    VH3 { text: qsTr("游戏") }
                    Item { Layout.fillWidth: true }
                    VButton {
                        objectName: "native-add"
                        primary: true
                        iconName: "plus"
                        text: qsTr("添加游戏")
                        onClicked: page.nm.addGame()
                    }
                }
                Text {
                    objectName: "native-empty"
                    visible: !!page.nm && page.nm.installed && page.nm.accepted && page.games.length === 0
                    Layout.fillWidth: true
                    text: qsTr("还没有游戏。点“添加游戏”，选择启动游戏的程序（.exe）。")
                    color: Theme.t3; font.family: Theme.fontUi; font.pixelSize: Theme.fsBody
                    wrapMode: Text.WordWrap
                }
                Flow {
                    objectName: "native-games"
                    visible: !!page.nm && page.nm.installed && page.nm.accepted
                    Layout.fillWidth: true
                    spacing: 8
                    Repeater {
                        model: page.games
                        delegate: Rectangle {
                            id: card
                            required property var modelData
                            objectName: "native-game-" + modelData.name
                            readonly property bool picked: modelData.exe === page.selected
                            width: 220; height: 58
                            radius: Theme.rCtl
                            color: picked ? Theme.accentSoft : cardHover.hovered ? Theme.ink(0.05) : Theme.ink(0.02)
                            border.color: picked ? Theme.accent : Theme.stroke
                            Column {
                                x: 12; y: 9; width: parent.width - 24
                                spacing: 3
                                Text {
                                    width: parent.width
                                    text: card.modelData.name
                                    color: Theme.t1; font.family: Theme.fontUi; font.pixelSize: 13
                                    font.weight: Font.DemiBold; font.variableAxes: Theme.axesDemiBold
                                    elide: Text.ElideMiddle
                                }
                                Text {
                                    width: parent.width
                                    text: card.modelData.checking ? qsTr("正在检查…")
                                          : card.modelData.dxgi === "ours" ? qsTr("已安装")
                                          : (card.modelData.code === 3 || card.modelData.code === 4 || card.modelData.code === 7) ? qsTr("已阻止")
                                          : qsTr("未安装")
                                    color: card.modelData.dxgi === "ours" ? Theme.accent
                                           : (card.modelData.code === 3 || card.modelData.code === 4 || card.modelData.code === 7) ? Theme.err : Theme.t3
                                    font.family: Theme.fontUi; font.pixelSize: 12
                                    elide: Text.ElideRight
                                }
                            }
                            HoverHandler { id: cardHover }
                            TapHandler { onTapped: page.selected = card.modelData.exe }
                        }
                    }
                }

                // The selected game.
                VGroup {
                    objectName: "native-game"
                    visible: !!page.game && page.nm.installed && page.nm.accepted
                    Layout.fillWidth: true
                    VRow {
                        objectName: "native-game-name"
                        label: page.game ? page.game.name : ""
                        hint: page.game ? page.game.folder : ""
                        VTag {
                            objectName: "native-game-status"
                            text: !page.game ? "" : page.game.checking ? qsTr("正在检查…") : page.ours ? qsTr("已安装 (PushFPS Native %1)").arg(page.game.version || "")
                                  : page.blocked ? qsTr("已阻止") : qsTr("未安装")
                            kind: page.ours ? "ok" : page.blocked ? "warn" : ""
                        }
                    }
                    VRow {
                        visible: !!page.game && page.game.checked === true
                        label: qsTr("图形接口")
                        hint: page.game && page.game.likelySupported === false
                              ? qsTr("这个游戏似乎不使用 Direct3D 11 或 12。PushFPS Native 只支持这两种；在其他游戏里它什么都不做。") : ""
                        hintColor: Theme.warn
                        value: page.game ? page.graphicsText(page.game.graphics) : ""
                    }
                    VRow {
                        objectName: "native-game-steam"
                        visible: !!page.game && page.game.steamGame === true
                        label: "Steam"
                        hint: !page.game ? "" : page.game.steamInfoRead === true
                              ? qsTr("%1：已对照这台电脑上 Steam 的游戏记录检查").arg(page.game.steamName || "")
                              : qsTr("这台电脑上没有找到 Steam 的游戏记录")
                    }
                    VRow {
                        objectName: "native-game-blocked"
                        visible: page.blocked
                        label: !page.game ? "" : page.game.code === 4 ? qsTr("这是 32 位程序：PushFPS Native 只支持 64 位。")
                               : page.game.code === 7 ? qsTr("同一文件夹里的 %1 是 32 位程序，旁边放 64 位 dxgi.dll 后它将无法启动。").arg(page.game.blocker32 || "")
                               : page.game.bySteam === true ? qsTr("已阻止：%1").arg(page.steamReason(page.game.antiCheat))
                               : qsTr("已阻止：发现了 %1").arg(page.game.antiCheat || "")
                        hint: page.game && page.game.code === 3 ? qsTr("PushFPS Native 不会安装在这里。反作弊软件分不清它和作弊工具，账号可能因此被封禁。") : ""
                        hintColor: Theme.warn
                    }
                    VRow {
                        objectName: "native-game-online"
                        visible: !!page.game && page.game.onlineToo === true && !page.blocked
                        label: page.game ? page.steamReason(page.game.onlineReason) : ""
                        hint: qsTr("在线时，游戏自己的服务器可能封禁被改动过的游戏：安装 PushFPS Native 期间请离线游玩，或者上线前先移除它。")
                        hintColor: Theme.warn
                        VSwitch {
                            objectName: "native-offline"
                            visible: page.needsOffline
                            checked: page.playsOffline
                            onToggled: checked => page.playsOffline = checked
                        }
                    }
                    VRow {
                        objectName: "native-keep-other"
                        visible: page.other && !page.blocked
                        label: qsTr("这里已有另一个模组的 dxgi.dll（例如 ReShade）")
                        hint: qsTr("保留它：PushFPS Native 会在自己之后加载它 (dxgi.chain.dll)")
                        VSwitch {
                            checked: page.keepOther
                            onToggled: checked => page.keepOther = checked
                        }
                    }
                    VRow {
                        label: ""
                        RowLayout {
                            spacing: 6
                            VButton {
                                objectName: "native-install"
                                primary: true
                                text: page.ours ? qsTr("更新") : qsTr("安装")
                                enabled: !!page.game && page.game.checked === true && !page.blocked && !page.nm.busy
                                         && (!page.needsOffline || page.playsOffline) && (!page.other || page.keepOther)
                                onClicked: page.nm.install(page.game.exe, page.keepOther, page.playsOffline || page.ours)
                            }
                            VButton {
                                objectName: "native-remove"
                                visible: page.ours
                                text: qsTr("移除")
                                enabled: !page.nm.busy
                                onClicked: page.nm.remove(page.game.exe)
                            }
                            VButton {
                                objectName: "native-folder"
                                ghost: true
                                iconName: "folder"
                                text: qsTr("打开文件夹")
                                onClicked: page.nm.openFolder(page.game.exe)
                            }
                            VButton {
                                objectName: "native-forget"
                                ghost: true
                                text: qsTr("从列表中移除")
                                onClicked: page.nm.forgetGame(page.game.exe)
                            }
                        }
                    }
                    Text {
                        objectName: "native-message"
                        visible: page.nm && page.nm.message.length > 0
                        Layout.fillWidth: true
                        text: page.nm ? page.nm.message : ""
                        color: page.nm && page.nm.messageBad ? Theme.err : Theme.accent
                        font.family: Theme.fontUi; font.pixelSize: Theme.fsBody
                        wrapMode: Text.WordWrap
                    }
                }

                // The selected game's settings: PushFPS Native's own file for that game.
                VGroup {
                    objectName: "native-settings"
                    visible: !!page.game && page.game.checked === true && !page.blocked && page.nm.installed && page.nm.accepted
                    Layout.fillWidth: true
                    VRow {
                        label: qsTr("补帧")
                        VSeg {
                            objectName: "native-fg"
                            options: [{ id: "1", label: qsTr("关") }, { id: "2", label: "2X" }, { id: "3", label: "3X" }, { id: "4", label: "4X" }]
                            current: String(Math.round(page.gs.FrameGeneration || 1))
                            onPicked: id => page.set("FrameGeneration", Number(id))
                        }
                    }
                    VRow {
                        label: qsTr("帧节奏")
                        VSeg {
                            objectName: "native-pacing"
                            options: [{ id: "0", label: qsTr("垂直同步（无撕裂）") }, { id: "1", label: qsTr("VRR 或撕裂") }]
                            current: String(Math.round(page.gs.Pacing || 0))
                            onPicked: id => page.set("Pacing", Number(id))
                        }
                    }
                    VRow {
                        label: qsTr("保留静止像素 (HUD)")
                        hint: qsTr("静止不动的 HUD、准星和地图在生成的帧里保持游戏原样")
                        VSwitch {
                            objectName: "native-hold"
                            checked: page.gs.HoldStillPixels !== 0
                            onToggled: checked => page.set("HoldStillPixels", checked ? 1 : 0)
                        }
                    }
                    VRow {
                        label: qsTr("帧率上限")
                        value: (page.gs.FPSLimit || 0) > 0 ? Math.round(page.gs.FPSLimit) + " FPS" : qsTr("关")
                        VSlider {
                            objectName: "native-fps-limit"
                            implicitWidth: 180
                            from: 0; to: 240; stepSize: 1
                            valueFromModel: true
                            value: page.gs.FPSLimit || 0
                            onMoved: v => page.set("FPSLimit", v > 0 && v < 20 ? 20 : Math.round(v))
                        }
                    }
                    VRow {
                        label: qsTr("以 HDR 显示这个 SDR 游戏")
                        hint: qsTr("需要在 Windows 显示设置里打开“使用 HDR”")
                        VSwitch {
                            objectName: "native-hdr"
                            checked: page.gs.NativeHDR === 1
                            onToggled: checked => page.set("NativeHDR", checked ? 1 : 0)
                        }
                    }
                    VRow {
                        visible: page.gs.NativeHDR === 1
                        label: qsTr("纸白")
                        value: Math.round(page.gs.PaperWhite || 200) + " nits"
                        VSlider {
                            objectName: "native-paper"
                            implicitWidth: 180
                            from: 80; to: 500; stepSize: 10
                            valueFromModel: true
                            value: page.gs.PaperWhite || 200
                            onMoved: v => page.set("PaperWhite", v)
                        }
                    }
                    VRow {
                        visible: page.gs.NativeHDR === 1
                        label: qsTr("峰值亮度")
                        value: (page.gs.PeakBrightness || 0) > 0 ? Math.round(page.gs.PeakBrightness) + " nits" : qsTr("屏幕自身")
                        VSlider {
                            objectName: "native-peak"
                            implicitWidth: 180
                            from: 0; to: 4000; stepSize: 50
                            valueFromModel: true
                            value: page.gs.PeakBrightness || 0
                            onMoved: v => page.set("PeakBrightness", v < 200 ? 0 : v)
                        }
                    }
                    VRow {
                        visible: page.gs.NativeHDR === 1
                        label: qsTr("高光")
                        value: Number(page.gs.Highlights ?? 0.5).toFixed(2)
                        VSlider {
                            objectName: "native-highlights"
                            implicitWidth: 180
                            from: 0; to: 1; stepSize: 0.05
                            valueFromModel: true
                            value: page.gs.Highlights ?? 0.5
                            onMoved: v => page.set("Highlights", v)
                        }
                    }
                    VRow {
                        label: qsTr("锐化")
                        value: (page.gs.Sharpen || 0) > 0 ? Number(page.gs.Sharpen).toFixed(2) : qsTr("关")
                        VSlider {
                            objectName: "native-sharpen"
                            implicitWidth: 180
                            from: 0; to: 1; stepSize: 0.05
                            valueFromModel: true
                            value: page.gs.Sharpen || 0
                            onMoved: v => page.set("Sharpen", v)
                        }
                    }
                    VRow {
                        label: qsTr("饱和度")
                        value: Number(page.gs.Saturation ?? 1).toFixed(2)
                        VSlider {
                            objectName: "native-saturation"
                            implicitWidth: 180
                            from: 0; to: 2; stepSize: 0.05
                            valueFromModel: true
                            value: page.gs.Saturation ?? 1
                            onMoved: v => page.set("Saturation", v)
                        }
                    }
                    VRow {
                        label: qsTr("在屏幕上显示帧率")
                        VSwitch {
                            objectName: "native-perf"
                            checked: page.gs.PerformanceOverlay === 1
                            onToggled: checked => page.set("PerformanceOverlay", checked ? 1 : 0)
                        }
                    }
                    VRow {
                        label: qsTr("游戏启动时提示如何打开菜单")
                        VSwitch {
                            objectName: "native-notice-start"
                            checked: page.gs.StartupNotice !== 0
                            onToggled: checked => page.set("StartupNotice", checked ? 1 : 0)
                        }
                    }
                    VRow {
                        label: qsTr("这个游戏开启 PushFPS Native")
                        VSwitch {
                            objectName: "native-enabled"
                            checked: page.gs.Enabled !== 0
                            onToggled: checked => page.set("Enabled", checked ? 1 : 0)
                        }
                    }
                    Text {
                        Layout.fillWidth: true
                        text: qsTr("立即保存，下次启动游戏时生效。游戏里按 Ctrl+Shift+N 打开的菜单也有这些设置，还有更多，并且可以边玩边调。")
                        color: Theme.t3; font.family: Theme.fontUi; font.pixelSize: 12
                        wrapMode: Text.WordWrap
                    }
                }
            }
        }
    }
}
