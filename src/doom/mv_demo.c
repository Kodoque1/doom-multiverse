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
#include "mv_trace.h"
#include "mv_demo.h"
#include "g_game.h"
#include "m_controls.h"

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
    int      name[MVD_SLOTS_MAX];    // the number it goes by: its slot, or in play mode its timeline
    int      gh_tic[MVD_SLOTS_MAX], gh_n[MVD_SLOTS_MAX], gh_diff[MVD_SLOTS_MAX], gh_drawn[MVD_SLOTS_MAX], gh_px[MVD_SLOTS_MAX], sc_px[MVD_SLOTS_MAX], sc_of[MVD_SLOTS_MAX];   // for the trace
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
static int     play_active = -1;
// play mode with a human at the keyboard (-mvplay -mvdemo, no -mvplaybot/-mvplayback)
static int     human, sw_open, sw_sel = -1, req_split, req_switch = -1, req_collapse, req_quit, c_armed = -1000;
static const int *sw_live;
static int     sw_n, cur_tic;
static int     on, window, watched, manual_map = -1, manual_watch, collapse_at = -1, stop;
static int     playing;        // play mode: the view is the played timeline's, the automap its player's (Tab)
static FILE   *rec;
static pixel_t comp[FW * FH];
static byte   *playpal;
static char    note[80];
static int     note_from, note_until, shown_twin = -1;

// The recording's picture is the fork tree, as a treemap. Every world on view
// has a tile; each fork's rectangle splits between its two branches, along its
// longer side, in proportion to their weights. A world's weight is 2^-d, d its
// distance from the watched world (the focus) in the tree, and the focus weighs
// four times all the others together: it takes 80% and the rest of the tree
// stays around it. Weights ease, so every change of focus is a smooth travel.
// One gesture per world operation: a fork opens a seam inside the forking tile
// (the halves are one picture, then diverge); a merge slides the merged tile
// onto its twin and dissolves it; a collapse crushes the others into the
// survivor; a death shows static, an exit a frozen frame, then the tile shrinks
// and its sibling takes the room. Camera operations never open a seam: before a
// collapse the weights flatten (the whole tree, evenly), and the focus moving is
// the weights moving. A small tile shows less of its world: the whole view,
// then the middle of it, then only the marine's face. The live window does none
// of this: it shows the watched world. The picture is 16:9, to fill a screen;
// the tiles split by the game's own 4:3, and a tile wider than that shows the
// view without its status bar rather than half of it.
#define OW       1920               // the picture is made at the recording's size
#define OH       1080
#define FA       (FW / (FH * 1.2f)) // the game's picture is 4:3 (its pixels are 1.2 tall)
#define VIEWH    (FH - ST_HEIGHT)   // the view, above the status bar
#define MAXNODE  (2 * MVD_SLOTS_MAX)
enum { CX, CY, KK, NP };            // the frame point at the tile's centre; output pixels per frame pixel
enum { T_LIVE, T_DEAD, T_EXIT, T_MERGED, T_CRUSHED };
static const uint8_t *frame_of(int slot);
static uint8_t still[MVD_SLOTS_MAX][FW * FH];   // a folded world's last picture
static uint8_t has_still[MVD_SLOTS_MAX];

typedef struct
{
    int   slot, a, b, up;           // a leaf: its world, else -1; children; parent
} fnode_t;
typedef struct
{
    int   on, how, since, into;     // on the tree; how it ended (T_*), when; merged into
    float x0, x1, y0, y1;           // its rectangle (from the layout, or, merged, its own)
    float w, wv;                    // eased weight
    float p[NP], v[NP];             // its view, anchored to the tile
    float sq[4];                    // crushed: the frame window it is squashed from
} tile_t;
static fnode_t tn[MAXNODE];
static int    nnode, root = -1, leaf_of[MVD_SLOTS_MAX];
static float  LW = OW, LH = OH;     // where the tree is laid out: the picture; 4:3 for the live window
static tile_t tile[MVD_SLOTS_MAX];
static int    fork_until, fork_a = -1, fork_b = -1, fold_tic = -1, fold_done = -1, fold_n, flash_until;
static uint8_t out[OW * OH], outpal[OW * OH], ovl[FW * FH];   // the picture, and each pixel's palette

// Each world's colour, everywhere it appears: its tile's border, its ghost in
// other worlds, its arrow on the automap, its name in the caption.
#define NCOL 10
// Doom's own: its marine colours (green, and the red and brown its translation
// tables make of it), six more from its palette's ramps, and its grey marine
// last (grey on the explainer's memory map means a page in several versions)
// (PLAYPAL 116, 180, 64, 161, 197, 216, 171, 252, 129, 90)
static const uint8_t col_rgb[NCOL][3] = {
    {91, 191, 79}, {203, 0, 0}, {191, 123, 75}, {235, 219, 87}, {83, 83, 255},
    {243, 115, 23}, {255, 155, 155}, {207, 0, 207}, {183, 159, 135}, {171, 171, 171}};
