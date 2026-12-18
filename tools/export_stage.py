#!/usr/bin/env python3
"""export_stage.py - everything viewer/underneath.html shows, from two traced runs.

    export_stage.py LEVEL.wad LEVEL_PREFIX SMALL.wad SMALL_PREFIX [DRAWN_PREFIX [SCREENS_PREFIX]] > stage.json

LEVEL_PREFIX: a real-level run traced with
    -mvtrace P -mvtraceevery 35 -mvtracedense N -mvtracewrites   (and -mvcollapse TIC),
    with N past the first fork
SMALL_PREFIX: the diamond run traced every tic with writes (a fork into three, an exact merge).
DRAWN_PREFIX: the level run again, drawn (-mvrecord; same events), traced for its
    ghosts (PREFIX.ghosts.csv), with MV_SHOTS frames beside it: the view in which
    the ghosts are shown and the automap (shot_TIC_SLOT_v.ppm/.txt, shot_TIC_SLOT_m.ppm)
SCREENS_PREFIX: the level run with its wall screens (no -mvnoscreens: the bot stops
    to look at them, so it is another run), drawn and traced, with two MV_SHOTS
    views: a world looking at a screen, and its twin's frame of the tic before

Out: the level as 3D geometry (floors of convex cells at their height, cut-away
walls, step risers), every marine's path with its height and its health (for its face), each world's own pages
over time, and the world's memory page by page: what lives in each page, which
pages a tic writes, and when each page is first copied for each world.
"""
import csv
import json
import os
import struct
import subprocess
import sys
import tempfile
from collections import defaultdict

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from navmesh import read_wad, write_wad, gl_vertices, MAP_LUMPS    # noqa: E402
from export_trace import load, kind_of, page_of        # noqa: E402

CUT = 40          # one-sided walls are cut to this height: a dollhouse


