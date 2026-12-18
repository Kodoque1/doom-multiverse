#!/usr/bin/env python3
"""export_session.py - a played session (-mvplay) as JSON for viewer/session.src.html.

    export_session.py MAP.wad RUN NAME > session.json
    export_session.py --mesh MAP.wad          (only the level: MAP.mesh.json)

The level's mesh needs zdbsp; it is kept beside the map, in MAP.mesh.json, so that
zdbsp is needed once (./play.sh makes it with the level).

RUN is the -mvout prefix of the session's replay (-mvplayback FILE -mvout RUN):
its .play.csv and .events.csv. ./play.sh view does it all.

Time is game time, one clock for every timeline: the session was played one
timeline at a time, and is shown as if they had all run side by side. A
timeline's history is its marine at each game tic, from the tic it split off to
the last tic played in it. After that it waits, paused, until a collapse folds
it, or the end.

Out:
  name, player ("you" | "bot"), end (the last game tic), play (tics of play), switches, mesh
  timelines: [{n, parent, born, t0, t1 (its history: game tics t0..t1), xy: [x, y, ...]
               and z (one per tic of its history), hp: [tic, health, ...] (each change),
               end: [tic, "collapse" | "death" | "exit" | "end", into]}]
  events: [tic, "split", parent, child] [tic, "stop", n] (its history ends; it waits)
          [tic, "collapse", into, worlds, reads, rooms, automap, killed] [tic, "death" | "exit", n]
  kills: [[tic, n, x, y, z], ...]: a monster killed in timeline n
  killed: [[tic, x, y, z], ...]: monsters a collapse killed in the survivor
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
    cur, parent, child, si = {0: 0}, {0: -1}, [], 0
    hist = {}                               # timeline -> {game tic: (x, y, health)}
    active = {}                             # play tic -> (timeline played, its game tic)

    def number(p):
        nonlocal si
        while si < len(splits) and splits[si][0] < p:     # the child's first row is the tic after
            t, a, b = splits[si]
            n = len(parent)
            parent[n] = cur[a]
            cur[b] = n
            child.append(n)
            si += 1

    by_tic = {}
    for r in rows:
        by_tic.setdefault(int(r["p"]), []).append(r)
    play_end = max(by_tic) if by_tic else 0
    for p in sorted(by_tic):
        number(p)
        for r in by_tic[p]:
            n, gt, v = cur[int(r["tl"])], int(r["gt"]), (int(r["x"]), int(r["y"]), int(r["health"]))
            if r["role"] == "a":            # played: its history
                active[p] = (n, gt)
                hist.setdefault(n, {})[gt] = v
            else:                           # an echo replays that history; a waiting one stands at its end
                hist.setdefault(n, {}).setdefault(gt, v)
    number(play_end + 1)
    # a timeline splits off at its parent's game tic then
    born = {0: 0}
    for (t, a, b), n in zip(splits, child):
        born[n] = active[t][1]

    # what happened, by timeline number (the slot each event names, at that tic), in game time
    cur2, si2 = {0: 0}, 0
    ends, events, kills, killed, coll, switches = {}, [], [], [], None, 0
    used = {"play_split", "play_switch", "kill", "collapse_kill", "collapse", "collapse_reads",
            "collapse_rooms", "collapse_automap", "death", "exit"}
    for e in ev:
        if e["event"] not in used:          # echo_mismatch, for one, carries hashes in hex
            continue
        p, k, s, o, wp = int(e["tic"]), e["event"], int(e["slot"]), int(e["other"]), int(e["wp"])
        while si2 < len(splits) and splits[si2][0] <= p:
            cur2[splits[si2][2]] = child[si2]
            si2 += 1
        n, gt = cur2.get(s, -1), active.get(p, (-1, -1))[1]
        if k == "play_split":
            events.append([gt, "split", cur2[s], cur2[o]])
        elif k == "play_switch":
            switches += 1
        elif k == "kill":
            kills.append([gt, n, o, wp])
        elif k == "collapse_kill":
            killed.append([gt, o, wp])
        elif k == "collapse":                       # slot s folds into slot o, the one played
            ends[n] = (gt, "collapse", cur2.get(o, -1))
        elif k == "collapse_reads":
            coll = [gt, "collapse", n, wp, o, 0, 0, 0]
            events.append(coll)
        elif k == "collapse_rooms" and coll:
            coll[5], coll[7] = o, wp
        elif k == "collapse_automap" and coll:
            coll[6] = o
        elif k in ("death", "exit"):                # wp: its game tic
            ends[n] = (wp, k, -1)
            events.append([wp, k, n])

    # On one clock a timeline folds at the survivor's game tic. What was played in
    # it past that tic is not on this clock (what it did is in the fold).
    for n, (t, kind, into) in list(ends.items()):
        if kind == "collapse" and n in hist and max(hist[n]) > t:
            keep = {g: v for g, v in hist[n].items() if g <= t}
            if not keep:                    # born later than the fold, in game time
                t0 = min(hist[n])
                keep, ends[n] = {t0: hist[n][t0]}, (t0, kind, into)
            hist[n] = keep
            kills = [x for x in kills if not (x[1] == n and x[0] > ends[n][0])]
    end = max([max(h) for h in hist.values()] + [e[0] for e in ends.values()] + [0])
    kz = heights(cells, [c for _, _, x, y in kills for c in (x, y)]) if kills else []
    cz = heights(cells, [c for _, x, y in killed for c in (x, y)]) if killed else []
    out = []
    for n in sorted(hist):
        d = hist[n]
        t0, t1 = min(d), max(d)
        xy, hp, last = [], [], d[t0]
        for t in range(t0, t1 + 1):
            last = d.get(t, last)
            xy += last[:2]
            if not hp or hp[-1] != last[2]:
                hp += [t, last[2]]
        stop = ends.get(n, (end, "end", -1))
        if t1 < stop[0] and stop[1] in ("collapse", "end"):
            events.append([t1, "stop", n])
        out.append({"n": n, "parent": parent[n], "born": born[n], "t0": t0, "t1": t1, "xy": xy,
                    "z": heights(cells, xy), "hp": hp, "end": list(stop)})
    json.dump({"name": name, "player": player, "end": end, "play": play_end, "switches": switches, "mesh": mesh,
               "timelines": out, "events": sorted(events, key=lambda e: e[0]),
               "kills": [[t, n, x, y, kz[i]] for i, (t, n, x, y) in enumerate(kills)],
               "killed": [[t, x, y, cz[i]] for i, (t, x, y) in enumerate(killed)]},
              sys.stdout, separators=(",", ":"))


if __name__ == "__main__":
    main()
