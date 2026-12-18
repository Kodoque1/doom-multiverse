#!/usr/bin/env python3
"""navmesh.py - a navigation mesh for an existing Doom map, for the multiverse bot.

    navmesh.py IWAD MAPNAME out.wad

Copies the map out of the IWAD, rebuilds its nodes with zdbsp in "GL nodes that
match the normal nodes" mode, and reads the GL nodes back: every GL subsector is
a CONVEX cell, and GL segs carry their partner seg, so which cell touches which
is exact - including across the partition lines that plain Doom nodes leave
implicit. A straight line between two points of one convex cell never leaves it.

The cells are numbered like the engine's own subsectors (the matching mode is
what guarantees it), so the bot finds its cell with R_PointInSubsector.

Written into the output WAD as the MVNAV text lump:
    C <cell> <sector> <cx> <cy>                       a cell and its centroid
    P <cellA> <cellB> <x1> <y1> <x2> <y2> <line>      a portal (line -1: same sector)
    D <sector> <open ceiling>                         a door the bot can open with Use
    S <line> <cell> <special> <tag> <x> <y>           a switch, used from that cell
    T <line> <cell> <dest cell> <bx> <by>             a teleporter, crossed from that cell
    L <sector> <low floor> <high floor>               a lift
Passability is NOT decided here: floors, ceilings and doors move during a game,
so the bot decides it at run time from the sectors' current heights.

The REJECT table is kept from the original map (sight checks read it).
"""
import math
import struct
import subprocess
import sys
import tempfile
import os

MAP_LUMPS = ["THINGS", "LINEDEFS", "SIDEDEFS", "VERTEXES", "SEGS", "SSECTORS",
             "NODES", "SECTORS", "REJECT", "BLOCKMAP"]


def read_wad(path):
    d = open(path, "rb").read()
    n, off = struct.unpack_from("<ii", d, 4)
    out = []
    for i in range(n):
        o, s, nm = struct.unpack_from("<ii8s", d, off + 16 * i)
        out.append((nm.rstrip(b"\0").decode(), d[o:o + s]))
    return out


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
            f.write(struct.pack("<ii8s", o, n, name.encode().ljust(8, b"\0")))


def fix_gl_vertices(glverts, verts, lines, segs, ssect, seg_cell, nodes):
    """Put back, in place, the GL vertices zdbsp did not put where its segs are.

    Some zdbsp builds write GL_VERT wrong: Ubuntu's 1.19 (built with GCC 15) left
    286 of MAP01's 424 at (0, 0) and the rest within a unit of it, which drew
    cells and portals out to the origin and walked the bot into walls. Every GL
    vertex is also where the lines of the segs that meet there cross. A seg along
    a wall lies on that wall's linedef. A miniseg between two cells lies on the
    partition that first set those cells apart: the node where their paths down
    the BSP part. A vertex zdbsp got right lies on all of those lines and is kept
    as it is. Returns how many were moved."""
    up = {}                           # BSP child -> parent; a subsector is ("ss", n)
    for n, nd in enumerate(nodes):
        for child in nd[12:14]:
            up[("ss", child & 0x7FFF) if child & 0x8000 else child] = n

    def path_up(c):
        out, n = [], up.get(("ss", c))
        while n is not None:
            out.append(n)
            n = up.get(n)
        return out

    paths = [path_up(c) for c in range(len(ssect))]

    def support(s):                   # the line seg s lies on: (x, y, dx, dy)
        v1, v2, line, side, partner = segs[s]
        if line != 0xFFFF:
            (x1, y1), (x2, y2) = verts[lines[line][0]], verts[lines[line][1]]
            return (x1, y1, x2 - x1, y2 - y1)
        if partner == 0xFFFF or s not in seg_cell or partner not in seg_cell:
            return None
        theirs = set(paths[seg_cell[partner]])
        for n in paths[seg_cell[s]]:
            if n in theirs:
                return tuple(nodes[n][:4])
        return None

    def off(p, ln):
        x, y, dx, dy = ln
        return abs((p[0] - x) * dy - (p[1] - y) * dx) / math.hypot(dx, dy)

    meet = {}                         # GL vertex -> the lines of the segs that end there
    for s, seg in enumerate(segs):
        ln = support(s)
        if ln is not None:
            for v in seg[:2]:
                if v & 0x8000:
                    meet.setdefault(v & 0x7FFF, []).append(ln)

    moved = 0
    for k, lns in meet.items():
        if max(off(glverts[k], ln) for ln in lns) < 1.0:
            continue                  # zdbsp's own (its partitions are whole units here)
        best, pair = 1e-3, None       # the two lines crossing most squarely
        for i in range(len(lns)):
            for j in range(i + 1, len(lns)):
                a, b = lns[i], lns[j]
                sin = abs(a[2] * b[3] - a[3] * b[2]) / (math.hypot(a[2], a[3]) * math.hypot(b[2], b[3]))
                if sin > best:
                    best, pair = sin, (a, b)
        if pair is None:
            raise SystemExit("GL vertex %d is off its segs' line and cannot be placed from the nodes" % k)
        a, b = pair
        t = ((b[0] - a[0]) * b[3] - (b[1] - a[1]) * b[2]) / (a[2] * b[3] - a[3] * b[2])
        glverts[k] = (a[0] + t * a[2], a[1] + t * a[3])
        if max(off(glverts[k], ln) for ln in lns) >= 1.0:
            raise SystemExit("GL vertex %d: its segs' lines do not meet at one point" % k)
        moved += 1
    return moved


