#!/usr/bin/env python3
"""build_session.py session.json OUT.html [assets.json] - one standalone page for a played session.

session.json comes from export_session.py. The page is viewer/session.src.html with
the session and Doom's font and faces put in it: it opens from disk, with no server.
The font and faces come from assets.json (doom_assets.py, from Freedoom's IWAD), or,
without it, from viewer/underneath.html, which already carries them.
"""
import json
import os
import sys

here = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "viewer")


def assets(path):
    if path:
        return open(path).read().strip()
    page = open(os.path.join(here, "underneath.html")).read()
    i = page.index("const ASSETS = ") + len("const ASSETS = ")
    a, _ = json.JSONDecoder().raw_decode(page, i)
    return json.dumps(a, separators=(",", ":"))


src = open(os.path.join(here, "session.src.html")).read()
data = open(sys.argv[1]).read().strip().replace("</", "<\\/")
page = src.replace("/*DATA*/null", data).replace("/*ASSETS*/null", assets(sys.argv[3] if len(sys.argv) > 3 else None))
open(sys.argv[2], "w").write(page)
