#!/usr/bin/env python3
"""screens.py - put screens that look into another timeline on a map's walls.

    screens.py IWAD MAP.wad RUN_PREFIX [N]

Picks N walls (default 4) that marines actually look at, from a recorded run
(RUN_PREFIX.pos.csv): one-sided walls about one screen wide and one storey
high (Doom repeats a wall texture every 128 rows, so a taller wall would show
a stack of screens), scored by how often a marine faces them from within 700
units with nothing in between. Walls are spread at least 640 units apart. The
chosen sidedefs get a 128x128 texture that the map never uses, centred on the
wall; its name goes into an
MVSCREEN lump, and the engine paints that texture, each tic, with the view
from another timeline. Textures do not touch game logic: runs are unchanged.
"""
import csv
import math
import struct
import sys

import numpy as np

sys.path.insert(0, __import__("os").path.dirname(__file__))
from navmesh import read_wad, write_wad      # noqa: E402

SPACING, RANGE, CONE = 640, 700, math.radians(40)


def textures(iwad):
    L = dict(read_wad(iwad))
    out = []
    for name in ("TEXTURE1", "TEXTURE2"):
        d = L.get(name)
        if not d:
            continue
        n = struct.unpack_from("<i", d, 0)[0]
        for i in range(n):
            o = struct.unpack_from("<i", d, 4 + 4 * i)[0]
            nm, _, w, h = struct.unpack_from("<8sihh", d, o)
            out.append((nm.rstrip(b"\0").decode(), w, h))
    return out


def main():
    iwad, mapwad, run = sys.argv[1:4]
    want = int(sys.argv[4]) if len(sys.argv) > 4 else 4
    lumps = read_wad(mapwad)
    L = dict(lumps)
    V = np.array([struct.unpack_from("<hh", L["VERTEXES"], 4 * k) for k in range(len(L["VERTEXES"]) // 4)], float)
    lines = [struct.unpack_from("<HHhhhHH", L["LINEDEFS"], 14 * k) for k in range(len(L["LINEDEFS"]) // 14)]
    sides = [list(struct.unpack_from("<hh8s8s8sh", L["SIDEDEFS"], 30 * k)) for k in range(len(L["SIDEDEFS"]) // 30)]
    secs = [struct.unpack_from("<hh8s8shhh", L["SECTORS"], 26 * k) for k in range(len(L["SECTORS"]) // 26)]
    used = {t.rstrip(b"\0").decode().upper() for s in sides for t in s[2:5]}
    tex = next(n for n, w, h in textures(iwad)
               if w == 128 and h == 128 and n.upper() not in used and not n.upper().startswith(("SW1", "SW2")))

    # walls that block sight, and the candidates
    solid = np.array([[*V[a], *V[b]] for a, b, f, sp, tg, s1, s2 in lines if s2 == 0xFFFF])
    cand = []
    for i, (a, b, f, sp, tg, s1, s2) in enumerate(lines):
        if s2 != 0xFFFF or sp:
            continue
        (x1, y1), (x2, y2) = V[a], V[b]
        ln = math.hypot(x2 - x1, y2 - y1)
        fl, ce = secs[sides[s1][5]][:2]
        if 96 <= ln <= 160 and 88 <= ce - fl <= 136:
            cand.append((i, x1, y1, x2, y2, ln, ce - fl))

    # where marines were, and which way they were going
    pos = {}
    for r in csv.DictReader(open(run + ".pos.csv")):
        pos.setdefault(r["slot"], []).append((int(r["tic"]), int(r["x"]), int(r["y"])))
    P, H, early = [], [], []
    for s, tr in pos.items():
        for k in range(6, len(tr), 6):
            t, x, y = tr[k]
            dx, dy = x - tr[k - 6][1], y - tr[k - 6][2]
            if dx * dx + dy * dy < 16:
                continue
            P.append((x, y)); H.append(math.atan2(dy, dx)); early.append(t < 700)
    P, H, early = np.array(P, float), np.array(H), np.array(early)

    def blocked(px, py, mx, my, skip):
        # does the segment marine -> wall midpoint cross another solid wall?
        ax, ay, bx, by = solid[:, 0], solid[:, 1], solid[:, 2], solid[:, 3]
        d1 = (bx - ax) * (py[:, None] - ay) - (by - ay) * (px[:, None] - ax)
        d2 = (bx - ax) * (my - ay) - (by - ay) * (mx - ax)
        d3 = (mx - px[:, None]) * (ay - py[:, None]) - (my - py[:, None]) * (ax - px[:, None])
        d4 = (mx - px[:, None]) * (by - py[:, None]) - (my - py[:, None]) * (bx - px[:, None])
        hit = (d1 * d2 < 0) & (d3 * d4 < 0)
        hit[:, skip] = False
        return hit.any(1)

    scored = []
    for i, x1, y1, x2, y2, ln, h in cand:
        mx, my = (x1 + x2) / 2, (y1 + y2) / 2
        nx, ny = (y2 - y1) / ln, -(x2 - x1) / ln          # the front side's normal (right of v1 -> v2)
        dx, dy = mx - P[:, 0], my - P[:, 1]
        dist = np.hypot(dx, dy)
        facing = (-(dx * nx + dy * ny)) > 0               # the marine is in front of it
        ang = np.abs((np.arctan2(dy, dx) - H + np.pi) % (2 * np.pi) - np.pi)
        m = facing & (dist > 96) & (dist < RANGE) & (ang < CONE)
        if not m.any():
            continue
        si = [k for k, row in enumerate(solid) if np.allclose(row, [x1, y1, x2, y2])]
        ok = ~blocked(P[m, 0], P[m, 1], mx, my, si)
        score = ok.sum() + 6 * (ok & early[m]).sum()
        scored.append((score, i, mx, my, ln, h))
    scored.sort(reverse=True)
    chosen = []
    for sc, i, mx, my, ln, h in scored:
        if all(math.hypot(mx - c[2], my - c[3]) >= SPACING for c in chosen):
            chosen.append((sc, i, mx, my, ln, h))
        if len(chosen) == want:
            break
    for sc, i, mx, my, ln, h in chosen:
        sd = lines[i][5]
        sides[sd][0] = int((128 - ln) // 2) % 128        # centred on the wall...
        sides[sd][1] = int(64 - h // 2) % 128            # ...both ways
        sides[sd][4] = tex.encode().ljust(8, b"\0")
        print("screen on line %4d at (%5d,%5d), %3d units wide, seen %d times" % (i, mx, my, ln, sc), file=sys.stderr)
    out = []
    for name, blob in lumps:
        if name == "SIDEDEFS":
            blob = b"".join(struct.pack("<hh8s8s8sh", *s) for s in sides)
        if name != "MVSCREEN":
            out.append((name, blob))
    out.append(("MVSCREEN", tex.encode() + b"\n"))
    write_wad(mapwad, out)
    print("texture %s on %d walls" % (tex, len(chosen)), file=sys.stderr)


if __name__ == "__main__":
    main()
