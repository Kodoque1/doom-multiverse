//
// mv_tree.c - the multiverse as a tree: a bot whose decisions fork the universe,
// and timelines that merge again when they reach equivalent worlds.
//
// THE BOT. A waypoint follower that reads the world directly (perfect knowledge
// is fine for a demo). Its route comes from the map: the MVBOTWP lump written by
// tools/mkmap.py. It is MEMORYLESS: its whole state is the waypoint it is heading
// for, which is part of the canonical state below. Two timelines that agree on
// the canonical state therefore have the same future, which is what makes
// merging them honest.
//
// THE RUNNER. Lockstep, ViZDoom-style: a coordinator process steps every live
// timeline one tic at a time and handles what they report, in slot order, between
// tics. So the tree is deterministic no matter how the OS schedules the
// processes.
//   - a timeline whose bot reaches a DECISION waypoint is forked, one timeline
//     per option (the real fork(2), in the timeline's own process);
//   - one that reaches a JOIN waypoint reports its canonical state; if another
//     timeline already reached that join in an equivalent world, it merges into
//     that one and ends;
//   - one whose marine dies ends there.
//
//   -mvmode tree   -mvrun TICS   -mvnomerge (log would-be merges, keep both running)
//   -mvmax N   at most N live timelines (default 64): past it the bot decides alone
//   -mvcollapse TIC   at that tic, collapse every universe into the best one (see below)
//   -mvcollapseat N   fold whenever N universes have been alive for a while (-mvcollapseage
//                     TICS, default 525: 15 s), and let the survivor fork again
//     -mvout PREFIX  (writes PREFIX.pos.csv and PREFIX.events.csv)
//

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <semaphore.h>
#include <sched.h>
#include <sys/mman.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <sys/uio.h>

#include "doomdef.h"
#include "doomstat.h"
#include "d_player.h"
#include "d_ticcmd.h"
#include "g_game.h"
#include "m_argv.h"
#include "p_local.h"
#include "p_mobj.h"
#include "r_main.h"
#include "r_state.h"
#include "w_wad.h"
#include "z_zone.h"
#include "i_system.h"
#include "mv.h"
#include "mv_nav.h"
#include "mv_trace.h"
#include "mv_demo.h"
#include "m_random.h"           // prndindex
#include <sys/resource.h>
#include <time.h>

// ================================================================ the bot

#define WP_MAX   2048
#define WP_NEXT  8

typedef struct
{
    int  x, y;
    char kind;                  // '-', 'D' decision, 'J' join, 'T' teleport, 'E' end
    int  n;
    int  next[WP_NEXT];
} wp_t;

static wp_t wp[WP_MAX];
static int  nwp;

// the bot's whole state (the waypoint bot; the real-map bot keeps its own, mv_nav.c)
static int  bot_wp;             // the waypoint it is heading for
static int  bot_waiting;        // at a decision, waiting to be forked
static int  nav_mode;           // the map carries MVNAV: use the real-map bot
static int  bot_k;              // options at this tic's decision

static void bot_load(void)
{
    int lump;

    if (Nav_Load())
    {
        nav_mode = 1;
        return;
    }
    lump = W_CheckNumForName("MVBOTWP");
    char *text, *line, *save;
    int len;

    if (lump < 0)
        I_Error("mv: this map has no MVBOTWP lump (build it with tools/mkmap.py)");
    len = W_LumpLength(lump);
    text = malloc(len + 1);
    memcpy(text, W_CacheLumpNum(lump, PU_STATIC), len);
    text[len] = 0;

    for (line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
    {
        int id, x, y, off, k;
        char kind;
        char *p;

        if (sscanf(line, "%d %d %d %c%n", &id, &x, &y, &kind, &off) < 4 || id < 0 || id >= WP_MAX)
            continue;
        wp[id].x = x;
        wp[id].y = y;
        wp[id].kind = kind;
        wp[id].n = 0;
        p = line + off;
        while (wp[id].n < WP_NEXT && sscanf(p, "%d%n", &k, &off) == 1)
        {
            wp[id].next[wp[id].n++] = k;
            p += off;
        }
        if (id + 1 > nwp)
            nwp = id + 1;
    }
    free(text);
    bot_wp = 0;
    bot_waiting = 0;
}

// A visible, living monster to shoot at: the nearest one.
static mobj_t *bot_target(mobj_t *mo)
{
    thinker_t *th;
    mobj_t *best = NULL;
    fixed_t bestd = 1600 * FRACUNIT;

    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        mobj_t *m;
        fixed_t d;

        if (th->function.acp1 != (actionf_p1) P_MobjThinker)
            continue;
        m = (mobj_t *) th;
        if (!(m->flags & MF_COUNTKILL) || m->health <= 0)
            continue;
        d = P_AproxDistance(m->x - mo->x, m->y - mo->y);
        if (d < bestd && P_CheckSight(mo, m))
        {
            bestd = d;
            best = m;
        }
    }
    return best;
}

static short bot_turn(mobj_t *mo, fixed_t x, fixed_t y, int *aligned_deg)
{
    angle_t want = R_PointToAngle2(mo->x, mo->y, x, y);
    int32_t delta = (int32_t)(want - mo->angle);
    int turn = delta >> 16;

    *aligned_deg = abs((int)((int64_t)delta * 180 / 0x80000000LL));
    if (turn > 1280) turn = 1280;
    if (turn < -1280) turn = -1280;
    return (short) turn;
}

enum { EV_NONE, EV_DECISION, EV_JOIN, EV_DEAD, EV_DOUBT, EV_EXIT };

// One tic of the bot. Returns what happened at this tic's waypoint, if anything.
static int bot_think(ticcmd_t *cmd)
{
    mobj_t *mo = players[0].mo;
    mobj_t *t;
    int deg;

    memset(cmd, 0, sizeof(*cmd));
    if (players[0].health <= 0)
        return EV_DEAD;

    if (nav_mode)
    {
        static const int map_ev[] = {EV_NONE, EV_DECISION, EV_JOIN, EV_DEAD, EV_DOUBT, EV_EXIT};
        return map_ev[Nav_Think(cmd, bot_target(mo), &bot_k)];
    }

    // A teleport waypoint lies past a teleporter line: the bot walks at it and
    // never gets there. Being teleported is the arrival. Checked before the fight
    // below - a bot that lands among monsters shoots first, and by then Doom's
    // 18-tic teleport freeze has run out - so "far from the alcove" counts too.
    if (wp[bot_wp].kind == 'T'
        && (mo->reactiontime > 0
            || P_AproxDistance(wp[bot_wp].x * FRACUNIT - mo->x,
                               wp[bot_wp].y * FRACUNIT - mo->y) > 512 * FRACUNIT))
        bot_wp = wp[bot_wp].next[0];

    t = bot_target(mo);
    if (t)
    {
        // stand and shoot: turn to it, fire once lined up
        cmd->angleturn = bot_turn(mo, t->x, t->y, &deg);
        if (deg < 4)
            cmd->buttons |= BT_ATTACK;
        return EV_NONE;
    }
    if (bot_waiting || nwp == 0)
        return EV_NONE;

    {
        wp_t *w = &wp[bot_wp];
        fixed_t tx = w->x * FRACUNIT, ty = w->y * FRACUNIT;


        if (P_AproxDistance(tx - mo->x, ty - mo->y) < 40 * FRACUNIT)
        {
            switch (w->kind)
            {
                case 'D':
                    bot_waiting = 1;
                    return EV_DECISION;
                case 'E':
                    return EV_NONE;     // arrived: hold the room
                case 'J':
                    bot_wp = w->next[0];
                    return EV_JOIN;
                default:
                    bot_wp = w->next[0];
                    return EV_NONE;
            }
        }
        cmd->angleturn = bot_turn(mo, tx, ty, &deg);
        cmd->forwardmove = deg < 35 ? 0x32 : 0x10;
    }
    return EV_NONE;
}

static void bot_take(int option, int k)
{
    wp_t *w = &wp[bot_wp];

    if (nav_mode)
    {
        Nav_Take(option, k);
        return;
    }
    if (option < w->n)
        bot_wp = w->next[option];
    bot_waiting = 0;
}

// ================================================================ canonical state
//
// What makes two worlds "the same" for a merge: everything, the clock included -
// a merge means identical worlds at the same instant, so it cannot hide a time
// shift that some later event depends on. The bot's state, the player, every mobj exactly (position, momentum, angle,
// state and its remaining tics, health, flags, target), the random-number
// position, every floor and ceiling. Not decorations (below). Two timelines equal on this have the same
// future tic for tic, so merging them loses nothing - and -mvnomerge exists to
// check that claim rather than trust it.
//
// (A looser equivalence - ignoring the marine's exact position - was tried first
// and measured: the merged timeline's real future drifted up to 578 units from
// the survivor's and killed at different tics. Same outcome, different history.
// The map now rejoins corridors through a teleporter instead, which delivers the
// marine to one exact spot, and the equivalence is exact. The clock was added
// afterwards, which only rules out merges across different tics.)

static uint32_t cn_fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n--)
    {
        h ^= *b++;
        h *= 16777619U;
    }
    return h;
}

