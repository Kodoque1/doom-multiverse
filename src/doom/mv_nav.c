//
// mv_nav.c - the bot for real maps: it explores, it doubts, and doubt forks it.
//
// NAVIGATION. The map's MVNAV lump (tools/navmesh.py) cuts the level into convex
// cells, numbered like the engine's subsectors, joined by portals. Whether a
// portal can be crossed is decided NOW, from the sectors' current floors and
// ceilings - a door it opened, a floor that lowered - with Doom's own limits: a
// step of at most 24 units, 56 units of headroom. Doors it can open itself count
// as open, at a cost. The route is a shortest path over the cells (Dijkstra with
// a heap), steered portal by portal.
//
// WHAT IT WANTS. To see the level: the nearest room it has not been in, or a
// switch it has not pressed - and, once there is nothing else, the exit. It
// calls lifts and waits for them, and walks through teleporters.
//
// DOUBT. When the two best rooms are about as near as each other but lie in
// different directions, the bot cannot decide. It stops and looks one way, then
// the other - and then the universe forks, one timeline per choice. So the tree's
// branch points are exactly the places where the bot hesitated.
//
// IT KNOWS IT DIVERGED. Each copy remembers which choice it took and that its
// other self took the other one: it leaves that room to its sibling (ceded), and
// only goes there once nothing else is left. Its memory - rooms seen, rooms ceded,
// its lineage - is part of its state, so two timelines merge only if the bots
// also remember the same things.
//

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <unistd.h>
#include <fcntl.h>

#include "doomdef.h"
#include "doomstat.h"
#include "d_player.h"
#include "p_local.h"
#include "p_mobj.h"
#include "r_main.h"
#include "r_state.h"
#include "w_wad.h"
#include "z_zone.h"
#include "i_system.h"
#include "m_argv.h"
#include "mv_nav.h"

#define DOUBT_TICS   40          // how long the bot hesitates before the fork: a slow look each way
#define STUCK_TICS   70          // x2: tics without getting closer before giving a room up

typedef struct { int sector, x, y, p0, np, width, crack; } cell_t;
typedef struct { int a, b, line, mx, my, cost, x1, y1, x2, y2; } port_t;

static cell_t *cells;
static port_t *ports;
static int    *adj;              // per cell: the portals touching it
static int     ncells, nports;
static fixed_t spawnfloor[NAV_MAXSEC], spawnceil[NAV_MAXSEC];   // debug only
static int     doorceil[NAV_MAXSEC];   // open ceiling of a door sector, or INT_MIN
static int     liftlow[NAV_MAXSEC], lifthigh[NAV_MAXSEC];   // a lift's floors, or INT_MIN

#define NAV_MAXSW 128
#define NAV_MAXTP 128
#define SW_BASE   10000           // a goal >= SW_BASE is a switch, not a room
static struct { int line, cell, special, tag, x, y; } sw[NAV_MAXSW];
static struct { int line, cell, dest, bx, by; } tp[NAV_MAXTP];
static int nsw, ntp;

// Screens on the walls (the MVSCREEN lump, from tools/screens.py): the bot glances
// at the ones it passes.
#define NAV_MAXSCR 16
static struct { fixed_t cx, cy; int line, cell; } scr[NAV_MAXSCR];
static int nscr;

// The bot's whole state: copied by every fork, hashed into the equivalence.
static struct
{
    uint8_t  visited[NAV_MAXSEC];
    uint8_t  ceded[NAV_MAXSEC];  // rooms its other self went to
    uint8_t  pressed[NAV_MAXSW]; // switches it has used
    uint8_t  sw_ceded[NAV_MAXSW];
    int      goal;               // sector it is heading for, SW_BASE + switch, -1 = choosing
    int      using;              // tics spent pressing the switch it is at
    int      wait_t;             // tics spent waiting for a lift
    int      fight_t;            // tics of the current fight that changed nothing
    int      fight_hp;           // the target's health when that count started
    int      fight_id;           // which monster that is (its spawn spot and kind)
    int      exit_tries;
    int      repress_t;          // when it last re-armed the repeatable switches
    fixed_t  lastx, lasty;       // where it was last tic
    int      blocked_t;          // tics it has tried to walk and not moved         // failed attempts at the exit switch
    int      calm_t;             // tics left ignoring monsters after a hopeless fight
    int      doubt;              // tics of hesitation left
    int      opt[NAV_MAXOPT], nopt;
    int      depth;              // how many times it has diverged
    uint32_t lineage;            // which way it went at each divergence
    int      best_d, best_t;      // closest it has got to its goal, and since when
    int      reached;            // set the tic it reaches its goal (a merge checkpoint)
    int      turnv;              // how fast its view is turning (eased)
    int      glance, glance_t;   // the screen it is looking at, and for how much longer
    int      glanced[NAV_MAXSCR];// when it last looked at each screen
    int      noway[8], noway_until[8];   // portals it found it cannot use (a lift that never came)
    int      noway_i;
    int      near_t;             // tics spent hovering on the point it walks to
    int      sweep_k, sweep_d;   // the view turn under way: tic k of d (0: holding still)
    int      sweep_a;            // ...and how far it set out to turn
    int      hold_t;             // tics the view has held still while slightly off
    int      item_t, item_calm;  // tics spent going for an item; tics to ignore items
    int      item_x, item_y;     // the item it is going for (items do not move)
    int      away[4], away_until[4];  // doorways+1 its other selves went through: theirs for now
    int      lift_off;           // stepping off a lift to walk back on over its trigger
    int      square;             // doorway+1 it steps out in front of; -(doorway+1): done
    int      square_t;           // tics spent stepping out
    fixed_t  gaze_x, gaze_y;     // where the view is actually headed (lags the wish)
    int      gaze_t;             // tics the wish has pointed elsewhere
} nb;

// What it means to do this tic: where to go, where to look. The motor turns
// that into Doom's inputs (Nav_Think, at the end).
static struct { int move, look, speed, cap; fixed_t mx, my, lx, ly; } want;

enum { SLOW = 0x10, WALK = 0x19, RUN = 0x32 };

// ---------------------------------------------------------------- loading

