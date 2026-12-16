#!/usr/bin/env python3
"""mkmap.py - write a vanilla Doom 2 map from axis-aligned rooms, plus its bot graph.

A map here is a list of rectangles (rooms and corridors). Rectangles that touch
share their common edge: that part of the edge becomes a two-sided line, the rest
of every edge a wall. Things are placed by coordinates. The bot's waypoint graph
goes into the same WAD as a text lump, MVBOTWP, so a map and the route the bot
can take through it are one file.

Waypoint lines:  id x y kind next...
    kind  -  plain waypoint, one next
          D  decision: several nexts, the timeline forks into one per option
          J  join: timelines that arrive in equivalent worlds merge here
          T  teleport: walk into it; the bot moves on once it has been teleported
          E  end: the bot stays and fights

Nodes, blockmap and reject come from zdbsp.

    mkmap.py diamond out.wad
"""
import struct
import subprocess
import sys
import tempfile
import os

WALL, FLOOR, CEIL = "STARTAN3", "FLOOR4_8", "CEIL3_5"


def diamond():
    rooms = [
        # name        x0    y0    x1    y1
        ("A",       -256, -256,  256,  256),
        ("left",    -224,  256,  -96, 1024),
        ("middle",   -64,  256,   64, 1024),
        ("right",     96,  256,  224, 1024),
        ("B",       -256, 1024,  256, 1536),
        ("link1",    256, 1344,  448, 1472),   # out of B to the east: no sight line
        ("link2",    320, 1472,  448, 1792),   # from B into the monster room
        ("C",        128, 1792,  896, 2560),
    ]
    things = [
        # x, y, angle, type, flags (7 = all skills)
        (0, -192, 90, 1, 7),          # player 1 start
        (0, 640, 0, 2015, 7),         # armor bonus, middle corridor only
        (256, 2400, 270, 3004, 7),    # zombiemen in C
        (512, 2460, 270, 3004, 7),
        (768, 2400, 270, 3004, 7),
    ]
    # The three corridors rejoin through ONE teleporter pad: crossing into B from
    # any corridor puts the marine at the same spot, facing the same way, with no
    # momentum. Two timelines that arrive at the same tic are then bit-identical,
    # and merging them loses nothing.
    triggers = [("left", "B", 97, 1), ("middle", "B", 97, 1), ("right", "B", 97, 1)]
    tags = {"B": 1}
    things.append((0, 1120, 90, 14, 7))   # teleport destination, facing north
    wp = [
        (0, 0, 0, "D", [1, 3, 5]),
        (1, -160, 300, "-", [2]),
        (2, -160, 980, "-", [7]),
        (3, 0, 300, "-", [4]),
        (4, 0, 980, "-", [7]),
        (5, 160, 300, "-", [6]),
        (6, 160, 980, "-", [7]),
        (7, 0, 1280, "J", [8]),
        (8, 200, 1408, "-", [9]),
        (9, 384, 1408, "-", [10]),
        (10, 384, 1700, "-", [11]),
        (11, 384, 1950, "-", [12]),
        (12, 512, 2150, "E", []),
    ]
    return rooms, things, wp, triggers, tags