static uint8_t col_ix[NCOL];        // nearest palette entries
static int     col_ready;
static int name_of(int s)
{
    return D && s >= 0 && s < MVD_SLOTS_MAX ? D->name[s] : s;
}
#define COLOR_OF(s) (name_of(s) % NCOL)
static int  new_node(int slot);
static void colours(void);
static int  busy(int tic);
static FILE   *dirlog;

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
        D->name[i] = i;
        D->buf[i] = -1;
    }
    D->status[0] = ST_LIVE;
    D->n = 1;
    nnode = 0;
    root = new_node(0);
    tile[0].on = 1;
    tile[0].w = 1;
    if (window && !rec)
        LW = LH * FA;           // the live window's switcher is 4:3
    tile[0].x1 = LW;
    tile[0].y1 = LH;
    tile[0].p[KK] = LW / FW;
    tile[0].p[CX] = FW / 2;
    tile[0].p[CY] = FH / 2;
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

    // every world in its colour; its twin and itself a size larger
    colours();
    for (s = 0; s < D->n; s++)
        if (s != me && D->status[s] == ST_DEAD)
            AM_DrawCross(D->x[s], D->y[s], col_ix[COLOR_OF(s)], 2);
    for (s = 0; s < D->n; s++)
        if (s != me && D->status[s] == ST_LIVE)
            AM_DrawArrow(D->x[s], D->y[s], D->ang[s], col_ix[COLOR_OF(s)], s == D->twin[me] ? 9 : 7);
    AM_DrawArrow(D->x[me], D->y[me], D->ang[me], col_ix[COLOR_OF(me)], 10);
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
    r_ghost_raw = 0;
    ghost_tic = tic;
    D->gh_tic[me] = tic;
    D->gh_n[me] = D->gh_diff[me] = D->gh_drawn[me] = 0;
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
    D->gh_px[me] = r_ghost_raw;
    D->sc_px[me] = screen_cols;
    D->sc_of[me] = D->twin[me];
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
// a ghost's shimmer, tinted towards its world's colour (one table per colour)
static void ghost_maps(void)
{
    static int done;
    int c, i, j;

    if (done)
        return;
    for (c = 0; c < NCOL && c < 16; c++)
    {
        byte *m = Z_Malloc(256, PU_STATIC, NULL);
        for (i = 0; i < 256; i++)
        {
            int r = (playpal[3 * i] * 40 + col_rgb[c][0] * 60) / 100;
            int g = (playpal[3 * i + 1] * 40 + col_rgb[c][1] * 60) / 100;
            int bl = (playpal[3 * i + 2] * 40 + col_rgb[c][2] * 60) / 100;
            int best = 0, bd = 1 << 30;
            for (j = 0; j < 256; j++)
            {
                int dr = playpal[3 * j] - r, dg = playpal[3 * j + 1] - g, db = playpal[3 * j + 2] - bl;
                int d = dr * dr + dg * dg + db * db;
                if (d < bd) { bd = d; best = j; }
            }
            m[i] = best;
        }
        r_ghostmaps[c] = m;
    }
    done = 1;
}

