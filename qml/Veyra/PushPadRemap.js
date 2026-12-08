// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
//
// PushFPS 4.6: the controller's buttons put on other buttons (issue 47). One preference, "pushPadRemap":
// {"on": true, "map": {"cross": "circle", "create": "none"}}, holding only what is moved. The program reads it
// in bridge/PushKbm.cpp and applies it in remoteplay/PushPadRemap.h, whose control names these are: change both
// together. Pure: no Qt (tests/js/push_pad_remap_test.js).
.pragma library

var controls = ["cross", "circle", "square", "triangle", "up", "down", "left", "right",
                "l1", "r1", "l2", "r2", "l3", "r3", "options", "create", "touchpad"]

function config(text) {
    var out = { on: false, map: {} }
    var parsed = null
    try { parsed = JSON.parse(String(text || "")) } catch (e) { parsed = null }
    if (!parsed || typeof parsed !== "object" || Array.isArray(parsed)) return out
    out.on = parsed.on === true
    var map = parsed.map
    if (map && typeof map === "object" && !Array.isArray(map)) {
        for (var i = 0; i < controls.length; ++i) {
            var from = controls[i], to = map[from]
            if (typeof to !== "string" || to === from) continue
            if (to === "none" || controls.indexOf(to) >= 0) out.map[from] = to
        }
    }
    return out
}

function targetOf(cfg, from) { return (cfg && cfg.map && cfg.map[from]) || from }

function moved(cfg) {
    var n = 0
    for (var i = 0; i < controls.length; ++i) if (targetOf(cfg, controls[i]) !== controls[i]) ++n
    return n
}

function text(cfg) {
    var map = {}
    for (var i = 0; i < controls.length; ++i) {
        var from = controls[i], to = targetOf(cfg, from)
        if (to !== from) map[from] = to
    }
    return JSON.stringify({ on: cfg && cfg.on === true, map: map })
}

function withTarget(cfg, from, to) {
    if (controls.indexOf(from) < 0 || (to !== "none" && controls.indexOf(to) < 0)) return cfg
    var next = { on: cfg.on === true, map: {} }
    for (var k in cfg.map) next.map[k] = cfg.map[k]
    if (to === from) delete next.map[from]
    else next.map[from] = to
    return next
}

// Two controls traded: what each pressed, the other presses now (the common case: confirm on Circle).
function swapped(cfg, a, b) {
    var ta = targetOf(cfg, a), tb = targetOf(cfg, b)
    return withTarget(withTarget(cfg, a, tb), b, ta)
}

function withOn(cfg, on) { return { on: on === true, map: cfg.map } }
function reset(cfg) { return { on: cfg.on === true, map: {} } }
