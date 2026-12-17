//
// The multiverse, watched from inside.
//
// -mvdemo opens a window on one timeline and lets it be watched as Doom: its
// own view, status bar and automap. Each timeline draws its own frame, in its
// own process, into shared memory; the coordinator only shows it.
//
//   - The automap (Tab) shows the other timelines' marines: green, the one this
//     world last forked from or into (its twin); grey, the others; a blue cross
//     where one died. This world's own marine is white. Rooms come from the bot's memory, so at a collapse the
//     survivor's map fills in with every room its other selves saw.
//   - Screens on the walls (placed by tools/screens.py) show the twin's view, live:
//     glowing rectangles drawn over the wall, column by column, in perspective.
//     Static once the twin is dead; its last frame once it has left the level;
//     black once it has merged or collapsed away. The twin's own screens show
//     this world, a tic late: a hall of mirrors between two universes. The bot
//     glances at the screens it passes (mv_nav.c), and the director cuts to a
//     timeline that is looking at one.
//
// Keys: Tab automap, left/right another timeline, A back to the automatic
// director, Esc quit. -mvrecord FILE.mp4 records the director's cut instead
// (through ffmpeg), as fast as it can render; -mvdirlog FILE writes what the
// director showed, tic by tic (tools/cut_highlights.py cuts a reel from it).
//
// Drawing changes nothing the game runs on: NetUpdate, the one renderer call
// that reaches game input, is off (singletics), and nothing the renderer writes
// is in the equivalence hash. Events of a run are the same with or without it.
//

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/mman.h>

#include "doomdef.h"
#include "doomstat.h"
#include "d_event.h"
#include "d_loop.h"
#include "i_system.h"
#include "i_timer.h"
#include "i_video.h"
#include "m_argv.h"
#include "m_misc.h"
#include "r_local.h"
#include "r_draw.h"
#include "p_local.h"
#include "r_data.h"
#include "st_stuff.h"
#include "hu_stuff.h"
#include "am_map.h"
#include "v_video.h"
#include "w_wad.h"
#include "i_swap.h"
#include "z_zone.h"
#include "doomkeys.h"
#include "mv_nav.h"
#include "mv_demo.h"

#define FW SCREENWIDTH
#define FH SCREENHEIGHT

enum { ST_NONE, ST_LIVE, ST_DEAD, ST_EXIT, ST_MERGED, ST_GONE };
#define MAXGH 384

typedef struct
{
    int      n;                      // slots in use
    int      status[MVD_SLOTS_MAX];
    int      twin[MVD_SLOTS_MAX], parent[MVD_SLOTS_MAX];
    int      want[MVD_SLOTS_MAX];    // coordinator: 1 draw the view, 2 the automap
    int      buf[MVD_SLOTS_MAX];     // the last finished frame (-1: none yet)
    int      pal[MVD_SLOTS_MAX];
    int      screen_cols[MVD_SLOTS_MAX];   // how many pixels of screen the last frame showed
    int      doubt[MVD_SLOTS_MAX];   // its bot is hesitating (a fork may follow)
    int      ghost_of[MVD_SLOTS_MAX];   // whose ghosts its last frame showed (-1: none)
    fixed_t  x[MVD_SLOTS_MAX], y[MVD_SLOTS_MAX];
    angle_t  ang[MVD_SLOTS_MAX];
    uint8_t  frame[MVD_SLOTS_MAX][2][FW * FH];
    // what each world holds, published every tic (double-buffered by tic & 1):
    // its marine and its monsters, for the twin's ghosts
    int      ghtic[MVD_SLOTS_MAX][2], ngh[MVD_SLOTS_MAX][2];
    struct ghost_s { int id, type, alive, sprite, frame; fixed_t x, y, z; angle_t angle; }
             gh[MVD_SLOTS_MAX][2][MAXGH];
} mvd_t;

static mvd_t  *D;
static int     on, window, watched, manual_map = -1, manual_watch, collapse_at = -1, stop;
static FILE   *rec;
static pixel_t comp[FW * FH];
static byte   *playpal;
static char    note[80];
static int     note_from, note_until, shown_twin = -1;

// The picture is made of panels, one per world shown. Normally one, filling
// the frame. At a fork of the watched world it is cut down the middle: both
// halves are still the same picture (the new world is a copy), then each slides
// outward and zooms out until it shows its own world whole, at half width. A few
// seconds later the kept one widens back to the full frame and the other slides
// off its edge. Before a collapse it opens into every living world (up to
// eight); at the collapse the others are squeezed out and the survivor widens
// back. A panel is a rectangle of the picture and, inside it, where the world's
// view sits and how big: every one of these eases toward where it is going.
#define OW       1280               // the picture is made at the recording's size
#define OH       960
#define MAXCELL  8
enum { X0, X1, Y0, Y1, CX, CY, SC, NP };   // edges, the view's centre, its zoom
typedef struct
{
    int   slot, shown, into, fresh;  // into: the panel it is squeezed out by (-1: the watched one)
    float p[NP], v[NP], t[NP];       // now, speed, target
} cell_t;
static cell_t cell[MAXCELL];
static int    ncell, fork_until, fold_tic = -1, fold_done = -1, fold_n, last_watched = -1;
static uint8_t out[OW * OH], outpal[OW * OH], ovl[FW * FH];   // the picture, and each pixel's palette
static FILE   *dirlog;
extern pixel_t *ylookup[];               // r_draw.c
extern int      columnofs[];