int Nav_Load(void)
{
    int lump = W_CheckNumForName("MVNAV"), len, i, pass;
    char *text;

    for (i = 0; i < numsectors && i < NAV_MAXSEC; i++)
    {
        spawnfloor[i] = sectors[i].floorheight;
        spawnceil[i] = sectors[i].ceilingheight;
    }

    if (lump < 0)
        return 0;
    len = W_LumpLength(lump);
    text = malloc(len + 1);
    memcpy(text, W_CacheLumpNum(lump, PU_STATIC), len);
    text[len] = 0;
    for (i = 0; i < NAV_MAXSEC; i++)
        doorceil[i] = liftlow[i] = lifthigh[i] = INT_MIN;
    nsw = ntp = 0;

    for (pass = 0; pass < 2; pass++)
    {
        char *p = text;
        int nc = 0, np = 0;

        while (*p)
        {
            char *e = strchr(p, '\n');
            int a, b, c, d, f, g, h;

            if (e)
                *e = 0;
            if (p[0] == 'C' && sscanf(p + 1, "%d %d %d %d", &a, &b, &c, &d) == 4)
            {
                if (pass)
                {
                    cells[a].sector = b;
                    cells[a].x = c;
                    cells[a].y = d;
                    cells[a].width = sscanf(p + 1, "%*d %*d %*d %*d %d", &f) == 1 ? f : 9999;
                }
                if (a + 1 > nc)
                    nc = a + 1;
            }
            else if (p[0] == 'P' && sscanf(p + 1, "%d %d %d %d %d %d %d", &a, &b, &c, &d, &f, &g, &h) == 7)
            {
                if (pass)
                {
                    port_t *q = &ports[np];
                    q->a = a; q->b = b; q->line = h;
                    q->mx = (c + f) / 2; q->my = (d + g) / 2;
                    q->x1 = c; q->y1 = d; q->x2 = f; q->y2 = g;
                }
                np++;
            }
            else if (p[0] == 'D' && sscanf(p + 1, "%d %d", &a, &b) == 2 && a >= 0 && a < NAV_MAXSEC)
                doorceil[a] = b;
            else if (p[0] == 'L' && sscanf(p + 1, "%d %d %d", &a, &b, &c) == 3 && a >= 0 && a < NAV_MAXSEC)
            {
                liftlow[a] = b;
                lifthigh[a] = c;
            }
            else if (pass && p[0] == 'S' && nsw < NAV_MAXSW
                     && sscanf(p + 1, "%d %d %d %d %d %d", &a, &b, &c, &d, &f, &g) == 6)
            {
                sw[nsw].line = a; sw[nsw].cell = b; sw[nsw].special = c;
                sw[nsw].tag = d; sw[nsw].x = f; sw[nsw].y = g;
                nsw++;
            }
            else if (pass && p[0] == 'T' && ntp < NAV_MAXTP
                     && sscanf(p + 1, "%d %d %d %d %d", &a, &b, &c, &d, &f) == 5)
            {
                tp[ntp].line = a; tp[ntp].cell = b; tp[ntp].dest = c;
                tp[ntp].bx = d; tp[ntp].by = f;
                ntp++;
            }
            if (e)
                *e = '\n';
            p = e ? e + 1 : p + strlen(p);
        }
        if (!pass)
        {
            ncells = nc;
            nports = np;
            cells = calloc(ncells, sizeof(*cells));
            ports = calloc(nports, sizeof(*ports));
            adj = calloc(2 * nports, sizeof(*adj));
        }
    }
    free(text);

    // adjacency lists, and each portal's length: centroid -> portal -> centroid
    for (i = 0; i < nports; i++)
    {
        port_t *q = &ports[i];
        cells[q->a].np++;
        cells[q->b].np++;
        q->cost = abs(cells[q->a].x - q->mx) + abs(cells[q->a].y - q->my)
                + abs(cells[q->b].x - q->mx) + abs(cells[q->b].y - q->my);
    }
    {
        int sum = 0, c;
        for (c = 0; c < ncells; c++)
        {
            cells[c].p0 = sum;
            sum += cells[c].np;
            cells[c].np = 0;
        }
        for (i = 0; i < nports; i++)
        {
            adj[cells[ports[i].a].p0 + cells[ports[i].a].np++] = i;
            adj[cells[ports[i].b].p0 + cells[ports[i].b].np++] = i;
        }
    }
    if (ncells != numsubsectors)
        I_Error("mv: MVNAV has %d cells, the map %d subsectors - rebuild it with tools/navmesh.py",
                ncells, numsubsectors);

    // Cracks: a cell narrower than a marine (32 units) whose floor is below all
    // its neighbours'. Nobody can stand at the bottom of one: a marine steps over
    // it at the height of its banks, so that is the height the planner uses.
    for (i = 0; i < ncells; i++)
    {
        int k, lo = INT_MAX, below = 1;
        fixed_t f = sectors[cells[i].sector].floorheight;

        cells[i].crack = INT_MIN;
        if (cells[i].width >= 32 || cells[i].np == 0)
            continue;
        for (k = 0; k < cells[i].np; k++)
        {
            port_t *q = &ports[adj[cells[i].p0 + k]];
            int o = q->a == i ? q->b : q->a;
            fixed_t of = sectors[cells[o].sector].floorheight;
            if (of <= f + 24 * FRACUNIT)
                below = 0;
            if (of < lo)
                lo = of;
        }
        if (below)
            cells[i].crack = lo;
    }

    // screens: centre of each, and the cell in front of it
    {
        int sl = M_CheckParm("-mvnoscreens") ? -1 : W_CheckNumForName("MVSCREEN");
        nscr = 0;
        if (sl >= 0)
        {
            int slen = W_LumpLength(sl);
            char *t = Z_Malloc(slen + 1, PU_STATIC, NULL), *q;
            memcpy(t, W_CacheLumpNum(sl, PU_STATIC), slen);
            t[slen] = 0;
            for (q = t; q && *q && nscr < NAV_MAXSCR; q = strchr(q, '\n') ? strchr(q, '\n') + 1 : NULL)
            {
                int ln, sd, u0, u1, z0, z1;
                if (sscanf(q, "screen %d %d %d %d %d %d", &ln, &sd, &u0, &u1, &z0, &z1) == 6 && ln >= 0 && ln < numlines)
                {
                    line_t *l = &lines[ln];
                    fixed_t len = P_AproxDistance(l->dx, l->dy), u = (u0 + u1) / 2 * FRACUNIT;
                    fixed_t ux = FixedDiv(l->dx, len), uy = FixedDiv(l->dy, len);
                    scr[nscr].line = ln;
                    scr[nscr].cx = l->v1->x + FixedMul(ux, u);
                    scr[nscr].cy = l->v1->y + FixedMul(uy, u);
                    // the front of a line is on its right, looking from v1 to v2
                    scr[nscr].cell = (int) (R_PointInSubsector(scr[nscr].cx + FixedMul(uy, 32 * FRACUNIT),
                                                               scr[nscr].cy - FixedMul(ux, 32 * FRACUNIT)) - subsectors);
                    nscr++;
                }
            }
            Z_Free(t);
        }
    }

    memset(&nb, 0, sizeof(nb));
    nb.goal = -1;
    nb.glance = -1;
    for (i = 0; i < NAV_MAXSCR; i++)
        nb.glanced[i] = -100000;
    return 1;
}

// ---------------------------------------------------------------- passability

// The cell it stands in. Usually the one under its centre - but a marine is 32
// units wide, and a crack narrower than that (an 8-unit gap 384 units deep, on
// this level) is under its centre while it stands on the rim. Then it is in the
// neighbouring cell whose floor it is actually standing on: otherwise it would
// believe itself at the bottom of the crack, with no way out.
static int cur_cell(mobj_t *mo)
{
    int c = (int)(R_PointInSubsector(mo->x, mo->y) - subsectors), i, best = c;
    fixed_t bd = INT_MAX;

    if (abs(sectors[cells[c].sector].floorheight - mo->floorz) <= 24 * FRACUNIT)
        return c;
    for (i = 0; i < nports; i++)
    {
        int o = ports[i].a == c ? ports[i].b : ports[i].b == c ? ports[i].a : -1;
        fixed_t d;
        if (o < 0 || abs(sectors[cells[o].sector].floorheight - mo->floorz) > 24 * FRACUNIT)
            continue;
        d = P_AproxDistance(ports[i].mx * FRACUNIT - mo->x, ports[i].my * FRACUNIT - mo->y);
        if (d < bd)
        {
            bd = d;
            best = o;
        }
    }
    return best;
}

static fixed_t ceil_of(int s)
{
    fixed_t c = sectors[s].ceilingheight;
    if (doorceil[s] != INT_MIN && c < doorceil[s] * FRACUNIT)
        c = doorceil[s] * FRACUNIT;     // a door it can open counts as open
    return c;
}

static int closed_door(int s)
{
    return doorceil[s] != INT_MIN && sectors[s].ceilingheight - sectors[s].floorheight < 56 * FRACUNIT;
}

static int is_teleport_line(int line)
{
    int i;
    for (i = 0; i < ntp; i++)
        if (tp[i].line == line)
            return 1;
    return 0;
}

static fixed_t clampf(fixed_t v, fixed_t lo, fixed_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

// May the marine go from cell a into cell b, through portal q? With `plan` set,
// a lift counts as being wherever it can be - at the level of the floor you step
// from, or of the floor you step onto - because the bot knows how to call it.
// Without it, only what is true this tic.
static int passable_ex(int a, int b, port_t *q, int plan)
{
    int sa = cells[a].sector, sb = cells[b].sector;
    fixed_t fa, fb, top;

    if (q->line < 0)
        return 1;
    if (lines[q->line].flags & ML_BLOCKING)
        return 0;
    {
        int i, qi = (int) (q - ports);
        for (i = 0; i < 8; i++)
            if (nb.noway[i] == qi + 1 && leveltime < nb.noway_until[i])
                return 0;
    }
    // walking forward through a teleporter line takes you somewhere else entirely:
    // that is a teleport edge of its own, not this portal
    if (is_teleport_line(q->line) && lines[q->line].frontsector == &sectors[sa]
        && lines[q->line].backsector == &sectors[sb])
        return 0;
    fa = sectors[sa].floorheight;
    fb = sectors[sb].floorheight;
    if (cells[a].crack != INT_MIN && fa < cells[a].crack)
        fa = cells[a].crack;
    if (cells[b].crack != INT_MIN && fb < cells[b].crack)
        fb = cells[b].crack;
    if (plan && sb < NAV_MAXSEC && liftlow[sb] != INT_MIN)
        fb = clampf(fa, liftlow[sb] * FRACUNIT, lifthigh[sb] * FRACUNIT);
    if (plan && sa < NAV_MAXSEC && liftlow[sa] != INT_MIN)
        fa = clampf(fb, liftlow[sa] * FRACUNIT, lifthigh[sa] * FRACUNIT);
    top = ceil_of(sa) < ceil_of(sb) ? ceil_of(sa) : ceil_of(sb);
    return fb - fa <= 24 * FRACUNIT && top - (fa > fb ? fa : fb) >= 56 * FRACUNIT;
}

static int passable(int a, int b, port_t *q)
{
    return passable_ex(a, b, q, 1);
}

// ---------------------------------------------------------------- shortest paths

static int *dist, *prevc, *prevp, *heap, *hpos;

static void heap_push(int *n, int c)
{
    int i = (*n)++;
    while (i > 0 && dist[heap[(i - 1) / 2]] > dist[c])
    {
        heap[i] = heap[(i - 1) / 2];
        hpos[heap[i]] = i;
        i = (i - 1) / 2;
    }
    heap[i] = c;
    hpos[c] = i;
}

static int heap_pop(int *n)
{
    int top = heap[0], last = heap[--(*n)], i = 0;

    while (2 * i + 1 < *n)
    {
        int k = 2 * i + 1;
        if (k + 1 < *n && dist[heap[k + 1]] < dist[heap[k]])
            k++;
        if (dist[last] <= dist[heap[k]])
            break;
        heap[i] = heap[k];
        hpos[heap[i]] = i;
        i = k;
    }
    heap[i] = last;
    hpos[last] = i;
    return top;
}

static void heap_up(int c)
{
    int i = hpos[c];
    while (i > 0 && dist[heap[(i - 1) / 2]] > dist[c])
    {
        heap[i] = heap[(i - 1) / 2];
        hpos[heap[i]] = i;
        i = (i - 1) / 2;
    }
    heap[i] = c;
    hpos[c] = i;
}

static void dijkstra(int from)
{
    int n = 0, c, i;

    if (!dist)
    {
        dist = malloc(ncells * sizeof(int));
        prevc = malloc(ncells * sizeof(int));
        prevp = malloc(ncells * sizeof(int));
        heap = malloc(ncells * sizeof(int));
        hpos = malloc(ncells * sizeof(int));
    }
    for (c = 0; c < ncells; c++)
    {
        dist[c] = INT_MAX;
        prevc[c] = prevp[c] = -1;
        hpos[c] = -1;
    }
    dist[from] = 0;
    heap_push(&n, from);
    while (n)
    {
        c = heap_pop(&n);
        hpos[c] = -2;
        for (i = 0; i < cells[c].np; i++)
        {
            int pi = adj[cells[c].p0 + i];
            port_t *q = &ports[pi];
            int b = q->a == c ? q->b : q->a, d;

            if (hpos[b] == -2 || !passable(c, b, q))
                continue;
            d = dist[c] + q->cost + (closed_door(cells[b].sector) ? 128 : 0);
            if (d < dist[b])
            {
                dist[b] = d;
                prevc[b] = c;
                prevp[b] = pi;
                if (hpos[b] == -1)
                    heap_push(&n, b);
                else
                    heap_up(b);
            }
        }
        for (i = 0; i < ntp; i++)           // teleporters leaving this cell
        {
            int b = tp[i].dest, d;
            if (tp[i].cell != c || b < 0 || hpos[b] == -2)
                continue;
            d = dist[c] + abs(cells[c].x - tp[i].bx) + abs(cells[c].y - tp[i].by) + 64;
            if (d < dist[b])
            {
                dist[b] = d;
                prevc[b] = c;
                prevp[b] = -(i + 2);
                if (hpos[b] == -1)
                    heap_push(&n, b);
                else
                    heap_up(b);
            }
        }
    }
}

// the first two portals on the way from the Dijkstra source to cell g
static void first_steps(int g, int *p1, int *p2)
{
    int c = g, last = -1, before = -1;

    *p1 = *p2 = -1;
    last = before = -1;
    if (prevc[c] < 0)
        return;
    while (prevc[c] >= 0)
    {
        before = last;
        last = prevp[c];
        c = prevc[c];
    }
    *p1 = last;
    *p2 = before;
}

// where a route step points the marine at: a portal's middle, or the far side of
// a teleporter line
static void step_point(int p, fixed_t *x, fixed_t *y)
{
    if (p >= 0)
    {
        *x = ports[p].mx * FRACUNIT;
        *y = ports[p].my * FRACUNIT;
    }
    else
    {
        *x = tp[-p - 2].bx * FRACUNIT;
        *y = tp[-p - 2].by * FRACUNIT;
    }
}

// nearest reachable cell of each sector, for the sectors it may want
static int best_cell_of(int s)
{
    int c, best = -1;
    for (c = 0; c < ncells; c++)
        if (cells[c].sector == s && dist[c] != INT_MAX && (best < 0 || dist[c] < dist[best]))
            best = c;
    return best;
}

// ---------------------------------------------------------------- steering

// Look at (x, y). Returns nothing to turn by: the motor turns, eased. *deg is
// how far off it is looking now.
static short turn_to(mobj_t *mo, fixed_t x, fixed_t y, int *deg)
{
    angle_t a = R_PointToAngle2(mo->x, mo->y, x, y);
    int32_t delta = (int32_t)(a - mo->angle);

    *deg = abs((int)((int64_t) delta * 180 / 0x80000000LL));
    want.look = 1;
    want.lx = x;
    want.ly = y;
    return 0;
}

static void move_to(fixed_t x, fixed_t y, int speed)
{
    want.move = 1;
    want.mx = x;
    want.my = y;
    want.speed = speed;
}

static int64_t isqrt64(int64_t v)
{
    int64_t r = 0, b = (int64_t) 1 << 62;
    while (b > v) b >>= 2;
    while (b)
    {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; }
        else r >>= 1;
        b >>= 2;
    }
    return r;
}