#define CH(v) (h = cn_fnv(h, &(v), sizeof(v)))

// A pointer, hashed as WHICH object it points to (its rank in the thinker list),
// not where: addresses are shared by every fork of one run, but not between runs,
// and the audit compares runs.
static mobj_t *cn_objs[4096];
static int     cn_nobjs;

static int cn_id(const mobj_t *m)
{
    int i;

    if (!m)
        return -1;
    for (i = 0; i < cn_nobjs; i++)
        if (cn_objs[i] == m)
            return i;
    return -2;          // points at something no longer in the list
}

static int cn_nobot;            // mv_canon_game: the game's state alone

static uint32_t mv_canon(void)
{
    uint32_t h = 2166136261U;
    player_t *p = &players[0];
    thinker_t *th;
    int i;

    cn_nobjs = 0;
    for (th = thinkercap.next; th != &thinkercap && cn_nobjs < 4096; th = th->next)
        if (th->function.acp1 == (actionf_p1) P_MobjThinker)
            cn_objs[cn_nobjs++] = (mobj_t *) th;

    CH(leveltime); CH(prndindex);
    if (cn_nobot)
        ;                       // the game alone: what an echo must reproduce
    else if (nav_mode)
        h = Nav_Hash(h);        // what the bot remembers is part of the world
    else
    {
        CH(bot_wp); CH(bot_waiting);
    }
    CH(p->health); CH(p->armorpoints); CH(p->armortype); CH(p->readyweapon);
    CH(p->pendingweapon); CH(p->weaponowned); CH(p->ammo); CH(p->maxammo);
    CH(p->cards); CH(p->powers); CH(p->killcount); CH(p->itemcount);
    CH(p->viewz); CH(p->viewheight); CH(p->deltaviewheight); CH(p->bob);
    CH(p->attackdown); CH(p->refire); CH(p->damagecount); CH(p->bonuscount);
    for (i = 0; i < NUMPSPRITES; i++)
    {
        int st = p->psprites[i].state ? (int)(p->psprites[i].state - states) : -1;
        CH(st); CH(p->psprites[i].tics); CH(p->psprites[i].sx); CH(p->psprites[i].sy);
    }
    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        mobj_t *m;
        int st;

        if (th->function.acp1 != (actionf_p1) P_MobjThinker)
            continue;
        m = (mobj_t *) th;
        // Decorations - teleport fog, puffs - touch nothing and draw no random
        // numbers while they live; the fog left at a corridor's exit is the one
        // thing two mirrored arrivals differ by (measured). Everything that can
        // interact counts.
        if (!m->player && !(m->flags & (MF_SOLID | MF_SHOOTABLE | MF_SPECIAL
                                        | MF_MISSILE | MF_COUNTKILL)))
            continue;
        st = (int)(m->state - states);
        CH(m->type); CH(m->x); CH(m->y); CH(m->z); CH(m->momx); CH(m->momy); CH(m->momz);
        CH(m->angle); CH(m->health); CH(m->flags); CH(m->tics); CH(st);
        CH(m->movedir); CH(m->movecount); CH(m->reactiontime); CH(m->threshold);
        {
            int tg = cn_id(m->target), tr = cn_id(m->tracer);
            CH(tg); CH(tr);
        }
        CH(m->floorz); CH(m->ceilingz);
    }
    for (i = 0; i < numsectors; i++)
    {
        CH(sectors[i].floorheight); CH(sectors[i].ceilingheight);
        CH(sectors[i].lightlevel);
        {
            int st = cn_id(sectors[i].soundtarget);
            CH(st);
        }
    }
    return h;
}

static uint32_t mv_canon_game(void)
{
    uint32_t h;
    cn_nobot = 1;
    h = mv_canon();
    cn_nobot = 0;
    return h;
}

// ================================================================ the runner


#define MV_SLOTS 2048
enum { CMD_STEP, CMD_FORK, CMD_EXIT, CMD_COLLAPSE, CMD_SNAP, CMD_SPAWN };

// play mode (-mvplay): what each timeline played, so its echo can replay it
#define MVP_TL   64                 // timelines in a session
#define MVP_MAXT 40000              // game tics a timeline can record (19 minutes)
typedef struct { ticcmd_t c[MVP_MAXT]; } mvp_rec_t;
static mvp_rec_t *R;

#define MV_COLLAPSE_MAX 1024
#define MV_LINES_MAX    16384
#define MV_SECT_MAX     8192

typedef struct
{
    sem_t    go;
    int      cmd, fork_k, fork_base;       // coordinator -> timeline
    int      event, k;                     // timeline -> coordinator
    uint32_t canon;
    int      wp, x, y, health, kills;
    pid_t    pid;
    long     minflt, step_ns;              // for the tracer: page faults and time this tic
    int      nnote, note[16][4];           // MV_Note this tic: kind, a, x, y
    // play mode
    int      as;                           // the timeline this process shows (an echo: another's)
    int      src;                          // its commands: 0 the bot, 1 cmd_in, 2 the recording,
                                           // 3 the recording with the bot thinking alongside
    int      fork_as, ff;                  // CMD_SPAWN: the echo's timeline, tics to fast-forward
    int      fork_nobot;                   // CMD_FORK from a player's split: the bot takes no option
    int      gt;                           // its gametic
    int      sector;                       // the sector its marine stands in
    uint32_t canon_g;                      // the game's state alone (no bot memory)
    ticcmd_t cmd_in, cmd_out;
} mv_slot_t;

typedef struct
{
    sem_t     done;
    mv_slot_t s[MV_SLOTS];

    // collapse mailbox: the coordinator lists the monsters dead in some other
    // universe; the survivor kills them and reports where they fell
    int       ncollapse, collapsed;
    uintptr_t collapse_addr[MV_COLLAPSE_MAX];
    int       collapse_x[MV_COLLAPSE_MAX], collapse_y[MV_COLLAPSE_MAX];
    uint8_t   brain[NAV_MAXSEC];    // the rooms remembered by all the other selves
    int       inherited;
    // ...and what their automaps show: the lines any of them has seen
    uint8_t   mapped[MV_LINES_MAX];
    int       nmapped;
    // play mode: the rooms (sectors) the other selves entered and the survivor did not
    uint8_t   rooms[MV_SECT_MAX];
    // play mode: timeline -> its recording, and the gametic its recording starts at
    int       tl_of[MV_SLOTS], born[MVP_TL];
    pid_t     failed;               // a timeline that stopped on an error
} mv_shared_t;

static mv_shared_t *S;
static int          mv_nomerge;   // -mvnomerge: report merges, do not perform them
static ticcmd_t     tree_cmds[MAXPLAYERS];

static int tl_me = -1;          // in a timeline: its slot
static pid_t mv_coord;          // the coordinator

// No timeline outlives the coordinator, and none fails unseen. A timeline waits
// on its semaphore for its next order: when the coordinator stops on an error (a
// bad recording, no slot left...), every one gets CMD_EXIT, or they would wait
// forever, holding the terminal's output open. A timeline that stops on an error
// says so and wakes the coordinator, which stops in turn. This runs first of the
// exit functions (registered last), and a timeline goes no further: the rest
// shut down what the coordinator owns (SDL waits there for threads a fork does
// not have).
static void mv_on_error(void)
{
    int i;

    if (!S)
        return;
    if (getpid() != mv_coord)
    {
        S->failed = getpid();
        sem_post(&S->done);
        _exit(255);
    }
    for (i = 0; i < MV_SLOTS; i++)
    {
        S->s[i].cmd = CMD_EXIT;
        sem_post(&S->s[i].go);
    }
}

// the coordinator: wait for a timeline to finish its order
static void mv_done(void)
{
    sem_wait(&S->done);
    if (S->failed)
        I_Error("mv: a timeline (process %d) stopped on an error", (int) S->failed);
}

void MV_Note(int kind, int a, int x, int y)
{
    mv_slot_t *s;

    if (!S || tl_me < 0)
        return;
    s = &S->s[tl_me];
    if (s->nnote < 16)
    {
        s->note[s->nnote][0] = kind;
        s->note[s->nnote][1] = a;
        s->note[s->nnote][2] = x;
        s->note[s->nnote][3] = y;
        s->nnote++;
    }
}

static void tl_publish(int me, int event)
{
    mv_slot_t *s = &S->s[me];
    mobj_t *mo = players[0].mo;

    s->event = event;
    s->pid = getpid();
    s->gt = gametic;
    s->sector = mo && mo->subsector ? (int)(mo->subsector->sector - sectors) : -1;
    if (!mo)
    {
        s->k = bot_k;
        return;
    }
    s->wp = nav_mode ? (mo->subsector ? (int)(mo->subsector->sector - sectors) : -1) : bot_wp;
    s->k = bot_k;
    s->x = mo->x >> FRACBITS;
    s->y = mo->y >> FRACBITS;
    s->health = players[0].health;
    s->kills = players[0].killcount;
    s->canon = mv_canon();      // every tic: the log carries it, so merges can be audited
    if (R)
        s->canon_g = mv_canon_game();
}

