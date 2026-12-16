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
//   - Screens on the walls (placed by tools/screens.py) show the twin's view, live.
//     Static once the twin is dead; its last frame once it has left the level;
//     black once it has merged or collapsed away. The twin's own screens show
//     this world, a tic late: a hall of mirrors between two universes.
//
// Keys: Tab automap, left/right another timeline, A back to the automatic
// director, Esc quit. -mvrecord FILE.mp4 records the director's cut instead
// (through ffmpeg), as fast as it can render.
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
    int      screen_cols[MVD_SLOTS_MAX];   // how much of a screen the last frame showed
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
static int     note_until, shown_twin = -1;
int            mvd_screentex = -1;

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
    playpal = W_CacheLumpName("PLAYPAL", PU_STATIC);
    on = 1;
    return 1;
}

// ---------------------------------------------------------------- in a timeline

static int me_now;
static uint8_t screen[128 * 128];       // column-major, like a wall texture

static int screen_cols;                 // columns of screen drawn in this frame

byte *MVD_ScreenColumn(int col)
{
    screen_cols++;
    return screen + (col & 127) * 128;
}

// What the screens on this world's walls show: its twin.
static void prepare_screen(int me, int tic)
{
    int t = D->twin[me], st = t >= 0 ? D->status[t] : ST_NONE, x, y;
    static uint32_t rnd = 2463534242u;

    memset(screen, 0, sizeof(screen));                  // black, outside the screen
    for (x = 1; x < 127; x++)                           // a grey rim
        for (y = 23; y < 104; y++)
            screen[x * 128 + y] = 100;
    for (x = 4; x < 124; x++)
        for (y = 26; y < 101; y++)
        {
            uint8_t c = 0;
            if (st == ST_DEAD)
            {
                rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5;
                c = 80 + (rnd >> 27);                   // static
            }
            else if ((st == ST_LIVE || st == ST_EXIT) && D->buf[t] >= 0)
                c = D->frame[t][D->buf[t]][((y - 26) * FH / 75) * FW + (x - 4) * FW / 120];
            screen[x * 128 + y] = c;
        }
    (void) tic;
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
        int lump = W_CheckNumForName("MVSCREEN");

        I_VideoBuffer = Z_Malloc(FW * FH, PU_STATIC, NULL);
        memset(I_VideoBuffer, 0, FW * FH);
        V_RestoreBuffer();
        R_SetViewSize(10, 0);           // the view, and the status bar
        R_ExecuteSetViewSize();
        if (lump >= 0)
        {
            char name[9] = {0};
            const char *t = W_CacheLumpNum(lump, PU_STATIC);
            for (i = 0; i < 8 && i < W_LumpLength(lump) && !isspace((unsigned char) t[i]); i++)
                name[i] = t[i];
            mvd_screentex = R_CheckTextureNumForName(name);
        }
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
    prepare_screen(me, tic);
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
    note_until = tic + 105;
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
                say(tic, "FORK: TIMELINE %d WENT THE OTHER WAY", other, 0);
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
            if (slot == watched || slot == D->twin[watched]) say(tic, "TIMELINE %d MERGED INTO %d", slot, other);
            break;
        case MVD_COLLAPSE:              // slot collapsed into `other`
            D->status[slot] = ST_GONE;
            say(tic, "COLLAPSE: EVERY WORLD INTO TIMELINE %d", other, 0);
            if (slot == watched)
                watched = other;
            break;
    }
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

// The director: keep watching; when the watched world ends, follow its twin
// (or, failing that, its nearest living ancestor, or any world).
static void direct(const int *live, int nslots)
{
    int s;

    if (watched < nslots && live[watched])
        return;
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
}

static int auto_map(int tic)
{
    if (collapse_at >= 0 && tic >= collapse_at - 70 && tic < collapse_at + 175)
        return 1;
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
    direct(live, nslots);
    D->n = nslots;
    for (s = 0; s < nslots; s++)
        D->want[s] = 0;
    map = manual_map >= 0 ? manual_map : auto_map(tic);
    D->want[watched] = map ? 2 : 1;
    t = D->twin[watched];
    if (t >= 0 && t < nslots && live[t])
        D->want[t] = 1;         // its frame is what this world's screens show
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
    if (b >= 0)
        memcpy(comp, D->frame[watched][b], sizeof(comp));
    else
        memset(comp, 0, sizeof(comp));
    // the first time a screen fills a good part of the view, say whose world it shows
    if (b >= 0 && D->screen_cols[watched] >= 48 && D->twin[watched] >= 0 && D->twin[watched] != shown_twin)
    {
        shown_twin = D->twin[watched];
        say(tic, "ON THE SCREEN: TIMELINE %d", shown_twin, 0);
    }
    V_UseBuffer(comp);
    M_snprintf(line, sizeof(line), "TIMELINE %d   %d WORLD%s", watched, n, n == 1 ? "" : "S");
    text(2, 2, line);
    if (tic < note_until)
        text(2, 12, note);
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
    if (rec)
        pclose(rec);
    rec = NULL;
}
