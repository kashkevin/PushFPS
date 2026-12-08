#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
#
# The 4.6 video: what is new in 4.6.0. The same machinery (make_release_video.py, the fact cards of
# make_v45_video.py) and the same beats, so the same music fits. Same commands:
#
#   python3 scripts/brand/make_v46_video.py --frame 12.5 frame.png
#   python3 scripts/brand/make_v46_video.py --parts out/v46 [n ...]
#   python3 scripts/brand/make_v46_video.py --join out/v46 film.mp4 --audio music.mp3
#
# The screenshots are not in the repository. They are the V-* entries of the screenshots workflow on the
# scratch branch video/v46 (1600 x 900), taken from the 4.6.0 release build, into out/v46-shots (or the folder
# PUSHFPS_VIDEO_SHOTS names): V-01-padremap and V-02-padremap-list (the Controller buttons window),
# V-03-home-padremap (quick setup, scrolled to its row), V-04-padremap-xbox (the window with Xbox names).
# What would need a console on the build machine (buttons pressed on a controller) is drawn and says that it
# is an illustration.
import math, os, sys
from functools import lru_cache
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import make_release_video as V
import make_v45_video as V45
from make_release_video import (FPS, LIME, T1, T2, T3, EDGE, beat, at, clamp, out_cubic, in_out_cubic,
                                put, window, focus, highlight, caption, scrim, chip, text_sprite, font,
                                rim_sprite, cam_base, cam_region, cam_mix)
from make_tour_video import panel, heading
from make_v45_video import facts

V.SHOTS = os.environ.get("PUSHFPS_VIDEO_SHOTS") or os.path.join(V.ROOT, "out", "v46-shots")
# The home page behind each window ends its source panel with a line of credits; the film is about PushFPS's
# own changes (the credit is in the release notes and the post), so that line is covered with the panel's own
# colour, as in the 4.5 films. CREDIT_BOX is measured on the V-* pictures.
CREDIT_BOX = (230, 706, 470, 734)


@lru_cache(maxsize=None)
def shot_without_credit_line(name):
    im = V45._shot(name).copy()
    for box in [CREDIT_BOX] + RUNNER_LINES.get(name, []):
        fill = im.getpixel((box[0] + 4, box[1] - 6))
        ImageDraw.Draw(im).rectangle(box, fill=fill)
    return im


V.shot = shot_without_credit_line
V.INTRO_TAG = [("4.6", LIME), ("   what's new", T1)]
V.ALSO_HEAD = [("Also in ", T1), ("4.6", LIME)]
V.OUTRO_TAG = [("4.6", LIME), ("  is out", T1)]
V.ALSO = [("Lowest latency", "Says what full screen saves"),
          ("Measurement clock", "Time PushFPS with a phone camera"),
          ("Virtual camera", "A safer setup for every program"),
          ("Capture cards", "UGREEN 25854 reported working"),
          ("Linux and macOS", "Ambient fill fills the bars"),
          ("Thank you", "eumarcodev and ShyVortex")]

# Rectangles in a 1600 x 900 screenshot (x, y, w, h), measured on the V-* pictures.
PAD_SWAP = (541, 240, 506, 58)       # V-01-padremap: the swap row
PAD_LIST = (541, 184, 506, 352)      # V-02-padremap-list: the control rows
HOME_ROW = (1180, 232, 396, 60)      # V-03-home-padremap: the Controller buttons row
XBOX_LIST = (541, 184, 506, 176)     # V-04-padremap-xbox: the first four rows, with Xbox names
# The build machine has no graphics card, so V-03's upscaling row says what that machine lacks; that one line
# is covered with the panel's colour, like the credit line (the rule: nothing that reads as a limit of the
# program when it is one of the runner).
RUNNER_LINES = {"V-03-home-padremap": [(1186, 750, 1470, 770)]}


# ---------------------------------------------------------------- the drawn controller
def face_symbol(d, name, cx, cy, r, colour):
    w = 4
    if name == "Cross":
        d.line((cx - r, cy - r, cx + r, cy + r), fill=colour, width=w)
        d.line((cx - r, cy + r, cx + r, cy - r), fill=colour, width=w)
    elif name == "Circle":
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=colour, width=w)
    elif name == "Square":
        d.rectangle((cx - r, cy - r, cx + r, cy + r), outline=colour, width=w)
    elif name == "Triangle":
        d.polygon([(cx, cy - r - 2), (cx - r - 2, cy + r - 1), (cx + r + 2, cy + r - 1)], outline=colour, width=w)