def gl_vertices(L, verts, lines, segs, ssect):
    """The GL vertices of a zdbsp -G build (its lumps L), each where its segs meet:
    fix_gl_vertices puts back those zdbsp did not. Returns (vertices, how many moved)."""
    gv = L["GL_VERT"]
    if gv[:4] != b"gNd2":
        raise SystemExit("unexpected GL_VERT format %r" % gv[:4])
    glverts = [(x / 65536.0, y / 65536.0) for x, y in
               (struct.unpack_from("<ii", gv, 4 + 8 * k) for k in range((len(gv) - 4) // 8))]
    seg_cell = {s: c for c, (count, first) in enumerate(ssect) for s in range(first, first + count)}
    gn = L["GL_NODES"]
    nodes = [struct.unpack_from("<hhhh8hHH", gn, 28 * k) for k in range(len(gn) // 28)]
    return glverts, fix_gl_vertices(glverts, verts, lines, segs, ssect, seg_cell, nodes)


def main():
    iwad, mapname, out = sys.argv[1:4]
    lumps = read_wad(iwad)
    names = [n for n, _ in lumps]
    i = names.index(mapname)
    entries = [lumps[i]] + [l for l in lumps[i + 1:i + 11] if l[0] in MAP_LUMPS]

    with tempfile.TemporaryDirectory() as td:
        raw = os.path.join(td, "raw.wad")
        built = os.path.join(td, "built.wad")
        write_wad(raw, entries)
        subprocess.run(["zdbsp", "-G", "-E", "-t", "-o", built, raw], check=True,
                       stdout=subprocess.DEVNULL)
        built_lumps = read_wad(built)

    L = dict(built_lumps)
    verts = [struct.unpack_from("<hh", L["VERTEXES"], 4 * k) for k in range(len(L["VERTEXES"]) // 4)]
    lines = [struct.unpack_from("<HHhhhHH", L["LINEDEFS"], 14 * k) for k in range(len(L["LINEDEFS"]) // 14)]
    sides = [struct.unpack_from("<hh8s8s8sh", L["SIDEDEFS"], 30 * k) for k in range(len(L["SIDEDEFS"]) // 30)]
    nss = len(L["SSECTORS"]) // 4

    def vert(v):
        return glverts[v & 0x7FFF] if v & 0x8000 else verts[v]

    gs = L["GL_SEGS"]
    segs = [struct.unpack_from("<HHHHH", gs, 10 * k) for k in range(len(gs) // 10)]
    gss = L["GL_SSECT"]
    ssect = [struct.unpack_from("<HH", gss, 4 * k) for k in range(len(gss) // 4)]
    if len(ssect) != nss:
        raise SystemExit("GL subsectors (%d) do not match the normal ones (%d)" % (len(ssect), nss))

    seg_cell = {}
    for c, (count, first) in enumerate(ssect):
        for s in range(first, first + count):
            seg_cell[s] = c

    glverts, nfixed = gl_vertices(L, verts, lines, segs, ssect)
    if nfixed:
        print("zdbsp left %d of its %d GL vertices off its own lines: placed from the nodes instead"
              % (nfixed, len(glverts)))

    def cell_sector(c):
        count, first = ssect[c]
        for s in range(first, first + count):
            v1, v2, line, side, partner = segs[s]
            if line != 0xFFFF:
                sd = lines[line][5 + side]
                return sides[sd][5]
        return -1

    out_lines = []
    cell_sec = [cell_sector(c) for c in range(len(ssect))]
    for c, (count, first) in enumerate(ssect):
        pts = [vert(segs[s][0]) for s in range(first, first + count)]
        cx = sum(p[0] for p in pts) / len(pts)
        cy = sum(p[1] for p in pts) / len(pts)
        # width: how narrow the convex cell is (min over edges of the farthest
        # vertex from that edge) - a crack narrower than a marine is stepped over
        width = 1e9
        for (x1, y1), (x2, y2) in zip(pts, pts[1:] + pts[:1]):
            ln = math.hypot(x2 - x1, y2 - y1)
            if ln < 1e-6:
                continue
            far = max(abs((x2 - x1) * (py - y1) - (y2 - y1) * (px - x1)) / ln for px, py in pts)
            width = min(width, far)
        out_lines.append("C %d %d %d %d %d" % (c, cell_sec[c], round(cx), round(cy), min(9999, round(width))))
    nport = 0
    for s, (v1, v2, line, side, partner) in enumerate(segs):
        if partner == 0xFFFF or s not in seg_cell or partner not in seg_cell:
            continue
        a, b = seg_cell[s], seg_cell[partner]
        if a >= b:                  # each portal once; both directions are implied
            continue
        (x1, y1), (x2, y2) = vert(v1), vert(v2)
        out_lines.append("P %d %d %d %d %d %d %d" % (a, b, round(x1), round(y1), round(x2), round(y2),
                                                    -1 if line == 0xFFFF else line))
        nport += 1

    # Doors the bot can open itself: the sector behind a manually used door line
    # (no key). Doom opens such a door to the lowest neighbouring ceiling, minus 4.
    #    D <sector> <open ceiling>
    MANUAL_DOORS = {1, 31, 117, 118}
    secs = [struct.unpack_from("<hh8s8shhh", L["SECTORS"], 26 * k) for k in range(len(L["SECTORS"]) // 26)]
    neigh = {}
    for v1, v2, flags, special, tag, s1, s2 in lines:
        if s1 != 0xFFFF and s2 != 0xFFFF:
            a, b = sides[s1][5], sides[s2][5]
            neigh.setdefault(a, set()).add(b)
            neigh.setdefault(b, set()).add(a)
    doors = set()
    for v1, v2, flags, special, tag, s1, s2 in lines:
        if special in MANUAL_DOORS and s2 != 0xFFFF:
            doors.add(sides[s2][5])
    for sec in sorted(doors):
        ceil = min((secs[n][1] for n in neigh.get(sec, ()) if n != sec), default=secs[sec][1] + 72) - 4
        out_lines.append("D %d %d" % (sec, ceil))

    # --- the level's mechanisms -------------------------------------------------
    things = [struct.unpack_from("<hhhhh", L["THINGS"], 10 * k) for k in range(len(L["THINGS"]) // 10)]

    def front_cell(line):
        for si, (v1, v2, ln, side, partner) in enumerate(segs):
            if ln == line and side == 0 and si in seg_cell:
                return seg_cell[si]
        return -1

    def cell_poly(c):
        count, first = ssect[c]
        return [vert(segs[k][0]) for k in range(first, first + count)]

    def inside(c, x, y):            # convex, either winding
        P = cell_poly(c)
        sgn = 0
        for (x1, y1), (x2, y2) in zip(P, P[1:] + P[:1]):
            cr = (x2 - x1) * (y - y1) - (y2 - y1) * (x - x1)
            if abs(cr) < 1e-6:
                continue
            if sgn == 0:
                sgn = 1 if cr > 0 else -1
            elif (cr > 0) != (sgn > 0):
                return False
        return True

    def cell_at(x, y):
        for c in range(len(ssect)):
            if inside(c, x, y):
                return c
        return -1

    # switches: lines used from their front side (S1 / SR). Exit switches included -
    # the bot keeps the exit for last.
    #    S <line> <front cell> <special> <tag> <mid x> <mid y>
    SWITCHES = {11, 51, 62, 63, 103, 123, 20, 21, 23, 18, 102, 70, 71, 101, 99, 114, 115, 41, 42, 112, 113,
                14, 15, 66, 67, 68, 69, 122, 7, 9, 29, 49, 50, 55, 61, 64, 65, 111, 127, 131, 132, 133, 134,
                135, 136, 137, 138, 139, 140, 140}
    for i, (v1, v2, flags, special, tag, s1, s2) in enumerate(lines):
        if special in SWITCHES:
            c = front_cell(i)
            if c >= 0:
                (x1, y1), (x2, y2) = verts[v1], verts[v2]
                out_lines.append("S %d %d %d %d %d %d" % (i, c, special, tag, (x1 + x2) // 2, (y1 + y2) // 2))

    # teleporters: crossing the line from its front side lands on the destination
    # thing in the tagged sector.
    #    T <line> <front cell> <destination cell> <x beyond the line> <y beyond>
    TELEPORTS = {39, 97, 125, 126}
    for i, (v1, v2, flags, special, tag, s1, s2) in enumerate(lines):
        if special in TELEPORTS and s2 != 0xFFFF:
            dest = [t for t in things if t[3] == 14 and cell_sector(cell_at(t[0], t[1])) in
                    [k for k, sec in enumerate([struct.unpack_from("<hh8s8shhh", L["SECTORS"], 26 * j)
                                                for j in range(len(L["SECTORS"]) // 26)]) if sec[6] == tag]]
            fc = front_cell(i)
            if not dest or fc < 0:
                continue
            dc = cell_at(dest[0][0], dest[0][1])
            (x1, y1), (x2, y2) = verts[v1], verts[v2]
            dx, dy = x2 - x1, y2 - y1
            ln = max(1.0, (dx * dx + dy * dy) ** 0.5)
            bx, by = (x1 + x2) / 2 - dy / ln * 32, (y1 + y2) / 2 + dx / ln * 32   # 32 units to the back side
            out_lines.append("T %d %d %d %d %d" % (i, fc, dc, round(bx), round(by)))

    # lifts: sectors that lift specials move between their own floor (up) and the
    # lowest neighbouring floor (down).
    #    L <sector> <low floor> <high floor>
    LIFTS = {10, 21, 62, 88, 120, 121, 122, 123, 95, 66, 67, 68}
    lifttags = {tag for (v1, v2, flags, special, tag, s1, s2) in lines if special in LIFTS and tag}
    for k, sec in enumerate(secs):
        if sec[6] in lifttags:
            low = min((secs[n][0] for n in neigh.get(k, ()) if n != k), default=sec[0])
            out_lines.append("L %d %d %d" % (k, min(low, sec[0]), sec[0]))

    nav = ("\n".join(out_lines) + "\n").encode()
    # the map as rebuilt (normal nodes now match the cells), plus the navmesh
    keep = [(n, b) for n, b in built_lumps if not n.startswith("GL_")]
    keep.append(("MVNAV", nav))
    write_wad(out, keep)
    print("%s %s: %d cells, %d portals, %d sectors, %d bytes of MVNAV"
          % (out, mapname, len(ssect), nport, len(L["SECTORS"]) // 26, len(nav)))


if __name__ == "__main__":
    main()
