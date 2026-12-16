#!/usr/bin/env python3
"""plot_tree.py - one run of the multiverse, two projections of the same log.

Left: the map, every timeline's trail.  Right: the timeline graph, game time
going up so it reads alongside the map (start at the bottom, monster room at
the top). A fork splits a line, a merge joins two, a death ends one in red.

    plot_tree.py MAP.wad RUN out.png     (RUN = the -mvout prefix)
"""
import csv
import struct
import sys
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

INK, DEAD, MERGE, WALL = "#534AB7", "#E24B4A", "#1D9E75", "#b3b3b3"


def map_lines(path):
    d = open(path, "rb").read()
    n, off = struct.unpack_from("<ii", d, 4)
    lumps = [struct.unpack_from("<ii8s", d, off + 16 * i) for i in range(n)]
    names = [l[2].rstrip(b"\0").decode() for l in lumps]
    i = names.index("MAP01")
    get = lambda nm: next(lumps[j] for j in range(i, i + 11) if names[j] == nm)
    vp, vs, _ = get("VERTEXES")
    lp, ls, _ = get("LINEDEFS")
    V = [struct.unpack_from("<hh", d, vp + 4 * k) for k in range(vs // 4)]
    L = [struct.unpack_from("<hhhhhhh", d, lp + 14 * k) for k in range(ls // 14)]
    return [(V[a], V[b], back) for a, b, _, _, _, _, back in L]


def main():
    wad, run, out = sys.argv[1:4]
    pos = defaultdict(list)
    for r in csv.DictReader(open(run + ".pos.csv")):
        pos[int(r["slot"])].append((int(r["tic"]), int(r["x"]), int(r["y"])))
    ev = list(csv.DictReader(open(run + ".events.csv")))

    fig, (am, at) = plt.subplots(1, 2, figsize=(11, 8), dpi=110,
                                 gridspec_kw={"width_ratios": [1.1, 1]})
    for (x1, y1), (x2, y2), back in map_lines(wad):
        am.plot([x1, x2], [y1, y2], color=WALL, lw=0.8 if back == -1 else 0.3)
    for s, pts in pos.items():
        # a teleport is a jump, not a path: break the trail there
        seg = [pts[0]]
        for a, b in zip(pts, pts[1:]):
            if abs(b[1] - a[1]) + abs(b[2] - a[2]) > 200:
                am.plot([p[1] for p in seg], [p[2] for p in seg], color=INK, lw=1.0, alpha=0.7)
                seg = []
            seg.append(b)
        am.plot([p[1] for p in seg], [p[2] for p in seg], color=INK, lw=1.0, alpha=0.7)
    am.set_aspect("equal")
    am.axis("off")

    # timeline graph: each slot is a lane; lanes ordered by birth
    start = {0: 0}
    end = {}
    parent = {}
    for e in ev:
        t, kind, s, o = int(e["tic"]), e["event"], int(e["slot"]), int(e["other"])
        if kind == "fork":
            start[o] = t
            parent[o] = s
        elif kind in ("merge", "death", "end"):
            end[s] = (t, kind, o)
    lane = {s: i for i, s in enumerate(sorted(start))}
    for s in start:
        t0 = start[s]
        t1, kind, o = end.get(s, (max(p[0] for p in pos[s]), "end", -1))
        x = lane[s]
        if s in parent:
            at.plot([lane[parent[s]], x], [t0, t0 + 6], color=INK, lw=1.5)
            t0 += 6
        at.plot([x, x], [t0, t1], color=INK, lw=1.5)
        if kind == "merge":
            at.plot([x, lane[o]], [t1, t1 + 6], color=MERGE, lw=1.5)
            at.plot(lane[o], t1 + 6, "o", color=MERGE, ms=6)
        elif kind == "death":
            at.plot(x, t1, "o", color=DEAD, ms=5)
    at.set_xlim(-0.6, len(lane) - 0.4)
    at.set_xticks([])
    at.set_xlabel("timelines")
    at.set_ylabel("game tic")
    for side in ("top", "right"):
        at.spines[side].set_visible(False)
    fig.tight_layout()
    fig.savefig(out)


if __name__ == "__main__":
    main()