// a recorded command of timeline `as`, for the gametic it is at
static ticcmd_t mvp_cmd(int as)
{
    int i = gametic - S->born[S->tl_of[as]];
    ticcmd_t none;
    if (i >= 0 && i < MVP_MAXT)
        return R[S->tl_of[as]].c[i];
    memset(&none, 0, sizeof(none));
    return none;
}

#include <execinfo.h>
static void tl_segv(int sig)
{
    void *bt[32];
    int n = backtrace(bt, 32);
    backtrace_symbols_fd(bt, n, 2);
    _exit(128 + sig);
}

// The life of one timeline: wait for the coordinator, do what it says.
static void tl_loop(int me)
{
    if (getenv("MV_DEBUG"))
        signal(SIGSEGV, tl_segv);
    for (;;)
    {
        mv_slot_t *s = &S->s[me];
        int i, event;

        sem_wait(&s->go);
        switch (s->cmd)
        {
            case CMD_EXIT:
                _exit(0);

            case CMD_FORK:
                // One universe becomes k. Child i takes option i; this process
                // keeps option 0. Only this process answers the command: the
                // children start by waiting for their first step.
                for (i = 1; i < s->fork_k; i++)
                {
                    pid_t pid = fork();

                    if (pid < 0)
                        I_Error("mv: fork failed");
                    if (pid == 0)
                    {
                        me = s->fork_base + i - 1;
                        S->s[me].as = me;
                        if (!s->fork_nobot)
                            bot_take(i, s->fork_k);
                        tl_publish(me, EV_NONE);
                        goto next;
                    }
                }
                if (!s->fork_nobot)
                    bot_take(0, s->fork_k);
                tl_publish(me, EV_NONE);
                sem_post(&S->done);
                break;

            case CMD_SNAP:
            {
                // play mode: a copy of this timeline as it is now, asleep, from
                // which echoes will be forked
                pid_t pid = fork();
                if (pid < 0)
                    I_Error("mv: fork failed");
                if (pid == 0)
                {
                    me = s->fork_base;
                    S->s[me].as = -2;
                    S->s[me].pid = getpid();
                    goto next;
                }
                sem_post(&S->done);
                break;
            }

            case CMD_SPAWN:
            {
                // play mode, to a snapshot: an echo of timeline fork_as, brought
                // forward ff tics by replaying what that timeline played
                pid_t pid = fork();
                if (pid < 0)
                    I_Error("mv: fork failed");
                if (pid == 0)
                {
                    int n = s->ff;
                    me = s->fork_base;
                    S->s[me].as = s->fork_as;
                    tl_me = -1;
                    for (i = 0; i < n && gamestate == GS_LEVEL; i++)
                    {
                        tree_cmds[0] = mvp_cmd(S->s[me].as);
                        netcmds = tree_cmds;
                        G_Ticker();
                        gametic++;
                    }
                    MVD_Timeline(S->s[me].as, gametic);
                    tl_publish(me, EV_NONE);
                    sem_post(&S->done);
                    goto next;
                }
                break;          // the snapshot sleeps on: its echo answers
            }

            case CMD_COLLAPSE:
                // This universe survives the collapse and inherits every kill made
                // in the others. Each address the coordinator sends is a monster
                // that exists here too - same allocation, same address, since
                // every timeline descends from one level load - and that some other
                // universe killed. It dies here by Doom's own rules, where it
                // stands, credited to the marine.
                S->collapsed = 0;
                for (i = 0; i < S->ncollapse; i++)
                {
                    mobj_t *m = (mobj_t *) S->collapse_addr[i];
                    thinker_t *th;

                    for (th = thinkercap.next; th != &thinkercap; th = th->next)
                        if (th == &m->thinker)
                            break;
                    if (th == &thinkercap || th->function.acp1 != (actionf_p1) P_MobjThinker
                        || !(m->flags & MF_COUNTKILL) || m->health <= 0)
                        continue;
                    S->collapse_x[S->collapsed] = m->x >> FRACBITS;
                    S->collapse_y[S->collapsed] = m->y >> FRACBITS;
                    S->collapsed++;
                    P_DamageMobj(m, NULL, players[0].mo, m->health);
                }
                // ...and their memories: every room any other self has been in
                S->inherited = nav_mode ? Nav_Inherit(S->brain) : 0;
                // ...and their automaps: every line any other self has seen, and
                // (play mode) every line around a room another self entered. Only
                // the picture: the count the run records is the coordinator's
                for (i = 0; i < numlines && i < MV_LINES_MAX; i++)
                {
                    int f = lines[i].frontsector ? (int)(lines[i].frontsector - sectors) : -1;
                    int b = lines[i].backsector ? (int)(lines[i].backsector - sectors) : -1;
                    if (S->mapped[i] || (f >= 0 && f < MV_SECT_MAX && S->rooms[f])
                        || (b >= 0 && b < MV_SECT_MAX && S->rooms[b]))
                        lines[i].flags |= ML_MAPPED;
                }
                tl_publish(me, EV_NONE);
                sem_post(&S->done);
                break;

            case CMD_STEP:
            {
                struct rusage ru0, ru1;
                struct timespec t0, t1;

                getrusage(RUSAGE_SELF, &ru0);
                clock_gettime(CLOCK_MONOTONIC, &t0);
                tl_me = s->as == me ? me : -1;     // an echo logs nothing: it already happened
                s->nnote = 0;
                if (s->src == 1)
                {
                    tree_cmds[0] = s->cmd_in;          // the player's
                    event = EV_NONE;
                }
                else if (s->src == 2)
                {
                    tree_cmds[0] = mvp_cmd(s->as);     // the recording's
                    event = EV_NONE;
                }
                else if (s->src == 3)
                {
                    // a bot session replayed: the recording moves the marine, and
                    // the bot thinks as it did, so it remembers what it remembered.
                    // Its thinking does not touch the game; its command goes unused.
                    event = bot_think(&tree_cmds[0]);
                    if (event == EV_DEAD || event == EV_EXIT)
                        event = EV_NONE;               // the step below finds out, as for 2
                    tree_cmds[0] = mvp_cmd(s->as);
                }
                else
                    event = bot_think(&tree_cmds[0]);
                s->cmd_out = tree_cmds[0];
                if (event != EV_DEAD && event != EV_EXIT)
                {
                    netcmds = tree_cmds;
                    G_Ticker();
                    gametic++;
                }
                if (players[0].health <= 0)
                    event = EV_DEAD;
                if (gamestate != GS_LEVEL)
                    event = EV_EXIT;    // it pressed the exit: this timeline finished the level
                MVD_Timeline(s->as >= 0 ? s->as : me, gametic);   // where it is, and its frame if someone watches
                tl_publish(me, event);
                clock_gettime(CLOCK_MONOTONIC, &t1);
                getrusage(RUSAGE_SELF, &ru1);
                s->minflt = ru1.ru_minflt - ru0.ru_minflt;
                s->step_ns = (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec);
                sem_post(&S->done);
                break;
            }
        }
    next:
        ;
    }
}

// ---------------------------------------------------------------- collapse
//
// The coordinator is the common ancestor of every timeline: it loaded the level
// and forked the trunk before tic 0, and has not moved since. So its own thinker
// list names, at their addresses, every monster of the level - and in every
// timeline those monsters sit at the same addresses. It reads each universe's
// copy of each monster in place with process_vm_readv (the primitive behind
// whitequark's unfork), finds the ones that some universe killed, and hands that
// list to the survivor.

static int mv_peek(pid_t pid, const void *addr, void *buf, size_t n)
{
    struct iovec l = { buf, n }, r = { (void *) addr, n };
    return process_vm_readv(pid, &l, 1, &r, 1, 0) == (ssize_t) n ? 0 : -1;
}

static int mv_dead_in(pid_t pid, mobj_t *m)
{
    mobj_t c;

    if (mv_peek(pid, m, &c, sizeof(c)) != 0)
        return 0;
    // a corpse stays allocated; a monster freed on death (no corpse) no longer
    // holds a mobj of its type at that address - in vanilla a counted monster
    // only goes away by dying
    return c.thinker.function.acp1 != (actionf_p1) P_MobjThinker || c.type != m->type
           || c.health <= 0;
}

static void trace_live(int nslots, const int *live, int tag)
{
    static int   sl[MV_SLOTS];
    static pid_t pd[MV_SLOTS];
    int s, n = 0;

    for (s = 0; s < nslots; s++)
        if (live[s] && S->s[s].pid)
        {
            sl[n] = s;
            pd[n++] = S->s[s].pid;
        }
    MVT_FramesTagged(tag, n, sl, pd);
}

static int collapse_into = -1;  // play mode: the survivor is the timeline being played
static const uint8_t *collapse_had;     // play mode: the rooms it had entered (MV_SECT_MAX flags)