// the screens on the walls (the MVSCREEN lump)
#define MVD_MAXSCR 16
static struct { int line, side, u0, u1; fixed_t z0, z1, cx, cy; } scr[MVD_MAXSCR];
static int  nscr;
static int *side_screen;            // per sidedef: its screen, or -1
int         mvd_wall_screen = -1;

static void load_screens(void)
{
    int lump = M_CheckParm("-mvnoscreens") ? -1 : W_CheckNumForName("MVSCREEN"), len, i;
    char *t, *q;

    nscr = 0;
    if (lump < 0)
        return;
    len = W_LumpLength(lump);
    t = Z_Malloc(len + 1, PU_STATIC, NULL);
    memcpy(t, W_CacheLumpNum(lump, PU_STATIC), len);
    t[len] = 0;
    side_screen = Z_Malloc(numsides * sizeof(int), PU_STATIC, NULL);
    for (i = 0; i < numsides; i++)
        side_screen[i] = -1;
    for (q = t; q && *q && nscr < MVD_MAXSCR; q = strchr(q, '\n') ? strchr(q, '\n') + 1 : NULL)
    {
        int ln, sd, u0, u1, z0, z1;
        if (sscanf(q, "screen %d %d %d %d %d %d", &ln, &sd, &u0, &u1, &z0, &z1) == 6
            && ln >= 0 && ln < numlines && sd >= 0 && sd < numsides)
        {
            line_t *l = &lines[ln];
            fixed_t len2 = P_AproxDistance(l->dx, l->dy), u = (u0 + u1) / 2 * FRACUNIT;
            scr[nscr].line = ln; scr[nscr].side = sd; scr[nscr].u0 = u0; scr[nscr].u1 = u1;
            scr[nscr].z0 = z0 * FRACUNIT; scr[nscr].z1 = z1 * FRACUNIT;
            scr[nscr].cx = l->v1->x + FixedMul(FixedDiv(l->dx, len2), u);
            scr[nscr].cy = l->v1->y + FixedMul(FixedDiv(l->dy, len2), u);
            side_screen[sd] = nscr++;
        }
    }
    Z_Free(t);
}

int MVD_On(void) { return on; }