def controller_sprite(lit, stick_l=(0, 0), stick_r=(0, 0), w=640, h=380):
    """A controller drawn plainly, no console maker's shape: shoulders, d-pad, face buttons, sticks."""
    im = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((40, 70, w - 41, h - 61), radius=110, fill=(28, 35, 44, 255), outline=EDGE + (255,), width=2)
    f = font("semi", 22)
    for x0, name, y0 in ((70, "L2", 4), (w - 230, "R2", 4), (70, "L1", 38), (w - 230, "R1", 38)):
        on = name in lit
        d.rounded_rectangle((x0, y0, x0 + 160, y0 + (26 if y0 == 4 else 24)), radius=12,
                            fill=(LIME if on else (34, 42, 52)) + (255,), outline=EDGE + (255,), width=2)
        d.text((x0 + 80 - f.getlength(name) / 2, y0 + 1), name, font=f, fill=((13, 26, 4) if on else T2) + (255,))
    cx, cy = 150, 170
    for dx, dy in ((0, -34), (0, 34), (-34, 0), (34, 0)):
        d.rounded_rectangle((cx + dx - 16, cy + dy - 16, cx + dx + 16, cy + dy + 16), radius=6, fill=(40, 49, 60, 255))
    fx, fy = w - 150, 170
    for name, (dx, dy) in {"Triangle": (0, -42), "Cross": (0, 42), "Square": (-42, 0), "Circle": (42, 0)}.items():
        on = name in lit
        d.ellipse((fx + dx - 22, fy + dy - 22, fx + dx + 22, fy + dy + 22), fill=(LIME if on else (40, 49, 60)) + (255,),
                  outline=EDGE + (255,), width=2)
        face_symbol(d, name, fx + dx, fy + dy, 9, ((13, 26, 4) if on else T2) + (255,))
    for (sx, sy), (vx, vy) in (((240, 250), stick_l), ((w - 240, 250), stick_r)):
        d.ellipse((sx - 46, sy - 46, sx + 46, sy + 46), fill=(18, 23, 29, 255), outline=EDGE + (255,), width=2)
        on = abs(vx) + abs(vy) > 0.05
        px, py = sx + vx * 22, sy + vy * 22
        d.ellipse((px - 30, py - 30, px + 30, py + 30), fill=(LIME if on else (52, 62, 76)) + (255,))
    return im


# (beat, pressed on the controller, what the console gets, left stick, label)
DEMO = [
    (8.7, ("Cross",), ("Circle",), (0, 0), "✕ presses ○"),
    (10.1, ("Circle",), ("Cross",), (0, 0), "○ presses ✕"),
    (11.5, ("Triangle",), ("R2",), (0, 0), "△ presses R2"),
    (12.9, (), (), (0.7, -0.6), "The sticks stay as they are"),
]


def demo_state(t):
    current = None
    for row in DEMO:
        if t >= beat(row[0]):
            current = row
    return current