// distance from point p to the segment a-b, map units
static int64_t pt_seg(int64_t px, int64_t py, int64_t ax, int64_t ay, int64_t bx, int64_t by)
{
    int64_t dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy, t, ex, ey;

    px -= ax; py -= ay;
    t = l2 ? px * dx + py * dy : 0;
    if (t < 0) t = 0;
    if (t > l2) t = l2;
    ex = l2 ? px - dx * t / l2 : px;
    ey = l2 ? py - dy * t / l2 : py;
    return isqrt64(ex * ex + ey * ey);
}

// does the segment (ax,ay)-(bx,by) cross the portal, keeping a marine's width
// (16 units) clear of its ends?
static int crosses(fixed_t ax, fixed_t ay, fixed_t bx, fixed_t by, port_t *q)
{
    int64_t px = q->x1, py = q->y1, qx = q->x2, qy = q->y2, len;
    int64_t dx = qx - px, dy = qy - py, d1, d2, e1, e2;
    int64_t Ax = ax >> FRACBITS, Ay = ay >> FRACBITS, Bx = bx >> FRACBITS, By = by >> FRACBITS;

    len = isqrt64(dx * dx + dy * dy);
    if (len <= 32)
        return 0;
    // shrink the portal by 16 units at each end
    px += dx * 16 / len; py += dy * 16 / len;
    qx -= dx * 16 / len; qy -= dy * 16 / len;
    dx = qx - px; dy = qy - py;
    d1 = dx * (Ay - py) - dy * (Ax - px);
    d2 = dx * (By - py) - dy * (Bx - px);
    e1 = (Bx - Ax) * (py - Ay) - (By - Ay) * (px - Ax);
    e2 = (Bx - Ax) * (qy - Ay) - (By - Ay) * (qx - Ax);
    if (!(((d1 <= 0 && d2 >= 0) || (d1 >= 0 && d2 <= 0)) && ((e1 <= 0 && e2 >= 0) || (e1 >= 0 && e2 <= 0))))
        return 0;
    // ...and a body 32 wide passes: the line keeps 16 units from both ends of
    // the doorway (grazing along it, a line would clip the wall's corner)
    return pt_seg(q->x1, q->y1, Ax, Ay, Bx, By) >= 16 && pt_seg(q->x2, q->y2, Ax, Ay, Bx, By) >= 16;
}

// distance in map units from the marine to a portal's segment
static int seg_dist(mobj_t *mo, port_t *q)
{
    int64_t ax = q->x1, ay = q->y1, dx = q->x2 - ax, dy = q->y2 - ay;
    int64_t px = (mo->x >> FRACBITS) - ax, py = (mo->y >> FRACBITS) - ay;
    int64_t l2 = dx * dx + dy * dy, t = l2 ? px * dx + py * dy : 0, ex, ey;

    if (t < 0) t = 0;
    if (t > l2) t = l2;
    ex = l2 ? px - dx * t / l2 : px;
    ey = l2 ? py - dy * t / l2 : py;
    return (int) isqrt64(ex * ex + ey * ey);
}

// The carrot: the farthest point along the route it can walk to in a straight
// line - through every portal on the way, not just towards the next one - so it
// cuts corners where the rooms allow, and its aim slides instead of jumping.
static fixed_t ahead_x, ahead_y;     // the route's next leg after the carrot: where to look

static void carrot(mobj_t *mo, int g, fixed_t *x, fixed_t *y)
{
    int route[24], n = 0, c = g, k, j, best = 0;

    while (prevc[c] >= 0)
    {
        if (n == 24)
        {
            memmove(route, route + 1, sizeof(int) * 23);
            n = 23;
        }
        route[n++] = prevp[c];       // goal to here
        c = prevc[c];
    }
    // route[n-1] is the first step
    step_point(route[n - 1], x, y);
    // Beside the doorway rather than in front of it - sliding along the
    // doorway's own line, where the wall at its end is in the way: first step
    // out to a point in front of it, on this side, and come at it square.
    if (abs(nb.square) - 1 != route[n - 1])
        nb.square = 0;                  // another doorway now
    if (route[n - 1] >= 0 && nb.square >= 0)
    {
        port_t *q = &ports[route[n - 1]];
        int64_t dx = q->x2 - q->x1, dy = q->y2 - q->y1, len = isqrt64(dx * dx + dy * dy);
        int64_t mx = (mo->x >> FRACBITS) - q->x1, my = (mo->y >> FRACBITS) - q->y1;
        int64_t cx = cells[c].x - q->x1, cy = cells[c].y - q->y1;
        if (len > 32)
        {
            int64_t off = (dx * my - dy * mx) / len;        // signed distance from its line
            int64_t along = (dx * mx + dy * my) / len;      // where it is along it
            int64_t side = dx * cy - dy * cx >= 0 ? 1 : -1; // this cell's side
            if (nb.square || (llabs(off) < 24 && (along < 16 || along > len - 16)))
            {
                // committed until it is there
                *x = (q->mx - (fixed_t) (dy * 32 * side / len)) * FRACUNIT;
                *y = (q->my + (fixed_t) (dx * 32 * side / len)) * FRACUNIT;
                if (!nb.square)
                    nb.square_t = 0;
                nb.square = route[n - 1] + 1;
                if (P_AproxDistance(*x - mo->x, *y - mo->y) > 20 * FRACUNIT && ++nb.square_t < 35)
                {
                    step_point(route[n - 1], &ahead_x, &ahead_y);
                    return;
                }
                nb.square = -nb.square;     // in front of it: now through
                step_point(route[n - 1], x, y);
            }
        }
    }
    for (k = 1; k < 8 && k < n; k++)
    {
        fixed_t tx, ty;
        int p = route[n - 1 - k], ok = 1;
        if (p < 0 || route[n - k] < 0)
            break;                   // a teleporter: no straight line through it
        step_point(p, &tx, &ty);
        // a doorway it is standing in counts as crossed - skimming along its
        // edge, a unit of rounding would otherwise flip its aim back and forth
        for (j = 0; j < k && ok; j++)
        {
            port_t *z = &ports[route[n - 1 - j]];
            int64_t Ax = mo->x >> FRACBITS, Ay = mo->y >> FRACBITS, Bx = tx >> FRACBITS, By = ty >> FRACBITS;
            ok = crosses(mo->x, mo->y, tx, ty, z)
                 || (seg_dist(mo, z) < 20 && pt_seg(z->x1, z->y1, Ax, Ay, Bx, By) >= 16
                     && pt_seg(z->x2, z->y2, Ax, Ay, Bx, By) >= 16);
        }
        if (!ok)
            break;
        best = k;
        *x = tx;
        *y = ty;
    }
    // standing right at the first step and nothing further in a straight line
    // (a teleporter next, say): aim at the step after it, so it crosses
    if (best == 0 && n >= 2 && P_AproxDistance(*x - mo->x, *y - mo->y) < 48 * FRACUNIT)
        step_point(route[n - 2], x, y);
    // the leg after the carrot: round a corner, a player is already looking
    // down it
    ahead_x = *x;
    ahead_y = *y;
    if (n - 2 - best >= 0 && route[n - 2 - best] >= 0)
        step_point(route[n - 2 - best], &ahead_x, &ahead_y);
}

