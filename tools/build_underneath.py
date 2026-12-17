#!/usr/bin/env python3
"""build_underneath.py stage.json assets.json - inline the data into viewer/underneath.html (self-contained).

stage.json comes from export_stage.py, assets.json from doom_assets.py (Freedoom's IWAD).
"""
import os
import sys

here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "viewer")
src = open(os.path.join(here, "underneath.src.html")).read()
open(os.path.join(here, "underneath.html"), "w").write(src.replace("/*DATA*/null", open(sys.argv[1]).read().strip())
                                                     .replace("/*ASSETS*/null", open(sys.argv[2]).read().strip()))
