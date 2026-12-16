#!/usr/bin/env python3
"""screens.py - put screens that look into another timeline on a map's walls.

    screens.py MAP.wad RUN_PREFIX [N]

A screen is a rectangle on a one-sided wall: up to 160 units wide (at least
112), 5/8 as high (the proportions of Doom's 320x200 frame as it appears on
screen), its bottom 24 units above the floor. The engine draws it over the wall, glowing, with the
view of the timeline this one last forked from or into.

Walls are chosen from a recorded run (RUN_PREFIX.pos.csv, .events.csv): the ones
marines face, from 128 to 600 units away with no wall in between, counted over
every timeline - eight times over during the hesitation before each fork, when a
marine looks around and is about to split. N walls (default 6), at least 512
units apart. They are written to an MVSCREEN lump, one line each:

    screen <line> <sidedef> <u0> <u1> <z0> <z1>

(u: distance along the line from its first vertex; z: absolute heights). The
map's own textures are left alone.
"""
import csv
import math
import struct
import sys

import numpy as np

sys.path.insert(0, __import__("os").path.dirname(__file__))
from navmesh import read_wad, write_wad      # noqa: E402

WMAX, WMIN, LIFT, SPACING, RANGE, CONE = 160, 112, 24, 512, 600, math.radians(35)


def main():
    mapwad, run = sys.argv[1:3]
    want = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    lumps = [(n, b) for n, b in read_wad(mapwad) if n != "MVSCREEN"]
    L = dict(lumps)
    V = np.array([struct.unpack_from("<hh", L["VERTEXES"], 4 * k) for k in range(len(L["VERTEXES"]) // 4)], float)
    lines = [struct.unpack_from("<HHhhhHH", L["LINEDEFS"], 14 * k) for k in range(len(L["LINEDEFS"]) // 14)]
    sides = [struct.unpack_from("<hh8s8s8sh", L["SIDEDEFS"], 30 * k) for k in range(len(L["SIDEDEFS"]) // 30)]
    secs = [struct.unpack_from("<hh8s8shhh", L["SECTORS"], 26 * k) for k in range(len(L["SECTORS"]) // 26)]

    solid = np.array([[*V[a], *V[b]] for a, b, f, sp, tg, s1, s2 in lines if s2 == 0xFFFF])
    cand = []
    for i, (a, b, f, sp, tg, s1, s2) in enumerate(lines):
        if s2 != 0xFFFF or sp:
            continue
        (x1, y1), (x2, y2) = V[a], V[b]
        ln = math.hypot(x2 - x1, y2 - y1)
        fl, ce = secs[sides[s1][5]][:2]
        w = min(WMAX, int(ln) - 24)
        h = w * 5 // 8
        if w < WMIN or ce - fl < h + LIFT + 8:
            continue
        cand.append((i, s1, x1, y1, x2, y2, ln, fl, ce, w, h))

    # where marines were, which way they were going, and where they hesitated
    pos, doubt = {}, set()
    for r in csv.DictReader(open(run + ".pos.csv")):
        pos.setdefault(r["slot"], {})[int(r["tic"])] = (int(r["x"]), int(r["y"]))
    for e in csv.DictReader(open(run + ".events.csv")):
        if e["event"] == "fork":
            for t in range(int(e["tic"]) - 40, int(e["tic"]) + 1):
                doubt.add((e["slot"], t))
    P, Hd, Wt = [], [], []
    for s, tr in pos.items():
        ts = sorted(tr)
        for k in range(6, len(ts), 3):
            t = ts[k]
            (x, y), (px, py) = tr[t], tr[ts[k - 6]]
            if (x - px) ** 2 + (y - py) ** 2 < 16 and (s, t) not in doubt:
                continue
            P.append((x, y)); Hd.append(math.atan2(y - py, x - px)); Wt.append(8 if (s, t) in doubt else 1)
    P, Hd, Wt = np.array(P, float), np.array(Hd), np.array(Wt)

    scored = []
    for i, s1, x1, y1, x2, y2, ln, fl, ce, W, H in cand:
        ux, uy = (x2 - x1) / ln, (y2 - y1) / ln
        u0 = (ln - W) / 2
        mx, my = x1 + ux * (u0 + W / 2), y1 + uy * (u0 + W / 2)
        nx, ny = uy, -ux                                   # front side: right of v1 -> v2
        dx, dy = mx - P[:, 0], my - P[:, 1]
        dist = np.hypot(dx, dy)
        facing = -(dx * nx + dy * ny) > 0
        ang = np.abs((np.arctan2(dy, dx) - Hd + np.pi) % (2 * np.pi) - np.pi)
        m = facing & (dist > 128) & (dist < RANGE) & (ang < CONE)
        if not m.any():
            continue
        skip = [k for k, row in enumerate(solid) if np.allclose(row, [x1, y1, x2, y2])]
        idx = np.nonzero(m)[0]
        # line of sight: no solid wall between the marine and the screen
        ax, ay, bx, by = solid[:, 0], solid[:, 1], solid[:, 2], solid[:, 3]
        px, py = P[idx, 0][:, None], P[idx, 1][:, None]
        d1 = (bx - ax) * (py - ay) - (by - ay) * (px - ax)
        d2 = (bx - ax) * (my - ay) - (by - ay) * (mx - ax)
        d3 = (mx - px) * (ay - py) - (my - py) * (ax - px)
        d4 = (mx - px) * (by - py) - (my - py) * (bx - px)
        hit = (d1 * d2 < 0) & (d3 * d4 < 0)
        hit[:, skip] = False
        vis = ~hit.any(1)
        score = int((Wt[idx] * vis).sum() * W / WMAX)   # a bigger screen is worth more
        z0 = fl + LIFT
        if z0 + H > ce - 8:
            z0 = ce - 8 - H
        scored.append((score, i, s1, int(round(u0)), int(round(u0 + W)), z0, z0 + H, mx, my))
    scored.sort(reverse=True)
    chosen = []
    for c in scored:
        if all(math.hypot(c[7] - o[7], c[8] - o[8]) >= SPACING for o in chosen):
            chosen.append(c)
        if len(chosen) == want:
            break
    text = ""
    for sc, i, sd, u0, u1, z0, z1, mx, my in chosen:
        text += "screen %d %d %d %d %d %d\n" % (i, sd, u0, u1, z0, z1)
        print("screen on line %4d at (%5d,%5d), z %d-%d, seen %d" % (i, mx, my, z0, z1, sc), file=sys.stderr)
    write_wad(mapwad, lumps + [("MVSCREEN", text.encode())])


if __name__ == "__main__":
    main()
