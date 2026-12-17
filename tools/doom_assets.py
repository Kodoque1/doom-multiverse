#!/usr/bin/env python3
"""doom_assets.py - Doom's own look for viewer/underneath.html, from an IWAD.

    doom_assets.py IWAD OUT.json

Out: the status bar font (STCFN*) as a TrueType font, one square per pixel, and
the marine's status bar faces (STF*) as one sprite sheet. Both base64, ready to
be put in the page. Use Freedoom's IWAD: its art is BSD-licensed, id's is not.
"""
import base64
import io
import json
import os
import struct
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from navmesh import read_wad                            # noqa: E402

# The faces, in Doom's own order (st_stuff.c): per pain level 0..4, three looks
# (straight, left, right), turned right and left, ouch, evil grin, rampage; then
# god mode and dead.
PER_PAIN = ["ST{p}0", "ST{p}1", "ST{p}2", "TR{p}0", "TL{p}0", "OUCH{p}", "EVL{p}", "KILL{p}"]
FACES = ["STF" + f.format(p=p) for p in range(5) for f in PER_PAIN] + ["STFGOD0", "STFDEAD0"]


def patch(blob, pal):
    """A Doom picture: RGBA, and its offsets."""
    w, h, lo, to = struct.unpack_from("<hhhh", blob, 0)
    img = np.zeros((h, w, 4), np.uint8)
    cols = struct.unpack_from("<%di" % w, blob, 8)
    for x, c in enumerate(cols):
        while blob[c] != 0xFF:
            y0, n = blob[c], blob[c + 1]
            px = blob[c + 3:c + 3 + n]
            for i, v in enumerate(px):
                img[y0 + i, x, :3] = pal[v]
                img[y0 + i, x, 3] = 255
            c += n + 4
    return img, lo, to


def font_ttf(glyphs):
    """A pixel font: each lit pixel a square, 100 units; the em is 8 pixels.
    A glyph is its letter's pixels without the dark outline round them: the
    outline's bottom row is under the baseline, the letter sits on it."""
    from fontTools.fontBuilder import FontBuilder
    from fontTools.pens.ttGlyphPen import TTGlyphPen

    P, top = 100, 6                                 # rows 0-5 above the baseline, row 6 the outline under it
    fb = FontBuilder(unitsPerEm=8 * P, isTTF=True)
    order, cmap, metrics, shapes = [".notdef", "space"], {32: "space"}, {}, {}
    pen = TTGlyphPen(None)
    shapes[".notdef"] = pen.glyph()
    shapes["space"] = TTGlyphPen(None).glyph()
    metrics[".notdef"] = (4 * P, 0)
    metrics["space"] = (4 * P, 0)
    # some IWADs carry extras numbered like lowercase letters (Freedoom: STCFN121);
    # lowercase is always the capital here
    glyphs = {c: g for c, g in glyphs.items() if not ord("a") <= c <= ord("z")}
    for code, img in sorted(glyphs.items()):
        name = "g%d" % code
        order.append(name)
        cmap[code] = name
        if ord("A") <= code <= ord("Z"):
            cmap[code + 32] = name                   # Doom's font has capitals only
        pen = TTGlyphPen(None)
        h, w = img.shape
        for y in range(h):
            for x in range(w):
                if img[y, x]:
                    # glyphs sit on the baseline; y grows downward in the patch
                    x0, x1 = x * P, (x + 1) * P
                    y0, y1 = (top - 1 - y) * P, (top - y) * P
                    pen.moveTo((x0, y0))
                    pen.lineTo((x0, y1))
                    pen.lineTo((x1, y1))
                    pen.lineTo((x1, y0))
                    pen.closePath()
        shapes[name] = pen.glyph()
        metrics[name] = ((w - 1) * P, 0)          # letters one pixel apart, outlines dropped
    fb.setupGlyphOrder(order)
    fb.setupCharacterMap(cmap)
    fb.setupGlyf(shapes)
    fb.setupHorizontalMetrics(metrics)
    fb.setupHorizontalHeader(ascent=top * P, descent=-2 * P)
    fb.setupNameTable({"familyName": "DoomHUD", "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=top * P, sTypoDescender=-2 * P, usWinAscent=top * P, usWinDescent=2 * P,
                sCapHeight=5 * P, sxHeight=5 * P)
    fb.setupPost()
    b = io.BytesIO()
    fb.save(b)
    return b.getvalue()


def main():
    wad, out = sys.argv[1:3]
    lumps = dict(read_wad(wad))
    pal = np.frombuffer(lumps["PLAYPAL"][:768], np.uint8).reshape(256, 3)

    glyphs = {}
    for name, blob in lumps.items():
        if name.startswith("STCFN"):
            img, _, _ = patch(blob, pal)
            lum = img[:, :, :3].astype(int).sum(2) / 3
            glyphs[int(name[5:])] = (img[:, :, 3] > 0) & (lum >= 36)     # the letter, not its outline

    faces = [patch(lumps[n], pal) for n in FACES]
    # one frame for all: every face drawn at its own offset, as the status bar does
    x0 = min(-lo for _, lo, _ in faces)
    y0 = min(-to for _, _, to in faces)
    x1 = max(-lo + f.shape[1] for f, lo, _ in faces)
    y1 = max(-to + f.shape[0] for f, _, to in faces)
    W, H = x1 - x0, y1 - y0
    sheet = np.zeros((H, W * len(faces), 4), np.uint8)
    for i, (f, lo, to) in enumerate(faces):
        ox, oy = i * W - lo - x0, -to - y0
        m = f[:, :, 3] > 0
        sheet[oy:oy + f.shape[0], ox:ox + f.shape[1]][m] = f[m]
    b = io.BytesIO()
    Image.fromarray(sheet).save(b, "PNG")
    json.dump({"font": base64.b64encode(font_ttf(glyphs)).decode(),
               "faces": {"png": base64.b64encode(b.getvalue()).decode(), "w": int(W), "h": int(H),
                         "names": FACES}},
              open(out, "w"), separators=(",", ":"))
    Image.fromarray(sheet).resize((sheet.shape[1] * 3, H * 3), Image.NEAREST).save(out + ".preview.png")
    print("font: %d glyphs; faces: %d, %dx%d" % (len(glyphs), len(faces), W, H))


if __name__ == "__main__":
    main()
