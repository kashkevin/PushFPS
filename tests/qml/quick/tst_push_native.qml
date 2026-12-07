// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS 4.7 Native mode: the safety notice comes first, a game with an anti-cheat (here Steam's VAC) can
// never be installed into, a game with online play needs the player's word to play offline, a setting
// changed on the page is written to that game's own file, and the settings shown are the chosen game's own.
import QtQuick
import QtTest
import Veyra

Item {
    id: fixture
    width: 1500; height: 1000
    PushNativePage { id: page; parent: fixture; width: fixture.width; height: fixture.height; visible: true; enabled: true }

    readonly property var plain: ({exe: "C:\\Games\\Plain\\plain.exe", name: "plain.exe", folder: "C:\\Games\\Plain", checked: true, code: 0,
                                    dxgi: "none", graphics: "Direct3D 11", likelySupported: true, onlineToo: false, steamGame: false})
    readonly property var vac: ({exe: "D:\\S\\steamapps\\common\\Vac\\vac.exe", name: "vac.exe", folder: "D:\\S\\steamapps\\common\\Vac", checked: true, code: 3,
                                  dxgi: "none", graphics: "Direct3D 12", likelySupported: true, antiCheat: "Steam lists Valve Anti-Cheat (VAC) for this game",
                                  bySteam: true, steamGame: true, steamInfoRead: true, steamName: "A VAC Game", onlineToo: false})
    readonly property var online: ({exe: "D:\\S\\steamapps\\common\\Souls\\souls.exe", name: "souls.exe", folder: "D:\\S\\steamapps\\common\\Souls", checked: true,
                                     code: 8, dxgi: "none", graphics: "Direct3D 12", likelySupported: true, onlineToo: true, steamGame: true, steamInfoRead: true,
                                     steamName: "Souls", onlineReason: "Steam lists online play for this game as well as single-player"})
    readonly property var installed: ({exe: "C:\\Games\\Mine\\mine.exe", name: "mine.exe", folder: "C:\\Games\\Mine", checked: true, code: 0,
                                        dxgi: "ours", version: "1.0.1", graphics: "Direct3D 11", likelySupported: true, onlineToo: false})

    TestCase {
        name: "PushNative"
        when: windowShown
        function init() {
            veyra.pushNative.accepted = false
            veyra.pushNative.games = []
            veyra.pushNative.calls = []
            page.selected = ""
        }
        function control(name) { const c = findChild(page, name); verify(c !== null, name); return c }
        function called(kind) { return veyra.pushNative.calls.filter(c => c[0] === kind) }

        function test_the_safety_notice_comes_first() {
            tryVerify(() => control("native-notice").visible, 3000)
            const accept = control("native-accept")
            verify(accept.visible, "the notice has to be read once")
            verify(!control("native-add").visible, "nothing can be added before the notice is read")
            accept.clicked()
            verify(veyra.pushNative.accepted)
            tryVerify(() => control("native-add").visible, 3000)
            verify(!accept.visible)
            verify(control("native-notice").visible, "the notice stays on the page")
            verify(control("native-empty").visible, "an empty list says how to add a game")
            control("native-add").clicked()
            compare(called("add").length, 1)
        }

        function test_a_plain_game_installs() {
            veyra.pushNative.accepted = true
            veyra.pushNative.games = [fixture.plain]
            tryCompare(page, "selected", fixture.plain.exe, 3000)
            const install = control("native-install")
            tryVerify(() => install.visible && install.enabled, 3000)
            install.clicked()
            const c = called("install")
            compare(c.length, 1)
            compare(c[0][1], fixture.plain.exe)
            compare(c[0][2], false)
            compare(c[0][3], false, "no word about playing offline for a game without online play")
        }

        function test_a_game_with_valve_anti_cheat_is_never_installed() {
            veyra.pushNative.accepted = true
            veyra.pushNative.games = [fixture.vac]
            tryCompare(page, "selected", fixture.vac.exe, 3000)
            tryVerify(() => control("native-game-blocked").visible, 3000)
            verify(control("native-game-blocked").label.indexOf("VAC") >= 0, control("native-game-blocked").label)
            verify(!control("native-install").enabled, "install stays off")
            verify(!control("native-settings").visible, "no settings for a game it cannot be installed in")
            verify(control("native-game-steam").visible)
        }

        function test_online_play_needs_the_word_to_play_offline() {
            veyra.pushNative.accepted = true
            veyra.pushNative.games = [fixture.online]
            tryCompare(page, "selected", fixture.online.exe, 3000)
            tryVerify(() => control("native-game-online").visible, 3000)
            const install = control("native-install")
            verify(!install.enabled, "install waits for the word")
            const offline = control("native-offline")
            verify(offline.visible)
            offline.toggled(true)
            tryVerify(() => install.enabled, 3000)
            install.clicked()
            const c = called("install")
            compare(c.length, 1)
            compare(c[0][3], true, "the word is passed on (--offline)")
        }

        // 4.7.0 read them through `game` in the handler of `selected`, before that binding had followed: every game
        // showed the settings of the one chosen before it.
        function test_the_settings_shown_are_the_chosen_games_own() {
            veyra.pushNative.accepted = true
            veyra.pushNative.games = [fixture.plain, fixture.installed]
            tryCompare(page, "selected", fixture.plain.exe, 3000)
            tryVerify(() => control("native-settings").visible, 3000)
            compare(control("native-fg").current, "1")
            verify(!control("native-hdr").checked)
            page.selected = fixture.installed.exe
            tryCompare(control("native-fg"), "current", "3", 3000)
            verify(control("native-hdr").checked, "the installed game's own HDR switch")
            page.selected = fixture.plain.exe
            tryCompare(control("native-fg"), "current", "1", 3000)
            verify(!control("native-hdr").checked)
        }

        function test_an_installed_game_can_be_removed_and_set_up() {
            veyra.pushNative.accepted = true
            veyra.pushNative.games = [fixture.plain, fixture.installed]
            page.selected = fixture.installed.exe
            tryVerify(() => control("native-remove").visible, 3000)
            compare(control("native-install").text.length > 0, true)
            control("native-remove").clicked()
            compare(called("remove").length, 1)
            compare(called("remove")[0][1], fixture.installed.exe)
            const fg = control("native-fg")
            tryVerify(() => control("native-settings").visible, 3000)
            fg.picked("3")
            tryVerify(() => called("set").length === 1, 3000)
            const s = called("set")[0]
            compare(s[1], fixture.installed.exe)
            compare(s[2], "FrameGeneration")
            compare(s[3], 3)
            control("native-hdr").toggled(true)
            tryVerify(() => called("set").length === 2, 3000)
            compare(called("set")[1][2], "NativeHDR")
            compare(called("set")[1][3], 1)
        }
    }
}
