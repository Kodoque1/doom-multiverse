#!/usr/bin/env python3
"""export_paths.py - marines' paths and each universe's private memory, for viewer/underneath.html.

    export_paths.py SMALL.wad SMALL_PREFIX LEVEL.wad LEVEL_PREFIX > paths.json

Per universe: where its marine is, and how many of its pages are its own (backed by
a physical frame no other living universe uses) - its whole difference from the others.
"""
import csv
import json
import sys
from collections import defaultdict

import numpy as np

sys.path.insert(0, __import__("os").path.dirname(__file__))
from export_run import map_lines          # noqa: E402
from export_trace import load             # noqa: E402


def own_pages(fr):
    """fr: universes x pages of frames -> pages unique to each universe."""
    p = fr > 0
    eq = fr[:, None, :] == fr[None, :, :]               # n x n x pages
    n = fr.shape[0]
    eq[np.arange(n), np.arange(n), :] = False
    return ((~eq.any(1)) & p).sum(1)


def run(wad, prefix, every):
    walls, doors, _, _, _, bounds = map_lines(wad)
    pos = defaultdict(dict)
    for r in csv.DictReader(open(prefix + ".pos.csv")):
        t, s = int(r["tic"]), int(r["slot"])
        if t % every == 0:
            pos[s][t] = (int(r["x"]), int(r["y"]))
    tracks = {str(s): {"t0": min(d), "xy": [v for t in sorted(d) for v in d[t]]} for s, d in pos.items()}
    NP, rng, S, recs = load(prefix)
    own = []
    for t, sl, fr in recs:
        if t < 0:
            continue
        own.append([t, list(sl), own_pages(fr).tolist(), int(len(np.unique(fr[fr > 0]))), int((fr > 0).sum(1).max())])
    ev = [[int(e["tic"]), e["event"], int(e["slot"]), int(e["other"])] for e in csv.DictReader(open(prefix + ".events.csv"))
          if e["event"] in ("fork", "merge", "death", "exit", "collapse", "end")]
    hashes = defaultdict(dict)
    for r in csv.DictReader(open(prefix + ".pos.csv")):
        hashes[r["slot"]][int(r["tic"])] = r["state"]
    return {"walls": walls, "doors": doors, "bounds": bounds, "every": every, "tracks": tracks,
            "own": own, "events": ev}, hashes


if __name__ == "__main__":
    small, h = run(sys.argv[1], sys.argv[2], 1)
    small["hash"] = {s: [h[s].get(t, "") for t in range(max(h[s]) + 1)] for s in ("0", "2")}
    level, _ = run(sys.argv[3], sys.argv[4], 6)
    json.dump({"small": small, "level": level}, sys.stdout, separators=(",", ":"))
