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

typedef struct
{
    int      n;                      // slots in use
    int      status[MVD_SLOTS_MAX];
    int      twin[MVD_SLOTS_MAX], parent[MVD_SLOTS_MAX];
    int      want[MVD_SLOTS_MAX];    // coordinator: 1 draw the view, 2 the automap
    int      buf[MVD_SLOTS_MAX];     // the last finished frame (-1: none yet)
    int      pal[MVD_SLOTS_MAX];
    int      screen_cols[MVD_SLOTS_MAX];   // how many pixels of screen the last frame showed
    fixed_t  x[MVD_SLOTS_MAX], y[MVD_SLOTS_MAX];
    angle_t  ang[MVD_SLOTS_MAX];
    uint8_t  frame[MVD_SLOTS_MAX][2][FW * FH];
} mvd_t;

static mvd_t  *D;
static int     on, window, watched, manual_map = -1, manual_watch, collapse_at = -1, stop;
static FILE   *rec;
static pixel_t comp[FW * FH];
static byte   *playpal;
static char    note[80];
static int     note_from, note_until, shown_twin = -1;

// The picture is a row of strips, one per world shown: each strip is the
// middle of that world's view. One strip, normally; at a fork the view tears in
// two; before a collapse it opens into every living world, and at the collapse
// the others close into the survivor.
#define MAXSTRIP 8
#define FULL     256
static struct { int slot, wt, target; } strip[MAXSTRIP];
static int nstrip, split_until, fold_tic = -1, fold_done = -1, fold_n;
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
    int lump = W_CheckNumForName("MVSCREEN"), len, i;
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
                   "-vf scale=1280:960:flags=neighbor -c:v libx264 -preset veryfast -crf 18 -pix_fmt yuv420p '%s'",
                   FW, FH, myargv[p + 1]);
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
        D->twin[i] = D->parent[i] = -1;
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
    D->screen_cols[me] = screen_cols;
    D->buf[me] = tic & 1;
}

