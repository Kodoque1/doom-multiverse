import csv, struct, sys
import matplotlib; matplotlib.use("Agg")
import matplotlib.pyplot as plt
from collections import defaultdict
wad, csvp, out = sys.argv[1], sys.argv[2], sys.argv[3]
d = open(wad, "rb").read()
n, off = struct.unpack_from("<ii", d, 4)
lumps = [struct.unpack_from("<ii8s", d, off + 16 * i) for i in range(n)]
names = [l[2].rstrip(b"\0").decode() for l in lumps]
i = names.index("MAP01")
get = lambda nm: next(lumps[j] for j in range(i, i + 11) if names[j] == nm)
vp, vs, _ = get("VERTEXES"); lp, ls, _ = get("LINEDEFS")
V = [struct.unpack_from("<hh", d, vp + 4 * k) for k in range(vs // 4)]
L = [struct.unpack_from("<hhhhhhh", d, lp + 14 * k) for k in range(ls // 14)]
T = defaultdict(list)
for r in csv.DictReader(open(csvp)):
    T[int(r["child"])].append((int(r["x"]), int(r["y"]), int(r["health"])))
fig, ax = plt.subplots(figsize=(9, 9), dpi=110)
for a, b, *_ in L:
    ax.plot([V[a][0], V[b][0]], [V[a][1], V[b][1]], color="#b3b3b3", lw=0.6)
for c, pts in T.items():
    xs = [p[0] for p in pts]; ys = [p[1] for p in pts]
    ax.plot(xs, ys, color="#534AB7", lw=0.5, alpha=0.25)
    if pts[-1][2] <= 0:
        ax.plot(xs[-1], ys[-1], "o", color="#E24B4A", ms=3)
    else:
        ax.plot(xs[-1], ys[-1], "o", color="#534AB7", ms=1.5)
ax.plot(T[0][0][0], T[0][0][1], "o", color="black", ms=5)
ax.set_aspect("equal"); ax.axis("off")
ax.set_title("256 timelines forked at tic 105, one tic of different input each, 30 s later", fontsize=10)
fig.tight_layout(); fig.savefig(out)