// A screen worth a look: in front of it, ahead of the marine, near, reachable,
// and not looked at in the last ten seconds.
static int screen_ahead(mobj_t *mo, fixed_t gx, fixed_t gy)
{
    int i;
    angle_t go = R_PointToAngle2(mo->x, mo->y, gx, gy);

    for (i = 0; i < nscr; i++)
    {
        fixed_t d = P_AproxDistance(scr[i].cx - mo->x, scr[i].cy - mo->y);
        int32_t off = (int32_t) (R_PointToAngle2(mo->x, mo->y, scr[i].cx, scr[i].cy) - go);
        if (leveltime - nb.glanced[i] < 350 || d > 352 * FRACUNIT || d < 96 * FRACUNIT)
            continue;
        if (P_PointOnLineSide(mo->x, mo->y, &lines[scr[i].line]) != 0)
            continue;
        if (abs((int) ((int64_t) off * 180 / 0x80000000LL)) > 75)
            continue;
        if (scr[i].cell < 0 || dist[scr[i].cell] == INT_MAX
            || dist[scr[i].cell] > (d >> FRACBITS) * 13 / 10 + 64)
            continue;                // walls in between
        return i;
    }
    return -1;
}

// ---------------------------------------------------------------- choosing
//
// What it may want: rooms it has not been in, and switches it has not used - a
// player presses the switches they find. The exit switch only once nothing else
// is left. A goal is a sector number, or SW_BASE + a switch index.

static int goal_cell(int goal)
{
    return goal >= SW_BASE ? sw[goal - SW_BASE].cell : best_cell_of(goal);
}

static int goal_done(int goal)
{
    return goal >= SW_BASE ? nb.pressed[goal - SW_BASE] : nb.visited[goal];
}

static int is_exit(int i)
{
    return sw[i].special == 11 || sw[i].special == 51;
}

// Switches that can be used again (Doom's "SR" types): a door it opens closes
// again a few seconds later.
static int is_repeatable(int i)
{
    switch (sw[i].special)
    {
        case 42: case 43: case 45: case 60: case 61: case 62: case 63: case 64:
        case 65: case 66: case 67: case 68: case 69: case 70: case 99: case 114:
        case 115: case 116: case 123: case 132: case 134: case 136: case 138: case 139:
            return 1;
    }
    return 0;
}

static int is_lift_switch(int i)
{
    int t = sw[i].tag, s;
    for (s = 0; s < numsectors && s < NAV_MAXSEC; s++)
        if (liftlow[s] != INT_MIN && sectors[s].tag == t)
            return 1;
    return 0;
}

// Does the way to this cell go through a doorway one of its other selves took
// at the fork? That side of the junction is theirs to explore for a while.
static int theirs(int cell)
{
    int c = cell, i, any = 0;

    for (i = 0; i < 4; i++)
        any |= nb.away[i] && leveltime < nb.away_until[i];
    if (!any)
        return 0;
    while (prevc[c] >= 0)
    {
        for (i = 0; i < 4; i++)
            if (nb.away[i] == prevp[c] + 1 && leveltime < nb.away_until[i])
                return 1;
        c = prevc[c];
    }
    return 0;
}

// Turning round is not free: a player keeps going roughly the way they face.
// A goal whose way leaves behind it costs up to 256 units more.
static int turn_cost(int cell)
{
    mobj_t *mo = players[0].mo;
    int c = cell, p = -1, deg;
    fixed_t x, y;

    while (prevc[c] >= 0)
    {
        p = prevp[c];
        c = prevc[c];
    }
    if (p == -1)
        return 0;
    step_point(p, &x, &y);
    deg = abs((int) ((int64_t) (int32_t) (R_PointToAngle2(mo->x, mo->y, x, y) - mo->angle) * 180 / 0x80000000LL));
    return deg * 256 / 180;
}

// Rank the goals; fill opt[] with the best and, if it is in doubt, the
// runner-up. Returns how many options it is torn between (0: nothing left).
static int choose(void)
{
    int s, b1 = -1, b2 = -1, d1 = INT_MAX, d2 = INT_MAX, pass;

#define CONSIDER(goal, cell)                                                        \
    do {                                                                            \
        int d_ = (cell) >= 0 ? dist[cell] : INT_MAX;                                \
        if (d_ == INT_MAX) break;                                                   \
        d_ += turn_cost(cell);                                                      \
        if (d_ < d1) { d2 = d1; b2 = b1; d1 = d_; b1 = (goal); }                    \
        else if (d_ < d2) { d2 = d_; b2 = (goal); }                                 \
    } while (0)

    for (pass = 0; pass < 3 && b1 < 0; pass++)
    {
        // pass 0: its own rooms and switches; 1: also the ones it left to its
        // other self; 2: the exit
        for (s = 0; s < numsectors && s < NAV_MAXSEC && pass < 2; s++)
            if (!nb.visited[s] && (pass || (!nb.ceded[s] && !theirs(best_cell_of(s)))))
                CONSIDER(s, best_cell_of(s));
        for (s = 0; s < nsw; s++)
            if (!nb.pressed[s] && !is_lift_switch(s) && (pass == 2) == is_exit(s)
                && (pass || (!nb.sw_ceded[s] && (sw[s].cell < 0 || !theirs(sw[s].cell)))))
                CONSIDER(SW_BASE + s, sw[s].cell);
    }
#undef CONSIDER
    if (b1 < 0)
        return 0;
    nb.opt[0] = b1;
    nb.nopt = 1;
    // doubt: the runner-up is nearly as near, and the way there leaves from here
    // in another direction
    // (by plain distance: which way it happens to face picks the favourite,
    // but does not settle a doubt)
    if (b2 >= 0 && dist[goal_cell(b2)] <= dist[goal_cell(b1)] * 2 + 256)
    {
        int p1a, p1b, p2a, p2b;
        first_steps(goal_cell(b1), &p1a, &p1b);
        first_steps(goal_cell(b2), &p2a, &p2b);
        if (p1a != p2a)
        {
            nb.opt[1] = b2;
            nb.nopt = 2;
        }
    }
    return nb.nopt;
}

static int navdebug = -1;
#define NAVLOG(...) do { if (navdebug < 0) navdebug = getenv("MV_NAVDEBUG") != NULL;              \
                         if (navdebug) { char b_[256]; int n_ = snprintf(b_, 64, "[%d] ", (int) getpid()); \
                             n_ += snprintf(b_ + n_, sizeof(b_) - n_, __VA_ARGS__);             \
                             if (write(2, b_, n_ < (int) sizeof(b_) ? n_ : (int) sizeof(b_) - 1) < 0) {} } } while (0)

void Nav_Take(int option, int k)
{
    int i;

    if (option >= nb.nopt)
        option = 0;
    nb.goal = nb.opt[option];
    NAVLOG("tic %d goal %d (option %d of %d)\n", leveltime, nb.goal, option, k);
    if (k > 1)
    {
        int mine1, mine2;

        first_steps(goal_cell(nb.opt[option]), &mine1, &mine2);
        for (i = 0; i < nb.nopt; i++)
            if (i != option)
            {
                int q1, q2, j;
                // that one is my other self's - and so, for half a minute, is
                // the doorway its way leaves by
                if (nb.opt[i] >= SW_BASE)
                    nb.sw_ceded[nb.opt[i] - SW_BASE] = 1;
                else
                    nb.ceded[nb.opt[i]] = 1;
                first_steps(goal_cell(nb.opt[i]), &q1, &q2);
                if (q1 >= 0 && q1 != mine1)
                {
                    for (j = 0; j < 3 && nb.away[j] && leveltime < nb.away_until[j]; j++)
                        ;
                    nb.away[j] = q1 + 1;
                    nb.away_until[j] = leveltime + 1050;
                }
            }
        if (nb.depth < 32)
            nb.lineage |= (uint32_t) option << nb.depth;
        nb.depth++;
    }
    nb.doubt = 0;
    nb.nopt = 0;
    nb.best_d = INT_MAX;
    nb.best_t = 0;
    nb.using = 0;
    nb.wait_t = 0;
}

static void give_up(void)
{
    NAVLOG("tic %d GIVE UP goal %d at %d,%d\n", leveltime, nb.goal,
           players[0].mo->x >> FRACBITS, players[0].mo->y >> FRACBITS);
    if (nb.goal >= SW_BASE && is_exit(nb.goal - SW_BASE))
        nb.exit_tries++;            // the exit is never given up: try again, from elsewhere
    else if (nb.goal >= SW_BASE)
        nb.pressed[nb.goal - SW_BASE] = 1;
    else if (nb.goal >= 0)
        nb.visited[nb.goal] = 1;
    nb.goal = -1;
}

// Can it see the floor of cell c from where it stands? Doom's own sight
// check, from its eyes to a marine-sized stand-in there: closed doors and
// walls block it.
static int in_sight(mobj_t *mo, int c)
{
    static mobj_t there;

    memset(&there, 0, sizeof(there));
    there.x = cells[c].x * FRACUNIT;
    there.y = cells[c].y * FRACUNIT;
    there.subsector = R_PointInSubsector(there.x, there.y);
    there.z = there.subsector->sector->floorheight;
    there.height = 56 * FRACUNIT;
    return P_CheckSight(mo, &there);
}

