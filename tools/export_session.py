#!/usr/bin/env python3
"""export_session.py - a played session (-mvplay) as JSON for viewer/session.src.html.

    export_session.py MAP.wad RUN NAME > session.json
    export_session.py --mesh MAP.wad          (only the level: MAP.mesh.json)

The level's mesh needs zdbsp; it is kept beside the map, in MAP.mesh.json, so that
zdbsp is needed once (./play.sh makes it with the level).

RUN is the -mvout prefix of the session's replay (-mvplayback FILE -mvout RUN):
its .play.csv and .events.csv. ./play.sh view does it all.

Time is play time: the tics as they were played, one after the other. Every
timeline has, at each tic, its marine and how the player saw it:
  a  played
  e  an echo: its past self, at the player's game time (the timeline's own
     recorded commands, replayed beside the player)
  w  waiting, paused where it was left (its echo has reached the end of its
     recording)
  h  not there (born later in game time than where the player is, or gone)

Out:
  name, player ("you" | "bot"), end (the last play tic), mesh (export_stage.geometry)
  timelines: [{n, parent, born, t0, xy: [x, y, ...] and z (one per tic from t0), gt (game tic,
               one per tic), state: [tic, letter, ...] (each change), hp: [tic, health, ...]
               (each change), end: [tic, "collapse" | "death" | "exit" | "end", into]}]
  events: [tic, "split", parent, child] [tic, "switch", from, to]
          [tic, "collapse", into, worlds, reads, rooms, automap, killed] [tic, "death" | "exit", n] [tic, "end", n]
  kills: [[tic, n, x, y, z], ...]: a monster killed in timeline n
  killed: [[x, y, z], ...]: monsters the collapse killed in the survivor
"""
import csv
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from export_stage import geometry, heights          # noqa: E402


def level(wad):
    """The level's mesh (export_stage.geometry), kept in MAP.mesh.json, and its
    floor cells, from the mesh (the same whether it was kept or not)."""
    cache = os.path.splitext(wad)[0] + ".mesh.json"
    if os.path.exists(cache) and os.path.getmtime(cache) >= os.path.getmtime(wad):
        mesh = json.load(open(cache))
    else:
        mesh, _ = geometry(wad)
        try:
            json.dump(mesh, open(cache, "w"), separators=(",", ":"))
        except OSError:
            pass
    f, cells, i, c = mesh["floors"], [], 0, 0
    while i < len(f):
        z, n = f[i], f[i + 1]
        cells.append((z, [(f[i + 2 + 2 * k], f[i + 3 + 2 * k]) for k in range(n)], mesh["fsec"][c]))
        i += 2 + 2 * n
        c += 1
    return mesh, cells


def main():
    if sys.argv[1] == "--mesh":
        level(sys.argv[2])
        return
    wad, run, name = sys.argv[1:4]
    mesh, cells = level(wad)
    ev = list(csv.DictReader(open(run + ".events.csv")))
    rows = list(csv.DictReader(open(run + ".play.csv")))
    player = "you"
    mvp = name if name.endswith(".mvp") else None
    if mvp and os.path.exists(mvp):
        for line in open(mvp):
            if line.startswith("player "):
                player = line.split()[1]
                break
            if line.startswith("cmds"):
                break
        name = os.path.basename(mvp)[:-4]

    # timeline numbers: the trunk is 0, then in the order they split off. A slot
    # can be used again after a collapse, so a slot means a timeline only for a while.
    splits = sorted((int(e["tic"]), int(e["slot"]), int(e["other"])) for e in ev if e["event"] == "play_split")
    cur, parent, born, child = {0: 0}, {0: -1}, {0: 0}, []
    events, si = [], 0
    T = {}                                  # timeline -> {tic: (x, y, gt, state, health)}

    def number(p):
        nonlocal si
        while si < len(splits) and splits[si][0] < p:     # the child's first row is the tic after
            t, a, b = splits[si]
            n = len(parent)
            parent[n], born[n] = cur[a], t
            cur[b] = n
            child.append(n)
            si += 1

    by_tic = {}
    for r in rows:
        by_tic.setdefault(int(r["p"]), []).append(r)
    end = max(by_tic) if by_tic else 0
    for p in sorted(by_tic):
        number(p)
        act = [r for r in by_tic[p] if r["role"] == "a"]
        agt = int(act[0]["gt"]) if act else None
        for r in by_tic[p]:
            n, gt = cur[int(r["tl"])], int(r["gt"])
            st = "a" if r["role"] == "a" else "e" if gt == agt else "w"
            T.setdefault(n, {})[p] = (int(r["x"]), int(r["y"]), gt, st, int(r["health"]))
    number(end + 1)

    # what happened, by timeline number (the slot each event names, at that tic)
    cur2, si2 = {0: 0}, 0
    ends, kills, killed, coll = {}, [], [], None
    for e in ev:
        p, k, s, o, wp = int(e["tic"]), e["event"], int(e["slot"]), int(e["other"]), int(e["wp"])
        while si2 < len(splits) and splits[si2][0] <= p:
            cur2[splits[si2][2]] = child[si2]
            si2 += 1
        n = cur2.get(s, -1)
        if k == "play_split":
            events.append([p, "split", cur2[s], cur2[o]])
        elif k == "play_switch":
            events.append([p, "switch", n, cur2.get(o, -1)])
        elif k == "kill":
            kills.append([p, n, o, wp])
        elif k == "collapse_kill":
            killed.append([o, wp])
        elif k == "collapse":                       # slot s folds into slot o
            ends[n] = (p, "collapse", cur2.get(o, -1))
        elif k == "collapse_reads":
            coll = [p, "collapse", n, wp, o, 0, 0, 0]
            events.append(coll)
        elif k == "collapse_rooms" and coll:
            coll[5], coll[7] = o, wp
        elif k == "collapse_automap" and coll:
            coll[6] = o
        elif k in ("death", "exit"):
            ends[n] = (p, k, -1)
            events.append([p, k, n])
        elif k == "play_end":
            events.append([p, "end", n])

    kz = heights(cells, [c for _, _, x, y in kills for c in (x, y)]) if kills else []
    cz = heights(cells, [c for x, y in killed for c in (x, y)]) if killed else []
    out = []
    for n in sorted(T):
        d = T[n]
        t0, t1 = min(d), max(d)
        if n in ends:
            t1 = max(t1, ends[n][0])
        xy, gts, state, hp = [], [], [], []
        last = d[t0]
        for p in range(t0, t1 + 1):
            x, y, gt, st, h = d.get(p, last[:3] + ("h", last[4]))
            if p in d:
                last = d[p]
            xy += [x, y]
            gts.append(gt)
            if not state or state[-1] != st:
                state += [p, st]
            if not hp or hp[-1] != h:
                hp += [p, h]
        out.append({"n": n, "parent": parent[n], "born": born[n], "t0": t0, "xy": xy, "z": heights(cells, xy),
                    "gt": gts, "state": state, "hp": hp, "end": list(ends.get(n, (t1, "end", -1)))})
    json.dump({"name": name, "player": player, "end": end, "mesh": mesh, "timelines": out,
               "events": sorted(events, key=lambda e: e[0]),
               "kills": [[p, n, x, y, kz[i]] for i, (p, n, x, y) in enumerate(kills)],
               "killed": [[x, y, cz[i]] for i, (x, y) in enumerate(killed)]},
              sys.stdout, separators=(",", ":"))


if __name__ == "__main__":
    main()
