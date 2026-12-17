#!/usr/bin/env python3
"""cut_highlights.py - a short reel from a -mvrecord recording.

    cut_highlights.py RECORDING.mp4 DIRLOG RUN_PREFIX OUT.mp4 [SCREEN_SHOTS]

DIRLOG is the director's log (-mvdirlog), RUN_PREFIX the run's logs (-mvout).
The recording has one frame per tic. The reel keeps, in order:
  - the first three seconds, then the first fork (from two seconds before it)
  - the first time the automap opens on more than one world
  - the best screen shots (default 6): the runs where the watched marine has a
    screen in view, ranked by how big the screen gets, each cut around that
    frame (sprites drawn in front of a screen are not known to the count)
  - every collapse: the worlds side by side, the fold, the survivor's map
  - a watched marine leaving the level
"""
import csv
import os
import subprocess
import sys
import tempfile


def main():
    rec, dirlog, run, out = sys.argv[1:5]
    nshots = int(sys.argv[5]) if len(sys.argv) > 5 else 6
    rows = [list(map(int, l.split()))[:5] for l in open(dirlog)]      # tic watched screen map pixels [strips]
    events = list(csv.DictReader(open(run + ".events.csv")))
    last = rows[-1][0]
    segs = []

    first_fork = min(int(e["tic"]) for e in events if e["event"] == "fork")
    # open on the first fork: one world for two seconds, then the seam
    segs.append((max(0, first_fork - 70), first_fork + 126))
    maps = [r[0] for r in rows if r[3] and r[0] > first_fork]
    if maps:
        a = maps[0]
        b = a
        while b + 1 in set(maps) and b - a < 105:
            b += 1
        segs.append((a, b))

    # screen shots: contiguous runs on one timeline, cut around the peak
    shots, cur = [], None
    for t, w, sc, mp, px in rows:
        if sc and cur and cur["w"] == w and t - cur["b"] <= 2:
            cur["b"] = t
            if px > cur["px"]:
                cur["px"], cur["peak"] = px, t
            cur["sum"] += px
        elif sc:
            cur = {"a": t, "b": t, "w": w, "px": px, "peak": t, "sum": px}
            shots.append(cur)
    shots = [s for s in shots if s["b"] - s["a"] >= 35 and s["px"] >= 600]
    shots.sort(key=lambda s: -s["px"])
    picked = []
    for s in shots:
        a, b = max(s["a"] - 20, s["peak"] - 70), min(s["b"] + 10, s["peak"] + 50)
        if all(b < pa or a > pb for pa, pb in picked):
            picked.append((a, b))
        if len(picked) == nshots:
            break
    segs += picked

    # every collapse: the strips opening, the fold, what it inherited, its map
    for c in sorted({int(e["tic"]) for e in events if e["event"] == "collapse"}):
        segs.append((c - 80, min(last, c + 180)))
    watched = {t: w for t, w, sc, mp, px in rows}
    for e in events:
        t = int(e["tic"])
        if e["event"] == "exit" and watched.get(t) == int(e["slot"]):
            segs.append((t - 70, min(last, t + 10)))
            break

    merged = []
    for a, b in sorted(set(segs)):
        if merged and a <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(b, merged[-1][1]))
        else:
            merged.append((a, b))
    segs = merged
    with tempfile.TemporaryDirectory() as td:
        names = []
        for i, (a, b) in enumerate(segs):
            n = os.path.join(td, "seg%02d.mp4" % i)
            # a dip to black between segments: time passes (without it a cut
            # from one room to another reads as a teleport)
            fades = []
            if i > 0:
                fades.append("fade=t=in:st=0:d=0.2")
            if i < len(segs) - 1:
                fades.append("fade=t=out:st=%.3f:d=0.2" % ((b - a) / 35 - 0.2))
            subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-ss", "%.4f" % (a / 35), "-i", rec,
                            "-frames:v", str(b - a)] + (["-vf", ",".join(fades)] if fades else []) +
                           ["-c:v", "libx264", "-preset", "veryfast", "-crf", "20",
                            "-pix_fmt", "yuv420p", "-r", "35", n], check=True)
            names.append(n)
        lst = os.path.join(td, "list.txt")
        open(lst, "w").write("".join("file '%s'\n" % n for n in names))
        subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "concat", "-safe", "0", "-i", lst,
                        "-c", "copy", "-movflags", "+faststart", out], check=True)
    for a, b in segs:
        print("tics %5d-%5d  %.1f s" % (a, b, (b - a) / 35))
    print("%.1f seconds in all" % (sum(b - a for a, b in segs) / 35))


if __name__ == "__main__":
    main()