def galton(layers=6, danger=()):
    """A Galton board of rooms. Room (k, i) - layer k, i in 0..k - has two exits:
    a left alcove teleporting to (k+1, i) and a right one to (k+1, i+1). Every
    history that reaches a room has made the same number of left and right hops,
    so all of them land on its pad at the same tic; if nothing else happened on
    the way, their worlds are identical and they merge.

    `danger` lists rooms (k, i) that hold two zombiemen: a lineage that fought
    there carries it for ever and never merges with one that did not."""
    S, R = 640, 160                     # room spacing, room half-size
    rooms, things, triggers, tags, wp = [], [], [], {}, []
    idx = {}
    for k in range(layers):
        for i in range(k + 1):
            idx[(k, i)] = len(idx)

    def name(k, i, part=""):
        return "r%d_%d%s" % (k, i, part)

    base = lambda k, i: 10 * idx[(k, i)]          # waypoint ids: 10 per room
    for (k, i), n in idx.items():
        cx, cy = int((i - k / 2) * S), k * S
        rooms.append((name(k, i), cx - R, cy - R, cx + R, cy + R))
        tags[name(k, i)] = n + 1
        things.append((cx, cy - 96, 90, 14, 7))     # this room's pad
        if (k, i) in danger:
            things.append((cx - 96, cy + 120, 270, 3004, 7))
            things.append((cx + 96, cy + 120, 270, 3004, 7))
        b = base(k, i)
        last = k == layers - 1
        wp.append((b + 0, cx, cy - 96, "J", [b + 1]))
        if last:
            wp.append((b + 1, cx, cy + 32, "E", []))
            continue
        wp.append((b + 1, cx, cy + 32, "D", [b + 2, b + 4]))
        for side, sx, child, w in (("L", -1, (k + 1, i), b + 2), ("R", 1, (k + 1, i + 1), b + 4)):
            ax = cx + sx * 112
            rooms.append((name(k, i, side + "a"), ax - 32, cy + R, ax + 32, cy + R + 96))
            rooms.append((name(k, i, side + "b"), ax - 32, cy + R + 96, ax + 32, cy + R + 160))
            triggers.append((name(k, i, side + "a"), name(k, i, side + "b"), 97, idx[child] + 1))
            wp.append((w, ax, cy + R + 40, "-", [w + 1]))
            wp.append((w + 1, ax, cy + R + 140, "T", [base(*child)]))
    things.insert(0, (0, -96, 90, 1, 7))           # player 1 on the first pad
    return rooms, things, wp, triggers, tags


def galton_danger():
    return galton(6, danger={(2, 0), (3, 2), (4, 3)})


MAPS = {"diamond": diamond, "galton": galton, "galton_danger": galton_danger}


def build(rooms, things, triggers=(), tags=None):
    names = [r[0] for r in rooms]
    trig = {(names.index(a), names.index(b)): (sp, tg) for a, b, sp, tg in triggers}
    # every rectangle edge, as (fixed coordinate, axis, lo, hi, room, side)
    # Doom's front side is the RIGHT of v1->v2 (y up): walking a room clockwise
    # keeps its inside on the right.
    edges = []
    for i, (_, x0, y0, x1, y1) in enumerate(rooms):
        edges.append(("x", x0, y0, y1, i, "W"))   # west edge, walked upward
        edges.append(("y", y1, x0, x1, i, "N"))   # north edge, walked east
        edges.append(("x", x1, y0, y1, i, "E"))   # east edge, walked downward
        edges.append(("y", y0, x0, x1, i, "S"))   # south edge, walked west

    # split collinear edges at every endpoint on the same line
    cuts = {}
    for ax, c, lo, hi, _, _ in edges:
        cuts.setdefault((ax, c), set()).update((lo, hi))
    segs = {}
    for ax, c, lo, hi, room, side in edges:
        pts = sorted(p for p in cuts[(ax, c)] if lo <= p <= hi)
        for a, b in zip(pts, pts[1:]):
            segs.setdefault((ax, c, a, b), []).append((room, side))

    verts, vidx = [], {}

    def v(x, y):
        if (x, y) not in vidx:
            vidx[(x, y)] = len(verts)
            verts.append((x, y))
        return vidx[(x, y)]

    lines, sides = [], []

    def side(room, mid):
        sides.append((0, 0, "-", "-", mid, room))
        return len(sides) - 1

    def oriented(ax, c, a, b, s):
        # v1 -> v2 walking the room clockwise
        if ax == "x":
            return ((c, a), (c, b)) if s == "W" else ((c, b), (c, a))
        return ((a, c), (b, c)) if s == "N" else ((b, c), (a, c))

    for (ax, c, a, b), owners in segs.items():
        if len(owners) == 1:
            room, s = owners[0]
            p1, p2 = oriented(ax, c, a, b, s)
            lines.append((v(*p1), v(*p2), 1, 0, 0, side(room, WALL), 0xFFFF))
        elif len(owners) == 2:
            (r1, s1), (r2, s2) = owners
            sp, tg = 0, 0
            if (r2, r1) in trig:            # the trigger must face the room it is entered from
                (r1, s1), (r2, s2) = (r2, s2), (r1, s1)
            if (r1, r2) in trig:
                sp, tg = trig[(r1, r2)]
            p1, p2 = oriented(ax, c, a, b, s1)
            lines.append((v(*p1), v(*p2), 4, sp, tg, side(r1, "-"), side(r2, "-")))
        else:
            raise SystemExit("three rooms on one edge at %r" % ((ax, c, a, b),))

    tags = tags or {}
    sectors = [(0, 128, FLOOR, CEIL, 192, 0, tags.get(r[0], 0)) for r in rooms]
    return verts, lines, sides, sectors