static int mv_collapse(int nslots, int *live, int tic, FILE *fev)
{
    static uint8_t mind[MV_SLOTS][NAV_MAXSEC];
    static int known[MV_SLOTS];
    thinker_t *th;
    int s, best = -1, n = 0, total = 0, union_dead = 0, best_dead = 0, reads = 0;

    // The brains first. The bot's memory is a static of this program, so it sits
    // at the same address in every timeline, the ancestor included: read it there.
    // The survivor is the one that has seen the most of the level (then: the most
    // kills, the most health) - the furthest along.
    for (s = 0; s < nslots; s++)
    {
        known[s] = 0;
        if (!live[s] || S->s[s].health <= 0)
            continue;
        memset(mind[s], 0, NAV_MAXSEC);
        if (nav_mode && mv_peek(S->s[s].pid, Nav_Visited(), mind[s], NAV_MAXSEC) == 0)
        {
            MVT_Read(tic, s, Nav_Visited(), NAV_MAXSEC, "brain");
            int k;
            for (k = 0; k < NAV_MAXSEC; k++)
                known[s] += mind[s][k] != 0;
            reads++;
        }
        if (best < 0 || known[s] > known[best]
            || (known[s] == known[best] && (S->s[s].kills > S->s[best].kills
                || (S->s[s].kills == S->s[best].kills && S->s[s].health > S->s[best].health))))
            best = s;
    }
    if (collapse_into >= 0 && collapse_into < nslots && live[collapse_into])
        best = collapse_into;
    if (best < 0)
        return -1;

    if (MVT_On())
        trace_live(nslots, live, -tic);     // every universe, just before it is read

    S->ncollapse = 0;
    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        mobj_t *m = (mobj_t *) th;
        int any = 0, mine;

        if (th->function.acp1 != (actionf_p1) P_MobjThinker || !(m->flags & MF_COUNTKILL))
            continue;
        total++;
        for (s = 0; s < nslots; s++)
            if (live[s] && s != best)
            {
                any |= mv_dead_in(S->s[s].pid, m);
                MVT_Read(tic, s, m, sizeof(mobj_t), "monster");
                reads++;
            }
        mine = mv_dead_in(S->s[best].pid, m);
        MVT_Read(tic, best, m, sizeof(mobj_t), "monster");
        best_dead += mine;
        if (mine && fev)    // already dead in the survivor (position as the ancestor has it)
            fprintf(fev, "%d,collapse_had,%d,%d,%d\n", tic, best, m->x >> FRACBITS, m->y >> FRACBITS);
        union_dead += mine || any;
        if (any && !mine && S->ncollapse < MV_COLLAPSE_MAX)
            S->collapse_addr[S->ncollapse++] = (uintptr_t) m;
    }

    // what their automaps show: the level's lines sit at the same address in every
    // universe; one read each, and the lines any of the others has seen
    memset(S->mapped, 0, sizeof(S->mapped));
    {
        static line_t buf[MV_LINES_MAX];
        int nl = numlines < MV_LINES_MAX ? numlines : MV_LINES_MAX, k;
        for (s = 0; s < nslots; s++)
            if (live[s] && s != best && mv_peek(S->s[s].pid, lines, buf, nl * sizeof(line_t)) == 0)
            {
                MVT_Read(tic, s, lines, nl * sizeof(line_t), "automap");
                reads++;
                for (k = 0; k < nl; k++)
                    S->mapped[k] |= (buf[k].flags & ML_MAPPED) != 0;
            }
    }

    // what the others saw: the union of their memories
    memset(S->brain, 0, sizeof(S->brain));
    if (nav_mode)
        for (s = 0; s < nslots; s++)
            if (live[s] && s != best && S->s[s].health > 0)
            {
                int k;
                for (k = 0; k < NAV_MAXSEC; k++)
                    S->brain[k] |= mind[s][k];
            }

    // How much automap the run records it gaining: the lines around the rooms it
    // learns of here (its other selves' memories; in play mode, the rooms they
    // entered too) that were not around a room it knew already. What the others
    // drew reaches its automap as well, but drawing is not part of the run: the
    // run's record is the same drawn or not, live or replayed.
    {
        static uint8_t gain[MV_SECT_MAX], had[MV_SECT_MAX];
        int k, mem = nav_mode && S->s[best].health > 0;    // mind[best] is this collapse's
        for (k = 0; k < MV_SECT_MAX; k++)
        {
            had[k] = (mem && k < NAV_MAXSEC && mind[best][k]) || (collapse_had && collapse_had[k]);
            gain[k] = !had[k] && ((k < NAV_MAXSEC && S->brain[k]) || S->rooms[k]);
        }
        S->nmapped = 0;
        for (k = 0; k < numlines && k < MV_LINES_MAX; k++)
        {
            int f = lines[k].frontsector ? (int) (lines[k].frontsector - sectors) : -1;
            int b = lines[k].backsector ? (int) (lines[k].backsector - sectors) : -1;
            f = f < MV_SECT_MAX ? f : -1;
            b = b < MV_SECT_MAX ? b : -1;
            if (((f >= 0 && gain[f]) || (b >= 0 && gain[b])) && !(f >= 0 && had[f]) && !(b >= 0 && had[b]))
                S->nmapped++;
        }
    }

    if (MVT_On())
        trace_live(nslots, live, -(tic + 1000000));  // ...and just after: reading copies

    S->s[best].cmd = CMD_COLLAPSE;
    sem_post(&S->s[best].go);
    mv_done();
    // what the survivor wrote into its own memory: the monsters it now knows dead,
    // and its bot's memory of the rooms, if it learnt any
    {
        int k;
        for (k = 0; k < S->ncollapse; k++)
            MVT_Read(tic, best, (const void *) S->collapse_addr[k], sizeof(mobj_t), "write_monster");
        if (nav_mode && S->inherited > 0)
            MVT_Read(tic, best, Nav_Visited(), NAV_MAXSEC, "write_brain");
    }

    for (s = 0; s < nslots; s++)
        if (live[s] && s != best)
        {
            if (fev) fprintf(fev, "%d,collapse,%d,%d,0\n", tic, s, best);
            MVD_Event(tic, MVD_COLLAPSE, s, best);
            live[s] = 0;
            S->s[s].cmd = CMD_EXIT;
            sem_post(&S->s[s].go);
            n++;
        }
    for (s = 0; s < S->collapsed; s++)
        if (fev) fprintf(fev, "%d,collapse_kill,%d,%d,%d\n", tic, best, S->collapse_x[s], S->collapse_y[s]);
    if (fev) fprintf(fev, "%d,collapse_reads,%d,%d,%d\n", tic, best, reads, n + 1);
    if (fev) fprintf(fev, "%d,collapse_rooms,%d,%d,%d\n", tic, best, S->inherited, S->collapsed);
    if (fev) fprintf(fev, "%d,collapse_automap,%d,%d,-1\n", tic, best, S->nmapped);
    printf("collapse at tic %d: %d universes into timeline %d (%d memory reads). It had killed %d of "
           "%d monsters; the union of all universes, %d; the collapse killed %d more. "
           "It inherited the memory of %d rooms it had never been in, and %d lines of automap.\n",
           tic, n + 1, collapse_into >= 0 ? S->tl_of[best] : best,   // play mode: its timeline, not its slot
           reads, best_dead, total, union_dead, S->collapsed, S->inherited, S->nmapped);
    return best;
}


// ================================================================ play mode
//
// -mvplay: one timeline at a time. The player (the bot, -mvplaybot; or the
// recording, -mvplayback FILE) plays the active timeline; the others are paused
// processes, not stepped. A split forks the active timeline: the copy waits,
// paused, where it was born. A switch makes another timeline active, at its own
// game tic. A collapse folds every timeline into the active one.
//
// Every timeline's commands are recorded, from its birth, with a sleeping
// snapshot of it at its birth. The other timelines are shown by echoes: forked
// from a snapshot, an echo replays what its timeline played, in step with the
// active one's game tic, and writes into that timeline's row of the shared window
// (ghosts, screens, the automap arrows). An echo that reaches the end of its
// timeline's recording stops there, frozen where the player left it; its game
// state must then be that timeline's exactly (checked: same hash).
//
// -mvplayrec FILE writes the session; -mvplayback FILE replays it (headless,
// with the tracer if wanted): the same states, tic for tic.

typedef struct
{
    int  slot, tl, parent, born, gt, snap, snap_gt, state, echo, echo_gt, end_canon_ok;
    uint32_t end_canon;
} mvp_t;
enum { MVP_PAUSED, MVP_ACTIVE, MVP_DEAD, MVP_EXIT, MVP_GONE };
typedef struct { int p, kind, a, b, k; } mvp_ev_t;
enum { MVP_SPLIT, MVP_SWITCH, MVP_COLLAPSE, MVP_END };

static mvp_t    tls[MVP_TL];
static uint8_t  mvp_seen[MVP_TL][MV_SECT_MAX];   // the rooms each timeline has entered
static uint8_t  mvp_had[MV_SECT_MAX];            // the survivor's, as they were before a collapse
static int      ntl, mvp_nslots;
static mvp_ev_t pev[4096];
static int      npev;
static int      rec_bot, rec_screens = -1;       // a recording: the bot played it, seeing that many screens

