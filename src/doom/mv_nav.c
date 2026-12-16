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
        int sl = W_CheckNumForName("MVSCREEN");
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
    return ((d1 <= 0 && d2 >= 0) || (d1 >= 0 && d2 <= 0)) && ((e1 <= 0 && e2 >= 0) || (e1 >= 0 && e2 <= 0));
}

// The carrot: the farthest point along the route it can walk to in a straight
// line - through every portal on the way, not just towards the next one - so it
// cuts corners where the rooms allow, and its aim slides instead of jumping.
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
    for (k = 1; k < 8 && k < n; k++)
    {
        fixed_t tx, ty;
        int p = route[n - 1 - k], ok = 1;
        if (p < 0 || route[n - k] < 0)
            break;                   // a teleporter: no straight line through it
        step_point(p, &tx, &ty);
        for (j = 0; j < k && ok; j++)
            ok = crosses(mo->x, mo->y, tx, ty, &ports[route[n - 1 - j]]);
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

// Rank the goals; fill opt[] with the best and, if it is in doubt, the
// runner-up. Returns how many options it is torn between (0: nothing left).
static int choose(void)
{
    int s, b1 = -1, b2 = -1, d1 = INT_MAX, d2 = INT_MAX, pass;

#define CONSIDER(goal, cell)                                                        \
    do {                                                                            \
        int d_ = (cell) >= 0 ? dist[cell] : INT_MAX;                                \
        if (d_ == INT_MAX) break;                                                   \
        if (d_ < d1) { d2 = d1; b2 = b1; d1 = d_; b1 = (goal); }                    \
        else if (d_ < d2) { d2 = d_; b2 = (goal); }                                 \
    } while (0)

    for (pass = 0; pass < 3 && b1 < 0; pass++)
    {
        // pass 0: its own rooms and switches; 1: also the ones it left to its
        // other self; 2: the exit
        for (s = 0; s < numsectors && s < NAV_MAXSEC && pass < 2; s++)
            if (!nb.visited[s] && (pass || !nb.ceded[s]))
                CONSIDER(s, best_cell_of(s));
        for (s = 0; s < nsw; s++)
            if (!nb.pressed[s] && !is_lift_switch(s) && (pass == 2) == is_exit(s)
                && (pass || !nb.sw_ceded[s]))
                CONSIDER(SW_BASE + s, sw[s].cell);
    }
#undef CONSIDER
    if (b1 < 0)
        return 0;
    nb.opt[0] = b1;
    nb.nopt = 1;
    // doubt: the runner-up is nearly as near, and the way there leaves from here
    // in another direction
    if (b2 >= 0 && d2 <= d1 + d1 / 4 + 96)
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
        for (i = 0; i < nb.nopt; i++)
            if (i != option)
            {
                // that one is my other self's
                if (nb.opt[i] >= SW_BASE)
                    nb.sw_ceded[nb.opt[i] - SW_BASE] = 1;
                else
                    nb.ceded[nb.opt[i]] = 1;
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

// ---------------------------------------------------------------- one tic

static int think_inner(ticcmd_t *cmd, mobj_t *target, int *k)
{
    mobj_t *mo = players[0].mo;
    int here, deg, p1, p2, g;

    memset(cmd, 0, sizeof(*cmd));
    memset(&want, 0, sizeof(want));
    *k = 0;
    if (gamestate != GS_LEVEL)
        return NAVEV_EXIT;
    if (players[0].health <= 0)
        return NAVEV_DEAD;

    here = cur_cell(mo);
    if (cells[here].sector >= 0 && cells[here].sector < NAV_MAXSEC)
        nb.visited[cells[here].sector] = 1;

    // A fight that changes nothing for eight seconds - a monster seen through a
    // window, out of reach - is abandoned: monsters are ignored for a while.
    if (nb.calm_t > 0)
    {
        nb.calm_t--;
        target = NULL;
    }
    if (target)
    {
        if (target->health != nb.fight_hp)
        {
            nb.fight_hp = target->health;
            nb.fight_t = 0;
        }
        else if (++nb.fight_t > 280)
        {
            nb.fight_t = 0;
            nb.calm_t = 350;
        }
        turn_to(mo, target->x, target->y, &deg);
        want.cap = 1600;            // aiming is quicker than looking around
        if (deg < 5)
            cmd->buttons |= BT_ATTACK;
        nb.best_t = 0;          // fighting is not being stuck
        return NAVEV_NONE;
    }
    nb.fight_t = 0;

    if (nb.goal >= 0 && goal_done(nb.goal))
    {
        nb.goal = -1;
        return NAVEV_JOIN;          // a checkpoint: equivalent worlds may merge here
    }

    dijkstra(here);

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
            give_up();
            return NAVEV_NONE;
        }

        if (p1 <= -2)               // a teleporter: walk straight through its line
        {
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
            turn_to(mo, scr[nb.glance].cx, scr[nb.glance].cy, &deg);
            if (nb.glance_t < 65)
                move_to(tx, ty, SLOW);
            nb.best_t = 0;
        }
        else
        {
            turn_to(mo, tx, ty, &deg);
            move_to(tx, ty, RUN);
        }
    }
    return NAVEV_NONE;
}

// The motor: what it wants, as Doom's inputs. The view turns towards where it
// looks, easing in and out (a mouse, not arrow keys); the body walks towards
// where it goes, forward and sideways at once, whatever the view is doing.
static void motor(ticcmd_t *cmd, mobj_t *mo)
{
    int turn, cap = want.cap ? want.cap : 1100, acc = want.cap > 1280 ? 360 : 200;

    if (want.look)
    {
        int delta = (int) ((int32_t) (R_PointToAngle2(mo->x, mo->y, want.lx, want.ly) - mo->angle) >> 16);
        turn = delta / 3;
        if (turn > cap) turn = cap;
        if (turn < -cap) turn = -cap;
        if (turn > nb.turnv + acc) turn = nb.turnv + acc;
        if (turn < nb.turnv - acc) turn = nb.turnv - acc;
        if ((delta >= 0 && turn > delta) || (delta <= 0 && turn < delta))
            turn = delta;           // never past it
    }
    else
        turn = nb.turnv * 2 / 3;    // coast to a stop
    nb.turnv = turn;
    cmd->angleturn = (short) turn;

    if (want.move)
    {
        angle_t facing = mo->angle + ((angle_t) turn << 16);
        angle_t rel = R_PointToAngle2(mo->x, mo->y, want.mx, want.my) - facing;
        int f = (want.speed * finecosine[rel >> ANGLETOFINESHIFT]) >> FRACBITS;
        int sd = -((want.speed * finesine[rel >> ANGLETOFINESHIFT]) >> FRACBITS);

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
    return n;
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
    return ev;
}

// Where the brain lives, for the tracer: the same address in every universe.
const void *Nav_Brain(size_t *size)
{
    *size = sizeof(nb);
    return &nb;
}