// Something worth picking up, in view and a few steps away: what a player
// grabs on the way - ammo, health while hurt, armour, weapons, keys.
static int useful(player_t *pl, mobj_t *m)
{
    switch (m->type)
    {
        case MT_MISC10: case MT_MISC11:                 // stimpack, medikit
            return pl->health < 100;
        case MT_MISC0: return pl->armorpoints < 100;    // green armour
        case MT_MISC1: return pl->armorpoints < 200;    // blue armour
        case MT_CLIP: case MT_MISC17:
            return pl->ammo[am_clip] < pl->maxammo[am_clip];
        case MT_MISC22: case MT_MISC23:
            return pl->ammo[am_shell] < pl->maxammo[am_shell];
        case MT_MISC18: case MT_MISC19:
            return pl->ammo[am_misl] < pl->maxammo[am_misl];
        case MT_MISC20: case MT_MISC21:
            return pl->ammo[am_cell] < pl->maxammo[am_cell];
        case MT_SHOTGUN:  return !pl->weaponowned[wp_shotgun] || pl->ammo[am_shell] < pl->maxammo[am_shell];
        case MT_SUPERSHOTGUN: return !pl->weaponowned[wp_supershotgun] || pl->ammo[am_shell] < pl->maxammo[am_shell];
        case MT_CHAINGUN: return !pl->weaponowned[wp_chaingun] || pl->ammo[am_clip] < pl->maxammo[am_clip];
        case MT_MISC27:   return !pl->weaponowned[wp_missile] || pl->ammo[am_misl] < pl->maxammo[am_misl];
        case MT_MISC28:   return !pl->weaponowned[wp_plasma] || pl->ammo[am_cell] < pl->maxammo[am_cell];
        case MT_MISC25:   return !pl->weaponowned[wp_bfg] || pl->ammo[am_cell] < pl->maxammo[am_cell];
        case MT_MISC26:   return !pl->weaponowned[wp_chainsaw];
        default:
            return 1;                                   // bonuses, spheres, keys, backpacks
    }
}

static mobj_t *item_in_view(mobj_t *mo)
{
    thinker_t *th;
    mobj_t *best = NULL;
    fixed_t bd = 320 * FRACUNIT;

    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        mobj_t *m;
        fixed_t d;
        int c;

        if (th->function.acp1 != (actionf_p1) P_MobjThinker)
            continue;
        m = (mobj_t *) th;
        if (!(m->flags & MF_SPECIAL) || !useful(&players[0], m))
            continue;
        d = P_AproxDistance(m->x - mo->x, m->y - mo->y);
        // the one it set out for wins against anything not much nearer
        if ((m->x >> FRACBITS) == nb.item_x && (m->y >> FRACBITS) == nb.item_y)
            d = d * 2 / 3;
        if (d >= bd)
            continue;
        c = (int) (R_PointInSubsector(m->x, m->y) - subsectors);
        if (dist[c] == INT_MAX || dist[c] > (d >> FRACBITS) * 13 / 10 + 64 || !P_CheckSight(mo, m))
            continue;
        bd = d;
        best = m;
    }
    return best;
}

// a line at the lift's edge that lowers it when walked over (W1/WR lifts),
// the nearest one
static int walk_trigger(int lift, mobj_t *mo)
{
    int i, best = -1;
    fixed_t bd = 384 * FRACUNIT;

    for (i = 0; i < numlines; i++)
    {
        line_t *ln = &lines[i];
        fixed_t d;
        if (ln->special != 10 && ln->special != 88 && ln->special != 120 && ln->special != 121)
            continue;
        if (ln->tag != sectors[lift].tag || !ln->backsector
            || (ln->frontsector != &sectors[lift] && ln->backsector != &sectors[lift]))
            continue;
        d = P_AproxDistance(ln->v1->x + ln->dx / 2 - mo->x, ln->v1->y + ln->dy / 2 - mo->y);
        if (d < bd)
        {
            bd = d;
            best = i;
        }
    }
    return best;
}

static mobj_t *item_at(int x, int y)
{
    thinker_t *th;

    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        mobj_t *m = (mobj_t *) th;
        if (th->function.acp1 == (actionf_p1) P_MobjThinker && (m->flags & MF_SPECIAL)
            && (m->x >> FRACBITS) == x && (m->y >> FRACBITS) == y && useful(&players[0], m))
            return m;
    }
    return NULL;
}

// ---------------------------------------------------------------- one tic

// what it was doing this tic, for the input log (MV_CMDLOG)
static int mode;
enum { M_NONE, M_FIGHT, M_DOUBT, M_SWITCH, M_LIFT, M_DOOR, M_TELE, M_GLANCE, M_WALK, M_ITEM };