static int mvp_newslot(void)
{
    if (mvp_nslots >= MV_SLOTS)
        I_Error("mv: out of slots");
    S->s[mvp_nslots].as = -1;
    return mvp_nslots++;
}

static void mvp_cmd_to(int slot, int cmd)
{
    S->s[slot].cmd = cmd;
    sem_post(&S->s[slot].go);
}

static int mvp_by_slot(int slot)
{
    int i;
    for (i = 0; i < ntl; i++)
        if (tls[i].slot == slot)
            return i;
    return -1;
}

// a sleeping copy of timeline i as it is now: its echoes start there
static void mvp_snapshot(int i)
{
    int sn = mvp_newslot();
    S->s[tls[i].slot].fork_base = sn;
    mvp_cmd_to(tls[i].slot, CMD_SNAP);
    mv_done();
    if (tls[i].snap >= 0)
        mvp_cmd_to(tls[i].snap, CMD_EXIT);     // the older one is no longer needed
    tls[i].snap = sn;
    tls[i].snap_gt = tls[i].gt;
}

static void mvp_kill_echo(int i)
{
    if (tls[i].echo >= 0)
        mvp_cmd_to(tls[i].echo, CMD_EXIT);
    tls[i].echo = -1;
}

// an echo of timeline i at game tic T (or where its recording ends, if sooner)
static void mvp_spawn_echo(int i, int T)
{
    int e, to = T < tls[i].gt ? T : tls[i].gt;
    if (tls[i].snap < 0 || to < tls[i].snap_gt)
        return;
    e = mvp_newslot();
    S->s[tls[i].snap].fork_base = e;
    S->s[tls[i].snap].fork_as = tls[i].slot;
    S->s[tls[i].snap].ff = to - tls[i].snap_gt;
    mvp_cmd_to(tls[i].snap, CMD_SPAWN);
    mv_done();
    tls[i].echo = e;
    tls[i].echo_gt = to;
    MVD_Show(tls[i].slot, 1);
}

// the active timeline's game tic changed (a switch): every echo again, there
static void mvp_echoes(int active, int T)
{
    int i;
    for (i = 0; i < ntl; i++)
    {
        mvp_kill_echo(i);
        if (i == active || tls[i].state != MVP_PAUSED)
            continue;
        if (tls[i].snap_gt <= T)
            mvp_spawn_echo(i, T);
        else
            MVD_Show(tls[i].slot, 0);       // not born yet, at this game tic
    }
}

static void mvp_log_event(FILE *fev, FILE *frec, int p, int kind, int a, int b, int k)
{
    static const char *nm[] = {"split", "switch", "collapse", "end"};
    if (fev) fprintf(fev, "%d,play_%s,%d,%d,%d\n", p, nm[kind], a, b, k);
    if (frec) fprintf(frec, "%s %d %d %d %d\n", nm[kind], p, a, b, k);
}

static void mvp_load(const char *path)
{
    FILE *f = fopen(path, "r");
    char w[32];
    if (!f)
        I_Error("mv: cannot read %s", path);
    while (fscanf(f, "%31s", w) == 1)
    {
        if (!strcmp(w, "mvplay"))
        {
            int v;
            if (fscanf(f, "%d", &v) != 1 || v != 1)
                I_Error("mv: %s: not a recording this program can play", path);
        }
        else if (!strcmp(w, "player"))
        {
            if (fscanf(f, "%31s", w) != 1)
                I_Error("mv: bad recording");
            rec_bot = !strcmp(w, "bot");
        }
        else if (!strcmp(w, "screens"))
        {
            if (fscanf(f, "%d", &rec_screens) != 1)
                I_Error("mv: bad recording");
        }
        else if (!strcmp(w, "cmds"))
        {
            int tl, born, n, j;
            if (fscanf(f, "%d %d %d", &tl, &born, &n) != 3 || tl < 0 || tl >= MVP_TL || n > MVP_MAXT)
                I_Error("mv: bad recording");
            for (j = 0; j < n; j++)
            {
                int fm, sm, at, ch, bt;
                ticcmd_t *c = &R[tl].c[j];
                if (fscanf(f, "%d %d %d %d %d", &fm, &sm, &at, &ch, &bt) != 5)
                    I_Error("mv: bad recording");
                memset(c, 0, sizeof(*c));
                c->forwardmove = fm; c->sidemove = sm; c->angleturn = at; c->chatchar = ch; c->buttons = bt;
            }
        }
        else if (npev < 4096)
        {
            static const char *nm[] = {"split", "switch", "collapse", "end"};
            mvp_ev_t *e = &pev[npev];
            int k;
            if (fscanf(f, "%d %d %d %d", &e->p, &e->a, &e->b, &e->k) != 4)
                continue;
            for (k = 0; k < 4; k++)
                if (!strcmp(w, nm[k]))
                    e->kind = k;
            npev++;
        }
    }
    fclose(f);
}