int MVD_Init(int slots)
{
    int p, i;

    if (slots > MVD_SLOTS_MAX)
        slots = MVD_SLOTS_MAX;
    window = M_CheckParm("-mvdemo") > 0;
    if ((p = M_CheckParmWithArgs("-mvrecord", 1)))
    {
        char cmd[1024];
        M_snprintf(cmd, sizeof(cmd), "ffmpeg -loglevel error -y -f rawvideo -pix_fmt rgb24 -s %dx%d -r 35 -i - "
                   "-c:v libx264 -preset veryfast -crf 18 -pix_fmt yuv420p '%s'",
                   OW, OH, myargv[p + 1]);
        rec = popen(cmd, "w");
        if (!rec)
            I_Error("mv: cannot start ffmpeg");
    }
    if (!window && !rec)
        return 0;
    if ((p = M_CheckParmWithArgs("-mvwatch", 1)))
        watched = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvcollapse", 1)))
        collapse_at = atoi(myargv[p + 1]);
    D = mmap(NULL, sizeof(*D), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (D == MAP_FAILED)
        I_Error("mv: no shared memory for the demo");
    for (i = 0; i < MVD_SLOTS_MAX; i++)
    {
        D->twin[i] = D->parent[i] = D->ghost_of[i] = -1;
        D->buf[i] = -1;
    }
    D->status[0] = ST_LIVE;
    D->n = 1;
    singletics = true;          // the renderer must not poll for input or network tics
    load_screens();
    if ((p = M_CheckParmWithArgs("-mvdirlog", 1)))
        dirlog = fopen(myargv[p + 1], "w");
    playpal = W_CacheLumpName("PLAYPAL", PU_STATIC);
    on = 1;
    return 1;
}

// ---------------------------------------------------------------- in a timeline

static int me_now;
static int ghost_tic = -1;              // the tic being drawn, for MVD_AddGhosts
static int screen_cols;                 // pixels of screen drawn in this frame
static const uint8_t *tw_frame;         // what the screens show this frame
static int tw_state;
static uint32_t noise = 2463534242u;

int MVD_ScreenOfSide(int side)
{
    return side_screen && D ? side_screen[side] : -1;
}

// One column of a screen: where its top and bottom edges project for this
// column of the wall, the twin's frame between them - full bright, a screen
// glows - and a rim lit like the wall around it.
void MVD_ScreenColumn(int i, int x, int u, int yl, int yh, fixed_t scale)
{
    int64_t top, bot;
    int y, y0, y1, fu, col, w = scr[i].u1 - scr[i].u0;

    if (u < scr[i].u0 || u >= scr[i].u1)
        return;
    top = (int64_t) centeryfrac - (((int64_t) (scr[i].z1 - viewz) * scale) >> FRACBITS);
    bot = (int64_t) centeryfrac - (((int64_t) (scr[i].z0 - viewz) * scale) >> FRACBITS);
    if (bot <= top)
        return;
    y0 = (int) ((top + FRACUNIT - 1) >> FRACBITS);
    y1 = (int) ((bot - 1) >> FRACBITS);
    if (y0 < yl) y0 = yl;
    if (y1 > yh) y1 = yh;
    if (y1 >= y0)
        screen_cols += y1 - y0 + 1;     // pixels of screen on view (counted as drawn)
    fu = (u - scr[i].u0) * 65536 / w;
    col = fu * FW >> 16;
    for (y = y0; y <= y1; y++)
    {
        int fv = (int) ((((int64_t) y << FRACBITS) + FRACUNIT / 2 - top) * 65536 / (bot - top));
        pixel_t *dest = ylookup[y] + columnofs[x];
        uint8_t c;

        if (fu < 4 * 65536 / w || fu > 65536 - 4 * 65536 / w || fv < 2600 || fv > 65536 - 2600)
        {
            *dest = dc_colormap[100];           // the rim
            continue;
        }
        if (tw_state == ST_DEAD)
        {
            noise ^= noise << 13; noise ^= noise >> 17; noise ^= noise << 5;
            c = 80 + (noise >> 27);             // static
        }
        else
            c = tw_frame ? tw_frame[(fv * FH >> 16) * FW + col] : 0;
        *dest = colormaps[c];                   // full bright
    }
}

// The other marines on the automap.
static void am_extras(void)
{
    int s, me = me_now;

    for (s = 0; s < D->n; s++)
        if (s != me && D->status[s] == ST_DEAD)
            AM_DrawCross(D->x[s], D->y[s], 200, 2);
    for (s = 0; s < D->n; s++)
        if (s != me && s != D->twin[me] && D->status[s] == ST_LIVE)
            AM_DrawArrow(D->x[s], D->y[s], D->ang[s], 88, 7);
    s = D->twin[me];
    if (s >= 0 && D->status[s] == ST_LIVE)
        AM_DrawArrow(D->x[s], D->y[s], D->ang[s], 112, 9);
    AM_DrawArrow(D->x[me], D->y[me], D->ang[me], 209, 9);
}

// The palette the status bar would pick: red when hurt, gold on a pickup.
static int palette_of(player_t *p)
{
    int cnt = p->damagecount, pal = 0;

    if (p->powers[pw_strength])
    {
        int bz = 12 - (p->powers[pw_strength] >> 6);
        if (bz > cnt)
            cnt = bz;
    }
    if (cnt)
    {
        pal = (cnt + 7) >> 3;
        if (pal >= 8) pal = 7;
        pal += 1;
    }
    else if (p->bonuscount)
    {
        pal = (p->bonuscount + 7) >> 3;
        if (pal >= 4) pal = 3;
        pal += 9;
    }
    else if (p->powers[pw_ironfeet] > 4 * 32 || (p->powers[pw_ironfeet] & 8))
        pal = 13;
    return pal;
}

static void render(int me, int tic, int map)
{
    static int ready;
    const uint8_t *seen;
    int i;

    if (!ready)
    {
        I_VideoBuffer = Z_Malloc(FW * FH, PU_STATIC, NULL);
        memset(I_VideoBuffer, 0, FW * FH);
        V_RestoreBuffer();
        R_SetViewSize(10, 0);           // the view, and the status bar
        R_ExecuteSetViewSize();
        AM_ExtraDrawer = am_extras;
        ready = 1;
    }
    me_now = me;
    // the map shows what this marine remembers
    if ((seen = Nav_Visited()))
        for (i = 0; i < numlines; i++)
        {
            int f = lines[i].frontsector ? (int) (lines[i].frontsector - sectors) : -1;
            int b = lines[i].backsector ? (int) (lines[i].backsector - sectors) : -1;
            if ((f >= 0 && f < NAV_MAXSEC && seen[f]) || (b >= 0 && b < NAV_MAXSEC && seen[b]))
                lines[i].flags |= ML_MAPPED;
        }
    {
        int t = D->twin[me];
        tw_state = t >= 0 ? D->status[t] : ST_NONE;
        tw_frame = (tw_state == ST_LIVE || tw_state == ST_EXIT) && D->buf[t] >= 0 ? D->frame[t][D->buf[t]] : NULL;
    }
    screen_cols = 0;
    r_ghost_pixels = 0;
    ghost_tic = tic;
    if (map)
    {
        if (!automapactive)
        {
            AM_Start();
            AM_ShowWholeMap();
        }
        AM_Drawer();
    }
    else
    {
        if (automapactive)
            AM_Stop();
        R_RenderPlayerView(&players[0]);
    }
    ST_Drawer(false, true);
    memcpy(D->frame[me][tic & 1], I_VideoBuffer, FW * FH);
    D->pal[me] = palette_of(&players[0]);
    D->screen_cols[me] = screen_cols + r_ghost_pixels;     // screen, or ghost, on view
    D->buf[me] = tic & 1;
}

// Whose ghosts a world sees: its twin, if the twin's marine is near (600
// units); otherwise the living world whose marine is nearest, if any is that
// near. Both processes (a timeline drawing, the coordinator directing) ask.
static int ghost_source(int me)
{
    int s, best = -1, t = D->twin[me];
    fixed_t bd = 600 * FRACUNIT;

    if (t >= 0 && D->status[t] == ST_LIVE
        && P_AproxDistance(D->x[t] - D->x[me], D->y[t] - D->y[me]) < bd)
        return t;
    for (s = 0; s < D->n; s++)
        if (s != me && D->status[s] == ST_LIVE)
        {
            fixed_t d = P_AproxDistance(D->x[s] - D->x[me], D->y[s] - D->y[me]);
            if (d < bd)
            {
                bd = d;
                best = s;
            }
        }
    return best;
}

// What this world holds now: its marine (id -1) and every monster, dead or
// alive, known by where and as what it was spawned - the same in every world.
static void publish(int me, int tic)
{
    thinker_t *th;
    int b = tic & 1, n = 0;

    for (th = thinkercap.next; th != &thinkercap && n < MAXGH; th = th->next)
    {
        mobj_t *m = (mobj_t *) th;
        struct ghost_s *g;
        if (th->function.acp1 != (actionf_p1) P_MobjThinker)
            continue;
        if (m != players[0].mo && !(m->flags & MF_COUNTKILL))
            continue;
        g = &D->gh[me][b][n++];
        g->id = m == players[0].mo ? -1 : ((m->spawnpoint.x & 0xffff) << 16) | (m->spawnpoint.y & 0xffff);
        g->type = m->type;
        g->alive = m->health > 0;
        g->sprite = m->sprite;
        g->frame = m->frame;
        g->x = m->x;
        g->y = m->y;
        g->z = m->z;
        g->angle = m->angle;
    }
    D->ngh[me][b] = n;
    D->ghtic[me][b] = tic;
}

// Called by the renderer between the walls and the sprites: everything of the
// twin's world (one tic ago) that differs from this world one tic ago - its
// marine, a monster alive there and dead here, or elsewhere - is projected as
// a sprite drawn in fuzz, Doom's spectre shimmer. Right after a fork the two
// worlds are identical: no ghosts; they appear as the worlds drift apart.
void MVD_AddGhosts(void)
{
    int t, b, i, j, me = me_now, nm, nt;
    struct ghost_s *mine, *theirs;

    if (!on || !D || ghost_tic < 1 || me < 0)
        return;
    t = ghost_source(me);
    D->ghost_of[me] = t;
    b = (ghost_tic - 1) & 1;
    if (t < 0 || D->status[t] != ST_LIVE
        || D->ghtic[me][b] != ghost_tic - 1 || D->ghtic[t][b] != ghost_tic - 1)
        return;
    mine = D->gh[me][b];
    theirs = D->gh[t][b];
    nm = D->ngh[me][b];
    nt = D->ngh[t][b];
    for (i = 0; i < nt; i++)
    {
        struct ghost_s *g = &theirs[i];
        static mobj_t fake;
        vissprite_t *before = vissprite_p;
        for (j = 0; j < nm; j++)
            if (mine[j].id == g->id && mine[j].type == g->type)
                break;
        if (j < nm && mine[j].alive == g->alive
            && abs(mine[j].x - g->x) < 8 * FRACUNIT && abs(mine[j].y - g->y) < 8 * FRACUNIT)
            continue;                   // the same here: nothing to see
        if (P_AproxDistance(g->x - viewx, g->y - viewy) < 64 * FRACUNIT)
            continue;                   // standing in the camera: a blur, not a ghost
        memset(&fake, 0, sizeof(fake));
        fake.x = g->x;
        fake.y = g->y;
        fake.z = g->z;
        fake.angle = g->angle;
        fake.sprite = g->sprite;
        fake.frame = g->frame & ~FF_FULLBRIGHT;
        fake.flags = MF_SHADOW;
        R_ProjectSprite(&fake);
        if (vissprite_p != before)
            vissprite_p[-1].ghost = 1;
    }
}

void MVD_Timeline(int me, int tic)
{
    mobj_t *mo = players[0].mo;

    if (!on)
        return;
    D->doubt[me] = Nav_Doubting();
    publish(me, tic);
    if (mo)
    {
        D->x[me] = mo->x;
        D->y[me] = mo->y;
        D->ang[me] = mo->angle;
    }
    if (D->want[me] && gamestate == GS_LEVEL && mo)
        render(me, tic, D->want[me] == 2);
}

// ---------------------------------------------------------------- the coordinator

void MVD_Start(void)
{
    if (!on || !window)
        return;
    I_SetWindowTitle("Doom multiverse");
    I_GraphicsCheckCommandLine();
    I_InitGraphics();
    I_SetPalette(playpal);
}

static void say(int tic, const char *fmt, int a, int b)
{
    M_snprintf(note, sizeof(note), fmt, a, b);
    note_from = tic;
    note_until = tic + 105;
}

static int cell_of(int slot)
{
    int i;
    for (i = 0; i < ncell; i++)
        if (cell[i].slot == slot)
            return i;
    return -1;
}

// show this world, in slot order; a new cell starts as a bud, born where it belongs
static int cell_show(int slot)
{
    int i, j;

    if ((i = cell_of(slot)) >= 0)
    {
        cell[i].shown = 1;
        cell[i].into = -1;
        return i;
    }
    if (ncell == MAXCELL)
    {
        // full: it takes over the last cell that is not the watched world
        for (i = ncell - 1; i > 0 && cell[i].slot == watched; i--)
            ;
        cell[i].slot = slot;
        cell[i].shown = 1;
        cell[i].into = -1;
        return i;
    }
    for (i = 0; i < ncell && cell[i].slot < slot; i++)
        ;
    for (j = ncell; j > i; j--)
        cell[j] = cell[j - 1];
    memset(&cell[i], 0, sizeof(cell[i]));
    cell[i].slot = slot;
    cell[i].shown = 1;
    cell[i].into = -1;
    cell[i].fresh = 1;              // opens from nothing where it belongs
    ncell++;
    return i;
}

static void cell_hide(int slot, int into)
{
    int i = cell_of(slot);
    if (i >= 0)
    {
        cell[i].shown = 0;
        cell[i].into = into;
    }
}

void MVD_FoldAt(int tic)
{
    fold_tic = tic;
}

void MVD_FoldResult(int into, int worlds, int rooms, int kills)
{
    if (!on)
        return;
    say(fold_done, "FOLD: %d WORLDS INTO TIMELINE %d", worlds, into);
    note_until = fold_done + 70;
    M_snprintf(note + 40, sizeof(note) - 40, "IT REMEMBERS %d ROOMS MORE, %d MORE DEAD", rooms, kills);
}

void MVD_Event(int tic, int kind, int slot, int other)
{
    if (!on)
        return;
    switch (kind)
    {
        case MVD_FORK:                  // slot forked, `other` is a new world
            D->status[other] = ST_LIVE;
            D->parent[other] = slot;
            D->twin[other] = slot;
            if (D->twin[slot] < 0 || D->parent[D->twin[slot]] != slot || D->twin[slot] < other - 1)
                D->twin[slot] = other;
            if (other + 1 > D->n)
                D->n = other + 1;
            if (slot == watched || D->twin[watched] == other)
            {
                say(tic, "FORK: TIMELINE %d WENT THE OTHER WAY", other, 0);
                if (slot == watched && !(fold_tic >= 0 && tic >= fold_tic - 70) && cell_of(slot) >= 0)
                {
                    // cut down the middle: the new world takes the right half
                    // of the very same picture (it is a copy), then each half
                    // slides out and completes its own view
                    cell_t m = cell[cell_of(slot)];
                    float mid = (m.p[X0] + m.p[X1]) / 2;
                    int a, b;
                    cell_show(other);
                    a = cell_of(slot);
                    b = cell_of(other);
                    cell[a] = m;
                    cell[b] = m;
                    cell[b].slot = other;
                    cell[a].p[X1] = cell[b].p[X0] = mid;
                    fork_until = tic + 140;
                }
            }
            break;
        case MVD_DEATH:
            D->status[slot] = ST_DEAD;
            if (slot == watched) say(tic, "TIMELINE %d DIED", slot, 0);
            else if (slot == D->twin[watched]) say(tic, "TIMELINE %d DIED", slot, 0);
            break;
        case MVD_EXIT:
            D->status[slot] = ST_EXIT;
            if (slot == watched || slot == D->twin[watched]) say(tic, "TIMELINE %d LEFT THE LEVEL", slot, 0);
            break;
        case MVD_MERGE:
            D->status[slot] = ST_MERGED;
            cell_hide(slot, other);     // the same picture as its twin: they fuse
            if (slot == watched || slot == D->twin[watched]) say(tic, "TIMELINE %d MERGED INTO %d", slot, other);
            break;
        case MVD_COLLAPSE:              // slot collapsed into `other`
            D->status[slot] = ST_GONE;
            if (fold_done != tic)
                fold_n = 1;
            fold_n++;
            fold_done = tic;
            cell_hide(slot, other);     // frozen on its last frame, it fuses into the survivor
            cell_show(other);
            if (slot == watched)
                watched = other;
            break;
    }
}

// Is timeline s looking at a screen - one whose twin is still alive - from
// nearby, in front of it, near the middle of its view, with no wall between?
static int segs_cross(fixed_t ax, fixed_t ay, fixed_t bx, fixed_t by, line_t *l)
{
    int64_t x1 = l->v1->x >> FRACBITS, y1 = l->v1->y >> FRACBITS, x2 = l->v2->x >> FRACBITS, y2 = l->v2->y >> FRACBITS;
    int64_t Ax = ax >> FRACBITS, Ay = ay >> FRACBITS, Bx = bx >> FRACBITS, By = by >> FRACBITS;
    int64_t d1 = (x2 - x1) * (Ay - y1) - (y2 - y1) * (Ax - x1);
    int64_t d2 = (x2 - x1) * (By - y1) - (y2 - y1) * (Bx - x1);
    int64_t e1 = (Bx - Ax) * (y1 - Ay) - (By - Ay) * (x1 - Ax);
    int64_t e2 = (Bx - Ax) * (y2 - Ay) - (By - Ay) * (x2 - Ax);
    return ((d1 < 0 && d2 > 0) || (d1 > 0 && d2 < 0)) && ((e1 < 0 && e2 > 0) || (e1 > 0 && e2 < 0));
}

static int sees_screen(int s)
{
    int i, j, t = nscr ? D->twin[s] : ghost_source(s);

    if (t < 0 || D->status[t] != ST_LIVE)
        return 0;
    // no screens: the other self's ghost - its marine - ahead, near, in plain sight
    if (!nscr)
    {
        fixed_t d = P_AproxDistance(D->x[t] - D->x[s], D->y[t] - D->y[s]);
        int32_t off = (int32_t) (R_PointToAngle2(D->x[s], D->y[s], D->x[t], D->y[t]) - D->ang[s]);
        if (d > 450 * FRACUNIT || d < 128 * FRACUNIT || abs((int) ((int64_t) off * 180 / 0x80000000LL)) > 20)
            return 0;
        for (j = 0; j < numlines; j++)
            if (!lines[j].backsector && segs_cross(D->x[s], D->y[s], D->x[t], D->y[t], &lines[j]))
                return 0;
        return 1;
    }
    for (i = 0; i < nscr; i++)
    {
        fixed_t d = P_AproxDistance(scr[i].cx - D->x[s], scr[i].cy - D->y[s]);
        int32_t off = (int32_t) (R_PointToAngle2(D->x[s], D->y[s], scr[i].cx, scr[i].cy) - D->ang[s]);
        if (d > 520 * FRACUNIT || d < 64 * FRACUNIT)
            continue;
        if (abs((int) ((int64_t) off * 180 / 0x80000000LL)) > 30)
            continue;
        if (P_PointOnLineSide(D->x[s], D->y[s], &lines[scr[i].line]) != 0)
            continue;
        for (j = 0; j < numlines; j++)
            if (j != scr[i].line && !lines[j].backsector
                && segs_cross(D->x[s], D->y[s], scr[i].cx, scr[i].cy, &lines[j]))
                break;
        if (j == numlines)
            return 1;
    }
    return 0;
}

static int next_live(int from, int dir, const int *live, int nslots)
{
    int i, s = from;

    for (i = 0; i < nslots; i++)
    {
        s = (s + dir + nslots) % nslots;
        if (live[s])
            return s;
    }
    return from;
}

// The director. A shot lasts at least four seconds. While the watched marine has
// a screen in view, it stays (and a second after). Otherwise, once the shot is
// long enough, it cuts to another timeline that has one in view. Geometry says
// who might ("scouts"); a scout then draws one frame, and the renderer counts
// how much screen it really drew - closed doors and steps hide screens that the
// geometry cannot know about. When the watched world ends it follows the twin
// (or, failing that, the nearest living ancestor, or any world).
#define SCOUTS 3
static int shot_start, watching_screen, screen_until, scout[SCOUTS], nscout;

static void direct(int tic, const int *live, int nslots)
{
    // screens: hold a shot from 1,200 pixels on view, cut for 2,500; ghosts are
    // smaller: 300 and 600
    int s, i, from = watched, best = -1, bestc = nscr ? 2500 : 600, hold = nscr ? 1200 : 300;

    if (watched < nslots && live[watched]
        && (tic < fork_until || ncell > 1 || (fold_tic >= 0 && tic >= fold_tic - 70) || tic < fold_done + 175
            || D->doubt[watched]))
    {
        nscout = 0;
        shot_start = tic;
        watching_screen = 0;
        screen_until = 0;
        return;                 // the cells tell the story now: no cuts
    }
    if (watched < nslots && live[watched])
    {
        if (D->buf[watched] >= 0 && D->screen_cols[watched] >= hold)
            screen_until = tic + 35;
        watching_screen = tic < screen_until;
        // last tic's scouts: did one really see a screen?
        for (i = 0; i < nscout; i++)
            if (live[scout[i]] && D->screen_cols[scout[i]] > bestc)
            {
                best = scout[i];
                bestc = D->screen_cols[scout[i]];
            }
        nscout = 0;
        if (!watching_screen && !manual_watch && tic - shot_start >= 140)
        {
            if (best >= 0)
            {
                watched = best;
                shot_start = tic;
                screen_until = tic + 35;
                watching_screen = 1;
                say(tic, nscr ? "TIMELINE %d, LOOKING INTO TIMELINE %d" : "TIMELINE %d SEES THE GHOST OF TIMELINE %d",
                    best, nscr ? D->twin[best] : D->ghost_of[best]);
                shown_twin = nscr ? D->twin[best] : D->ghost_of[best];
                return;
            }
            for (s = 0; s < nslots && nscout < SCOUTS; s++)
                if (live[s] && s != watched && sees_screen(s))
                    scout[nscout++] = s;
        }
        return;
    }
    nscout = 0;
    shot_start = tic;
    s = D->twin[watched];
    if (s >= 0 && s < nslots && live[s])
    {
        watched = s;
        return;
    }
    for (s = D->parent[watched]; s >= 0; s = D->parent[s])
        if (live[s])
        {
            watched = s;
            return;
        }
    for (s = 0; s < nslots; s++)
        if (live[s])
        {
            watched = s;
            return;
        }
    (void) from;
}

static int auto_map(int tic)
{
    // after a collapse, the survivor's map, with the rooms it now remembers
    if (fold_done >= 0 && tic >= fold_done + 35 && tic < fold_done + 175)
        return 1;
    if ((fold_tic >= 0 && tic >= fold_tic - 70) || tic < fork_until || ncell > 1 || D->doubt[watched])
        return 0;
    return tic % 1050 >= 280 && tic % 1050 < 385;
}

static void keys(const int *live, int nslots)
{
    event_t *ev;

    I_StartTic();
    while ((ev = D_PopEvent()) != NULL)
    {
        if (ev->type == ev_quit)
            stop = 1;
        if (ev->type != ev_keydown)
            continue;
        if (ev->data1 == KEY_ESCAPE)
            stop = 1;
        else if (ev->data1 == KEY_TAB)
            manual_map = manual_map < 0 ? 1 : !manual_map;
        else if (ev->data1 == KEY_RIGHTARROW || ev->data1 == KEY_LEFTARROW)
        {
            watched = next_live(watched, ev->data1 == KEY_RIGHTARROW ? 1 : -1, live, nslots);
            manual_watch = 1;
        }
        else if (ev->data1 == 'a')
            manual_map = -1, manual_watch = 0;
    }
}

int MVD_BeforeTic(int tic, const int *live, int nslots)
{
    int s, t, map;

    if (!on)
        return 1;
    if (window)
        keys(live, nslots);
    if (stop)
        return 0;
    direct(tic, live, nslots);
    D->n = nslots;
    for (s = 0; s < nslots; s++)
        D->want[s] = 0;
    map = manual_map >= 0 ? manual_map : auto_map(tic) && !watching_screen;

    // the cells: before a collapse, every living world (up to eight); after a
    // fork, until fork_until, the two; otherwise only the one watched
    if (fold_tic >= 0 && tic >= fold_tic - 70 && tic < fold_tic)
    {
        cell_show(watched);
        for (s = 0; s < nslots && ncell < MAXCELL; s++)
            if (live[s] && s != watched)
                cell_show(s);
    }
    else
        for (s = 0; s < ncell; s++)
            if (cell[s].slot != watched && cell[s].shown && (tic >= fork_until || !live[cell[s].slot]))
            {
                cell[s].shown = 0;
                cell[s].into = -1;
            }
    // a plain cut (the director, a key, a death): no animation
    if (watched != last_watched && ncell == 1 && cell[0].slot == last_watched && cell[0].p[SC] > 0.999f)
        cell[0].slot = watched;
    last_watched = watched;
    if (ncell == 0)
    {
        cell_show(watched);
        cell[0].fresh = 0;
        cell[0].p[X1] = OW;
        cell[0].p[Y1] = OH;
        cell[0].p[CX] = OW / 2;
        cell[0].p[CY] = OH / 2;
        cell[0].p[SC] = 1;
    }
    cell_show(watched);
    for (s = 0; s < ncell; s++)
        if (cell[s].slot < nslots && live[cell[s].slot] && cell[s].slot != watched)
            D->want[cell[s].slot] = 1;
    (void) collapse_at;

    D->want[watched] = map ? 2 : 1;
    t = D->twin[watched];
    if (t >= 0 && t < nslots && live[t])
        D->want[t] = 1;         // its frame is what this world's screens show
    for (s = 0; s < nscout; s++)
        if (!D->want[scout[s]])
            D->want[scout[s]] = 1;  // a scout: draw one frame, so we know what it sees
    return 1;
}

static void text(int x, int y, const char *s)
{
    for (; *s; s++)
    {
        int c = toupper((unsigned char) *s) - HU_FONTSTART;
        if (c < 0 || c >= HU_FONTSIZE)
        {
            x += 4;
            continue;
        }
        if (x + SHORT(hu_font[c]->width) > FW)
            break;
        V_DrawPatch(x, y, hu_font[c]);
        x += SHORT(hu_font[c]->width);
    }
}

// Where each panel is going. One: the full frame. Several: side by side, in
// two rows past three, each world's whole view at the size that fits. A hidden
// panel is squeezed to nothing toward its outer side, away from the one that
// stays, its view sliding out with it.
static void lay_out(int tic)
{
    int i, n = 0, k = 0, cols, rows, keep = cell_of(watched);
    float ch;

    for (i = 0; i < ncell; i++)
        n += cell[i].shown;
    cols = n <= 3 ? n : (n + 1) / 2;
    rows = n <= 3 ? 1 : 2;
    if (cols < 1)
        cols = 1;
    ch = (float) OH / rows;
    for (i = 0; i < ncell; i++)
    {
        cell_t *c = &cell[i];
        float *t = c->t;
        if (c->shown)
        {
            int col = k % cols, row = k / cols, inrow = row == rows - 1 ? n - cols * (rows - 1) : cols;
            float w = (float) OW / inrow, sw = w / OW, sh = ch / OH;
            t[X0] = col * w;
            t[X1] = (col + 1) * w;
            t[Y0] = row * ch;
            t[Y1] = (row + 1) * ch;
            t[CX] = (t[X0] + t[X1]) / 2;
            t[CY] = (t[Y0] + t[Y1]) / 2;
            t[SC] = sw < sh ? sw : sh;
            k++;
        }
        else
        {
            int j = c->into >= 0 ? cell_of(c->into) : keep;
            int right = j < 0 || c->p[CX] >= cell[j].p[CX];
            float edge = right ? OW : 0, half = (c->p[X1] - c->p[X0]) / 2;
            t[X0] = t[X1] = edge;
            t[Y0] = c->p[Y0];
            t[Y1] = c->p[Y1];
            t[CX] = edge + (right ? half : -half);
            t[CY] = c->p[CY];
            t[SC] = c->p[SC];
        }
        if (c->fresh)                   // opens from its own middle
        {
            int q;
            for (q = 0; q < NP; q++)
                c->p[q] = t[q];
            c->p[X0] = c->p[X1] = (t[X0] + t[X1]) / 2;
            c->fresh = 0;
        }
    }
    // critically damped springs: they ease in and out, and never overshoot
    for (i = 0; i < ncell; i++)
    {
        int q;
        for (q = 0; q < NP; q++)
        {
            const float K = 0.03f, B = 0.346f;
            cell[i].v[q] += K * (cell[i].t[q] - cell[i].p[q]) - B * cell[i].v[q];
            cell[i].p[q] += cell[i].v[q];
        }
    }
    for (i = 0; i < ncell; )
        if (!cell[i].shown && cell[i].p[X1] - cell[i].p[X0] < 2)
        {
            int j;
            for (j = i; j < ncell - 1; j++)
                cell[j] = cell[j + 1];
            ncell--;
        }
        else
            i++;
    (void) tic;
}

// a world's last frame; a new world not drawn yet shows its parent's picture
static const uint8_t *frame_of(int slot)
{
    int b = D->buf[slot];
    if (b < 0 && D->parent[slot] >= 0 && D->buf[D->parent[slot]] >= 0)
    {
        slot = D->parent[slot];
        b = D->buf[slot];
    }
    return b >= 0 ? D->frame[slot][b] : NULL;
}

static void compose(void)
{
    int i, k, x, y;

    // one panel, the full frame: a plain upscale
    if (ncell == 1 && cell[0].p[SC] > 0.999f && cell[0].p[X0] < 0.5f && cell[0].p[X1] > OW - 0.5f
        && fabsf(cell[0].p[CX] - OW / 2) < 0.5f && fabsf(cell[0].p[CY] - OH / 2) < 0.5f)
    {
        const uint8_t *f = frame_of(cell[0].slot);
        for (y = 0; y < OH; y++)
            for (x = 0; x < OW; x++)
                out[y * OW + x] = f ? f[(y * FH / OH) * FW + x * FW / OW] : 0;
        memset(outpal, D->pal[cell[0].slot], sizeof(outpal));
        return;
    }
    memset(out, 0, sizeof(out));
    memset(outpal, 0, sizeof(outpal));      // black, whatever a world's palette
    // the watched world's panel last, on top
    for (k = 0; k <= ncell; k++)
    {
        const cell_t *c;
        const uint8_t *f;
        int x0, x1, y0, y1;
        float sx, sy;

        i = k < ncell ? k : cell_of(watched);
        if (i < 0 || (k < ncell && cell[i].slot == watched))
            continue;
        c = &cell[i];
        f = frame_of(c->slot);
        x0 = (int) (c->p[X0] + 0.5f); x1 = (int) (c->p[X1] + 0.5f);
        y0 = (int) (c->p[Y0] + 0.5f); y1 = (int) (c->p[Y1] + 0.5f);
        if (x0 < 0) x0 = 0;
        if (x1 > OW) x1 = OW;
        if (y0 < 0) y0 = 0;
        if (y1 > OH) y1 = OH;
        sx = c->p[SC] * OW / FW;
        sy = c->p[SC] * OH / FH;
        for (y = y0; y < y1; y++)
        {
            int fy = (int) floorf(FH / 2 + (y - c->p[CY]) / sy);
            for (x = x0; x < x1; x++)
            {
                int fx = (int) floorf(FW / 2 + (x - c->p[CX]) / sx);
                int in = f && fx >= 0 && fx < FW && fy >= 0 && fy < FH;
                out[y * OW + x] = in ? f[fy * FW + fx] : 0;
                outpal[y * OW + x] = in ? D->pal[c->slot] : 0;    // its own pain and pickups
            }
        }
        // the seam: two white pixels where a panel meets the next
        if (x0 > 0 && x1 > x0)
            for (y = y0; y < y1; y++)
            {
                out[y * OW + x0] = out[y * OW + x0 + (x0 + 1 < OW)] = 4;
                outpal[y * OW + x0] = outpal[y * OW + x0 + (x0 + 1 < OW)] = 0;
            }
        if (y0 > 0 && x1 > x0)
            for (x = x0; x < x1; x++)
            {
                out[y0 * OW + x] = 4;
                outpal[y0 * OW + x] = 0;
            }
    }
}

void MVD_AfterTic(int tic, const int *live, int nslots)
{
    static int last_ms;
    int n = 0, s, b = D ? D->buf[watched] : -1;
    char line[64];

    if (!on)
        return;
    for (s = 0; s < nslots; s++)
        n += live[s];
    lay_out(tic);
    compose();
    // the first time a screen fills a good part of the view, say whose world it shows
    if (b >= 0 && D->screen_cols[watched] >= (nscr ? 2500 : 600)
        && (nscr ? D->twin[watched] : D->ghost_of[watched]) >= 0
        && (nscr ? D->twin[watched] : D->ghost_of[watched]) != shown_twin)
    {
        shown_twin = nscr ? D->twin[watched] : D->ghost_of[watched];
        say(tic, nscr ? "ON THE SCREEN: TIMELINE %d" : "THE GHOST: TIMELINE %d", shown_twin, 0);
    }
    // what was shown: tic, timeline, a screen shot?, automap?, screen pixels on view
    if (dirlog)
        fprintf(dirlog, "%d %d %d %d %d %d\n", tic, watched, watching_screen, D->want[watched] == 2,
                b >= 0 ? D->screen_cols[watched] : 0, ncell);
    memset(ovl, 0xff, sizeof(ovl));
    V_UseBuffer(ovl);
    M_snprintf(line, sizeof(line), "TIMELINE %d   %d WORLD%s", watched, n, n == 1 ? "" : "S");
    text(2, 2, line);
    if (tic >= note_from && tic < note_until)
        text(2, 12, note);
    if (note[40] && tic >= note_until && tic < note_until + 105)
        text(2, 12, note + 40);
    else if (note[40] && tic >= note_until + 105)
        note[40] = 0;
    V_RestoreBuffer();

    // the captions, over the picture
    {
        int y, x;
        for (y = 0; y < 24 * OH / FH; y++)
            for (x = 0; x < OW; x++)
            {
                uint8_t c = ovl[(y * FH / OH) * FW + x * FW / OW];
                if (c != 0xff)
                {
                    out[y * OW + x] = c;
                    outpal[y * OW + x] = 0;
                }
            }
    }
    if (rec)
    {
        static uint8_t rgb[OW * OH * 3];
        for (s = 0; s < OW * OH; s++)
            memcpy(rgb + 3 * s, playpal + 768 * outpal[s] + 3 * out[s], 3);
        fwrite(rgb, sizeof(rgb), 1, rec);
    }
    if (window)
    {
        int now, y, x;
        for (y = 0; y < FH; y++)
            for (x = 0; x < FW; x++)
                comp[y * FW + x] = out[(y * OH / FH) * OW + x * OW / FW];
        memcpy(I_VideoBuffer, comp, sizeof(comp));
        I_SetPalette(playpal + 768 * (b >= 0 ? D->pal[watched] : 0));
        I_FinishUpdate();
        // 35 tics a second
        now = I_GetTimeMS();
        if (last_ms && now - last_ms < 1000 / 35)
            I_Sleep(1000 / 35 - (now - last_ms));
        last_ms = I_GetTimeMS();
    }
}

void MVD_End(void)
{
    if (dirlog)
        fclose(dirlog);
    dirlog = NULL;
    if (rec)
        pclose(rec);
    rec = NULL;
}