static int think_inner(ticcmd_t *cmd, mobj_t *target, int *k)
{
    mobj_t *mo = players[0].mo;
    int here, deg, p1, p2, g;

    memset(cmd, 0, sizeof(*cmd));
    memset(&want, 0, sizeof(want));
    mode = M_NONE;
    *k = 0;
    if (gamestate != GS_LEVEL)
        return NAVEV_EXIT;
    if (players[0].health <= 0)
        return NAVEV_DEAD;

    here = cur_cell(mo);
    if (cells[here].sector >= 0 && cells[here].sector < NAV_MAXSEC)
        nb.visited[cells[here].sector] = 1;

    dijkstra(here);

    // A fight that hurts nothing for four seconds - a monster seen through a
    // window, out of reach - is abandoned: monsters are ignored for a while.
    if (nb.calm_t > 0)
    {
        nb.calm_t--;
        target = NULL;
    }
    // with only its fists, a monster it cannot walk up to is not a fight
    if (target && (players[0].readyweapon == wp_fist || players[0].readyweapon == wp_chainsaw))
    {
        int tc = (int) (R_PointInSubsector(target->x, target->y) - subsectors);
        fixed_t e = P_AproxDistance(target->x - mo->x, target->y - mo->y);
        if (e > 768 * FRACUNIT || dist[tc] == INT_MAX || dist[tc] > (e >> FRACBITS) * 3 / 2 + 64)
            target = NULL;
    }
    if (target)
    {
        int id = (target->spawnpoint.x * 65536 + (target->spawnpoint.y & 0xffff)) ^ target->type;
        if (id != nb.fight_id)
        {
            nb.fight_id = id;               // another one (sight flickers between two)
            nb.fight_hp = target->health;
        }
        else if (target->health < nb.fight_hp)
        {
            nb.fight_hp = target->health;   // hurt it: this fight is going somewhere
            nb.fight_t = 0;
        }
        if (++nb.fight_t > 140)
        {
            nb.fight_t = 0;
            nb.calm_t = 350;
        }
        mode = M_FIGHT;
        if ((leveltime % 70) == 0)
            NAVLOG("tic %d FIGHT type %d hp %d at %d,%d z %d (me z %d) weapon %d ammo %d/%d health %d\n", leveltime,
                   target->type, target->health, target->x >> FRACBITS, target->y >> FRACBITS, target->z >> FRACBITS,
                   mo->z >> FRACBITS, players[0].readyweapon, players[0].ammo[0], players[0].ammo[1], players[0].health);
        turn_to(mo, target->x, target->y, &deg);
        want.cap = 1600;            // aiming is quicker than looking around
        // nothing left to shoot with: walk up and punch
        if (players[0].readyweapon == wp_fist || players[0].readyweapon == wp_chainsaw)
            move_to(target->x, target->y, RUN);
        if (deg < 5)
            cmd->buttons |= BT_ATTACK;
        nb.best_t = 0;          // fighting is not being stuck
        return NAVEV_NONE;
    }
    if ((leveltime & 3) == 0 && nb.fight_t > 0)
        nb.fight_t--;

    if (nb.goal >= 0 && goal_done(nb.goal))
    {
        nb.goal = -1;
        return NAVEV_JOIN;          // a checkpoint: equivalent worlds may merge here
    }

    // Rooms are seen, not entered: every bit of floor near it that it could
    // walk to in a nearly straight line is in plain view, and counts as visited
    // - a stair step, a strip of light, the far side of the room it is in. What
    // is left to want are the places it has not laid eyes on.
    {
        int c, mx = mo->x >> FRACBITS, my = mo->y >> FRACBITS;
        for (c = 0; c < ncells; c++)
        {
            int sct = cells[c].sector, m;
            if (sct < 0 || sct >= NAV_MAXSEC || nb.visited[sct] || dist[c] == INT_MAX)
                continue;
            m = abs(cells[c].x - mx) + abs(cells[c].y - my);
            if (m < 384 && dist[c] <= m * 5 / 4 + 48 && in_sight(mo, c))
                nb.visited[sct] = 1;
        }
    }

    if (nb.doubt > 0)
    {
        // hesitate: a slow look down one way, then down the other
        int which = nb.doubt > DOUBT_TICS / 2 ? 0 : 1, c = goal_cell(nb.opt[which]);
        if (c >= 0 && c != here && prevc[c] >= 0)
        {
            fixed_t x, y;
            carrot(mo, c, &x, &y);
            turn_to(mo, x, y, &deg);
            want.cap = 480;
            mode = M_DOUBT;
        }
        if (--nb.doubt == 0)
        {
            *k = nb.nopt;
            return NAVEV_DECISION;
        }
        return NAVEV_DOUBT;
    }

    if (nb.goal < 0)
    {
        int n = choose();
        if (n == 0 && leveltime - nb.repress_t > 350)
        {
            // Nothing left it can reach. The repeatable switches it already used
            // are worth another press: a door they open may have closed since.
            int j, any = 0;
            for (j = 0; j < nsw; j++)
                if (nb.pressed[j] && is_repeatable(j) && !is_lift_switch(j))
                {
                    nb.pressed[j] = 0;
                    any = 1;
                }
            nb.repress_t = leveltime;
            if (any)
                n = choose();
        }
        if (n == 0)
        {
            if ((leveltime & 1023) == 0)
            {
                int j;
                NAVLOG("tic %d IDLE at %d,%d cell %d\n", leveltime, mo->x >> FRACBITS, mo->y >> FRACBITS, here);
                for (j = 0; j < nsw; j++)
                    if (is_exit(j))
                    {
                        int ec = sw[j].cell, pp;
                        NAVLOG("   exit sw %d cell %d sector %d width %d\n", j, ec, ec >= 0 ? cells[ec].sector : -1,
                               ec >= 0 ? cells[ec].width : -1);
                        for (pp = 0; ec >= 0 && pp < cells[ec].np; pp++)
                        {
                            port_t *z = &ports[adj[cells[ec].p0 + pp]];
                            int o = z->a == ec ? z->b : z->a;
                            NAVLOG("     portal %d to cell %d (sec %d) dist %d passable-in %d\n", adj[cells[ec].p0 + pp], o,
                                   cells[o].sector, dist[o], passable(o, ec, z));
                        }
                    }
                for (j = 0; j < 8; j++)
                    if (nb.noway[j])
                        NAVLOG("   noway portal %d until %d\n", nb.noway[j] - 1, nb.noway_until[j]);
                for (j = 0; j < nsw; j++)
                    NAVLOG("   sw %d pressed %d ceded %d dist %d\n", j, nb.pressed[j], nb.sw_ceded[j],
                           sw[j].cell >= 0 ? dist[sw[j].cell] : -1);
                for (j = 0; j < ntp; j++)
                    NAVLOG("   tp %d cell %d dist %d\n", j, tp[j].cell, dist[tp[j].cell]);
                for (j = 0; j < numsectors; j++)
                    if (sectors[j].floorheight != spawnfloor[j] || sectors[j].ceilingheight != spawnceil[j])
                        NAVLOG("   sector %d moved: floor %d->%d ceil %d->%d\n", j, spawnfloor[j] >> FRACBITS,
                               sectors[j].floorheight >> FRACBITS, spawnceil[j] >> FRACBITS,
                               sectors[j].ceilingheight >> FRACBITS);
            }
            return NAVEV_NONE;      // nothing left it can reach
        }
        if (n == 1)
            Nav_Take(0, 1);
        else
        {
            nb.doubt = DOUBT_TICS;
            return NAVEV_DOUBT;
        }
    }

    g = goal_cell(nb.goal);
    if (g < 0 || dist[g] == INT_MAX)    // unreachable now (a door shut, a floor rose)
    {
        give_up();
        return NAVEV_NONE;
    }

    // a switch, and it is there: face it and press Use until it has been pressed
    if (nb.goal >= SW_BASE)
    {
        int i = nb.goal - SW_BASE;
        fixed_t sx = sw[i].x * FRACUNIT, sy = sw[i].y * FRACUNIT;
        fixed_t dd = P_AproxDistance(sx - mo->x, sy - mo->y);

        // Near it, it walks to a spot 40 units in front of the switch, not into
        // the switch's own cell (which may be too thin for it), and presses only
        // from the front: Doom will not use a switch from behind, and a console
        // often has a different switch on each face.
        if (here == g || dd < 128 * FRACUNIT)
        {
            line_t *ln = &lines[sw[i].line];
            fixed_t nx = ln->dy, ny = -ln->dx, nl = P_AproxDistance(nx, ny);
            fixed_t stand = (nb.exit_tries & 1 ? 28 : 40) * FRACUNIT;
            fixed_t fx = sx + FixedMul(FixedDiv(nx, nl), stand);
            fixed_t fy = sy + FixedMul(FixedDiv(ny, nl), stand);
            int front = P_PointOnLineSide(mo->x, mo->y, ln) == 0;

            mode = M_SWITCH;
            if (!front || dd > 60 * FRACUNIT)
            {
                if (!front)
                {
                    // behind it: first round the nearer end of the switch line
                    fixed_t ex = ln->v1->x, ey = ln->v1->y, ox = -ln->dx, oy = -ln->dy, ol;
                    if (P_AproxDistance(ln->v2->x - mo->x, ln->v2->y - mo->y)
                        < P_AproxDistance(ex - mo->x, ey - mo->y))
                    {
                        ex = ln->v2->x; ey = ln->v2->y; ox = ln->dx; oy = ln->dy;
                    }
                    ol = P_AproxDistance(ox, oy);
                    fx = ex + FixedMul(FixedDiv(ox, ol), 40 * FRACUNIT)
                            + FixedMul(FixedDiv(nx, nl), 40 * FRACUNIT);
                    fy = ey + FixedMul(FixedDiv(oy, ol), 40 * FRACUNIT)
                            + FixedMul(FixedDiv(ny, nl), 40 * FRACUNIT);
                }
                turn_to(mo, fx, fy, &deg);
                move_to(fx, fy, WALK);
                if (P_AproxDistance(fx - mo->x, fy - mo->y) > 12 * FRACUNIT)
                {
                    if (++nb.using > 175)      // five seconds and it cannot get there
                    {
                        give_up();
                        return NAVEV_NONE;
                    }
                    return NAVEV_NONE;
                }
            }
            turn_to(mo, sx, sy, &deg);
            if (dd < 60 * FRACUNIT && deg < 15 && (leveltime & 3) == 0)
                cmd->buttons |= BT_USE;
            // pressed: the line changed (a once-only switch loses its special)
            // - or seven seconds of trying got nothing
            if (lines[sw[i].line].special != sw[i].special || ++nb.using > 245)
            {
                if (is_exit(i) && lines[sw[i].line].special == sw[i].special)
                {
                    give_up();          // the exit is never written off: again, later
                    return NAVEV_NONE;
                }
                nb.pressed[i] = 1;
                nb.goal = -1;
                return NAVEV_JOIN;
            }
            return NAVEV_NONE;
        }
    }

    {
        fixed_t tx, ty;
        port_t *q;
        int nextc;

        first_steps(g, &p1, &p2);
        if (p1 == -1)
            return NAVEV_NONE;
        step_point(p1, &tx, &ty);

        // A room is seen once it is at arm's length: a player looks into a wall
        // niche, a ledge's edge or a pit, and does not climb in.
        if (nb.goal < SW_BASE && p1 >= 0)
        {
            port_t *z = &ports[p1];
            int zc = z->a == here ? z->b : z->a;
            if (cells[zc].sector == nb.goal && seg_dist(mo, z) < 28)
            {
                NAVLOG("tic %d SEEN room %d from its edge\n", leveltime, nb.goal);
                nb.visited[nb.goal] = 1;
                nb.goal = -1;
                return NAVEV_JOIN;
            }
        }

        // Progress, not motion: if it has not got closer to its goal for a while
        // (orbiting a ledge, pushing a door that will not open), it gives that
        // goal up.
        if (dist[g] < nb.best_d - 16)
        {
            nb.best_d = dist[g];
            nb.best_t = 0;
        }
        else if (++nb.best_t >= STUCK_TICS * 2)
        {
            if (p1 >= 0)
            {
                port_t *z = &ports[p1];
                NAVLOG("   step portal %d line %d cells %d(sec %d f %d c %d) -> %d(sec %d f %d c %d) here %d mo z %d\n",
                       p1, z->line, z->a, cells[z->a].sector, sectors[cells[z->a].sector].floorheight >> FRACBITS,
                       sectors[cells[z->a].sector].ceilingheight >> FRACBITS, z->b, cells[z->b].sector,
                       sectors[cells[z->b].sector].floorheight >> FRACBITS,
                       sectors[cells[z->b].sector].ceilingheight >> FRACBITS, here, mo->floorz >> FRACBITS);
            }
            else
                NAVLOG("   step teleporter %d\n", p1);
            // that way does not work (a corner it cannot get round, a ledge):
            // route around it for a minute
            if (p1 >= 0)
            {
                nb.noway[nb.noway_i] = p1 + 1;
                nb.noway_until[nb.noway_i] = leveltime + 2100;
                nb.noway_i = (nb.noway_i + 1) & 7;
            }
            give_up();
            return NAVEV_NONE;
        }

        if (p1 <= -2)               // a teleporter: walk straight through its line
        {
            mode = M_TELE;
            turn_to(mo, tx, ty, &deg);
            move_to(tx, ty, RUN);
            return NAVEV_NONE;
        }
        q = &ports[p1];
        nextc = q->a == here ? q->b : q->a;

        // A lift between here and there that is not where it is needed yet: call
        // it (its face is a switch, or a switch nearby shares its tag), then wait.
        if (!passable_ex(here, nextc, q, 0))
        {
            int sa = cells[here].sector, sb = cells[nextc].sector, i;
            int lift = (sb < NAV_MAXSEC && liftlow[sb] != INT_MIN) ? sb
                     : (sa < NAV_MAXSEC && liftlow[sa] != INT_MIN) ? sa : -1;

            if (lift >= 0)
            {
                fixed_t ux = q->mx * FRACUNIT, uy = q->my * FRACUNIT, best = 512 * FRACUNIT;
                int call = 0;

                mode = M_LIFT;

                // the nearest switch that calls this lift (often its own face,
                // the very line between here and the lift): walk up to it
                for (i = 0; i < nsw; i++)
                    if (sw[i].tag == sectors[lift].tag && sw[i].cell >= 0 && dist[sw[i].cell] != INT_MAX)
                    {
                        fixed_t d = P_AproxDistance(sw[i].x * FRACUNIT - mo->x, sw[i].y * FRACUNIT - mo->y);
                        if (d < best)
                        {
                            best = d;
                            ux = sw[i].x * FRACUNIT;
                            uy = sw[i].y * FRACUNIT;
                            call = 1;
                        }
                    }
                // Standing on a lift that will not come down, with a line at its
                // edge that sends it down when walked over: step off over that
                // line, then walk back on.
                if (lift == sa && (nb.lift_off || nb.wait_t > 70))
                {
                    int tl = walk_trigger(lift, mo);
                    if (tl >= 0)
                    {
                        line_t *ln = &lines[tl];
                        fixed_t nx = ln->dy, ny = -ln->dx, nl = P_AproxDistance(nx, ny);
                        fixed_t lx = ln->v1->x + ln->dx / 2, ly = ln->v1->y + ln->dy / 2;
                        int s0 = ln->frontsector == &sectors[lift] ? -1 : 1;   // away from the lift
                        fixed_t ox = lx + s0 * FixedMul(FixedDiv(nx, nl), 40 * FRACUNIT);
                        fixed_t oy = ly + s0 * FixedMul(FixedDiv(ny, nl), 40 * FRACUNIT);
                        if (!nb.lift_off)
                            nb.lift_off = 1;
                        turn_to(mo, ox, oy, &deg);
                        move_to(ox, oy, WALK);
                        if (P_AproxDistance(ox - mo->x, oy - mo->y) < 16 * FRACUNIT || ++nb.lift_off > 105)
                        {
                            nb.lift_off = 0;    // off: the route takes it back on
                            nb.wait_t = 0;
                        }
                        nb.best_t = 0;
                        return NAVEV_NONE;
                    }
                }
                if (call && best > 48 * FRACUNIT && lift == sb)
                    move_to(ux, uy, best > 128 * FRACUNIT ? WALK : SLOW);
                turn_to(mo, ux, uy, &deg);
                if (call && lift == sb && best < 62 * FRACUNIT && deg < 20 && (leveltime & 7) == 0)
                    cmd->buttons |= BT_USE;
                nb.best_t = 0;
                if (++nb.wait_t > 350)          // ten seconds: it is not coming
                {
                    // ...and cannot be made to come from here: route around it
                    // for a minute (a lift whose switches face the other way)
                    nb.noway[nb.noway_i] = (int) (q - ports) + 1;
                    nb.noway_until[nb.noway_i] = leveltime + 2100;
                    nb.noway_i = (nb.noway_i + 1) & 7;
                    nb.wait_t = 0;
                    give_up();
                }
                return NAVEV_NONE;
            }
        }
        nb.wait_t = 0;

        carrot(mo, g, &tx, &ty);

        // Standing on the very point it walks to, for a second, and still not
        // there: whatever it is cannot be reached from here.
        if (P_AproxDistance(tx - mo->x, ty - mo->y) < 24 * FRACUNIT)
        {
            if (++nb.near_t > 35)
            {
                nb.near_t = 0;
                give_up();
                return NAVEV_NONE;
            }
        }
        else
            nb.near_t = 0;

        // A closed door ahead - up to three steps along the route, because doors
        // sit in recesses narrower than the marine (a door frame is often 16
        // units deep: his centre can never enter it while the door is shut, so
        // the door is the SECOND step, never the first). Walk up to it, press Use.
        {
            int steps[3], ns = 0, c = g, i;

            while (prevc[c] >= 0)               // the route, goal to here
            {
                if (ns == 3)
                {
                    steps[0] = steps[1];
                    steps[1] = steps[2];
                    ns = 2;
                }
                steps[ns++] = prevp[c];
                c = prevc[c];
            }
            for (i = ns - 1; i >= 0; i--)       // nearest step first
            {
                port_t *d;
                int dc;
                fixed_t dd;

                if (steps[i] < 0)
                    break;                      // a teleporter: no door before it
                d = &ports[steps[i]];
                dc = cells[d->a].sector == cells[d->b].sector ? -1
                   : (closed_door(cells[d->a].sector) ? d->a : closed_door(cells[d->b].sector) ? d->b : -1);
                dd = P_AproxDistance(d->mx * FRACUNIT - mo->x, d->my * FRACUNIT - mo->y);
                if (d->line >= 0 && dc >= 0 && dd < 112 * FRACUNIT)
                {
                    mode = M_DOOR;
                    turn_to(mo, d->mx * FRACUNIT, d->my * FRACUNIT, &deg);
                    if (dd > 36 * FRACUNIT)
                        move_to(d->mx * FRACUNIT, d->my * FRACUNIT, SLOW);
                    // only when the door is at rest: using a door that is already
                    // moving makes Doom close it again
                    if (dd < 62 * FRACUNIT && (leveltime & 3) == 0 && !sectors[cells[dc].sector].specialdata)
                        cmd->buttons |= BT_USE;
                    return NAVEV_NONE;
                }
            }
        }
        // Something useful in plain view: grab it on the way (but not for
        // ever - three seconds, then items are ignored for ten)
        if (nb.item_calm > 0)
            nb.item_calm--;
        else
        {
            // once it sets out for one it keeps going, in sight or not, until
            // it has it (or it is gone)
            mobj_t *it = nb.item_t > 0 ? item_at(nb.item_x, nb.item_y) : NULL;
            if (!it)
            {
                nb.item_t = 0;
                it = item_in_view(mo);
            }
            if (it && ++nb.item_t < 105)
            {
                nb.item_x = it->x >> FRACBITS;
                nb.item_y = it->y >> FRACBITS;
                mode = M_ITEM;
                turn_to(mo, it->x, it->y, &deg);
                move_to(it->x, it->y, RUN);
                nb.best_t = 0;
                return NAVEV_NONE;
            }
            if (it)
            {
                nb.item_calm = 350;
                nb.item_t = 0;
            }
        }

        // Walk on; look where it is going - or, passing a screen, at the screen
        // for a moment, walking slower. It stops looking once the screen falls
        // behind.
        if (nb.glance_t > 0 && nb.glance >= 0)
        {
            int32_t off = (int32_t) (R_PointToAngle2(mo->x, mo->y, scr[nb.glance].cx, scr[nb.glance].cy)
                                     - R_PointToAngle2(mo->x, mo->y, tx, ty));
            if (abs((int) ((int64_t) off * 180 / 0x80000000LL)) > 110)
                nb.glance_t = 0;
        }
        if (nb.glance_t == 0)
        {
            int sc = screen_ahead(mo, tx, ty);
            if (sc >= 0)
            {
                nb.glance = sc;
                nb.glance_t = 100;
                nb.glanced[sc] = leveltime;
            }
        }
        if (nb.glance_t > 0)
        {
            // it stops for a second to look - its other self is on that screen -
            // then walks on slowly, still looking
            nb.glance_t--;
            mode = M_GLANCE;
            turn_to(mo, scr[nb.glance].cx, scr[nb.glance].cy, &deg);
            if (nb.glance_t < 65)
                move_to(tx, ty, SLOW);
            nb.best_t = 0;
        }
        else
        {
            if (P_AproxDistance(tx - mo->x, ty - mo->y) < 128 * FRACUNIT)
            {
                // into the turn - at most 60 degrees off the way it walks
                angle_t a0 = R_PointToAngle2(mo->x, mo->y, tx, ty);
                int32_t da = (int32_t) (R_PointToAngle2(mo->x, mo->y, ahead_x, ahead_y) - a0);
                if (da > (int32_t) (ANG45 / 3 * 4)) da = (int32_t) (ANG45 / 3 * 4);
                if (da < -(int32_t) (ANG45 / 3 * 4)) da = -(int32_t) (ANG45 / 3 * 4);
                a0 += (angle_t) da;
                turn_to(mo, mo->x + 256 * finecosine[a0 >> ANGLETOFINESHIFT],
                        mo->y + 256 * finesine[a0 >> ANGLETOFINESHIFT], &deg);
            }
            else
                turn_to(mo, tx, ty, &deg);
            move_to(tx, ty, RUN);
            mode = M_WALK;
        }
    }
    return NAVEV_NONE;
}