static void mvp_session(int run, int *nslots_io, FILE *fev, const char *out)
{
    FILE *fplay = NULL, *frec = NULL;
    static int live[MV_SLOTS], shown[MV_SLOTS];
    int p, i, active = 0, back = 0, next_ev = 0, splits = 0, switches = 0, collapses = 0, mismatches = 0, checks = 0;
    int last_split = -1000, last_switch = 0, collapse_p = -1, cap = 5, stint = 700;
    int bot = M_CheckParm("-mvplaybot") > 0, q, human = 0, waiting = 0;
    const char *recpath = NULL, *backpath = NULL;

    if ((q = M_CheckParmWithArgs("-mvplayrec", 1)))
        recpath = myargv[q + 1];
    if ((q = M_CheckParmWithArgs("-mvplayback", 1)))
        backpath = myargv[q + 1];
    if ((q = M_CheckParmWithArgs("-mvplaycap", 1)))
        cap = atoi(myargv[q + 1]);
    if ((q = M_CheckParmWithArgs("-mvplaystint", 1)))
        stint = atoi(myargv[q + 1]);
    if ((q = M_CheckParmWithArgs("-mvplaycollapse", 1)))
        collapse_p = atoi(myargv[q + 1]);
    back = backpath != NULL;
    if (back)
        mvp_load(backpath);
    if (back && bot)
        rec_bot = 1;            // a recording older than its "player" line: the bot played it
    human = !bot && !back && MVD_Human();
    if (!bot && !back && !human)
        I_Error("-mvplay: who plays? -mvplaybot, -mvplayback FILE, or -mvdemo (you)");
    if (out)
    {
        char path[512];
        snprintf(path, sizeof(path), "%s.play.csv", out);
        fplay = fopen(path, "w");
        if (fplay) fprintf(fplay, "p,tl,gt,x,y,health,kills,role,canon\n");
    }
    if (recpath && !back)
        frec = fopen(recpath, "w");
    if (frec)
    {
        fprintf(frec, "mvplay 1\n");
        if (bot)
            fprintf(frec, "player bot\nscreens %d\n", nav_mode ? Nav_Screens() : 0);
        else
            fprintf(frec, "player you\n");
    }
    // replaying a bot's session, the bot thinks again: what it saw on the screens
    // changed where it went, so it must see the same ones to remember the same
    if (back && rec_bot && nav_mode && rec_screens >= 0 && rec_screens != Nav_Screens())
        printf("mv: the bot played %s seeing %d wall screens, and sees %d here: the game replays "
               "the same, its memory may not (use the same map, and -mvnoscreens only if it was used)\n",
               backpath, rec_screens, Nav_Screens());

    mvp_nslots = *nslots_io;
    // timeline 0: the trunk, already forked at slot 0
    memset(tls, 0, sizeof(tls));
    tls[0].slot = 0; tls[0].tl = 0; tls[0].parent = -1; tls[0].state = MVP_ACTIVE;
    tls[0].snap = tls[0].echo = -1;
    ntl = 1;
    S->tl_of[0] = 0;
    while (!S->s[0].pid)
        sched_yield();
    tls[0].gt = tls[0].born = S->s[0].gt;
    S->born[0] = tls[0].born;
    mvp_snapshot(0);
    MVD_Play(0);

    for (p = 0; p < run; p++)
    {
        int n, a = tls[active].slot, ev, split_k = 0, want_switch = -1, want_collapse = 0, end = 0;
        mv_slot_t *sl = &S->s[a];
        int stepping = tls[active].state == MVP_ACTIVE;    // or the player is choosing where to go on

        // 1. this tic: the active timeline, and every echo still within its recording
        for (i = 0; i < mvp_nslots; i++)
            live[i] = shown[i] = 0;
        for (i = 0; i < ntl; i++)
            if (tls[i].state == MVP_PAUSED || tls[i].state == MVP_ACTIVE)
                shown[tls[i].slot] = 1;
        if (!MVD_BeforeTic(p, shown, mvp_nslots))
            break;
        if (human)
        {
            int hs, hw, hc, hq;
            MVD_Input(&sl->cmd_in, &hs, &hw, &hc, &hq);
            if (hs) split_k = 2;
            if (hw >= 0) want_switch = mvp_by_slot(hw);
            if (hc) want_collapse = 1;
            if (hq) end = 1;
        }
        sl->src = back ? (rec_bot ? 3 : 2) : bot ? 0 : 1;
        n = 0;
        if (stepping)
        {
            mvp_cmd_to(a, CMD_STEP);
            n = 1;
        }
        for (i = 0; i < ntl; i++)
            if (tls[i].echo >= 0 && tls[i].echo_gt < tls[i].gt)
            {
                S->s[tls[i].echo].src = 2;
                mvp_cmd_to(tls[i].echo, CMD_STEP);
                tls[i].echo_gt++;
                n++;
            }
        while (n--)
            mv_done();

        // 2. what happened: record the active timeline's command, log, check the echoes
        if (stepping && sl->sector >= 0 && sl->sector < MV_SECT_MAX && !mvp_seen[active][sl->sector])
        {
            mvp_seen[active][sl->sector] = 1;
            if (fev) fprintf(fev, "%d,visit,%d,-1,%d\n", p, a, sl->sector);
        }
        {
            mvp_t *t = &tls[active];
            int j = t->gt - t->born;
            if (stepping && !back && j >= 0 && j < MVP_MAXT)
                R[t->tl].c[j] = sl->cmd_out;
            t->gt = sl->gt;
            if (fplay && stepping)
                fprintf(fplay, "%d,%d,%d,%d,%d,%d,%d,a,%08x\n", p, a, t->gt, sl->x, sl->y, sl->health, sl->kills, sl->canon_g);
        }
        for (i = 0; i < ntl; i++)
            if (tls[i].echo >= 0)
            {
                mv_slot_t *es = &S->s[tls[i].echo];
                if (fplay)
                    fprintf(fplay, "%d,%d,%d,%d,%d,%d,%d,e,%08x\n", p, tls[i].slot, es->gt, es->x, es->y, es->health, es->kills, es->canon_g);
                // an echo at the end of its timeline's recording must be that timeline, exactly
                if (tls[i].echo_gt == tls[i].gt && !tls[i].end_canon_ok)
                {
                    checks++;
                    tls[i].end_canon_ok = 1;
                    if (es->canon_g != tls[i].end_canon)
                    {
                        mismatches++;
                        if (fev) fprintf(fev, "%d,echo_mismatch,%d,%08x,%08x\n", p, tls[i].slot, es->canon_g, tls[i].end_canon);
                    }
                }
            }
        if (fev)
        {
            static const char *nk[] = {"", "kill", "use", "cross", "shoot"};
            int k;
            for (k = 0; k < sl->nnote && k < 16; k++)
                if (sl->note[k][0] == MV_NOTE_KILL)
                    fprintf(fev, "%d,kill,%d,%d,%d\n", p, a, sl->note[k][2], sl->note[k][3]);
                else
                    fprintf(fev, "%d,%s,%d,%d,%d\n", p, nk[sl->note[k][0]], a, sl->note[k][1], sl->note[k][2]);
            sl->nnote = 0;
        }
        ev = stepping ? sl->event : EV_NONE;
        if (ev == EV_DEAD || ev == EV_EXIT)
        {
            tls[active].state = ev == EV_DEAD ? MVP_DEAD : MVP_EXIT;
            if (fev) fprintf(fev, "%d,%s,%d,-1,%d\n", p, ev == EV_DEAD ? "death" : "exit", a, tls[active].gt);
            MVD_Event(p, ev == EV_DEAD ? MVD_DEATH : MVD_EXIT, a, -1);
        }

        // 3. what the player does: the recording's actions at this tic, or the bot player's
        if (back)
            while (next_ev < npev && pev[next_ev].p == p)
            {
                mvp_ev_t *e = &pev[next_ev++];
                if (e->kind == MVP_SPLIT) split_k = 2;
                if (e->kind == MVP_SWITCH) want_switch = mvp_by_slot(e->b);
                if (e->kind == MVP_COLLAPSE) want_collapse = 1;
                if (e->kind == MVP_END) end = 1;
            }
        else if (bot)
        {
            int nalive = 0, best = -1;
            for (i = 0; i < ntl; i++)
            {
                nalive += tls[i].state == MVP_PAUSED || tls[i].state == MVP_ACTIVE;
                if (tls[i].state == MVP_PAUSED && (best < 0 || tls[i].gt < tls[best].gt))
                    best = i;
            }
            // at a doorway with k ways, the bot player splits, if it may
            if (ev == EV_DECISION && (nav_mode ? sl->k : 2) >= 2 && nalive < cap && p - last_split >= 175 && collapse_p != -2)
                split_k = 2;
            // a stint in each timeline, then the least played one
            if (best >= 0 && (tls[active].state != MVP_ACTIVE || (p - last_switch >= stint && p - last_split >= 210)))
                want_switch = best;
            if (collapse_p >= 0 && p >= collapse_p && nalive > 1 && tls[active].state == MVP_ACTIVE)
            {
                want_collapse = 1;
                want_switch = -1;
                collapse_p = -2;    // once
            }
        }
        if (ev == EV_DECISION && !split_k)
        {
            // the bot at a doorway decides alone
            sl->cmd = CMD_FORK;
            sl->fork_k = 1;
            sl->fork_nobot = 0;
            sl->fork_base = mvp_nslots;
            sem_post(&sl->go);
            mv_done();
        }

        // 4. the player's actions, always in this order: split, collapse, switch
        if (split_k && tls[active].state == MVP_ACTIVE && ntl < MVP_TL)
        {
            int c = mvp_newslot(), j = ntl++;
            S->s[c].as = c;
            S->s[c].pid = 0;
            sl->cmd = CMD_FORK;
            sl->fork_k = 2;
            sl->fork_nobot = !(ev == EV_DECISION);   // the bot's doorway (live or replayed), or the player's own split
            sl->fork_base = c;
            sem_post(&sl->go);
            mv_done();
            while (!S->s[c].pid)
                sched_yield();
            memset(&tls[j], 0, sizeof(tls[j]));
            tls[j].slot = c; tls[j].tl = j; tls[j].parent = a; tls[j].state = MVP_PAUSED;
            tls[j].snap = tls[j].echo = -1;
            tls[j].born = tls[j].gt = tls[active].gt;
            S->tl_of[c] = j;
            MVD_Name(c, j);             // on screen it is timeline j, whichever slot it got
            S->born[j] = tls[j].born;
            memcpy(mvp_seen[j], mvp_seen[active], sizeof(mvp_seen[j]));   // it remembers its past
            mvp_snapshot(j);
            tls[j].end_canon = S->s[c].canon_g;
            MVD_Event(p, MVD_FORK, a, c);
            mvp_spawn_echo(j, tls[active].gt);      // it stands where it was born
            mvp_log_event(fev, frec, p, MVP_SPLIT, a, c, 2);
            splits++;
            last_split = p;
        }
        if (want_collapse && tls[active].state == MVP_ACTIVE)
        {
            int k, folded = 0;
            for (k = 0; k < mvp_nslots; k++)
                live[k] = 0;
            for (k = 0; k < ntl; k++)
            {
                mvp_kill_echo(k);
                if (tls[k].state == MVP_PAUSED || tls[k].state == MVP_ACTIVE)
                    live[tls[k].slot] = 1;
            }
            collapse_into = tls[active].slot;
            memcpy(mvp_had, mvp_seen[active], sizeof(mvp_had));
            collapse_had = mvp_had;
            {
                // the rooms the others entered and the survivor did not: its automap gains them
                int r, nr = 0;
                memset(S->rooms, 0, sizeof(S->rooms));
                for (k = 0; k < ntl; k++)
                    if (k != active && tls[k].state == MVP_PAUSED)
                        for (r = 0; r < MV_SECT_MAX; r++)
                            if (mvp_seen[k][r] && !mvp_seen[active][r] && !S->rooms[r])
                            {
                                S->rooms[r] = 1;
                                nr++;
                            }
                for (r = 0; r < MV_SECT_MAX; r++)
                    if (S->rooms[r])
                    {
                        mvp_seen[active][r] = 1;
                        if (fev) fprintf(fev, "%d,inherit,%d,-1,%d\n", p, tls[active].slot, r);
                    }
                if (fev) fprintf(fev, "%d,play_rooms,%d,%d,-1\n", p, tls[active].slot, nr);
            }
            if (mv_collapse(mvp_nslots, live, p, fev) >= 0)
            {
                for (k = 0; k < ntl; k++)
                    if (tls[k].state == MVP_PAUSED)
                    {
                        tls[k].state = MVP_GONE;
                        if (tls[k].snap >= 0)
                            mvp_cmd_to(tls[k].snap, CMD_EXIT);
                        tls[k].snap = -1;
                        folded++;
                    }
                MVD_FoldResult(tls[active].slot, folded + 1, S->inherited, S->collapsed);
                mvp_snapshot(active);   // the survivor changed: its echoes start from here
                collapses++;
                mvp_log_event(fev, frec, p, MVP_COLLAPSE, tls[active].slot, folded, 0);
            }
            collapse_into = -1;
            collapse_had = NULL;
            memset(S->rooms, 0, sizeof(S->rooms));
        }
        if (want_switch >= 0 && want_switch != active && tls[want_switch].state == MVP_PAUSED)
        {
            int from = active;
            if (tls[active].state == MVP_ACTIVE)
            {
                tls[active].state = MVP_PAUSED;
                tls[active].end_canon = S->s[tls[active].slot].canon_g;
                tls[active].end_canon_ok = 0;
            }
            active = want_switch;
            tls[active].state = MVP_ACTIVE;
            mvp_kill_echo(active);
            MVD_Show(tls[active].slot, 1);
            MVD_Play(tls[active].slot);
            mvp_echoes(active, tls[active].gt);
            mvp_log_event(fev, frec, p, MVP_SWITCH, tls[from].slot, tls[active].slot, tls[active].gt);
            switches++;
            last_switch = p;
        }
        if (tls[active].state != MVP_ACTIVE)
        {
            int k, any = 0;
            for (k = 0; k < ntl; k++)
                any |= tls[k].state == MVP_PAUSED;
            if (!any)
                end = 1;            // dead or out, and nowhere left to go
            else if (human && !waiting)
                MVD_PickNext();     // dead or out here: the player picks another timeline
            waiting = 1;
        }
        else
            waiting = 0;

        // a timeline born at the game tic the player has reached: its echo appears
        for (i = 0; i < ntl; i++)
            if (i != active && tls[i].state == MVP_PAUSED && tls[i].echo < 0 && tls[i].snap_gt <= tls[active].gt)
                mvp_spawn_echo(i, tls[active].gt);

        MVD_AfterTic(p, shown, mvp_nslots);
        while (waitpid(-1, NULL, WNOHANG) > 0)
            ;
        if (end)
            break;
    }

    mvp_log_event(fev, frec, p, MVP_END, tls[active].slot, 0, 0);
    if (frec)
    {
        for (i = 0; i < ntl; i++)
        {
            int j, n = tls[i].gt - S->born[i];
            if (n < 0) n = 0;
            fprintf(frec, "cmds %d %d %d\n", i, S->born[i], n);
            for (j = 0; j < n; j++)
            {
                ticcmd_t *c = &R[i].c[j];
                fprintf(frec, "%d %d %d %d %d\n", c->forwardmove, c->sidemove, c->angleturn, c->chatchar, c->buttons);
            }
        }
        fclose(frec);
    }
    printf("play: %d tics of play, %d timelines, %d splits, %d switches, %d collapses; "
           "echoes checked at their end: %d, mismatches: %d\n", p, ntl, splits, switches, collapses, checks, mismatches);
    for (i = 0; i < ntl; i++)
        printf("  timeline %d (slot %d, from %d): born at gametic %d, now %d, %s\n", i, tls[i].slot,
               tls[i].parent >= 0 ? S->tl_of[tls[i].parent] : -1, S->born[i], tls[i].gt,
               (const char *[]){"paused", "active", "dead", "exited", "folded"}[tls[i].state]);
    if (fplay) fclose(fplay);
    for (i = 0; i < mvp_nslots; i++)
        if (S->s[i].pid)
        {
            S->s[i].cmd = CMD_EXIT;
            sem_post(&S->s[i].go);
        }
    *nslots_io = mvp_nslots;
}

