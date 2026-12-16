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
Passability is NOT decided here: floors, ceilings and doors move during a game,
so the bot decides it at run time from the sectors' current heights.

The REJECT table is kept from the original map (sight checks read it).
"""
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

    gv = L["GL_VERT"]
    if gv[:4] != b"gNd2":
        raise SystemExit("unexpected GL_VERT format %r" % gv[:4])
    glverts = [(x / 65536.0, y / 65536.0) for x, y in
               (struct.unpack_from("<ii", gv, 4 + 8 * k) for k in range((len(gv) - 4) // 8))]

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
        out_lines.append("C %d %d %d %d" % (c, cell_sec[c], round(cx), round(cy)))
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

    nav = ("\n".join(out_lines) + "\n").encode()
    # the map as rebuilt (normal nodes now match the cells), plus the navmesh
    keep = [(n, b) for n, b in built_lumps if not n.startswith("GL_")]
    keep.append(("MVNAV", nav))
    write_wad(out, keep)
    print("%s %s: %d cells, %d portals, %d sectors, %d bytes of MVNAV"
          % (out, mapname, len(ssect), nport, len(L["SECTORS"]) // 26, len(nav)))


if __name__ == "__main__":
    main()
