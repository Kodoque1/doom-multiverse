#!/usr/bin/env python3
"""build_underneath.py trace.json paths.json - inline the data into viewer/underneath.html.

trace.json from export_trace.py (the small run's memory and per-tic writes),
paths.json from export_paths.py (the marines' paths, each world's own pages).
"""
import json
import os
import sys

here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "viewer")
tr = json.load(open(sys.argv[1]))["diamond"]
data = {"trace": {"n": tr["n"], "writes": tr["writes"], "labels": tr["labels"]},
        "paths": json.load(open(sys.argv[2]))}
src = open(os.path.join(here, "underneath.src.html")).read()
open(os.path.join(here, "underneath.html"), "w").write(src.replace("/*DATA*/null", json.dumps(data, separators=(",", ":"))))
