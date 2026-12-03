#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 DosukaSOL and the PushFPS contributors. Part of PushFPS, a modified version of Veyra.
"""Turns evidence crops (logs/evidence/*.slev: group-NN.slev up to Package 18, g<seq>-b<block>-s<score>.slev since Package 19;
include/veyra/pipeline/PushEvidence.h) into PNG pictures. Crop sizes come from each file's header (side crop 384 px since Package 19).

    python3 -I tools/evidence/read_evidence.py group-07.slev [out-folder] [--zoom 3]

Writes one PNG per picture and crop (<group>-<kind>-<centre|side>.png) and one sheet per crop with all pictures of
the group side by side in display order: real A, input A, then every generated frame as the generator returned it
(raw N) and as shown (generated N), input B, real B. A mark in "input": it reached the generator. Clean inputs but
copies in "raw": the generator made them. "raw" clean but "generated" not: the compose put them there. HDR10 pictures (format 24,
output mode 2) are PQ codes: they are shown as their code values (8 bits of the 10), which is how a PQ picture looks
on an SDR screen without tone mapping: dim, but every edge and copy is where it is in the real picture. Standard
library only (struct, zlib). Nothing is uploaded or sent anywhere.
"""
import struct, sys, zlib, os


def read(path):
    data = open(path, 'rb').read()
    if data[:5] != b'SLEV1':
        raise SystemExit('not an evidence file: ' + path)
    v = struct.unpack_from('<12I', data, 8)
    header = dict(headerBytes=v[0], format=v[1], outputMode=v[2], width=v[3], height=v[4], images=v[5], crops=v[6], group=v[7],
                  multiplier=v[8], flags=v[9])
    dx, dy = struct.unpack_from('<2i', data, 8 + 40)
    header['shift'] = None if dx == 0x7fffffff else (dx, dy)
    # Where the shift comes from (include/veyra/pipeline/PushEvidenceRules.h pushEvidenceShiftSource): from stream
    # "s14-xhair" on the aim refill's checked motion d (flags 16 and 128), else unknown; older files: the side crop's estimate.
    header['shiftSource'] = 'none' if header['shift'] is None else ('aim' if (header['flags'] & 144) == 144 else 'crop')
    at = 8 + 48
    rects = [struct.unpack_from('<4I', data, at + 16 * i) for i in range(header['crops'])]
    at += 16 * header['crops']
    kinds = [struct.unpack_from('<2I', data, at + 8 * i) for i in range(header['images'])]
    at = header['headerBytes']
    pictures = []
    for kind, time in kinds:
        crops = []
        for (x, y, w, h) in rects:
            crops.append((w, h, struct.unpack_from('<%dI' % (w * h), data, at)))
            at += 4 * w * h
        pictures.append((kind, time, crops))
    return header, rects, pictures


def name(kind):
    return {0: 'realA', 1: 'inputA', 2: 'realB', 3: 'inputB'}.get(kind, 'raw%d' % (kind - 32) if kind >= 32 else 'generated%d' % (kind - 16))


def rgb(words, ten_bit):
    out = bytearray()
    for w in words:
        if ten_bit:
            out += bytes(((w & 1023) >> 2, ((w >> 10) & 1023) >> 2, ((w >> 20) & 1023) >> 2))
        else:
            out += bytes((w & 255, (w >> 8) & 255, (w >> 16) & 255))
    return bytes(out)


def png(path, w, h, pixels, zoom=1):
    rows = bytearray()
    for y in range(h):
        row = bytearray()
        for x in range(w):
            row += pixels[(y * w + x) * 3:(y * w + x) * 3 + 3] * zoom
        for _ in range(zoom):
            rows += b'\x00' + row

    def chunk(tag, body):
        return struct.pack('>I', len(body)) + tag + body + struct.pack('>I', zlib.crc32(tag + body) & 0xffffffff)
    open(path, 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w * zoom, h * zoom, 8, 2, 0, 0, 0)) +
                           chunk(b'IDAT', zlib.compress(bytes(rows), 6)) + chunk(b'IEND', b''))


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    zoom = int(sys.argv[sys.argv.index('--zoom') + 1]) if '--zoom' in sys.argv else 1
    if '--zoom' in sys.argv:
        args = [a for a in args if a != str(zoom)]
    if not args:
        raise SystemExit(__doc__)
    header, rects, pictures = read(args[0])
    out = args[1] if len(args) > 1 else os.path.dirname(os.path.abspath(args[0]))
    os.makedirs(out, exist_ok=True)
    ten_bit = header['format'] == 24
    base = os.path.splitext(os.path.basename(args[0]))[0]
    # detailRestore (Package 19 stream "motion"): flag 1024 = rawN before Detail restore, generatedN after it (printed 1); flag 2048 =
    # after Turn assist too (printed 2). Flags 16..512 are stream xhair's (aim refill).
    f = header['flags']
    print('%s: %dx%d format=%d mode=%d multiplier=%d preClean=%d fastPath=%d guard=%d mark=%d refill=%d refillSeed=%d refillGrown=%d '
          'refillMoved=%d refillFilled=%d refillRestored=%d refillCoreLost=%d detailRestore=%d backgroundShiftPx=%s shiftSource=%s' % (
              base, header['width'], header['height'], header['format'], header['outputMode'], header['multiplier'], f & 1,
              (f >> 1) & 1, (f >> 2) & 1, (f >> 3) & 1, (f >> 4) & 1, (f >> 5) & 1, (f >> 6) & 1, (f >> 7) & 1, (f >> 8) & 1, (f >> 9) & 1,
              (f >> 12) & 1, 1 if f & 1024 else 2 if f & 2048 else 0,
              header['shift'], header['shiftSource']))
    if header['shift']:
        dx, dy = header['shift']
        print('  copies of a still mark at the centre c would lie at: generated 1 (t=1/3): c%+.0f,%+.0f (from A) and c%+.0f,%+.0f (from B); '
              'generated 2 (t=2/3): c%+.0f,%+.0f (from A) and c%+.0f,%+.0f (from B)' % (dx / 3, dy / 3, -2 * dx / 3, -2 * dy / 3, 2 * dx / 3, 2 * dy / 3, -dx / 3, -dy / 3))
    # Each generated frame twice: as the generator returned it (raw) and as shown.
    def place(kind):
        if kind in (0, 1):
            return kind
        if kind in (3, 2):
            return 1000 + (0 if kind == 3 else 1)
        return 10 + 2 * (kind - 32) if kind >= 32 else 11 + 2 * (kind - 16)
    order = sorted(range(len(pictures)), key=lambda i: place(pictures[i][0]))
    for crop, label in enumerate(('centre', 'side')):
        x, y, w, h = rects[crop]
        sheet = bytearray(w * len(order) * h * 3)
        for column, i in enumerate(order):
            kind, time, crops = pictures[i]
            pixels = rgb(crops[crop][2], ten_bit)
            png(os.path.join(out, '%s-%s-%s.png' % (base, name(kind), label)), w, h, pixels, zoom)
            for row in range(h):
                sheet[(row * w * len(order) + column * w) * 3:(row * w * len(order) + column * w + w) * 3] = pixels[row * w * 3:(row + 1) * w * 3]
        png(os.path.join(out, '%s-sheet-%s.png' % (base, label)), w * len(order), h, bytes(sheet), zoom)
        print('  %s crop %dx%d at %d,%d: %s' % (label, w, h, x, y, ' | '.join(name(pictures[i][0]) for i in order)))


if __name__ == '__main__':
    main()
