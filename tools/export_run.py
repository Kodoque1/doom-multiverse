#!/usr/bin/env python3
"""export_run.py - one multiverse run as compact JSON for viewer/index.html.

    export_run.py MAP.wad RUN NAME > run.json      (RUN = the -mvout prefix)

Output:
  name, tics, bounds: map extent
  walls: [x1, y1, x2, y2, ...]  one-sided lines;  doors: same, two-sided lines
  monsters: [x, y, ...] where the map places monsters
  wsec / dsec: the sector of each wall / the two sectors of each two-sided line
               (real-map runs only: the viewer reveals lines as timelines see rooms)
  timelines[].know: [sector, tic, ...] when this timeline first knew each room
  timelines: one per slot, in lane order (each child placed right after its parent):
     id, parent, born (tic), endTic, end ("end" | "merge" | "death" | "exit" | "collapse"), into
  collapses: [{tic, into, kills: [x, y, ...] monsters the collapse killed,
               had: [x, y, ...] monsters already dead in the survivor}, ...]
     track: [x0, y0, x1, y1, ...] one point per tic from `born`
     marks: [[tic, kills, health], ...] whenever kills or health change
"""
import csv
import json
import struct
import sys
from collections import defaultdict


def map_lines(path):
    d = open(path, "rb").read()
    n, off = struct.unpack_from("<ii", d, 4)
    lumps = [struct.unpack_from("<ii8s", d, off + 16 * i) for i in range(n)]
    names = [l[2].rstrip(b"\0").decode() for l in lumps]
    i = names.index("MAP01")
    get = lambda nm: next(lumps[j] for j in range(i, i + 11) if names[j] == nm)
    vp, vs, _ = get("VERTEXES")
    lp, ls, _ = get("LINEDEFS")
    sp, ss, _ = get("SIDEDEFS")
    tp, ts, _ = get("THINGS")
    SD = [struct.unpack_from("<hh8s8s8sh", d, sp + 30 * k)[5] for k in range(ss // 30)]
    MONSTERS = {3004, 9, 3001, 3002, 58, 3006, 3005, 3003, 69, 64, 66, 67, 68, 65, 71, 16, 7, 84}
    T = [struct.unpack_from("<hhhhh", d, tp + 10 * k) for k in range(ts // 10)]
    monsters = [v for x, y, a, ty, f in T if ty in MONSTERS for v in (x, y)]
    V = [struct.unpack_from("<hh", d, vp + 4 * k) for k in range(vs // 4)]
    L = [struct.unpack_from("<hhhhhhh", d, lp + 14 * k) for k in range(ls // 14)]
    walls, doors, wsec, dsec = [], [], [], []
    for a, b, _, _, _, front, back in L:
        (walls if back == -1 else doors).extend([V[a][0], V[a][1], V[b][0], V[b][1]])
        if back == -1:
            wsec.append(SD[front])
        else:
            dsec.extend([SD[front], SD[back]])
    xs, ys = [v[0] for v in V], [v[1] for v in V]
    return walls, doors, wsec, dsec, monsters, [min(xs), min(ys), max(xs), max(ys)]


def main():
    wad, run, name = sys.argv[1:4]
    walls, doors, wsec, dsec, monsters, bounds = map_lines(wad)
    track = defaultdict(list)
    marks = defaultdict(list)            # [tic, kills, health] whenever either changes
    prev = {}
    born = {0: 0}
    last = 0
    for r in csv.DictReader(open(run + ".pos.csv")):
        t, s = int(r["tic"]), int(r["slot"])
        track[s].extend([int(r["x"]), int(r["y"])])
        kh = (int(r["kills"]), int(r["health"]))
        if prev.get(s) != kh:
            marks[s].append([t, kh[0], kh[1]])
            prev[s] = kh
        last = max(last, t)
    parent, end = {0: -1}, {}
    collapses = {}                          # tic -> that collapse
    own = defaultdict(dict)                 # slot -> {sector: tic it first got there}
    for e in csv.DictReader(open(run + ".events.csv")):
        t, kind, s, o = int(e["tic"]), e["event"], int(e["slot"]), int(e["other"])
        if kind in ("visit", "inherit"):    # wp = the sector
            own[s].setdefault(int(e["wp"]), t)
            continue
        if kind in ("collapse_kill", "collapse_had"):  # other = x, wp = y of a monster
            K = collapses.setdefault(t, dict(tic=t, into=s, kills=[], had=[]))
            K["kills" if kind == "collapse_kill" else "had"].extend([o, int(e["wp"])])
            continue
        if kind == "collapse":
            collapses.setdefault(t, dict(tic=t, into=o, kills=[], had=[]))
            end[s] = (t, kind, o)
            continue
        if kind == "fork":
            born[o] = t + 1         # a child's first logged tic is the one after the fork
            parent[o] = s
        elif kind in ("merge", "death", "exit", "end"):
            end[s] = (t, kind, o)

    # lane order: depth-first, each child right after its parent
    kids = defaultdict(list)
    for s, p in parent.items():
        if p >= 0:
            kids[p].append(s)
    order = []

    def walk(s):
        order.append(s)
        for c in sorted(kids[s], key=lambda c: born[c]):
            walk(c)
    walk(0)

    # what each timeline knows: its parent's knowledge up to the fork, then its own
    know = {}
    for s in order:
        k = {}
        if parent[s] >= 0:
            k = {sec: t for sec, t in know[parent[s]].items() if t < born[s]}
        for sec, t in own[s].items():
            if sec not in k:
                k[sec] = t
        know[s] = k

    out = []
    for s in order:
        t1, kind, o = end.get(s, (last, "end", -1))
        out.append(dict(id=s, parent=parent[s], born=born[s], endTic=t1,
                        end=kind, into=o, track=track[s], marks=marks[s],
                        know=[v for sec, t in sorted(know[s].items()) for v in (sec, t)]))
    json.dump(dict(name=name, tics=last + 1, bounds=bounds, walls=walls, doors=doors,
                   monsters=monsters, collapses=[collapses[k] for k in sorted(collapses)],
                   wsec=wsec if any(own.values()) else None, dsec=dsec if any(own.values()) else None,
                   timelines=out), sys.stdout, separators=(",", ":"))


if __name__ == "__main__":
    main()
