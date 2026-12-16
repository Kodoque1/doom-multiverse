#!/usr/bin/env python3
"""How a player moves, from its inputs: a Doom demo is nothing but the
player's ticcmds (forward, sideways, turn, buttons), 35 per second.

    demostats.py SOURCE...

SOURCE is a .lmp demo, WAD:LUMP (a demo inside a WAD, e.g.
freedoom2.wad:DEMO1), or a bot log written with MV_CMDLOG (one line per tic:
"tic forward side angleturn buttons").

Prints, per source and for all of them together, the numbers the bot's motor
is fitted to. "Wiggle" is the view turning one way, then the other, within a
quarter of a second - small back-and-forth corrections a viewer sees as
shaking.
"""
import struct
import sys

DEG = 360.0 / 65536          # angleturn units -> degrees
GAP = 8                      # tics: a reversal this soon is a wiggle


def read_lmp(d):
    ver = d[0]
    if ver >= 104:
        hdr = 13
        players = sum(1 for i in range(4) if d[9 + i])
    else:
        hdr = 7
        players = sum(1 for i in range(4) if d[3 + i])
    longtics = ver == 111
    step = 5 if longtics else 4
    p, cmds = hdr, []
    while p < len(d) and d[p] != 0x80:
        f, s = struct.unpack_from('<bb', d, p)
        if longtics:
            t = struct.unpack_from('<h', d, p + 2)[0]
            b = d[p + 4]
        else:
            t = struct.unpack_from('<b', d, p + 2)[0] * 256
            b = d[p + 3]
        cmds.append((f, s, t, b))
        p += step * players   # player 1 only
    return cmds


def read_wad(path, lump):
    w = open(path, 'rb').read()
    n, off = struct.unpack_from('<ii', w, 4)
    for i in range(n):
        o, sz, nm = struct.unpack_from('<ii8s', w, off + 16 * i)
        if nm.rstrip(b'\0').decode() == lump:
            return read_lmp(w[o:o + sz])
    raise SystemExit('no lump %s in %s' % (lump, path))


def read_log(path):
    """A bot log, its turns rounded the way a vanilla demo stores them (8 bits:
    1.41 degree steps), so it is measured exactly as the human demos are."""
    cmds = []
    for ln in open(path):
        v = ln.split()
        if len(v) >= 5:
            t = ((int(v[3]) + 128) >> 8) * 256
            cmds.append((int(v[1]), int(v[2]), t, int(v[4])))
    return cmds


def load(src):
    if ':' in src and not src.endswith('.lmp'):
        path, lump = src.rsplit(':', 1)
        return read_wad(path, lump)
    if src.endswith('.lmp'):
        return read_lmp(open(src, 'rb').read())
    return read_log(src)


def pct(v, q):
    if not v:
        return 0.0
    v = sorted(v)
    return v[min(len(v) - 1, int(q * len(v)))]


def stats(cmds):
    turn = [c[2] * DEG for c in cmds]
    fwd = [c[0] for c in cmds]
    side = [c[1] for c in cmds]
    n = len(cmds)
    sec = n / 35.0
    act = [abs(t) for t in turn if t]
    acc = [abs(turn[i] - turn[i - 1]) for i in range(1, n) if turn[i] or turn[i - 1]]

    # reversals: consecutive turning tics of opposite sign, with at most GAP
    # still tics between them
    wig = rev = 0
    last, lastt = 0, -999
    for i, t in enumerate(turn):
        if t == 0:
            continue
        sg = 1 if t > 0 else -1
        if last and sg != last:
            rev += 1
            if i - lastt <= GAP:
                wig += 1
        last, lastt = sg, i

    # sweeps: runs of turning the same way (still tics of up to 3 allowed)
    sweeps, cur, cl, sg0, still = [], 0.0, 0, 0, 0
    for t in turn + [0] * 4:
        if t == 0:
            still += 1
            if still > 3 and cl:
                sweeps.append((cl, abs(cur)))
                cur, cl, sg0 = 0.0, 0, 0
            continue
        sg = 1 if t > 0 else -1
        if sg0 and sg != sg0:
            sweeps.append((cl, abs(cur)))
            cur, cl = 0.0, 0
        sg0, still = sg, 0
        cur += t
        cl += 1
    # still spans: tics of not turning while moving
    holds, h = [], 0
    for i in range(n):
        if turn[i] == 0 and (fwd[i] or side[i]):
            h += 1
        else:
            if h:
                holds.append(h)
            h = 0

    sflip = sum(1 for i in range(1, n) if side[i] * side[i - 1] < 0)
    kb = sum(1 for c in cmds if c[2] in (320, -320, 768, -768, 1280, -1280, 512, -512)) if cmds else 0
    return {
        'seconds': sec,
        'turning %': 100.0 * len(act) / max(n, 1),
        'turn p50 deg/tic': pct(act, .5),
        'turn p90 deg/tic': pct(act, .9),
        'turn p99 deg/tic': pct(act, .99),
        'turn accel p50': pct(acc, .5),
        'turn accel p90': pct(acc, .9),
        'reversals /s': rev / max(sec, 1e-9),
        'WIGGLE /s': wig / max(sec, 1e-9),
        'sweep tics p50': pct([s[0] for s in sweeps], .5),
        'sweep deg p50': pct([s[1] for s in sweeps], .5),
        'sweep deg p90': pct([s[1] for s in sweeps], .9),
        'small sweeps <3deg %': 100.0 * sum(1 for s in sweeps if s[1] < 3) / max(len(sweeps), 1),
        'still view p50 tics': pct(holds, .5),
        'still view p90 tics': pct(holds, .9),
        'forward run %': 100.0 * sum(1 for f in fwd if abs(f) >= 0x28) / max(n, 1),
        'backward %': 100.0 * sum(1 for f in fwd if f < 0) / max(n, 1),
        'strafing %': 100.0 * sum(1 for s in side if s) / max(n, 1),
        'strafe flips /s': sflip / max(sec, 1e-9),
        'keyboard turns %': 100.0 * kb / max(len(act), 1),
    }


def main():
    srcs = sys.argv[1:]
    if not srcs:
        raise SystemExit(__doc__)
    allc, rows = [], []
    for s in srcs:
        c = load(s)
        allc += c
        rows.append((s.split('/')[-1][-18:], stats(c)))
    if len(srcs) > 1:
        rows.append(('ALL', stats(allc)))
    keys = list(rows[0][1])
    print('%-24s' % '' + ''.join('%19s' % r[0] for r in rows))
    for k in keys:
        print('%-24s' % k + ''.join('%19.2f' % r[1][k] for r in rows))


if __name__ == '__main__':
    main()