// ---------------------------------------------------------------- coordinator

typedef struct { int wp; uint32_t canon; int slot; } join_t;

void MV_Tree(void)
{
    static int  live[MV_SLOTS], parent[MV_SLOTS];
    static join_t joins[MV_SLOTS];
    int nslots = 1, njoins = 0, tic, p, i, run = 1400;
    int forks = 0, merges = 0, deaths = 0, exits = 0, peak = 1, collapse_at = -1, maxlive = 64;
    int collapse_live = 0, collapses = 0, collapse_age = 525, full_since = -1;
    static int was_doubting[MV_SLOTS];
    static uint8_t seen[MV_SLOTS][NAV_MAXSEC];   // where each timeline has been (for the viewer)
    FILE *fpos = NULL, *fev = NULL;
    int trace_writes = 0;
    static int   tr_slots[MV_SLOTS];
    static pid_t tr_pids[MV_SLOTS];
    pid_t pid0;

    if ((p = M_CheckParmWithArgs("-mvrun", 1)))
        run = atoi(myargv[p + 1]);
    mv_nomerge = M_CheckParm("-mvnomerge") > 0;
    if ((p = M_CheckParmWithArgs("-mvmax", 1)))
        maxlive = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvcollapse", 1)))
        collapse_at = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvcollapseat", 1)))
        collapse_live = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvcollapseage", 1)))
        collapse_age = atoi(myargv[p + 1]);
    if (collapse_live > 1 && maxlive > collapse_live)
        maxlive = collapse_live;    // full: no more forks until it folds
    if ((p = M_CheckParmWithArgs("-mvout", 1)))
    {
        char path[512];
        snprintf(path, sizeof(path), "%s.pos.csv", myargv[p + 1]);
        fpos = fopen(path, "w");
        snprintf(path, sizeof(path), "%s.events.csv", myargv[p + 1]);
        fev = fopen(path, "w");
        if (fpos) fprintf(fpos, "tic,slot,x,y,health,kills,state\n");
        if (fev) fprintf(fev, "tic,event,slot,other,wp\n");
    }

    if ((p = M_CheckParmWithArgs("-mvtrace", 1)))
    {
        int every = 35, q;
        if ((q = M_CheckParmWithArgs("-mvtraceevery", 1)))
            every = atoi(myargv[q + 1]);
        trace_writes = M_CheckParm("-mvtracewrites") > 0;
        if ((q = M_CheckParmWithArgs("-mvtracedense", 1)))
            MVT_Dense(atoi(myargv[q + 1]));
        if (!MVT_Init(myargv[p + 1], every))
            I_Error("mv: cannot write the trace");
    }

    bot_load();

    S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (S == MAP_FAILED)
        I_Error("mv: no shared memory");
    sem_init(&S->done, 1, 0);
    for (i = 0; i < MV_SLOTS; i++)
    {
        sem_init(&S->s[i].go, 1, 0);
        S->s[i].as = -1;
    }
    S->s[0].as = 0;
    if (M_CheckParm("-mvplay"))
    {
        // what every timeline plays, shared by all: the echoes replay it
        R = mmap(NULL, sizeof(mvp_rec_t) * MVP_TL, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (R == MAP_FAILED)
            I_Error("mv: no memory for the recording");
    }
    MVD_Init(MV_SLOTS);         // -mvdemo / -mvrecord: frames shared by every timeline

    // Timelines fork from timelines, so most of them are not this process's
    // children: become their reaper anyway.
    prctl(PR_SET_CHILD_SUBREAPER, 1);

    mv_coord = getpid();
    I_AtExit(mv_on_error, true);

    // Slot 0: the trunk. This process stays out of the game from here on.
    pid0 = fork();
    if (pid0 < 0)
        I_Error("mv: fork failed");
    if (pid0 == 0)
    {
        tl_publish(0, EV_NONE);
        tl_loop(0);
    }
    live[0] = 1;
    parent[0] = -1;
    if (fev) fprintf(fev, "0,start,0,-1,0\n");
    MVD_Start();                // the window, in this process only: no timeline inherits it

    if (MVT_On())
    {
        size_t bs;
        const void *brain;

        while (!S->s[0].pid)
            sched_yield();
        MVT_Regions(S->s[0].pid);
        // a few objects, at the addresses they have in every universe
        MVT_Symbol("players", players, sizeof(players));
        MVT_Symbol("prndindex", &prndindex, sizeof(prndindex));
        MVT_Symbol("leveltime", &leveltime, sizeof(leveltime));
        MVT_Symbol("thinkercap", &thinkercap, sizeof(thinkercap));
        MVT_Symbol("sectors", sectors, numsectors * sizeof(sector_t));
        MVT_Symbol("lines", lines, numlines * sizeof(line_t));
        MVT_Symbol("marine", players[0].mo, sizeof(mobj_t));
        if (nav_mode && (brain = Nav_Brain(&bs)))
            MVT_Symbol("brain", brain, bs);
        else
            MVT_Symbol("brain", &bot_wp, sizeof(bot_wp));
        // what lives where: the level's arrays, and every object in it
        MVT_Array("sectors", sectors, sizeof(sector_t), numsectors);
        MVT_Array("lines", lines, sizeof(line_t), numlines);
        MVT_Array("sides", sides, sizeof(side_t), numsides);
        MVT_Object("players", players, sizeof(players[0]));
        {
            thinker_t *th;
            for (th = thinkercap.next; th != &thinkercap; th = th->next)
                if (th->function.acp1 == (actionf_p1) P_MobjThinker)
                {
                    mobj_t *m = (mobj_t *) th;
                    MVT_Object(m->player ? "marine" : (m->flags & MF_COUNTKILL) ? "monster"
                               : (m->flags & MF_SPECIAL) ? "item" : "thing", m, sizeof(*m));
                }
        }
    }

    if (R)
    {
        mvp_session(run, &nslots, fev, (p = M_CheckParmWithArgs("-mvout", 1)) ? myargv[p + 1] : NULL);
        if (fpos) fclose(fpos);
        if (fev) fclose(fev);
        MVT_Close();
        MVD_End();
        while (wait(NULL) > 0)
            ;
        fflush(stdout);
        exit(0);
    }

    for (tic = 0; tic < run; tic++)
    {
        int n = 0, s, startlive = 0;

        for (s = 0; s < nslots; s++)
            startlive += live[s];

        if (!MVD_BeforeTic(tic, live, nslots))
            break;              // the viewer closed the window

        for (s = 0; s < nslots; s++)
            if (live[s])
            {
                S->s[s].cmd = CMD_STEP;
                sem_post(&S->s[s].go);
                n++;
            }
        if (!n)
            break;
        while (n--)
            mv_done();

        // Only the timelines that took this tic: one born below in a fork has not
        // written its first record yet, and reading it would race its process.
        for (s = 0, n = nslots; s < n; s++)
        {
            mv_slot_t *sl = &S->s[s];

            if (!live[s])
                continue;
            if (fpos)
                fprintf(fpos, "%d,%d,%d,%d,%d,%d,%08x\n", tic, s, sl->x, sl->y, sl->health, sl->kills, sl->canon);
            MVT_Tick(tic, s, sl->minflt, sl->step_ns);

            if (fev)
            {
                static const char *nk[] = {"", "kill", "use", "cross", "shoot"};
                int k;
                for (k = 0; k < sl->nnote && k < 16; k++)
                    if (sl->note[k][0] == MV_NOTE_KILL)    // other: x, wp: y
                        fprintf(fev, "%d,kill,%d,%d,%d\n", tic, s, sl->note[k][2], sl->note[k][3]);
                    else                                   // other: line, wp: special
                        fprintf(fev, "%d,%s,%d,%d,%d\n", tic, nk[sl->note[k][0]], s, sl->note[k][1], sl->note[k][2]);
                sl->nnote = 0;
            }
            if (nav_mode && sl->wp >= 0 && sl->wp < NAV_MAXSEC && !seen[s][sl->wp])
            {
                seen[s][sl->wp] = 1;
                if (fev) fprintf(fev, "%d,visit,%d,-1,%d\n", tic, s, sl->wp);
            }
            if (sl->event == EV_DOUBT && !was_doubting[s] && fev)
                fprintf(fev, "%d,doubt,%d,-1,%d\n", tic, s, sl->wp);
            was_doubting[s] = sl->event == EV_DOUBT;

            switch (sl->event)
            {
                case EV_EXIT:
                    exits++;
                    if (fev) fprintf(fev, "%d,exit,%d,-1,%d\n", tic, s, sl->wp);
                    MVD_Event(tic, MVD_EXIT, s, -1);
                    live[s] = 0;
                    sl->cmd = CMD_EXIT;
                    sem_post(&sl->go);
                    break;

                case EV_DEAD:
                    deaths++;
                    if (fev) fprintf(fev, "%d,death,%d,-1,%d\n", tic, s, sl->wp);
                    MVD_Event(tic, MVD_DEATH, s, -1);
                    live[s] = 0;
                    sl->cmd = CMD_EXIT;
                    sem_post(&sl->go);
                    break;

                case EV_JOIN:
                {
                    int j, into = -1;

                    for (j = 0; j < njoins; j++)
                        if (joins[j].wp == sl->wp && joins[j].canon == sl->canon
                            && live[joins[j].slot])
                            into = joins[j].slot;
                    if (into >= 0 && mv_nomerge)
                    {
                        // the check mode: log what WOULD merge, let both run on
                        if (fev) fprintf(fev, "%d,would_merge,%d,%d,%d\n", tic, s, into, sl->wp);
                    }
                    else if (into >= 0)
                    {
                        merges++;
                        if (fev) fprintf(fev, "%d,merge,%d,%d,%d\n", tic, s, into, sl->wp);
                        MVD_Event(tic, MVD_MERGE, s, into);
                        live[s] = 0;
                        sl->cmd = CMD_EXIT;
                        sem_post(&sl->go);
                    }
                    else
                    {
                        joins[njoins].wp = sl->wp;
                        joins[njoins].canon = sl->canon;
                        joins[njoins].slot = s;
                        njoins++;
                        if (fev) fprintf(fev, "%d,join,%d,-1,%d\n", tic, s, sl->wp);
                    }
                    break;
                }

                case EV_DECISION:
                {
                    int k = nav_mode ? sl->k : wp[sl->wp].n, c, nlive = 0, q;

                    for (q = 0; q < nslots; q++)
                        nlive += live[q];
                    // over budget: the bot decides alone, without forking
                    if (k < 2 || nslots + k - 1 > MV_SLOTS || nlive + k - 1 > maxlive)
                    {
                        if (fev && k >= 2) fprintf(fev, "%d,decide_alone,%d,-1,%d\n", tic, s, sl->wp);
                        sl->cmd = CMD_FORK;     // no room: take option 0 alone
                        sl->fork_k = 1;
                        sl->fork_base = nslots;
                        sem_post(&sl->go);
                        mv_done();
                        break;
                    }
                    {
                        struct timespec t0, t1;
                        clock_gettime(CLOCK_MONOTONIC, &t0);
                        sl->cmd = CMD_FORK;
                        sl->fork_k = k;
                        sl->fork_base = nslots;
                        sem_post(&sl->go);
                        mv_done();
                        clock_gettime(CLOCK_MONOTONIC, &t1);
                        MVT_Cost(tic, "fork", (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec), k);
                    }
                    forks++;
                    for (c = 1; c < k; c++)
                    {
                        live[nslots] = 1;
                        parent[nslots] = s;
                        memcpy(seen[nslots], seen[s], sizeof(seen[s]));
                        if (fev) fprintf(fev, "%d,fork,%d,%d,%d\n", tic, s, nslots, sl->wp);
                        MVD_Event(tic, MVD_FORK, s, nslots);
                        nslots++;
                    }
                    break;
                }
            }
        }

        // -mvcollapseat N: the multiverse folds whenever it holds N worlds, then
        // the survivor forks again - explore, fold what was learnt, explore again
        if (collapse_live > 1)
            full_since = startlive < collapse_live ? -1 : full_since < 0 ? tic : full_since;
        if (tic == collapse_at || (full_since >= 0 && tic - full_since >= collapse_age))
        {
            struct timespec t0, t1;
            int b, k;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            b = mv_collapse(nslots, live, tic, fev);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            MVT_Cost(tic, "collapse", (t1.tv_sec - t0.tv_sec) * 1000000000L + (t1.tv_nsec - t0.tv_nsec), b);
            collapses += b >= 0;
            full_since = -1;
            if (MVT_On())
                MVT_Dense(tic + 36);    // trace every tic for a second: memory folding back
            if (b >= 0)
                MVD_FoldResult(b, startlive, S->inherited, S->collapsed);
            // what the survivor now knows: the rooms the others walked through
            if (b >= 0 && nav_mode)
                for (k = 0; k < NAV_MAXSEC; k++)
                    if (S->brain[k] && !seen[b][k])
                    {
                        seen[b][k] = 1;
                        if (fev) fprintf(fev, "%d,inherit,%d,-1,%d\n", tic, b, k);
                    }
        }

        {
            int now = 0;
            for (s = 0; s < nslots; s++)
                now += live[s];
            if (now > peak)
                peak = now;
        }
        if (MVT_On())
        {
            int n = 0;
            for (s = 0; s < nslots; s++)
                if (live[s])
                {
                    while (!S->s[s].pid)     // a universe born this tic: wait for it to say who it is
                        sched_yield();
                    tr_slots[n] = s;
                    tr_pids[n++] = S->s[s].pid;
                }
            MVT_Frames(tic, n, tr_slots, tr_pids);
            if (trace_writes && live[0])
                MVT_Writes(tic, S->s[0].pid);
        }
        MVD_FoldAt(full_since >= 0 ? full_since + collapse_age : collapse_at > tic ? collapse_at : -1);
        MVD_AfterTic(tic, live, nslots);
        while (waitpid(-1, NULL, WNOHANG) > 0)
            ;
    }

    {
        int s, alive = 0;

        for (s = 0; s < nslots; s++)
            if (live[s])
            {
                alive++;
                if (fev) fprintf(fev, "%d,end,%d,-1,%d\n", tic, s, S->s[s].wp);
                printf("  timeline %d (from %d): health %d, kills %d, at waypoint %d\n",
                       s, parent[s], S->s[s].health, S->s[s].kills, S->s[s].wp);
                S->s[s].cmd = CMD_EXIT;
                sem_post(&S->s[s].go);
            }
        printf("tree: %d tics, %d timelines created, %d forks, %d merges, %d deaths, %d exits, "
               "%d alive at the end (peak %d)%s\n", tic, nslots, forks, merges, deaths, exits, alive, peak,
               collapses > 1 ? "" : "");
        if (collapses > 1)
            printf("      %d collapses\n", collapses);
    }
    if (fpos) fclose(fpos);
    if (fev) fclose(fev);
    MVT_Close();
    MVD_End();
    while (wait(NULL) > 0)
        ;
    fflush(stdout);
    exit(0);
}