def name8(s):
    return s.encode().ljust(8, b"\0")[:8]


def lumps_for(verts, lines, sides, sectors, things):
    L = {}
    L["THINGS"] = b"".join(struct.pack("<hhhhh", *t) for t in things)
    L["LINEDEFS"] = b"".join(struct.pack("<HHhhhHH", *l) for l in lines)
    L["SIDEDEFS"] = b"".join(struct.pack("<hh8s8s8sh", xo, yo, name8(u), name8(lo), name8(m), sec)
                             for xo, yo, u, lo, m, sec in sides)
    L["VERTEXES"] = b"".join(struct.pack("<hh", x, y) for x, y in verts)
    L["SECTORS"] = b"".join(struct.pack("<hh8s8shhh", f, c, name8(ft), name8(ct), light, sp, tag)
                            for f, c, ft, ct, light, sp, tag in sectors)
    return L


def write_wad(path, entries):
    if os.path.dirname(path):
        os.makedirs(os.path.dirname(path), exist_ok=True)
    data, dirs, off = b"", [], 12
    for name, blob in entries:
        dirs.append((off, len(blob), name))
        data += blob
        off += len(blob)
    with open(path, "wb") as f:
        f.write(b"PWAD" + struct.pack("<ii", len(entries), 12 + len(data)))
        f.write(data)
        for o, n, name in dirs:
            f.write(struct.pack("<ii8s", o, n, name8(name)))


def main():
    which, out = sys.argv[1], sys.argv[2]
    rooms, things, wp, triggers, tags = MAPS[which]()
    verts, lines, sides, sectors = build(rooms, things, triggers, tags)
    L = lumps_for(verts, lines, sides, sectors, things)
    order = ["THINGS", "LINEDEFS", "SIDEDEFS", "VERTEXES", "SEGS", "SSECTORS",
             "NODES", "SECTORS", "REJECT", "BLOCKMAP"]
    entries = [("MAP01", b"")] + [(n, L.get(n, b"")) for n in order]
    with tempfile.TemporaryDirectory() as td:
        raw = os.path.join(td, "raw.wad")
        write_wad(raw, entries)
        subprocess.run(["zdbsp", "-R", "-t", "-o", out, raw], check=True,
                       stdout=subprocess.DEVNULL)
    # append the bot graph after the map (zdbsp keeps other lumps, but write it
    # ourselves so the format stays ours)
    with open(out, "rb") as f:
        d = f.read()
    n, diroff = struct.unpack_from("<ii", d, 4)
    dirs = [struct.unpack_from("<ii8s", d, diroff + 16 * i) for i in range(n)]
    entries = [(nm.rstrip(b"\0").decode(), d[o:o + s]) for o, s, nm in dirs]
    text = "".join("%d %d %d %s %s\n" % (i, x, y, k, " ".join(map(str, nx)))
                   for i, x, y, k, nx in wp).encode()
    entries.append(("MVBOTWP", text))
    write_wad(out, entries)
    print("%s: %d rooms, %d vertices, %d lines, %d things, %d waypoints"
          % (out, len(rooms), len(verts), len(lines), len(things), len(wp)))


if __name__ == "__main__":
    main()
