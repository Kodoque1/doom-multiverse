"""Rebuild the alternate explainer from the original's published measurements."""
import json
from pathlib import Path

viewer = Path(__file__).resolve().parents[1] / "viewer"
original = (viewer / "underneath.html").read_text()
payload = original.split("const DATA = ", 1)[1].split(";\n", 1)[0]
data = json.loads(payload)
small, level = (data["paths"][name] for name in ("small", "level"))
# Editorial checkpoints for this recording. Fail loudly on a different run.
def check(ok, claim):
    if not ok:
        raise ValueError(f"Revisit the caption for {claim} before publishing")

check([17, "fork", 0, 1] in small["events"] and [136, "merge", 2, 0] in small["events"], "fork and merge")
a, b = small["hash"]["0"], small["hash"]["2"]
check(all(a[t] and b[t] and (a[t] == b[t]) == (t >= 102) for t in range(18, 136)), "hash match")
check([small["own"][t][3] for t in (16, 102, 135, 136)] == [3908, 3970, 3970, 3939], "diamond frames")
check(small["own"][399][2] == [32, 32], "final private counts")
check(max(level["own"], key=lambda row: row[3])[0] == 3780, "sampled peak")
rows = {r[0]: r for r in level["own"]}
check(rows[3780][3:] == [6762, 4138] and len(rows[3780][1]) == 32, "peak comparison")
check([t for t, event, *_ in level["events"] if event == "collapse"] == [4000] * 31, "collapse")
check([(len(rows[t][1]), rows[t][3]) for t in (3990, 4025)] == [(32, 6750), (1, 4138)], "collapse samples")
template = (viewer / "afterimage.src.html").read_text()
check(template.count("/*DATA*/null") == 1, "data placeholder")
(viewer / "afterimage.html").write_text(template.replace("/*DATA*/null", payload))