void MVD_AddGhosts(void)
{
    int t, b, i, j, me = me_now, nm, nt;
    struct ghost_s *mine, *theirs;

    if (!on || !D || ghost_tic < 1 || me < 0)
        return;
    ghost_maps();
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
    D->gh_n[me] = nt;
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
        D->gh_diff[me]++;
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
        {
            vissprite_p[-1].ghost = 1 + COLOR_OF(t);        // in its own world's colour
            D->gh_drawn[me]++;
        }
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

static int new_node(int slot)
{
    fnode_t *n = &tn[nnode];
    n->slot = slot;
    n->a = n->b = n->up = -1;
    if (slot >= 0)
        leaf_of[slot] = nnode;
    return nnode++;
}

// a world forks: its leaf becomes a fork, with it and its copy beneath
static void tree_fork(int p, int c)
{
    int n, a, b;

    if (root < 0 || p >= MVD_SLOTS_MAX || !tile[p].on || nnode + 2 > MAXNODE)
        return;
    n = leaf_of[p];
    a = new_node(p);
    b = new_node(c);
    tn[n].slot = -1;
    tn[n].a = a;
    tn[n].b = b;
    tn[a].up = tn[b].up = n;
    has_still[c] = 0;
    memset(&tile[c], 0, sizeof(tile[c]));
    tile[c] = tile[p];              // the very same picture, on the same spot
    tile[c].w = tile[p].w = tile[p].w / 2;
    tile[c].wv = tile[p].wv = 0;
    {
        // the tile splits in two halves along its longer side; each half keeps
        // showing the part of the picture it covers
        tile_t *t = &tile[p];
        float w = t->x1 - t->x0, h = t->y1 - t->y0, k = t->p[KK] > 0 ? t->p[KK] : 1;
        if (w >= h * FA)
        {
            tile[p].p[CX] -= w / 4 / k;
            tile[c].p[CX] += w / 4 / k;
        }
        else
        {
            tile[p].p[CY] -= h / 4 / (1.2f * k);
            tile[c].p[CY] += h / 4 / (1.2f * k);
        }
    }
}

// a leaf leaves the tree: its sibling takes the fork's place
static void tree_remove(int s)
{
    int l = leaf_of[s], up = tn[l].up, sib, g;

    tile[s].on = 0;
    if (up < 0)
    {
        root = -1;
        return;
    }
    sib = tn[up].a == l ? tn[up].b : tn[up].a;
    g = tn[up].up;
    tn[sib].up = g;
    if (g < 0)
        root = sib;
    else if (tn[g].a == up)
        tn[g].a = sib;
    else
        tn[g].b = sib;
}

static int depth_of(int n)
{
    int d = 0;
    for (; tn[n].up >= 0; n = tn[n].up)
        d++;
    return d;
}

// distance between two leaves in the tree
static int tree_dist(int a, int b)
{
    int da = depth_of(a), db = depth_of(b), d = 0;
    while (da > db) { a = tn[a].up; da--; d++; }
    while (db > da) { b = tn[b].up; db--; d++; }
    while (a != b) { a = tn[a].up; b = tn[b].up; d += 2; }
    return d;
}

static float sum_w(int n)
{
    if (tn[n].slot >= 0)
        return tile[tn[n].slot].w;
    return sum_w(tn[n].a) + sum_w(tn[n].b);
}

// rectangles from weights: split along the longer side
static void place(int n, float x0, float x1, float y0, float y1)
{
    if (tn[n].slot >= 0)
    {
        tile_t *t = &tile[tn[n].slot];
        t->x0 = x0; t->x1 = x1; t->y0 = y0; t->y1 = y1;
        return;
    }
    {
        float wa = sum_w(tn[n].a), wb = sum_w(tn[n].b), f = wa + wb > 0 ? wa / (wa + wb) : 0.5f;
        if (x1 - x0 >= (y1 - y0) * FA)
        {
            float xm = x0 + (x1 - x0) * f;
            place(tn[n].a, x0, xm, y0, y1);
            place(tn[n].b, xm, x1, y0, y1);
        }
        else
        {
            float ym = y0 + (y1 - y0) * f;
            place(tn[n].a, x0, x1, y0, ym);
            place(tn[n].b, x0, x1, ym, y1);
        }
    }
}

static int     ntiles;              // tiles on view, for the director's log

static void colours(void)
{
    int i, j;
    if (col_ready)
        return;
    for (i = 0; i < NCOL; i++)
    {
        int best = 0, bd = 1 << 30;
        for (j = 0; j < 256; j++)
        {
            int dr = playpal[3 * j] - col_rgb[i][0], dg = playpal[3 * j + 1] - col_rgb[i][1];
            int db = playpal[3 * j + 2] - col_rgb[i][2], d = dr * dr + dg * dg + db * db;
            if (d < bd) { bd = d; best = j; }
        }
        col_ix[i] = best;
    }
    col_ready = 1;
}

void MVD_FoldAt(int tic)
{
    fold_tic = tic;
}

void MVD_FoldResult(int into, int worlds, int rooms, int kills)
{
    if (!on)
        return;
    say(fold_done, "FOLD: %d WORLDS INTO TIMELINE %d", worlds, name_of(into));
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
            tree_fork(slot, other);     // a seam opens inside its tile
            if (slot == watched || D->twin[watched] == other)
            {
                say(tic, "FORK: TIMELINE %d WENT THE OTHER WAY", name_of(other), 0);
                if (slot == watched && !(fold_tic >= 0 && tic >= fold_tic - 70))
                {
                    fork_until = tic + 105;     // both halves held, three seconds
                    fork_a = slot;
                    fork_b = other;
                }
            }
            break;
        case MVD_DEATH:
            D->status[slot] = ST_DEAD;
            if (slot < MVD_SLOTS_MAX) { tile[slot].how = T_DEAD; tile[slot].since = tic; }
            // the watched world, its twin, or the one whose ghost is on view
            if (slot == watched || slot == D->twin[watched] || slot == shown_twin)
                say(tic, "TIMELINE %d DIED", name_of(slot), 0);
            if (slot == shown_twin)
                shown_twin = -1;
            break;
        case MVD_EXIT:
            D->status[slot] = ST_EXIT;
            if (slot < MVD_SLOTS_MAX) { tile[slot].how = T_EXIT; tile[slot].since = tic; }
            if (slot == watched || slot == D->twin[watched] || slot == shown_twin)
                say(tic, "TIMELINE %d LEFT THE LEVEL", name_of(slot), 0);
            if (slot == shown_twin)
                shown_twin = -1;
            break;
        case MVD_MERGE:
            D->status[slot] = ST_MERGED;
            if (slot < MVD_SLOTS_MAX && tile[slot].on && root != leaf_of[slot])
            {
                // the same world as its twin: it slides onto it and dissolves
                tile[slot].how = T_MERGED;
                tile[slot].since = tic;
                tile[slot].into = other;
                tree_remove(slot);
            }
            if (slot == watched || slot == D->twin[watched]) say(tic, "TIMELINE %d MERGED INTO %d", name_of(slot), name_of(other));
            break;
        case MVD_COLLAPSE:              // slot collapsed into `other`
            D->status[slot] = ST_GONE;
            if (fold_done != tic)
                fold_n = 1;
            fold_n++;
            fold_done = tic;
            if (slot < MVD_SLOTS_MAX && tile[slot].on)
            {
                // crushed into the survivor: squashed from the view it showed
                tile_t *t = &tile[slot];
                const uint8_t *f = frame_of(slot);
                if (f)
                {
                    memcpy(still[slot], f, sizeof(still[slot]));
                    has_still[slot] = 1;
                }
                t->how = T_CRUSHED;
                t->since = tic;
                t->sq[0] = t->p[CX] - (t->x1 - t->x0) / 2 / t->p[KK];
                t->sq[1] = t->p[CX] + (t->x1 - t->x0) / 2 / t->p[KK];
                t->sq[2] = t->p[CY] - (t->y1 - t->y0) / 2 / (1.2f * t->p[KK]);
                t->sq[3] = t->p[CY] + (t->y1 - t->y0) / 2 / (1.2f * t->p[KK]);
            }
            flash_until = tic + 18;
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

// The director. A shot lasts at least eight seconds. While the watched marine has
// a screen in view, it stays (and a second after). Otherwise, once the shot is
// long enough, it cuts to another timeline that has one in view. Geometry says
// who might ("scouts"); a scout then draws one frame, and the renderer counts
// how much screen it really drew - closed doors and steps hide screens that the
// geometry cannot know about. When the watched world ends it follows the twin
// (or, failing that, the nearest living ancestor, or any world).
#define SCOUTS 3
#define SHOT_MIN 280                // eight seconds: a cut is a change of world, give each its time
static int shot_start, watching_screen, screen_until, scout[SCOUTS], nscout;

void MVD_Play(int active)
{
    playing = 1;
    play_active = active;
    if (on && active >= 0)
        watched = active;
}

void MVD_Name(int slot, int number)
{
    if (on && slot >= 0 && slot < MVD_SLOTS_MAX)
        D->name[slot] = number;
}

void MVD_Show(int slot, int shown)
{
    if (on && slot >= 0 && slot < MVD_SLOTS_MAX && (D->status[slot] == ST_LIVE || D->status[slot] == ST_NONE))
        D->status[slot] = shown ? ST_LIVE : ST_NONE;
}

static void direct(int tic, const int *live, int nslots)
{
    if (play_active >= 0)
    {
        watched = play_active;      // play mode: the player chose
        return;
    }
    // screens: hold a shot from 1,200 pixels on view, cut for 2,500; ghosts are
    // smaller: 300 and 600
    int s, i, from = watched, best = -1, bestc = nscr ? 2500 : 600, hold = nscr ? 1200 : 300;

    if (watched < nslots && live[watched]
        && (busy(tic) || (fold_tic >= 0 && tic >= fold_tic - 70) || tic < fold_done + 155 || D->doubt[watched]))
    {
        nscout = 0;
        shot_start = tic;
        watching_screen = 0;
        screen_until = 0;
        return;                 // the tree tells the story now: no cuts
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
        if (!watching_screen && !manual_watch && tic - shot_start >= SHOT_MIN)
        {
            if (best >= 0)
            {
                watched = best;
                shot_start = tic;
                screen_until = tic + 35;
                watching_screen = 1;
                say(tic, nscr ? "TIMELINE %d, LOOKING INTO TIMELINE %d" : "TIMELINE %d SEES THE GHOST OF TIMELINE %d",
                    name_of(best), name_of(nscr ? D->twin[best] : D->ghost_of[best]));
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
    if (fold_done >= 0 && tic >= fold_done + 35 && tic < fold_done + 120)
        return 1;
    if (busy(tic) || D->doubt[watched])
        return 0;
    return tic % 1050 >= 280 && tic % 1050 < 385;
}


static int sw_tile(int s);

// the switcher's arrows move across the treemap: to the nearest tile that way
static int sw_step(int from, int dx, int dy)
{
    int s, best = from;
    float bd = 1e30f, cx, cy;
    if (!sw_tile(from))
    {
        for (s = 0; s < D->n; s++)
            if (sw_tile(s))
                return s;
        return from;
    }
    cx = (tile[from].x0 + tile[from].x1) / 2; cy = (tile[from].y0 + tile[from].y1) / 2;
    for (s = 0; s < D->n; s++)
        if (s != from && sw_tile(s))
        {
            float x = (tile[s].x0 + tile[s].x1) / 2 - cx, y = (tile[s].y0 + tile[s].y1) / 2 - cy;
            float along = x * dx + y * dy, across = dx ? fabsf(y) : fabsf(x);
            if (along > 1 && along + 2 * across < bd)
            {
                bd = along + 2 * across;
                best = s;
            }
        }
    return best;
}

// play mode: the player's own keys, and the game's (to the coordinator's copy of
// Doom's input code, which builds the command the active timeline will play)
static void play_keys(const int *live, int nslots)
{
    event_t *ev;

    I_StartTic();
    while ((ev = D_PopEvent()) != NULL)
    {
        int k = ev->data1;
        if (ev->type == ev_quit)
            req_quit = 1;           // this tic is played, then the session ends (as its replay will)
        if (ev->type == ev_keydown && sw_open)
        {
            // the treemap of timelines: arrows choose, Enter (or Q) goes there, Esc closes
            if (k == KEY_RIGHTARROW || k == KEY_LEFTARROW || k == KEY_UPARROW || k == KEY_DOWNARROW)
                sw_sel = sw_step(sw_sel, k == KEY_RIGHTARROW ? 1 : k == KEY_LEFTARROW ? -1 : 0,
                                 k == KEY_DOWNARROW ? 1 : k == KEY_UPARROW ? -1 : 0);
            else if (k == KEY_ENTER || k == 'q')
            {
                if (sw_sel != play_active)
                    req_switch = sw_sel;
                sw_open = 0;
            }
            else if (k == KEY_ESCAPE && D->status[play_active] == ST_LIVE)
                sw_open = 0;
            continue;
        }
        if (ev->type == ev_keydown)
        {
            if (k == KEY_ESCAPE)
            {
                req_quit = 1;
                continue;
            }
            if (k == 'f')
            {
                req_split = 1;
                continue;
            }
            if (k == 'q')
            {
                sw_open = 1;
                sw_sel = play_active;
                continue;
            }
            if (k == 'c')
            {
                if (cur_tic - c_armed < 70)
                {
                    req_collapse = 1;
                    c_armed = -1000;
                }
                else
                {
                    c_armed = cur_tic;
                    say(cur_tic, "PRESS C AGAIN: EVERY TIMELINE INTO THIS ONE", 0, 0);
                }
                continue;
            }
            if (k == KEY_TAB)
            {
                manual_map = manual_map < 0 ? 1 : !manual_map;
                continue;
            }
            if (k == key_pause)
                continue;           // a pause would be a command: none here
        }
        if (ev->type == ev_keyup && (k == 'f' || k == 'q' || k == 'c' || k == KEY_TAB))
            continue;
        G_Responder(ev);
    }
}

int MVD_Human(void)
{
    return on && window;
}

// play mode: this tic's command for the active timeline, and what the player asks
void MVD_Input(ticcmd_t *cmd, int *split, int *switch_to, int *collapse, int *quit)
{
    human = 1;
    G_BuildTiccmd(cmd, 0);
    cmd->consistancy = 0;
    *split = req_split;
    *switch_to = req_switch;
    *collapse = req_collapse;
    *quit = req_quit;
    req_split = req_collapse = 0;
    req_switch = -1;
}

// the active timeline died or left: the treemap opens, to go on in another
void MVD_PickNext(void)
{
    if (on && window && !sw_open)
    {
        sw_open = 1;
        sw_sel = sw_step(play_active, 1, 0);
    }
}

static void keys(const int *live, int nslots)
{
    event_t *ev;

    if (human)
    {
        sw_live = live;
        sw_n = nslots;
        play_keys(live, nslots);
        return;
    }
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

// MV_SHOTS="tic:slot:v,tic:slot:m,...": that world draws its view (v) or its
// automap (m) at that tic, saved as shot_TIC_SLOT_v.ppm (for the explainer)
static struct { int tic, slot, map; } shots[64];
static int nshots = -1;

static void shots_parse(void)
{
    const char *e = getenv("MV_SHOTS");
    nshots = 0;
    while (e && *e && nshots < 64)
    {
        char k = 'v';
        if (sscanf(e, "%d:%d:%c", &shots[nshots].tic, &shots[nshots].slot, &k) >= 2)
        {
            shots[nshots].map = k == 'm';
            nshots++;
        }
        e = strchr(e, ',');
        if (e)
            e++;
    }
}

static void shots_save(int tic)
{
    int i;
    for (i = 0; i < nshots; i++)
        if (shots[i].tic == tic && D->buf[shots[i].slot] >= 0)
        {
            int s = shots[i].slot, k;
            const byte *pal = (const byte *) W_CacheLumpName("PLAYPAL", PU_CACHE) + D->pal[s] * 768;
            const byte *f = D->frame[s][D->buf[s]];
            char name[64];
            FILE *o;
            M_snprintf(name, sizeof(name), "shot_%d_%d_%c.ppm", tic, s, shots[i].map ? 'm' : 'v');
            o = fopen(name, "wb");
            if (!o)
                continue;
            fprintf(o, "P6\n%d %d\n255\n", FW, FH);
            for (k = 0; k < FW * FH; k++)
                fwrite(pal + 3 * f[k], 1, 3, o);
            fclose(o);
            if (!shots[i].map)
            {
                // the two lists its ghosts came from: its own and its sibling's, of the tic before
                int b = (D->gh_tic[s] - 1) & 1, t = D->ghost_of[s], w, j;
                M_snprintf(name, sizeof(name), "shot_%d_%d_v.txt", tic, s);
                o = fopen(name, "w");
                if (!o)
                    continue;
                fprintf(o, "source %d entries %d differ %d drawn %d pixels %d\n", t, D->gh_n[s], D->gh_diff[s], D->gh_drawn[s], D->gh_px[s]);
                for (w = 0; w < 2; w++)
                {
                    int who = w ? t : s;
                    if (who < 0)
                        break;
                    for (j = 0; j < D->ngh[who][b]; j++)
                    {
                        struct ghost_s *g = &D->gh[who][b][j];
                        fprintf(o, "%s %d %d %d %d %d\n", w ? "theirs" : "mine", g->id, g->type, g->alive, g->x >> FRACBITS, g->y >> FRACBITS);
                    }
                }
                fclose(o);
            }
        }
}

int MVD_BeforeTic(int tic, const int *live, int nslots)
{
    int s, t, map;

    if (!on)
        return 1;
    cur_tic = tic;
    if (window)
        keys(live, nslots);
    if (stop)
        return 0;
    direct(tic, live, nslots);
    D->n = nslots;
    for (s = 0; s < nslots; s++)
        D->want[s] = 0;
    // the director opens the automap now and then for whoever watches a run; in
    // play mode only the player does (Tab)
    map = manual_map >= 0 ? manual_map : !playing && auto_map(tic) && !watching_screen;

    // recording: every world on the tree draws (the live window shows only the
    // watched one)
    if (rec)
        for (s = 0; s < nslots && s < MVD_SLOTS_MAX; s++)
            if (live[s] && tile[s].on)
                D->want[s] = 1;
    (void) collapse_at;

    D->want[watched] = map ? 2 : 1;
    t = D->twin[watched];
    if (t >= 0 && t < nslots && live[t])
        D->want[t] = 1;         // its frame is what this world's screens show
    for (s = 0; s < nscout; s++)
        if (!D->want[scout[s]])
            D->want[scout[s]] = 1;  // a scout: draw one frame, so we know what it sees
    if (nshots < 0)
        shots_parse();
    for (s = 0; s < nshots; s++)
        if (shots[s].tic == tic && shots[s].slot < nslots && live[shots[s].slot])
            D->want[shots[s].slot] = shots[s].map ? 2 : 1;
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

// a world's last frame; a new world not drawn yet shows its parent's picture
static const uint8_t *frame_of(int slot)
{
    if (slot < MVD_SLOTS_MAX && has_still[slot])
        return still[slot];
    int b = D->buf[slot];
    if (b < 0 && D->parent[slot] >= 0 && D->buf[D->parent[slot]] >= 0)
    {
        slot = D->parent[slot];
        b = D->buf[slot];
    }
    return b >= 0 ? D->frame[slot][b] : NULL;
}

static int busy(int tic)
{
    return tic < fork_until || (fold_tic >= 0 && tic >= fold_tic - 70 && tic < fold_tic) || tic < fold_done + 30;
}

// what a tile of this size shows: the whole view (filling it), then, smaller,
// the middle of the view, then, smallest, the marine's face
static void framing(tile_t *t, float *ocx, float *ocy, float *k)
{
    float w = t->x1 - t->x0, h = t->y1 - t->y0, sz = fminf(w / LW, h / LH);
    float kw = fmaxf(w / FW, h / (FH * 1.2f)), cw = FH / 2, km, kf = fminf(w / 44.0f, h / (34 * 1.2f));
    float cx = FW / 2, cy, kk, f;

    // wider than the game's picture: cut a little of the top to keep the status
    // bar whole, or, if that would take much of the view, show the view alone
    if (h / (1.2f * kw) < FH - 24)
    {
        kw = fmaxf(w / FW, h / (VIEWH * 1.2f));
        cw = VIEWH / 2.0f;
    }
    else if (h / (1.2f * kw) < FH)
        cw = FH - h / (2.4f * kw);
    km = kw * 2.2f;
    cy = cw;
    kk = kw;

    if (kf < km && sz < 0.15f)
        kf = km;                        // never zoom out again to reach the face
    if (sz < 0.06f)
    {
        kk = kf; cx = 155; cy = 184;
    }
    else if (sz < 0.15f)
    {
        f = (0.15f - sz) / 0.09f;
        kk = km * powf(kf / km, f); cx = FW / 2 + (155 - FW / 2) * f; cy = 84 + (184 - 84) * f;
    }
    else if (sz < 0.35f)
    {
        f = (0.35f - sz) / 0.2f;
        kk = kw * powf(km / kw, f); cy = cw + (84 - cw) * f;
    }
    // keep the frame's edges out of the tile where the view is big enough to fill it
    if (FW * kk >= w) cx = fmaxf(w / 2 / kk, fminf(cx, FW - w / 2 / kk));
    if (FH * 1.2f * kk >= h) cy = fmaxf(h / 2 / (1.2f * kk), fminf(cy, FH - h / 2 / (1.2f * kk)));
    *k = kk;
    *ocx = cx;
    *ocy = cy;
}

static void spring(float *p, float *v, float target, float k)
{
    *v += k * (target - *p) - 2 * sqrtf(k) * *v;
    *p += *v;
}

static void lay_out(int tic)
{
    static float tgt[MVD_SLOTS_MAX];
    int s, f = watched, n = D->n < MVD_SLOTS_MAX ? D->n : MVD_SLOTS_MAX;
    int reveal = (fold_tic >= 0 && tic >= fold_tic - 70 && tic < fold_tic) || sw_open;
    int hold = tic < fork_until && fork_a >= 0 && fork_b >= 0 && tile[fork_a].on && tile[fork_b].on;
    float others = 0, total = 0;

    if (root < 0)
        return;
    if (f >= n || !tile[f].on || tile[f].how != T_LIVE)
        f = -1;
    for (s = 0; s < n; s++)
    {
        tile_t *t = &tile[s];
        if (!t->on)
            continue;
        if (t->how == T_CRUSHED || (t->how != T_LIVE && tic >= t->since + 105))
            tgt[s] = 0;                         // crushed; or a tombstone, reclaimed
        else if (reveal || f < 0)
            tgt[s] = 1;
        else if (s == f || (hold && (s == fork_a || s == fork_b)))
            tgt[s] = -1;                        // the focus: below
        else
            tgt[s] = ldexpf(1, -tree_dist(leaf_of[f], leaf_of[s]));
        if (tgt[s] > 0)
            others += tgt[s];
    }
    for (s = 0; s < n; s++)
        if (tile[s].on && tgt[s] < 0)
            tgt[s] = others > 0 ? (hold ? 2 : 4) * others : 1;
    for (s = 0; s < n; s++)
        if (tile[s].on)
        {
            spring(&tile[s].w, &tile[s].wv, tgt[s], tile[s].how == T_CRUSHED ? 0.09f : 0.03f);
            if (tile[s].w < 0)
                tile[s].w = 0;
            total += tile[s].w;
        }
    for (s = 0; s < n; s++)
        if (tile[s].on && tgt[s] == 0 && tile[s].w < total * 0.002f && root != leaf_of[s])
            tree_remove(s);
    if (root < 0)
        return;
    place(root, 0, LW, 0, LH);
    ntiles = 0;
    for (s = 0; s < n; s++)
    {
        tile_t *t = &tile[s];
        float ox, oy, k;
        if (t->how == T_MERGED && !t->on && tic < t->since + 40 && t->into >= 0 && tile[t->into].on)
        {
            // sliding onto its twin
            tile_t *u = &tile[t->into];
            t->x0 += (u->x0 - t->x0) * 0.15f; t->x1 += (u->x1 - t->x1) * 0.15f;
            t->y0 += (u->y0 - t->y0) * 0.15f; t->y1 += (u->y1 - t->y1) * 0.15f;
        }
        else if (!t->on)
            continue;
        ntiles += t->on;
        framing(t, &ox, &oy, &k);
        spring(&t->p[CX], &t->v[CX], ox, 0.03f);
        spring(&t->p[CY], &t->v[CY], oy, 0.03f);
        spring(&t->p[KK], &t->v[KK], k, 0.03f);
        {
            // the zoom eases, but never so far behind the tile that its picture
            // stops filling it
            float w = t->x1 - t->x0, h = t->y1 - t->y0, kw = fmaxf(w / FW, h / (FH * 1.2f));
            if (t->p[KK] < kw)
            {
                t->p[KK] = kw;
                if (t->v[KK] < 0) t->v[KK] = 0;
            }
            k = t->p[KK];
            t->p[CX] = fmaxf(w / 2 / k, fminf(t->p[CX], FW - w / 2 / k));
            t->p[CY] = fmaxf(h / 2 / (1.2f * k), fminf(t->p[CY], FH - h / 2 / (1.2f * k)));
        }
    }
}

static void draw_tile(int s, int tic)
{
    tile_t *t = &tile[s];
    const uint8_t *f = frame_of(s);
    int x0 = (int) (t->x0 + 0.5f), x1 = (int) (t->x1 + 0.5f), y0 = (int) (t->y0 + 0.5f), y1 = (int) (t->y1 + 0.5f);
    int x, y, pal = D->pal[s], col = col_ix[COLOR_OF(s)], fade = 0;
    static int fx[OW];

    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > OW) x1 = OW;
    if (y1 > OH) y1 = OH;
    if (x1 - x0 < 1 || y1 - y0 < 1)
        return;
    if (t->how == T_MERGED && !t->on)
        fade = (tic - t->since) * 256 / 40;         // dissolving into its twin
    for (x = x0; x < x1; x++)
        fx[x] = t->how == T_CRUSHED
                ? (int) floorf(t->sq[0] + (x - t->x0) / (t->x1 - t->x0) * (t->sq[1] - t->sq[0]))
                : (int) floorf(t->p[CX] + (x - (t->x0 + t->x1) / 2) / t->p[KK]);
    for (y = y0; y < y1; y++)
    {
        int fy = t->how == T_CRUSHED
                 ? (int) floorf(t->sq[2] + (y - t->y0) / (t->y1 - t->y0) * (t->sq[3] - t->sq[2]))
                 : (int) floorf(t->p[CY] + (y - (t->y0 + t->y1) / 2) / (1.2f * t->p[KK]));
        for (x = x0; x < x1; x++)
        {
            uint8_t c = 0;
            if (fade && (int) (((unsigned) (x * 73856093u ^ y * 19349663u) >> 4) & 255) < fade)
                continue;
            if (t->how == T_DEAD && tic >= t->since)
            {
                unsigned h = (unsigned) (x / 4) * 73856093u ^ (unsigned) (y / 4) * 19349663u ^ (unsigned) tic * 83492791u;
                h ^= h >> 15; h *= 2654435761u; h ^= h >> 13;
                c = 80 + (h >> 27);         // static: grey snow, 4x4 grains
            }
            else if (f && fx[x] >= 0 && fx[x] < FW && fy >= 0 && fy < FH)
            {
                c = f[fy * FW + fx[x]];
                if (t->how == T_EXIT && tic > t->since)
                    c = colormaps[(4 + (tic - t->since < 20 ? (tic - t->since) / 2 : 10)) * 256 + c];
            }
            out[y * OW + x] = c;
            outpal[y * OW + x] = t->how == T_DEAD ? 0 : pal;
        }
    }
    // its colour, round it (white for a moment on a survivor)
    if (!fade)
    {
        int b = tic < flash_until && s == watched ? 4 : col, w = 3;
        for (y = y0; y < y1; y++)
            for (x = 0; x < w && x0 + x < x1; x++)
            {
                out[y * OW + x0 + x] = out[y * OW + x1 - 1 - x] = b;
                outpal[y * OW + x0 + x] = outpal[y * OW + x1 - 1 - x] = 0;
            }
        for (x = x0; x < x1; x++)
            for (y = 0; y < w && y0 + y < y1; y++)
            {
                out[(y0 + y) * OW + x] = out[(y1 - 1 - y) * OW + x] = b;
                outpal[(y0 + y) * OW + x] = outpal[(y1 - 1 - y) * OW + x] = 0;
            }
    }
}

static void compose(int tic)
{
    int s, n = D->n < MVD_SLOTS_MAX ? D->n : MVD_SLOTS_MAX;

    colours();
    memset(out, 0, sizeof(out));
    memset(outpal, 0, sizeof(outpal));
    for (s = 0; s < n; s++)
        if (tile[s].on)
            draw_tile(s, tic);
    for (s = 0; s < n; s++)                     // merged ones float on top
        if (!tile[s].on && tile[s].how == T_MERGED && tic < tile[s].since + 40)
            draw_tile(s, tic);
}

static int sw_tile(int s)
{
    return s >= 0 && s < MVD_SLOTS_MAX && s < D->n && tile[s].on && tile[s].w >= 0.02f
        && (sw_live == NULL || s >= sw_n || sw_live[s]);
}

// play mode: the treemap of timelines, in the live window (every tile the same
// size: the tree, evenly); each tile shows its timeline: its echo, live, or the
// frame it stopped on; its colour around it, white around the one chosen
static void draw_switcher(int tic)
{
    int s, x, y;
    colours();
    lay_out(tic);
    memset(comp, 0, sizeof(comp));
    for (s = 0; s < MVD_SLOTS_MAX && s < D->n; s++)
    {
        tile_t *t = &tile[s];
        const uint8_t *f;
        int x0, x1, y0, y1, b, c;
        if (!sw_tile(s))
            continue;
        x0 = (int) (t->x0 * FW / LW) + 4; x1 = (int) (t->x1 * FW / LW) - 4;
        y0 = (int) (t->y0 * FH / LH) + 4; y1 = (int) (t->y1 * FH / LH) - 4;
        if (x1 - x0 < 4 || y1 - y0 < 4)
            continue;
        f = frame_of(s);
        for (y = y0; y < y1; y++)
            for (x = x0; x < x1; x++)
            {
                uint8_t v = f ? f[((y - y0) * FH / (y1 - y0)) * FW + (x - x0) * FW / (x1 - x0)] : 0;
                if (D->status[s] != ST_LIVE)
                    v = colormaps[16 * 256 + v];        // dead, out, or not born yet here: dim
                comp[y * FW + x] = v;
            }
        b = s == sw_sel ? 4 : 2;
        c = s == sw_sel ? 4 : col_ix[COLOR_OF(s)];     // 4: white in Doom's palette
        for (y = y0 - b; y < y1 + b; y++)
            for (x = x0 - b; x < x1 + b; x++)
                if ((y < y0 || y >= y1 || x < x0 || x >= x1) && x >= 0 && x < FW && y >= 0 && y < FH)
                    comp[y * FW + x] = c;
        {
            char num[8];
            M_snprintf(num, sizeof(num), "%d", name_of(s));
            V_UseBuffer(comp);
            text(x0 + 3, y0 < 12 ? y0 + 12 : y0 + 3, num);
            V_RestoreBuffer();
        }
    }
}

static int last_tic = -1, last_nslots, last_n, epilogue;

void MVD_AfterTic(int tic, const int *live, int nslots)
{
    static int last_ms;
    int n = 0, s, b = D ? D->buf[watched] : -1;
    char line[64];

    if (!on)
        return;
    if (!epilogue)
    {
        // the ghost path of every world that drew this tic, for the trace
        // (a world stamps Doom's own gametic, not the coordinator's tic: a new
        // stamp is a new frame)
        static int last_gh[MVD_SLOTS_MAX];
        for (s = 0; s < nslots && s < MVD_SLOTS_MAX; s++)
            if (live[s] && D->gh_tic[s] != last_gh[s] && D->want[s] == 1)
            {
                last_gh[s] = D->gh_tic[s];
                MVT_Ghosts(tic, s, D->ghost_of[s], D->gh_n[s], D->gh_diff[s], D->gh_drawn[s], D->gh_px[s], D->sc_px[s], D->sc_of[s]);
            }
        if (nshots > 0)
            shots_save(tic);
    }
    for (s = 0; s < nslots; s++)
        n += live[s];
    if (epilogue)
        n = last_n;
    else
    {
        last_tic = tic;
        last_nslots = nslots;
        last_n = n;
    }
    if (rec)
    {
        lay_out(tic);
        compose(tic);
    }
    // the first time a screen fills a good part of the view, say whose world it shows
    if (b >= 0 && D->screen_cols[watched] >= (nscr ? 2500 : 600)
        && (nscr ? D->twin[watched] : D->ghost_of[watched]) >= 0
        && D->status[nscr ? D->twin[watched] : D->ghost_of[watched]] == ST_LIVE
        && (nscr ? D->twin[watched] : D->ghost_of[watched]) != shown_twin)
    {
        shown_twin = nscr ? D->twin[watched] : D->ghost_of[watched];
        say(tic, nscr ? "ON THE SCREEN: TIMELINE %d" : "THE GHOST: TIMELINE %d", name_of(shown_twin), 0);
    }
    // what was shown: tic, timeline, a screen shot?, automap?, screen pixels on view
    if (dirlog)
        fprintf(dirlog, "%d %d %d %d %d %d\n", tic, watched, watching_screen, D->want[watched] == 2,
                b >= 0 ? D->screen_cols[watched] : 0, ntiles);
    memset(ovl, 0xff, sizeof(ovl));
    V_UseBuffer(ovl);
    M_snprintf(line, sizeof(line), "TIMELINE %d   %d WORLD%s", name_of(watched), n, n == 1 ? "" : "S");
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
        // in the game's proportions: as tall as before, x scaled as y / 1.2
        for (y = 0; y < 24 * OH / FH; y++)
            for (x = 0; x < OW && x * 6 * FH / (5 * OH) < FW; x++)
            {
                uint8_t c = ovl[(y * FH / OH) * FW + x * 6 * FH / (5 * OH)];
                if (c != 0xff)
                {
                    // the first line names the watched world: in its colour
                    if (y < 10 * OH / FH)
                        c = playpal[3 * c] + playpal[3 * c + 1] > 120 ? col_ix[COLOR_OF(watched)] : 0;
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
        int now;
        const uint8_t *f = frame_of(watched);
        // the live window: the watched world, as Doom shows it
        if (f)
            memcpy(comp, f, sizeof(comp));
        if (sw_open)
            draw_switcher(tic);
        V_UseBuffer(comp);
        text(2, 2, sw_open ? "TIMELINES: ARROWS, ENTER" : line);
        if (tic >= note_from && tic < note_until)
            text(2, 12, note);
        V_RestoreBuffer();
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
    (void) 0;
    // the run is over, the picture is not: three more seconds, every world
    // frozen, for what was still moving (a collapse's crush, a last exit)
    if (rec && last_tic >= 0)
    {
        static int none[MVD_SLOTS_MAX];
        int k;
        epilogue = 1;
        for (k = 1; k <= 105; k++)
            MVD_AfterTic(last_tic + k, none, last_nslots);
    }
    if (dirlog)
        fclose(dirlog);
    dirlog = NULL;
    if (rec)
        pclose(rec);
    rec = NULL;
}