def label_sprite(text):
    """The demo's label; the four face buttons' symbols are drawn, since the film's typeface has none."""
    f = font("semi", 40)
    glyphs = {"✕": "Cross", "○": "Circle", "△": "Triangle", "□": "Square"}
    parts, width = [], 0
    for ch in text:
        if ch in glyphs:
            parts.append(("sym", glyphs[ch]))
            width += 36
        else:
            parts.append(("txt", ch))
            width += f.getlength(ch)
    im = Image.new("RGBA", (int(width) + 16, 60), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    x = 4
    for kind, v in parts:
        if kind == "sym":
            face_symbol(d, v, x + 16, 30, 11, LIME + (255,))
            x += 36
        else:
            d.text((x, 4), v, font=f, fill=T1 + (255,))
            x += f.getlength(v)
    return im


def scene_pad_demo(canvas, t):
    t0, t1 = beat(8), beat(16)
    enter = out_cubic(at(t, t0, t0 + 0.3))
    a = enter * (1 - at(t, t1 - 0.2, t1))
    heading(canvas, [("Controller buttons, ", T1), ("your way", LIME)], 100, enter, a)
    state = demo_state(t)
    pressed = state[1] if state else ()
    gets = state[2] if state else ()
    stick = state[3] if state else (0, 0)
    if stick != (0, 0):
        wob = math.sin((t - t0) * 6.0) * 0.2
        stick = (clamp(stick[0] + wob, -1, 1), stick[1])
    pw, ph = 800, 460
    for i, (lit, name, lime) in enumerate(((pressed, "Your controller", False), (gets, "What the console gets", True))):
        k = out_cubic(at(t, t0 + 0.12 + i * 0.16, t0 + 0.5 + i * 0.16))
        x, y = (140 if i == 0 else 980), 250 + (1 - k) * 30
        panel(canvas, Image.new("RGB", (pw, ph), (16, 21, 27)), x, y, a * k, lime=lime)
        put(canvas, controller_sprite(lit, stick, (0, 0)), x + 80, y + 50, a * k)
        put(canvas, chip(name, lime), x + 22, y - 50, a * k)
    if state:
        lab = label_sprite(state[4])
        fade = out_cubic(at(t, beat(state[0]), beat(state[0]) + 0.25))
        put(canvas, lab, 960 - lab.width / 2, 722 + (1 - fade) * 12, a * fade)
    caption(canvas, t, t0 + 0.3, t1, "Any button on any button", "Or on nothing. PS5 and Xbox streaming. Illustration", y=806)


# ---------------------------------------------------------------- the real program
def scene_pad_window(canvas, t):
    b0, b1 = 16, 24
    cam = cam_mix(cam_base(), cam_region(515, 100, 575, 560, max_s=1.6),
                  in_out_cubic(at(t, beat(17.0), beat(17.0) + 0.7)))
    enter = out_cubic(at(t, beat(b0), beat(b0) + 0.3))
    leave = at(t, beat(b1) - 0.18, beat(b1))
    swap = in_out_cubic(at(t, beat(20.2), beat(20.2) + 0.35))
    alpha = enter * (1 - leave)
    window(canvas, "V-01-padremap", cam, alpha=alpha, shadow=clamp(1.7 - cam[0]))
    if swap > 0.001:
        window(canvas, "V-02-padremap-list", cam, alpha=alpha * swap, shadow=0.0)
    lit1 = at(t, beat(18), beat(18) + 0.3) * (1 - at(t, beat(20.0), beat(20.0) + 0.25))
    focus(canvas, cam, PAD_SWAP, lit1, radius=8, grow=6, blur=5.0, dim=0.36)
    highlight(canvas, cam, PAD_SWAP, lit1 * 0.9, radius=8, grow=6)
    lit2 = at(t, beat(20.8), beat(20.8) + 0.3) * (1 - at(t, beat(b1) - 0.2, beat(b1)))
    focus(canvas, cam, PAD_LIST, lit2, radius=8, grow=6, blur=5.0, dim=0.36)
    highlight(canvas, cam, PAD_LIST, lit2 * 0.9, radius=8, grow=6)
    scrim(canvas, cam, alpha)
    caption(canvas, t, beat(b0) + 0.2, beat(20.4), "One press swaps Cross and Circle", "For games that confirm with Circle")
    caption(canvas, t, beat(20.4) + 0.1, beat(b1), "Every button, your choice", "Seventeen buttons; the PS button stays put")


def scene_pad_where(canvas, t):
    b0, b1 = 24, 32
    rx, ry, rw, rh = HOME_ROW
    cam = cam_mix(cam_base(), cam_region(rx - 30, ry - 150, rw + 60, 380, max_s=1.9),
                  in_out_cubic(at(t, beat(25), beat(25) + 0.7)))
    enter = out_cubic(at(t, beat(b0), beat(b0) + 0.3))
    leave = at(t, beat(b1) - 0.18, beat(b1))
    window(canvas, "V-03-home-padremap", cam, alpha=enter * (1 - leave), shadow=clamp(1.7 - cam[0]))
    lit = at(t, beat(26.2), beat(26.2) + 0.3) * (1 - at(t, beat(b1) - 0.2, beat(b1)))
    focus(canvas, cam, HOME_ROW, lit, radius=8, grow=6, blur=5.0, dim=0.36)
    highlight(canvas, cam, HOME_ROW, lit * 0.9, radius=8, grow=6)
    scrim(canvas, cam, enter * (1 - leave))
    caption(canvas, t, beat(b0) + 0.2, beat(28.2), "In quick setup", "Change opens the layout, the switch turns it on")
    caption(canvas, t, beat(28.2) + 0.1, beat(b1), "Works with the mouse and keyboard", "Both reach the console together")


def scene_xbox(canvas, t):
    facts(canvas, t, 32, 40, [("Xbox: ", T1), ("every button counts", LIME)],
          [("Buttons in every game", "Games on Microsoft's newer input respond now"),
           ("Mouse and keyboard too", "They reach those games as well"),
           ("No touch controls", "GTA Online keeps the controller layout"),
           ("Your button layout", "Works on Xbox streaming too")],
          None)


def scene_latency(canvas, t):
    facts(canvas, t, 40, 48, [("Lowest latency, ", T1), ("lower", LIME)],
          [("Shown the moment it arrives", "With frame generation off, no refresh wait"),
           ("No tearing with VRR", "On G-SYNC and FreeSync screens"),
           ("Smooth with frame generation", "It switches along with it"),
           ("Hitches let go", "One slow frame no longer holds back a second")],
          None)


def scene_sound(canvas, t):
    facts(canvas, t, 48, 56, [("Cleaner sound, ", T1), ("steadier app", LIME)],
          [("No clicks with USB cards", "The sound's clock runs on through jumps"),
           ("No Dolby or DTS buzz", "A rejected stream stays silent"),
           ("Any Windows user name", "Every script, every language"),
           ("FSR without a crash", "Switch upscaling while it generates")],
          None)


def scene_pad_xbox(canvas, t):
    b0, b1 = 56, 64
    rx, ry, rw, rh = XBOX_LIST
    cam = cam_mix(cam_base(), cam_region(rx - 20, ry - 60, rw + 40, rh + 80, max_s=1.6),
                  in_out_cubic(at(t, beat(57), beat(57) + 0.7)))
    enter = out_cubic(at(t, beat(b0), beat(b0) + 0.3))
    leave = at(t, beat(b1) - 0.18, beat(b1))
    window(canvas, "V-04-padremap-xbox", cam, alpha=enter * (1 - leave), shadow=clamp(1.7 - cam[0]))
    lit = at(t, beat(58.2), beat(58.2) + 0.3) * (1 - at(t, beat(b1) - 0.2, beat(b1)))
    focus(canvas, cam, XBOX_LIST, lit, radius=8, grow=6, blur=5.0, dim=0.36)
    highlight(canvas, cam, XBOX_LIST, lit * 0.9, radius=8, grow=6)
    scrim(canvas, cam, enter * (1 - leave))
    caption(canvas, t, beat(b0) + 0.2, beat(b1), "Xbox names on an Xbox", "A, B, X and Y when your console is an Xbox")


def scene_bridge(canvas, t):
    t0, t1 = beat(64), beat(68)
    enter = out_cubic(at(t, t0, t0 + 0.3))
    a = enter * (1 - at(t, t1 - 0.2, t1))
    sp = text_sprite([("Your controller,", T1)], "title", 92)
    put(canvas, sp, 960 - sp.width / 2, 380 + (1 - enter) * 24, a)
    k = out_cubic(at(t, t0 + 0.5, t0 + 0.8))
    sp2 = text_sprite([("your layout.", LIME)], "title", 92)
    put(canvas, sp2, 960 - sp2.width / 2, 500 + (1 - k) * 24, a * k)


def frame(t):
    canvas = V.background().copy()
    if t < beat(8):
        V.scene_intro(canvas, t)
    if beat(8) - 0.05 <= t < beat(16):
        scene_pad_demo(canvas, t)
    if beat(16) <= t < beat(24):
        scene_pad_window(canvas, t)
    if beat(24) <= t < beat(32):
        scene_pad_where(canvas, t)
    if beat(32) <= t < beat(40):
        scene_xbox(canvas, t)
    if beat(40) <= t < beat(48):
        scene_latency(canvas, t)
    if beat(48) <= t < beat(56):
        scene_sound(canvas, t)
    if beat(56) <= t < beat(64):
        scene_pad_xbox(canvas, t)
    if beat(64) <= t < beat(68):
        scene_bridge(canvas, t)
    if beat(68) <= t < beat(80):
        V.scene_also(canvas, t)
    if t >= beat(80):
        V.scene_outro(canvas, t)
    return canvas.convert("RGB")


V.frame = frame
V.PARTS = [("intro", 0, 8), ("pad", 8, 32), ("facts", 32, 56), ("xbox", 56, 64), ("bridge", 64, 68), ("also", 68, 80), ("outro", 80, None)]

if __name__ == "__main__":
    V.main()