// The motor: what it wants, as Doom's inputs. The view turns towards where it
// looks, easing in and out (a mouse, not arrow keys); the body walks towards
// where it goes, forward and sideways at once, whatever the view is doing.
static void motor(ticcmd_t *cmd, mobj_t *mo)
{
    // Fitted to people: the four demos recorded by players in Freedoom's
    // IWAD (tools/demostats.py). A player holds the view still, and turns in
    // sweeps - quick, smooth, ending on the target - that take about 1.5 x the
    // square root of the angle, in tics (90 degrees: 14 tics), and peak at
    // about twice their average speed: a minimum-jerk movement. Small errors
    // are left alone for a while, then corrected in one go.
    int turn = 0, start = 5, drift = 2, pace = 15;      // degrees, degrees, tenths

    if (want.cap >= 1600 || mode == M_SWITCH || mode == M_DOOR || mode == M_LIFT)
    { start = 2; drift = 1; pace = 12; }                              // aiming, or lining up a switch
    else if (want.cap && want.cap <= 480) { start = 6; pace = 30; }   // in doubt: a slow look

    // Walking, a point at its feet says little about where it is going (and
    // the way to it swings with every step): look far along the way it wants
    // to go instead.
    if (want.look && (mode == M_WALK || mode == M_ITEM)
        && P_AproxDistance(want.lx - mo->x, want.ly - mo->y) < 96 * FRACUNIT)
    {
        fixed_t dx = want.mx - mo->x, dy = want.my - mo->y, d = P_AproxDistance(dx, dy);
        if (want.move && d > 8 * FRACUNIT)
        {
            want.lx = mo->x + FixedMul(FixedDiv(dx, d), 256 * FRACUNIT);
            want.ly = mo->y + FixedMul(FixedDiv(dy, d), 256 * FRACUNIT);
        }
        else
            want.look = 0;
    }
    if (want.look)
    {
        // Reaction time: a new place to look is taken up only once it has
        // stayed new for a fifth of a second (half that when aiming). A target
        // that flickers for a few tics - an aim point hopping between two
        // doorways, sight of an item lost and found - never moves the view.
        int react = (want.cap >= 1600) ? 3 : 6;
        int32_t moved = (int32_t) (R_PointToAngle2(mo->x, mo->y, want.lx, want.ly)
                                   - R_PointToAngle2(mo->x, mo->y, nb.gaze_x, nb.gaze_y));
        // ...and a sweep once launched is finished before anything new is
        // looked at (a gaze shift is ballistic) - except when aiming
        int take = 0;

        if ((nb.gaze_x == 0 && nb.gaze_y == 0) || abs(moved >> 16) < 10 * 65536 / 360)
            take = 1;
        else if (++nb.gaze_t >= react && (!nb.sweep_d || want.cap >= 1600))
            take = 1;
        if (take)
        {
            if (nb.gaze_t >= react)
                nb.sweep_d = 0;         // a new target: a new sweep, planned from here
            nb.gaze_x = want.lx;
            nb.gaze_y = want.ly;
            nb.gaze_t = 0;
        }
        want.lx = nb.gaze_x;
        want.ly = nb.gaze_y;
    }
    else
        nb.gaze_t = 0;
    if (want.look)
    {
        int delta = (int) ((int32_t) (R_PointToAngle2(mo->x, mo->y, want.lx, want.ly) - mo->angle) >> 16);
        int deg = abs(delta) * 360 / 65536;


        if (nb.sweep_d)
        {
            // the target jumped mid-sweep: a new sweep, from here
            if ((int64_t) delta * nb.sweep_a < 0 || deg > abs(nb.sweep_a) * 2 + 10)
                nb.sweep_d = 0;
        }
        if (!nb.sweep_d)
        {
            nb.hold_t = deg > drift ? nb.hold_t + 1 : 0;
            if (deg > start || nb.hold_t > 12)
            {
                int d = (int) isqrt64((int64_t) deg * pace * pace / 100);
                nb.sweep_d = d < 1 ? 1 : d;
                nb.sweep_k = 0;
                nb.sweep_a = delta >= 0 ? deg : -deg;
                nb.hold_t = 0;
            }
        }
        if (nb.sweep_d)
        {
            // minimum jerk: position 10s^3 - 15s^4 + 6s^5 of the way; this tic
            // covers its share of what is left, so a moving target is followed
            int64_t D = nb.sweep_d, k0 = nb.sweep_k, k1 = k0 + 1, D5 = D * D * D * D * D;
            int64_t p0 = k0 * k0 * k0 * (10 * D * D - 15 * k0 * D + 6 * k0 * k0) * 4096 / D5;
            int64_t p1 = k1 * k1 * k1 * (10 * D * D - 15 * k1 * D + 6 * k1 * k1) * 4096 / D5;

            turn = k1 >= D ? delta : (int) ((int64_t) delta * (p1 - p0) / (4096 - p0));
            if (++nb.sweep_k >= nb.sweep_d)
                nb.sweep_d = 0;
        }
    }
    else
        nb.sweep_d = nb.hold_t = 0;
    nb.turnv = turn;
    cmd->angleturn = (short) turn;

    if (want.move)
    {
        angle_t facing = mo->angle + ((angle_t) turn << 16);
        angle_t rel = R_PointToAngle2(mo->x, mo->y, want.mx, want.my) - facing;
        int r = abs((int) ((int64_t) (int32_t) rel * 180 / 0x80000000LL)), speed = want.speed;
        int f, sd;

        // going far off the way it faces: slow down while the view comes
        // round - a player turns, then walks (and seldom walks backwards)
        if (r >= 100)
            speed = 0;                  // behind it: turn first
        else if (r > 60)
            speed = speed * (100 - r) / 40;
        f = (speed * finecosine[rel >> ANGLETOFINESHIFT]) >> FRACBITS;
        sd = -((speed * finesine[rel >> ANGLETOFINESHIFT]) >> FRACBITS);

        sd = sd * 4 / 5;            // Doom's sidestep is slower than its run
        if (want.speed < RUN && P_AproxDistance(want.mx - mo->x, want.my - mo->y) < 32 * FRACUNIT)
        {
            f /= 2;                 // arrive gently at a switch or a door
            sd /= 2;
        }
        cmd->forwardmove = (signed char) f;
        cmd->sidemove = (signed char) sd;
    }
}

