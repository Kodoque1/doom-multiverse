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
// WHAT IT WANTS. To see the level: the nearest sector it has not been in.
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

#define DOUBT_TICS   24          // how long the bot hesitates before the fork
#define STUCK_TICS   70          // x2: tics without getting closer before giving a room up

typedef struct { int sector, x, y, p0, np; } cell_t;
typedef struct { int a, b, line, mx, my, cost; } port_t;

static cell_t *cells;
static port_t *ports;
static int    *adj;              // per cell: the portals touching it
static int     ncells, nports;
static int     doorceil[NAV_MAXSEC];   // open ceiling of a door sector, or INT_MIN

// The bot's whole state: copied by every fork, hashed into the equivalence.
static struct
{
    uint8_t  visited[NAV_MAXSEC];
    uint8_t  ceded[NAV_MAXSEC];  // rooms its other self went to
    int      goal;               // sector it is heading for, -1 = choosing
    int      doubt;              // tics of hesitation left
    int      opt[NAV_MAXOPT], nopt;
    int      depth;              // how many times it has diverged
    uint32_t lineage;            // which way it went at each divergence
    int      best_d, best_t;      // closest it has got to its goal, and since when
    int      reached;            // set the tic it reaches its goal (a merge checkpoint)
} nb;

// ---------------------------------------------------------------- loading

int Nav_Load(void)
{
    int lump = W_CheckNumForName("MVNAV"), len, i, pass;
    char *text;

    if (lump < 0)
        return 0;
    len = W_LumpLength(lump);
    text = malloc(len + 1);
    memcpy(text, W_CacheLumpNum(lump, PU_STATIC), len);
    text[len] = 0;
    for (i = 0; i < NAV_MAXSEC; i++)
        doorceil[i] = INT_MIN;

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
                }
                np++;
            }
            else if (p[0] == 'D' && sscanf(p + 1, "%d %d", &a, &b) == 2 && a >= 0 && a < NAV_MAXSEC)
                doorceil[a] = b;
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

    memset(&nb, 0, sizeof(nb));
    nb.goal = -1;
    return 1;
}

// ---------------------------------------------------------------- passability

static int cur_cell(mobj_t *mo)
{
    return (int)(R_PointInSubsector(mo->x, mo->y) - subsectors);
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

// may the marine go from cell a into cell b, through portal q?
static int passable(int a, int b, port_t *q)
{
    int sa = cells[a].sector, sb = cells[b].sector;
    fixed_t fa, fb, top;

    if (q->line < 0)
        return 1;
    if (lines[q->line].flags & ML_BLOCKING)
        return 0;
    fa = sectors[sa].floorheight;
    fb = sectors[sb].floorheight;
    top = ceil_of(sa) < ceil_of(sb) ? ceil_of(sa) : ceil_of(sb);
    return fb - fa <= 24 * FRACUNIT && top - (fa > fb ? fa : fb) >= 56 * FRACUNIT;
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
    }
}