def geometry(wad):
    lumps = read_wad(wad)
    names = [n for n, _ in lumps]
    i = next(k for k, n in enumerate(names) if n.startswith("MAP") or (n[0] == "E" and n[2] == "M"))
    entries = [lumps[i]] + [l for l in lumps[i + 1:i + 11] if l[0] in MAP_LUMPS]
    with tempfile.TemporaryDirectory() as td:
        raw, built = os.path.join(td, "raw.wad"), os.path.join(td, "built.wad")
        write_wad(raw, entries)
        subprocess.run(["zdbsp", "-G", "-E", "-t", "-o", built, raw], check=True, stdout=subprocess.DEVNULL)
        L = dict(read_wad(built))
    verts = [struct.unpack_from("<hh", L["VERTEXES"], 4 * k) for k in range(len(L["VERTEXES"]) // 4)]
    lines = [struct.unpack_from("<HHhhhHH", L["LINEDEFS"], 14 * k) for k in range(len(L["LINEDEFS"]) // 14)]
    sides = [struct.unpack_from("<hh8s8s8sh", L["SIDEDEFS"], 30 * k) for k in range(len(L["SIDEDEFS"]) // 30)]
    secs = [struct.unpack_from("<hh8s8shhh", L["SECTORS"], 26 * k) for k in range(len(L["SECTORS"]) // 26)]
    segs = [struct.unpack_from("<HHHHH", L["GL_SEGS"], 10 * k) for k in range(len(L["GL_SEGS"]) // 10)]
    ssect = [struct.unpack_from("<HH", L["GL_SSECT"], 4 * k) for k in range(len(L["GL_SSECT"]) // 4)]
    glverts, _ = gl_vertices(L, verts, lines, segs, ssect)      # as navmesh.py: some zdbsp builds misplace them
    vert = lambda v: glverts[v & 0x7FFF] if v & 0x8000 else verts[v]
    cells = []
    for count, first in ssect:
        sec = -1
        for s in range(first, first + count):
            v1, v2, line, side, partner = segs[s]
            if line != 0xFFFF:
                sec = sides[lines[line][5 + side]][5]
                break
        if sec >= 0 and count >= 3:
            cells.append((secs[sec][0], [vert(segs[s][0]) for s in range(first, first + count)], sec))
    floors, walls, fsec = [], [], []
    for z, pts, sec in cells:
        floors += [z, len(pts)] + [round(c) for p in pts for c in p]
        fsec.append(sec)
    # every line's middle and the floor in front of it (for marks on the level)
    linemid = []
    for v1, v2, flags, special, tag, s1, s2 in lines:
        (x1, y1), (x2, y2) = verts[v1], verts[v2]
        linemid.append([round((x1 + x2) / 2), round((y1 + y2) / 2), secs[sides[s1][5]][0]])
    for v1, v2, flags, special, tag, s1, s2 in lines:
        (x1, y1), (x2, y2) = verts[v1], verts[v2]
        if s2 == 0xFFFF:
            f, c = secs[sides[s1][5]][:2]
            if c > f:
                walls += [x1, y1, x2, y2, f, min(c, f + CUT)]
        else:
            fa, fb = secs[sides[s1][5]][0], secs[sides[s2][5]][0]
            if fa != fb:
                walls += [x1, y1, x2, y2, min(fa, fb), max(fa, fb)]
    xs = [p[0] for _, pts, _ in cells for p in pts]
    ys = [p[1] for _, pts, _ in cells for p in pts]
    zs = [z for z, _, _ in cells]
    return {"floors": floors, "walls": walls, "fsec": fsec, "linemid": linemid,
            "bounds": [round(min(xs)), round(min(ys)), round(max(xs)), round(max(ys)), min(zs), max(zs)]}, cells


def heights(cells, xy):
    """Floor height under each point (points outside every cell keep the last height)."""
    xy = np.asarray(xy, float).reshape(-1, 2)
    z = np.full(len(xy), np.nan)
    for fz, pts, *_ in cells:
        p = np.asarray(pts)
        m = (xy[:, 0] >= p[:, 0].min() - 1) & (xy[:, 0] <= p[:, 0].max() + 1) & \
            (xy[:, 1] >= p[:, 1].min() - 1) & (xy[:, 1] <= p[:, 1].max() + 1) & np.isnan(z)
        if not m.any():
            continue
        q = xy[m]
        a, b = p, np.roll(p, -1, axis=0)
        cr = (b[None, :, 0] - a[None, :, 0]) * (q[:, None, 1] - a[None, :, 1]) - \
             (b[None, :, 1] - a[None, :, 1]) * (q[:, None, 0] - a[None, :, 0])
        inside = (cr <= 1e-6).all(1) | (cr >= -1e-6).all(1)
        idx = np.nonzero(m)[0][inside]
        z[idx] = fz
    for i in range(len(z)):                       # fill the gaps
        if np.isnan(z[i]):
            z[i] = z[i - 1] if i and not np.isnan(z[i - 1]) else 0
    return z.astype(int).tolist()


def tracks(prefix, cells, every):
    pos = defaultdict(dict)
    hashes = defaultdict(dict)
    hp = defaultdict(list)               # [tic, health] each time it changes: the face
    first = {}
    for r in csv.DictReader(open(prefix + ".pos.csv")):
        t, s = int(r["tic"]), int(r["slot"])
        hashes[s][t] = r["state"]
        h = int(r["health"])
        if not hp[s] or hp[s][-1] != h:
            hp[s] += [t, h]
        first.setdefault(s, t)
        if (t - first[s]) % every == 0:
            pos[s][t] = (int(r["x"]), int(r["y"]))
    out = {}
    for s, d in pos.items():
        ts = sorted(d)
        xy = [v for t in ts for v in d[t]]
        out[str(s)] = {"t0": ts[0], "b": ts[0], "xy": xy, "z": heights(cells, xy), "hp": hp[s]}
    # a world exists from the tic of its fork, one tic before its first logged position
    for t, parent, child in events(prefix)["fork"]:
        if str(child) in out:
            out[str(child)]["b"] = t - 1
    return out, hashes


def own_pages(fr):
    p = fr > 0
    n = fr.shape[0]
    if n == 1:
        return np.zeros(1, int)                   # one world: nothing to differ from
    eq = fr[:, None, :] == fr[None, :, :]
    eq[np.arange(n), np.arange(n), :] = False
    return ((~eq.any(1)) & p).sum(1)


def versions(fr):
    """How many distinct copies of each page exist across the worlds."""
    s = np.sort(fr, axis=0)
    v = (np.diff(s, axis=0) != 0).sum(0) + 1
    return v - (s[0] == 0) * (s[-1] > 0)


def memory(prefix, dense):
    NP, rng, S, recs = load(prefix)
    if dense is None:
        # the dense window: every tic is sampled up to here (-mvtracedense)
        ts = sorted({t for t, sl, fr in recs if t >= 0})
        dense = next((ts[k] for k in range(1, len(ts)) if ts[k] != ts[k - 1] + 1), ts[-1] + 1)
    O = [l.split() for l in open(prefix + ".regions.txt") if l[0] == "O"]
    A = [l.split() for l in open(prefix + ".regions.txt") if l[0] == "A"]
    samples = [(t, sl, fr) for t, sl, fr in recs if t >= 0]
    before = [(t, sl, fr) for t, sl, fr in recs if -1000000 < t < 0]
    present = np.zeros(NP, bool)
    for t, sl, fr in samples[:1] + before[:1]:
        present |= (fr > 0).any(0)
    pres = np.nonzero(present)[0]
    gi = np.full(NP, -1)
    gi[pres] = np.arange(len(pres))

    own, hot = [], []
    first = {}
    for t, sl, fr in samples:
        if not len(sl):
            continue                    # every world has left the level
        o = own_pages(fr)
        phys = int(len(np.unique(fr[fr > 0])))
        own.append([t, list(sl), o.tolist(), phys, int((fr > 0).sum(1).max())])
        if t < dense and len(sl) > 1:             # when each page first belongs to one world alone
            for k, s in enumerate(sl):
                mine = fr[k]
                shared = np.zeros(NP, bool)
                for j in range(len(sl)):
                    if j != k:
                        shared |= fr[j] == mine
                for pg in np.nonzero(~shared & (mine > 0))[0]:
                    if gi[pg] >= 0:
                        first.setdefault((s, int(gi[pg])), t)
        elif t >= dense:
            v = versions(fr)
            hot.append([t] + [int(g) for g in gi[np.nonzero(v > 1)[0]] if g >= 0])
    priv = defaultdict(list)
    for (s, g), t in first.items():
        priv[str(s)].append([g, t])
    for s in priv:
        priv[s].sort(key=lambda x: (x[1], x[0]))

    # what lives in each page
    tags = defaultdict(lambda: defaultdict(list))
    def span(addr, size):
        a, b = page_of(rng, addr), page_of(rng, addr + size - 1)
        return [] if a is None else range(a, (b if b is not None else a) + 1)
    for s in S:
        nm = {"prndindex": "random index", "leveltime": "clock", "brain": "bot memory"}.get(s[1])
        if nm:
            for pg in span(int(s[2], 16), int(s[3])):
                tags[pg][nm] = [1]
    for o in O:
        for pg in span(int(o[2], 16), int(o[3])):
            tags[pg][o[1]].append(1)
    for a in A:
        base, elem, count = int(a[2], 16), int(a[3]), int(a[4])
        for k in range(count):
            for pg in span(base + k * elem, elem):
                tags[pg][a[1]].append(k)
    ORDER = ["marine", "clock", "random index", "bot memory", "players", "monster", "sectors", "lines", "item", "thing", "sides"]
    def label(pg):
        t = tags.get(pg)
        if not t:
            return ["program variables", "heap", "libraries"][kind_of(rng, pg)]
        parts = []
        for k in ORDER:
            if k not in t:
                continue
            v = t[k]
            if k in ("sectors", "lines", "sides"):
                parts.append("%s %d–%d" % (k, min(v), max(v)))
            elif k in ("monster", "item", "thing"):
                parts.append("%d %s%s" % (len(v), k, "s" if len(v) > 1 else ""))
            elif k == "players":
                parts.append("player state")
            else:
                parts.append(k)
        return " · ".join(parts[:3])
    labs, lab_ix, lab_of = [], {}, []
    for pg in pres:
        l = label(int(pg))
        if l not in lab_ix:
            lab_ix[l] = len(labs); labs.append(l)
        lab_of.append(lab_ix[l])
    named = [int(int(pg) in tags and any(k in tags[int(pg)] for k in ORDER[:8])) for pg in pres]

    W = [l.split() for l in open(prefix + ".writes.txt")]
    writes = [[int(gi[int(p)]) for p in l[1:] if gi[int(p)] >= 0] for l in W[:dense]]
    allw = [len(l) - 1 for l in W[2:]]
    cost = list(csv.DictReader(open(prefix + ".cost.csv")))
    # the collapse, read by read: [slot, page, what] (what: 0 bot memory, 1 monster,
    # 2 written back into the survivor: a monster, 3: its bot memory, 4 the level's
    # lines, which hold a world's automap), with a count
    reads = []
    if os.path.exists(prefix + ".reads.csv"):
        what = {"brain": 0, "monster": 1, "write_monster": 2, "write_brain": 3, "automap": 4}
        cnt = defaultdict(int)
        for r in csv.DictReader(open(prefix + ".reads.csv")):
            for pg in span(int(r["addr"], 16), int(r["size"])):
                if gi[pg] >= 0:
                    cnt[(int(r["slot"]), int(gi[pg]), what[r["what"]])] += 1
        reads = [[k[0], k[1], k[2], c] for k, c in sorted(cnt.items())]
    # just before the collapse's reads (the tracer's -tic snapshot): each world's
    # own pages, those no other world shares
    before_own = {}
    if before:
        t, sl, fr = before[0]
        for k, s in enumerate(sl):
            shared = np.zeros(NP, bool)
            for j in range(len(sl)):
                if j != k:
                    shared |= fr[j] == fr[k]
            before_own[str(s)] = [int(g) for g in gi[np.nonzero(~shared & (fr[k] > 0))[0]] if g >= 0]
    return {"reads": reads, "before_own": before_own, "n": len(pres), "kind": [kind_of(rng, int(p)) for p in pres], "labels": labs, "label": lab_of,
            "named": named, "writes": writes, "priv": priv, "hot": hot, "own": own,
            "writes_mean": round(sum(allw) / len(allw), 1),
            "fork_ms": [round(int(c["ns"]) / 1e6, 2) for c in cost if c["what"] == "fork"],
            "collapse_ms": [round(int(c["ns"]) / 1e6, 2) for c in cost if c["what"] == "collapse"]}


def png64(path):
    import base64, io
    from PIL import Image
    b = io.BytesIO()
    Image.open(path).convert("P", palette=Image.ADAPTIVE, colors=256).save(b, "PNG", optimize=False)
    return base64.b64encode(b.getvalue()).decode()


def drawn(prefix):
    """How the worlds see each other: the ghost path, and two real frames."""
    d = os.path.dirname(os.path.abspath(prefix))
    R = list(csv.DictReader(open(prefix + ".ghosts.csv")))
    out = {"frames": len(R), "with_ghosts": sum(1 for r in R if int(r["pixels"]) > 0),
           "entries": max(int(r["entries"]) for r in R)}
    shots = sorted(f for f in os.listdir(d) if f.startswith("shot_"))
    view = next(f for f in shots if f.endswith("_v.txt"))
    tic, slot = map(int, view.split("_")[1:3])
    L = [l.split() for l in open(os.path.join(d, view))]
    head = dict(zip(L[0][0::2], map(int, L[0][1::2])))
    mine = [x for x in L[1:] if x[0] == "mine"]
    theirs = [x for x in L[1:] if x[0] == "theirs"]
    mk = {(x[1], x[2]): x for x in mine}
    rows = []
    for x in theirs:                     # [kind (0 marine, 1 monster), alive here, alive there, differs]
        m = mk.get((x[1], x[2]))
        same = m is not None and m[3] == x[3] and abs(int(m[4]) - int(x[4])) < 8 and abs(int(m[5]) - int(x[5])) < 8
        rows.append([0 if x[1] == "-1" else 1, int(m[3]) if m else -1, int(x[3]), 0 if same else 1])
    out["example"] = {"tic": tic, "slot": slot, "source": head["source"], "differ": head["differ"],
                      "drawn": head["drawn"], "pixels": head["pixels"], "rows": rows,
                      "png": png64(os.path.join(d, view.replace(".txt", ".ppm")))}
    # who reads whom, every 6 tics (as the paths): [tic, reader, source, differ, drawn]
    out["reads"] = [[int(r["tic"]), int(r["slot"]), int(r["source"]), int(r["differ"]), int(r["drawn"])]
                    for r in R if int(r["tic"]) % 6 == 0 and int(r["source"]) >= 0]
    am = [f for f in shots if f.endswith("_m.ppm")][0]
    t2, s2 = map(int, am.split("_")[1:3])
    out["automap"] = {"tic": t2, "slot": s2, "png": png64(os.path.join(d, am))}
    return out


# Line specials, by what they are to a player (Doom's numbering)
DOOR_USE = {1, 26, 27, 28, 31, 32, 33, 34, 117, 118}                # doors opened by hand
EXIT = {11, 51, 52, 124}
WALK = {2, 3, 4, 5, 6, 8, 10, 12, 13, 16, 17, 19, 22, 25, 30, 35, 36, 37, 38, 40, 44, 53, 54, 56, 57,
        58, 59, 72, 73, 74, 75, 76, 77, 79, 80, 81, 82, 83, 84, 86, 87, 88, 89, 90, 91, 92, 93, 94, 95,
        96, 98, 100, 104, 105, 106, 107, 108, 109, 110, 119, 120, 121, 128, 129, 130}   # walk-over triggers
GUN = {24, 46, 47}


def differences(prefix, cells, mesh):
    """What one timeline did that another may not have: rooms entered, monsters
    killed, doors and switches. Each item: who did it first, and when
    ([world, tic, ...]); a world also has what its ancestors did before it forked."""
    rooms, kills, lines = defaultdict(dict), defaultdict(dict), defaultdict(dict)
    kind_of_line = {}
    for e in csv.DictReader(open(prefix + ".events.csv")):
        t, k, w, o, wp = int(e["tic"]), e["event"], int(e["slot"]), int(e["other"]), int(e["wp"])
        if k in ("visit", "inherit"):
            rooms[wp].setdefault(w, t)
        elif k == "kill":
            kills[(o, wp)].setdefault(w, t)
        elif k in ("use", "cross", "shoot"):
            if k == "use" and wp not in EXIT:
                kind = 0 if wp in DOOR_USE else 1
            elif k == "cross" and wp in WALK:
                kind = 2
            elif k == "shoot" and wp in GUN:
                kind = 1
            else:
                continue
            kind_of_line[o] = kind
            lines[o].setdefault(w, t)
    flat = lambda d: [v for w, t in sorted(d.items(), key=lambda x: x[1]) for v in (w, t)]
    kz = heights(cells, [c for xy in kills for c in xy]) if kills else []
    return {"rooms": [[sec, flat(d)] for sec, d in sorted(rooms.items())],
            "kills": [[x, y, kz[i], flat(d)] for i, ((x, y), d) in enumerate(kills.items())],
            "lines": [[*mesh["linemid"][ln], kind_of_line[ln], flat(d)] for ln, d in sorted(lines.items())]}


def screens(prefix):
    """A wall screen: a world looking at its twin's last frame, read from the shared window."""
    d = os.path.dirname(os.path.abspath(prefix))
    R = list(csv.DictReader(open(prefix + ".ghosts.csv")))
    views = sorted((int(f.split("_")[1]), int(f.split("_")[2]), f) for f in os.listdir(d)
                   if f.startswith("shot_") and f.endswith("_v.ppm"))
    (t0, s0, f0), (t1, s1, f1) = views[0], views[-1]         # the twin's frame, then the view showing it
    row = next(r for r in R if int(r["tic"]) == t1 and int(r["slot"]) == s1)
    ev = list(csv.DictReader(open(prefix + ".events.csv")))
    return {"tic": t1, "slot": s1, "twin": s0, "twin_tic": t0, "pixels": int(row["screen"]),
            "frames": len(R), "with_screen": sum(1 for r in R if int(r["screen"]) > 0),
            "timelines": 1 + sum(1 for e in ev if e["event"] == "fork"),
            "png": png64(os.path.join(d, f1)), "twin_png": png64(os.path.join(d, f0))}


def events(prefix):
    ev = list(csv.DictReader(open(prefix + ".events.csv")))
    out = {"fork": [], "exit": [], "death": [], "merge": []}
    seen = set()
    for e in ev:
        t, k, s, o = int(e["tic"]), e["event"], int(e["slot"]), int(e["other"])
        if k == "fork" and (t, s, o) not in seen:
            seen.add((t, s, o)); out["fork"].append([t, s, o])
        elif k in ("exit", "death", "merge"):
            out[k].append([t, s])
        elif k == "collapse":
            out.setdefault("collapse", [t, o, 0, 0])
        elif k == "collapse_reads":         # other: memory reads, wp: worlds folded
            out["collapse"] = [t, s, o, int(e["wp"])]
        elif k == "collapse_rooms":         # other: rooms it had never been in, wp: monsters it learnt dead
            out["rooms"] = [o, int(e["wp"])]
    return out


if __name__ == "__main__":
    lw, lp, sw, sp = sys.argv[1:5]
    mesh, cells = geometry(lw)
    tr, _ = tracks(lp, cells, 6)
    level = {"mesh": mesh, "tracks": tr, "every": 6, "events": events(lp), "mem": memory(lp, None),
             "diff": differences(lp, cells, mesh)}
    level["end"] = max(t["t0"] + (len(t["xy"]) // 2 - 1) * 6 for t in tr.values())
    print("level: %d pages, %d worlds, ends at tic %d" % (level["mem"]["n"], len(tr), level["end"]), file=sys.stderr)
    mesh, cells = geometry(sw)
    tr, h = tracks(sp, cells, 1)
    NP, rng, S, recs = load(sp)
    own = [[t, list(sl), own_pages(fr).tolist(), int(len(np.unique(fr[fr > 0]))), int((fr > 0).sum(1).max())]
           for t, sl, fr in recs if t >= 0]
    W = [l.split() for l in open(sp + ".writes.txt")]
    small = {"mesh": mesh, "tracks": tr, "every": 1, "events": events(sp), "own": own,
             "hash": {str(s): [h[s].get(t, "") for t in range(max(h[s]) + 1)] for s in (0, 2)},
             "n": own[0][4], "tic1": len(W[1]) - 1}
    if len(sys.argv) > 5:
        level["drawn"] = drawn(sys.argv[5])
    if len(sys.argv) > 6:
        level["screen"] = screens(sys.argv[6])
    json.dump({"level": level, "small": small}, sys.stdout, separators=(",", ":"))