void MVD_Timeline(int me, int tic)
{
    mobj_t *mo = players[0].mo;

    if (!on)
        return;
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

static int strip_of(int slot)
{
    int i;
    for (i = 0; i < nstrip; i++)
        if (strip[i].slot == slot)
            return i;
    return -1;
}

// show this world (in slot order), opening from nothing
static void strip_open(int slot)
{
    int i, j;

    if ((i = strip_of(slot)) >= 0)
    {
        strip[i].target = FULL;
        return;
    }
    if (nstrip == MAXSTRIP)
    {
        // full: it takes over the last strip that is not the watched world
        for (i = nstrip - 1; i > 0 && strip[i].slot == watched; i--)
            ;
        strip[i].slot = slot;
        strip[i].target = FULL;
        return;
    }
    for (i = 0; i < nstrip && strip[i].slot < slot; i++)
        ;
    for (j = nstrip; j > i; j--)
        strip[j] = strip[j - 1];
    strip[i].slot = slot;
    strip[i].wt = 0;
    strip[i].target = FULL;
    nstrip++;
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
                if (slot == watched && !(fold_tic >= 0 && tic >= fold_tic - 70))
                {
                    strip_open(slot);
                    strip_open(other);   // the view tears in two
                    split_until = tic + 105;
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
            if (strip_of(slot) >= 0)
                strip[strip_of(slot)].target = 0;   // the same picture as its twin: it closes
            if (slot == watched || slot == D->twin[watched]) say(tic, "TIMELINE %d MERGED INTO %d", slot, other);
            break;
        case MVD_COLLAPSE:              // slot collapsed into `other`
            D->status[slot] = ST_GONE;
            if (fold_done != tic)
                fold_n = 1;
            fold_n++;
            fold_done = tic;
            if (strip_of(slot) >= 0)
                strip[strip_of(slot)].target = 0;   // frozen on its last frame, it closes
            strip_open(other);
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
    int i, j, t = D->twin[s];

    if (t < 0 || D->status[t] != ST_LIVE)
        return 0;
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
    int s, i, from = watched, best = -1, bestc = 2500;

    if (watched < nslots && live[watched]
        && (tic < split_until || (fold_tic >= 0 && tic >= fold_tic - 70) || tic < fold_done + 175))
    {
        nscout = 0;
        shot_start = tic;
        watching_screen = 0;
        screen_until = 0;
        return;                 // the strips tell the story now: no cuts
    }
    if (watched < nslots && live[watched])
    {
        if (D->buf[watched] >= 0 && D->screen_cols[watched] >= 1200)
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
                say(tic, "TIMELINE %d, LOOKING INTO TIMELINE %d", best, D->twin[best]);
                shown_twin = D->twin[best];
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
    if ((fold_tic >= 0 && tic >= fold_tic - 70) || tic < split_until || nstrip > 1)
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

    // the strips: before a collapse, every living world (up to eight); after a
    // fork, until split_until, the two; otherwise only the one watched
    if (fold_tic >= 0 && tic >= fold_tic - 70 && tic < fold_tic)
    {
        int k = 0;
        strip_open(watched);
        for (s = 0; s < nslots && nstrip < MAXSTRIP; s++)
            if (live[s] && s != watched && ++k)
                strip_open(s);
    }
    else
        for (s = 0; s < nstrip; s++)
            if (strip[s].slot != watched && (tic >= split_until || !live[strip[s].slot]))
                strip[s].target = 0;
    strip_open(watched);
    for (s = 0; s < nstrip; s++)
        if (strip[s].slot < nslots && live[strip[s].slot] && strip[s].slot != watched)
            D->want[strip[s].slot] = 1;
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

void MVD_AfterTic(int tic, const int *live, int nslots)
{
    static int last_ms;
    int n = 0, s, b = D ? D->buf[watched] : -1;
    char line[64];

    if (!on)
        return;
    for (s = 0; s < nslots; s++)
        n += live[s];
    // ease the strips' widths, drop the closed ones
    for (s = 0; s < nstrip; s++)
    {
        int d = strip[s].target - strip[s].wt;
        strip[s].wt += d > 18 ? 18 : d < -18 ? -18 : d;
    }
    for (s = 0; s < nstrip; )
        if (strip[s].wt == 0 && strip[s].target == 0 && strip[s].slot != watched)
        {
            int j;
            for (j = s; j < nstrip - 1; j++)
                strip[j] = strip[j + 1];
            nstrip--;
        }
        else
            s++;
    if (nstrip <= 1)
    {
        if (b >= 0)
            memcpy(comp, D->frame[watched][b], sizeof(comp));
        else
            memset(comp, 0, sizeof(comp));
    }
    else
    {
        // smoothstep each weight, share out the width, copy the middle of each view
        int e[MAXSTRIP], tot = 0, x0 = 0, i;
        for (i = 0; i < nstrip; i++)
        {
            int w = strip[i].wt;
            e[i] = w * w * (3 * FULL - 2 * w) / (FULL * FULL);
            tot += e[i];
        }
        for (i = 0; i < nstrip; i++)
        {
            int w = tot ? (i == nstrip - 1 ? FW - x0 : FW * e[i] / tot) : 0, y, x;
            int sb = D->buf[strip[i].slot];
            const uint8_t *src = sb >= 0 ? D->frame[strip[i].slot][sb] : NULL;
            int sx = FW / 2 - w / 2;
            for (y = 0; y < FH; y++)
                for (x = 0; x < w; x++)
                    comp[y * FW + x0 + x] = src ? src[y * FW + sx + x] : 0;
            if (i && w > 0)
                for (y = 0; y < FH; y++)
                    comp[y * FW + x0] = 4;      // the seam
            x0 += w;
        }
    }
    // the first time a screen fills a good part of the view, say whose world it shows
    if (b >= 0 && D->screen_cols[watched] >= 2500 && D->twin[watched] >= 0 && D->twin[watched] != shown_twin)
    {
        shown_twin = D->twin[watched];
        say(tic, "ON THE SCREEN: TIMELINE %d", shown_twin, 0);
    }
    // what was shown: tic, timeline, a screen shot?, automap?, screen pixels on view
    if (dirlog)
        fprintf(dirlog, "%d %d %d %d %d %d\n", tic, watched, watching_screen, D->want[watched] == 2,
                b >= 0 ? D->screen_cols[watched] : 0, nstrip);
    V_UseBuffer(comp);
    M_snprintf(line, sizeof(line), "TIMELINE %d   %d WORLD%s", watched, n, n == 1 ? "" : "S");
    text(2, 2, line);
    if (tic >= note_from && tic < note_until)
        text(2, 12, note);
    if (note[40] && tic >= note_until && tic < note_until + 105)
        text(2, 12, note + 40);
    else if (note[40] && tic >= note_until + 105)
        note[40] = 0;
    V_RestoreBuffer();

    if (rec)
    {
        static uint8_t rgb[FW * FH * 3];
        const byte *pal = playpal + 768 * (b >= 0 ? D->pal[watched] : 0);
        for (s = 0; s < FW * FH; s++)
            memcpy(rgb + 3 * s, pal + 3 * comp[s], 3);
        fwrite(rgb, sizeof(rgb), 1, rec);
    }
    if (window)
    {
        int now;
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
