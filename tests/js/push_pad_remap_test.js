// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
// PushFPS 4.6: the rules of qml/Veyra/PushPadRemap.js (the controller's buttons on other buttons, issue 47).
'use strict'
const t = require('./load.js')
const R = t.load('PushPadRemap.js')
const check = t.check

const empty = R.config("")
check(empty.on === false && R.moved(empty) === 0, "nothing saved: off, nothing moved")
check(R.config("not json").on === false && R.config("[1]").on === false && R.config("{\"on\":\"yes\"}").on === false, "damaged text reads as off")
const read = R.config(JSON.stringify({ on: true, map: { cross: "circle", circle: "cross", create: "none", ps: "cross", square: "ps", l2: "l2", r1: 5 } }))
check(read.on && R.targetOf(read, "cross") === "circle" && R.targetOf(read, "circle") === "cross" && R.targetOf(read, "create") === "none", "a saved map is read")
check(R.targetOf(read, "square") === "square" && R.targetOf(read, "r1") === "r1" && read.map.ps === undefined && read.map.l2 === undefined,
      "unknown names, the PS button, a control on itself and wrong types are left out")
check(R.moved(read) === 3, "three controls moved")
const back = R.config(R.text(read))
check(JSON.stringify(back) === JSON.stringify(read), "written and read again, the same")
check(R.text(R.withOn(R.config(""), true)) === "{\"on\":true,\"map\":{}}", "switched on with nothing moved writes an empty map")
let c = R.withTarget(R.config(""), "triangle", "r2")
check(R.targetOf(c, "triangle") === "r2", "a control is put on another")
c = R.withTarget(c, "triangle", "triangle")
check(R.moved(c) === 0 && R.text(c).indexOf("triangle") < 0, "put back on itself, it is not written")
check(R.withTarget(c, "ps", "cross") === c && R.withTarget(c, "cross", "ps") === c, "the PS button can be neither moved nor a target")
c = R.swapped(R.config(""), "cross", "circle")
check(R.targetOf(c, "cross") === "circle" && R.targetOf(c, "circle") === "cross", "swapped: each presses the other")
c = R.swapped(c, "cross", "circle")
check(R.moved(c) === 0, "swapped twice: as before")
check(R.moved(R.reset(read)) === 0 && R.reset(read).on === true, "reset keeps the switch and moves nothing")
check(R.controls.length === 17 && R.controls.indexOf("ps") < 0, "seventeen controls, no PS button")
t.done('push_pad_remap')
