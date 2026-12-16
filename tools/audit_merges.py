#!/usr/bin/env python3
"""audit_merges.py - check that merging timelines changed nothing but the count.

Compares a run with merges against the same run with -mvnomerge. At every tic,
the set of distinct world states (full-state hash) must be the same in both: a
merge may only remove copies of a world, never a world.

    audit_merges.py RUN_WITH_MERGES RUN_WITHOUT
"""
import csv
import sys
from collections import defaultdict


def worlds(run):
    w, n = defaultdict(set), defaultdict(int)
    for r in csv.DictReader(open(run + ".pos.csv")):
        w[int(r["tic"])].add(r["state"])
        n[int(r["tic"])] += 1
    return w, n


a, an = worlds(sys.argv[1])
b, bn = worlds(sys.argv[2])
bad = [t for t in sorted(set(a) | set(b)) if a.get(t) != b.get(t)]
last = max(a)
print("tics compared: %d, tics where the sets of worlds differ: %d" % (len(set(a) | set(b)), len(bad)))
print("at the end: %d timelines with merges, %d without, %d distinct worlds in both"
      % (an[last], bn[last], len(b[last])))
sys.exit(1 if bad else 0)
