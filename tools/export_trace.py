#!/usr/bin/env python3
"""export_trace.py - the kernel-level traces of two runs, as JSON for viewer/underneath.html.

    export_trace.py SMALL_PREFIX MAP_PREFIX > trace.json
    python3 tools/build_underneath.py trace.json      # writes viewer/underneath.html

SMALL_PREFIX: a run traced every tic with writes (-mvtrace P -mvtraceevery 1 -mvtracewrites),
              on maps/diamond.wad: a fork into three, an exact merge.
MAP_PREFIX:   a real-level run with a collapse (-mvtrace P -mvtracewrites, -mvcollapse TIC).
"""
import csv
import json
import struct
import sys
from collections import defaultdict

import numpy as np


def load(prefix):
    R = [l.split() for l in open(prefix + ".regions.txt") if l[0] == "R"]
    S = [l.split() for l in open(prefix + ".regions.txt") if l[0] == "S"]
    npages = sum((int(r[2], 16) - int(r[1], 16)) // 4096 for r in R)
    d = open(prefix + ".frames.bin", "rb").read()
    o, recs = 0, []
    while o < len(d):
        tic, n = struct.unpack_from("<ii", d, o); o += 8
        sl = struct.unpack_from("<%di" % n, d, o); o += 4 * n
        fr = np.frombuffer(d, dtype=np.uint32, count=n * npages, offset=o).reshape(n, npages); o += 4 * n * npages
        recs.append((tic, sl, fr))
    rng, i = [], 0
    for r in R:
        a, b = int(r[1], 16), int(r[2], 16)
        rng.append((i, i + (b - a) // 4096, a, r[3].split("/")[-1])); i += (b - a) // 4096
    return npages, rng, S, recs


def kind_of(rng, p):
    for k, (s, e, a, n) in enumerate(rng):
        if s <= p < e:
            return 0 if k <= 1 else 1 if n == "[heap]" else 2   # program statics / heap / libraries


def page_of(rng, addr):
    for s, e, a, n in rng:
        if a <= addr < a + (e - s) * 4096:
            return s + (addr - a) // 4096


def labels_for(rng, S, gi):
    out = {}
    for s in S:
        p = page_of(rng, int(s[2], 16))
        if p is not None and p in gi:
            out[s[1]] = gi[p]
    return out


def small(prefix):
    NP, rng, S, recs = load(prefix)
    D = {t: (sl, fr) for t, sl, fr in recs}
    ev = list(csv.DictReader(open(prefix + ".events.csv")))
    fork_tic = min(int(e["tic"]) for e in ev if e["event"] == "fork")
    pres = np.nonzero(D[fork_tic - 1][1][0] > 0)[0]
    gi = {int(p): k for k, p in enumerate(pres)}
    out = {"n": len(pres), "kind": [kind_of(rng, int(p)) for p in pres], "labels": labels_for(rng, S, gi)}
    W = [l.split() for l in open(prefix + ".writes.txt")]
    out["writes"] = [[gi[int(p)] for p in l[1:] if int(p) in gi] for l in W]
    last = max(t for t in D if t >= 0)
    first = {}
    for t in range(fork_tic, last + 1):
        sl, fr = D[t]
        for k, s in enumerate(sl):
            mine = fr[k][pres]
            shared = np.zeros(len(pres), bool)
            for j in range(len(sl)):
                if j != k:
                    shared |= fr[j][pres] == mine
            for g in np.nonzero(~shared & (mine > 0))[0].tolist():
                first.setdefault((s, g), t)
    slots = sorted({s for (s, g) in first})
    out["private"] = {str(s): sorted([[g, t] for (ss, g), t in first.items() if ss == s], key=lambda x: x[1]) for s in slots}
    out["frames"] = [int(len(np.unique(D[t][1][D[t][1] > 0]))) for t in range(0, last + 1)]
    T, H = defaultdict(dict), defaultdict(dict)
    for r in csv.DictReader(open(prefix + ".ticks.csv")):
        T[int(r["tic"])][int(r["slot"])] = int(r["minflt"])
    for r in csv.DictReader(open(prefix + ".pos.csv")):
        H[int(r["tic"])][int(r["slot"])] = r["state"]
    out["faults"] = {str(s): [T[t].get(s, 0) for t in range(last + 1)] for s in slots}
    out["hash"] = {str(s): [H[t].get(s, "") for t in range(last + 1)] for s in slots}
    out["fork_ns"] = int(next(c for c in csv.DictReader(open(prefix + ".cost.csv")) if c["what"] == "fork")["ns"])
    return out


def level(prefix):
    NP, rng, S, recs = load(prefix)
    curve = [[t, len(sl), int((fr > 0).sum(1).max()), int(len(np.unique(fr[fr > 0])))] for t, sl, fr in recs if t >= 0]
    before = [(t, sl, fr) for t, sl, fr in recs if -1000000 < t < 0]
    t, sl, fr = before[0]
    p = fr > 0
    pres = np.nonzero(p[0])[0]
    gi = {int(q): k for k, q in enumerate(pres)}
    out = {"curve": curve, "n": len(pres),
           "ver": [int(len(np.unique(fr[:, q][p[:, q]]))) for q in pres],
           "kind": [kind_of(rng, int(q)) for q in pres], "labels": labels_for(rng, S, gi),
           "brain_addr": next(s[2] for s in S if s[1] == "brain"), "universes_at_collapse": len(sl)}
    cost = list(csv.DictReader(open(prefix + ".cost.csv")))
    out["fork_ms"] = [round(int(c["ns"]) / 1e6, 2) for c in cost if c["what"] == "fork"]
    out["collapse_ms"] = [round(int(c["ns"]) / 1e6, 2) for c in cost if c["what"] == "collapse"]
    W = [l.split() for l in open(prefix + ".writes.txt")][2:]
    out["writes_mean"] = round(sum(len(l) - 1 for l in W) / len(W), 1)
    return out


if __name__ == "__main__":
    json.dump({"diamond": small(sys.argv[1]), "map01": level(sys.argv[2])}, sys.stdout, separators=(",", ":"))