// The brain, for the collapse: where it lives (the same address in every
// timeline - fork copies the whole process) and how to inherit memories.
const uint8_t *Nav_Visited(void)
{
    return nb.visited;
}

int Nav_Inherit(const uint8_t *visited)
{
    int s, n = 0;

    for (s = 0; s < NAV_MAXSEC; s++)
        if (visited[s] && !nb.visited[s])
        {
            nb.visited[s] = 1;
            n++;
        }
    if (nb.goal >= 0 && nb.goal < SW_BASE && nb.visited[nb.goal])
        nb.goal = -1;       // it now remembers that room: choose again
    // its other selves are gone: what it left to them is its own again
    memset(nb.ceded, 0, sizeof(nb.ceded));
    memset(nb.sw_ceded, 0, sizeof(nb.sw_ceded));
    memset(nb.away, 0, sizeof(nb.away));
    return n;
}

int Nav_Doubting(void)
{
    return nb.doubt > 0;
}

int Nav_Goal(void)
{
    return nb.goal;
}

int Nav_Depth(void)
{
    return nb.depth;
}

uint32_t Nav_Hash(uint32_t h)
{
    const uint8_t *b = (const uint8_t *) &nb;
    size_t n = sizeof(nb);

    while (n--)
    {
        h ^= *b++;
        h *= 16777619U;
    }
    return h;
}

// The input log: with MV_CMDLOG=PREFIX each timeline writes PREFIX.PID, one
// line per tic - what it sent Doom, and why. tools/demostats.py reads it, and
// reads human demos the same way.
static void cmdlog(ticcmd_t *cmd, mobj_t *mo, int ev)
{
    static int fd = -2, pid;
    char b[160];
    int n, err = 0;

    if (fd == -2 || pid != getpid())
    {
        const char *pre = getenv("MV_CMDLOG");
        pid = getpid();
        fd = -1;
        if (pre)
        {
            snprintf(b, sizeof(b), "%s.%d", pre, pid);
            fd = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        }
    }
    if (fd < 0)
        return;
    if (want.look)
        err = (int) ((int32_t) (R_PointToAngle2(mo->x, mo->y, want.lx, want.ly) - mo->angle) >> 16);
    n = snprintf(b, sizeof(b), "%d %d %d %d %d %d %d %d %d %d %d %d %d %d %d\n", leveltime, cmd->forwardmove,
                 cmd->sidemove, cmd->angleturn, cmd->buttons, ev, mode, want.look, err, want.lx >> FRACBITS,
                 want.ly >> FRACBITS, want.move ? want.mx >> FRACBITS : 0, want.move ? want.my >> FRACBITS : 0,
                 mo->angle >> 16, nb.sweep_d);
    if (write(fd, b, n) < 0) {}
}

// One tic: decide, then move. Walls are in the navmesh; trees, pillars and
// barrels are not. When it is trying to walk and has not moved, it adds a
// sidestep - to one side for a second, then the other - until it slides past.
int Nav_Think(ticcmd_t *cmd, mobj_t *target, int *k)
{
    int ev = think_inner(cmd, target, k);
    mobj_t *mo = players[0].mo;

    if (ev == NAVEV_DEAD || ev == NAVEV_EXIT || !mo || gamestate != GS_LEVEL)
        return ev;
    motor(cmd, mo);
    if (ev != NAVEV_NONE)
        cmdlog(cmd, mo, ev);
    if ((leveltime % 500) == 0)
        NAVLOG("tic %d STATE at %d,%d goal %d target %d calm %d fight %d glance %d wait %d best_t %d move %d (%d,%d) look %d fwd %d side %d turn %d doubt %d\n",
               leveltime, mo->x >> FRACBITS, mo->y >> FRACBITS, nb.goal, target != NULL, nb.calm_t, nb.fight_t,
               nb.glance_t, nb.wait_t, nb.best_t, want.move, want.mx >> FRACBITS, want.my >> FRACBITS, want.look,
               cmd->forwardmove, cmd->sidemove, cmd->angleturn, nb.doubt);
    if (ev != NAVEV_NONE)
        return ev;
    if (want.move && (cmd->forwardmove || cmd->sidemove)
        && P_AproxDistance(mo->x - nb.lastx, mo->y - nb.lasty) < FRACUNIT)
        nb.blocked_t++;
    else if (nb.blocked_t > 0)
        nb.blocked_t--;
    if (nb.blocked_t > 6)
    {
        int side = cmd->sidemove + (((nb.blocked_t / 35) & 1) ? -0x28 : 0x28);
        cmd->sidemove = (signed char) (side > 0x28 ? 0x28 : side < -0x28 ? -0x28 : side);
    }
    nb.lastx = mo->x;
    nb.lasty = mo->y;
    cmdlog(cmd, mo, ev);
    return ev;
}

// Where the brain lives, for the tracer: the same address in every universe.
const void *Nav_Brain(size_t *size)
{
    *size = sizeof(nb);
    return &nb;
}

int Nav_Screens(void)
{
    return nscr;
}