// the first two portals on the way from the Dijkstra source to cell g
static void first_steps(int g, int *p1, int *p2)
{
    int c = g, last = -1, before = -1;

    *p1 = *p2 = -1;
    while (prevc[c] >= 0)
    {
        before = last;
        last = prevp[c];
        c = prevc[c];
    }
    *p1 = last;
    *p2 = before;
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

static short turn_to(mobj_t *mo, fixed_t x, fixed_t y, int *deg)
{
    angle_t want = R_PointToAngle2(mo->x, mo->y, x, y);
    int32_t delta = (int32_t)(want - mo->angle);
    int turn = delta >> 16;

    *deg = abs((int)((int64_t) delta * 180 / 0x80000000LL));
    if (turn > 1280) turn = 1280;
    if (turn < -1280) turn = -1280;
    return (short) turn;
}

// ---------------------------------------------------------------- choosing

// Rank the rooms it may want; fill opt[] with the best and, if it is in doubt,
// the runner-up. Returns how many options it is torn between (0: nothing left).
static int choose(int here)
{
    int s, c, b1 = -1, b2 = -1, d1 = INT_MAX, d2 = INT_MAX, pass;

    for (pass = 0; pass < 2 && b1 < 0; pass++)          // ceded rooms only as a last resort
        for (s = 0; s < numsectors && s < NAV_MAXSEC; s++)
        {
            int d;

            if (nb.visited[s] || (!pass && nb.ceded[s]))
                continue;
            c = best_cell_of(s);
            if (c < 0)
                continue;
            d = dist[c];
            if (d < d1)
            {
                d2 = d1; b2 = b1;
                d1 = d; b1 = s;
            }
            else if (d < d2)
            {
                d2 = d;
                b2 = s;
            }
        }
    if (b1 < 0)
        return 0;
    nb.opt[0] = b1;
    nb.nopt = 1;
    // doubt: the runner-up is nearly as near, and the way there leaves from here
    // in another direction
    if (b2 >= 0 && d2 <= d1 + d1 / 4 + 96)
    {
        int p1a, p1b, p2a, p2b;
        first_steps(best_cell_of(b1), &p1a, &p1b);
        first_steps(best_cell_of(b2), &p2a, &p2b);
        if (p1a != p2a)
        {
            nb.opt[1] = b2;
            nb.nopt = 2;
        }
    }
    (void) here;
    return nb.nopt;
}

void Nav_Take(int option, int k)
{
    int i;

    if (option >= nb.nopt)
        option = 0;
    nb.goal = nb.opt[option];
    if (k > 1)
    {
        for (i = 0; i < nb.nopt; i++)
            if (i != option)
                nb.ceded[nb.opt[i]] = 1;    // that one is my other self's
        if (nb.depth < 32)
            nb.lineage |= (uint32_t) option << nb.depth;
        nb.depth++;
    }
    nb.doubt = 0;
    nb.nopt = 0;
    nb.best_d = INT_MAX;
    nb.best_t = 0;
}

// ---------------------------------------------------------------- one tic

int Nav_Think(ticcmd_t *cmd, mobj_t *target, int *k)
{
    mobj_t *mo = players[0].mo;
    int here, deg, p1, p2;

    memset(cmd, 0, sizeof(*cmd));
    *k = 0;
    if (players[0].health <= 0)
        return NAVEV_DEAD;

    here = cur_cell(mo);
    if (cells[here].sector >= 0 && cells[here].sector < NAV_MAXSEC)
        nb.visited[cells[here].sector] = 1;

    if (target)
    {
        cmd->angleturn = turn_to(mo, target->x, target->y, &deg);
        if (deg < 4)
            cmd->buttons |= BT_ATTACK;
        nb.best_t = 0;          // fighting is not being stuck
        return NAVEV_NONE;
    }

    if (nb.goal >= 0 && nb.visited[nb.goal])
    {
        nb.goal = -1;
        return NAVEV_JOIN;          // a checkpoint: equivalent worlds may merge here
    }

    dijkstra(here);

    if (nb.doubt > 0)
    {
        // hesitate: look toward one option, then the other
        int which = nb.doubt > DOUBT_TICS / 2 ? 0 : 1, c = best_cell_of(nb.opt[which]);
        if (c >= 0)
        {
            first_steps(c, &p1, &p2);
            if (p1 >= 0)
                cmd->angleturn = turn_to(mo, ports[p1].mx * FRACUNIT, ports[p1].my * FRACUNIT, &deg);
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
        int n = choose(here);
        if (n == 0)
            return NAVEV_NONE;      // nothing left it can reach
        if (n == 1)
        {
            Nav_Take(0, 1);
        }
        else
        {
            nb.doubt = DOUBT_TICS;
            return NAVEV_DOUBT;
        }
    }

    {
        int g = best_cell_of(nb.goal);
        port_t *q;
        fixed_t tx, ty;

        if (g < 0)                  // unreachable now (a door shut, a floor rose)
        {
            nb.visited[nb.goal] = 1;
            nb.goal = -1;
            return NAVEV_NONE;
        }
        first_steps(g, &p1, &p2);
        if (p1 < 0)
            return NAVEV_NONE;
        q = &ports[p1];
        tx = q->mx * FRACUNIT;
        ty = q->my * FRACUNIT;
        // look one portal ahead once the next one is close: smoother corners
        if (p2 >= 0 && P_AproxDistance(tx - mo->x, ty - mo->y) < 48 * FRACUNIT)
        {
            tx = ports[p2].mx * FRACUNIT;
            ty = ports[p2].my * FRACUNIT;
        }
        cmd->angleturn = turn_to(mo, tx, ty, &deg);

        // Progress, not motion: if it has not got closer to its goal for a while
        // (orbiting a ledge, pushing a door that will not open), it gives that
        // room up.
        if (dist[g] < nb.best_d - 16)
        {
            nb.best_d = dist[g];
            nb.best_t = 0;
        }
        else if (++nb.best_t >= STUCK_TICS * 2)
        {
            nb.visited[nb.goal] = 1;
            nb.goal = -1;
            return NAVEV_NONE;
        }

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
                port_t *d = &ports[steps[i]];
                int dc = cells[d->a].sector == cells[d->b].sector ? -1
                       : (closed_door(cells[d->a].sector) ? d->a : closed_door(cells[d->b].sector) ? d->b : -1);
                fixed_t dd = P_AproxDistance(d->mx * FRACUNIT - mo->x, d->my * FRACUNIT - mo->y);

                if (d->line >= 0 && dc >= 0 && dd < 112 * FRACUNIT)
                {
                    cmd->angleturn = turn_to(mo, d->mx * FRACUNIT, d->my * FRACUNIT, &deg);
                    if (dd > 36 * FRACUNIT && deg < 20)
                        cmd->forwardmove = 0x10;
                    if (dd < 62 * FRACUNIT && (leveltime & 3) == 0)
                        cmd->buttons |= BT_USE;
                    return NAVEV_NONE;
                }
            }
        }
        // turn in place when the way is well off to the side: no orbiting
        cmd->forwardmove = deg < 30 ? 0x32 : deg < 60 ? 0x19 : 0;
    }
    return NAVEV_NONE;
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
    if (nb.goal >= 0 && nb.visited[nb.goal])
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
