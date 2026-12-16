//
// mv.c - the Doom multiverse, first proof.
//
// Runs the game headless, tic by tic, with scripted input. At a chosen tic the
// process fork(2)s into N timelines; the parent stays paused at that tic and is
// the ANCESTOR every timeline shares. Each child records one small record per tic
// into shared memory (a state hash, the marine's position, health, kills), then
// stops itself. The parent then reads every child's monsters AT THE SAME
// ADDRESSES as its own - fork keeps the address space identical - with
// process_vm_readv, which is the "collapse" readout.
//
//   -multiverse                      enable this mode (instead of the normal loop)
//   -mvtimelines N                   number of timelines (default 64)
//   -mvfork T                        tic at which to fork (default 105 = 3 s)
//   -mvrun T                         tics each timeline runs after the fork (default 1050)
//   -mvmode same|nudge               same: every child gets the same inputs (fidelity)
//                                    nudge: child i differs in ONE tic, right after the fork
//                  tree: see mv_tree.c - the bot's decisions fork, equivalent worlds merge
//   -mvout FILE                      write every record as CSV (tic,child,hash,x,y,health,kills)
//

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/uio.h>

#include "doomdef.h"
#include "doomstat.h"
#include "d_player.h"
#include "d_ticcmd.h"
#include "g_game.h"
#include "m_argv.h"
#include "m_random.h"
#include "p_local.h"
#include "p_mobj.h"
#include "r_state.h"
#include "i_system.h"
#include "mv.h"

extern int prndindex;   // m_random.c: the gameplay RNG position

typedef struct
{
    uint32_t hash;
    int32_t  x, y;          // map units
    int16_t  health;
    int16_t  kills;
} mv_rec_t;

static ticcmd_t  mv_cmds[MAXPLAYERS];
static mv_rec_t *mv_recs;           // shared: [child][tic]
static int       mv_n = 64, mv_fork = 105, mv_run = 1050;
static int       mv_nudge;

// ---------------------------------------------------------------- input
//
// The marine's input is a deterministic function of (stream seed, tic) - NOT of
// Doom's own random numbers, which are part of the world being compared. It holds
// an action for a while then picks another, so it walks rather than jitters.

static uint32_t mv_mix(uint32_t x)
{
    x ^= x >> 16; x *= 0x7feb352dU;
    x ^= x >> 15; x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static void mv_input(int tic, uint32_t seed, ticcmd_t *cmd)
{
    uint32_t seg = (uint32_t)tic / 18u;        // a new action every half second
    uint32_t r = mv_mix(seed * 0x9e3779b9U ^ seg);

    memset(cmd, 0, sizeof(*cmd));
    cmd->forwardmove = (r & 3) ? 0x32 : -0x19; // mostly forward
    cmd->sidemove    = (signed char)(((int)((r >> 2) & 3) - 1) * 0x18);
    cmd->angleturn   = (short)(((int)((r >> 4) & 7) - 3) * 0x180);
    if ((r >> 8) & 1)
        cmd->buttons |= BT_ATTACK;
    if (((r >> 9) & 7) == 0)
        cmd->buttons |= BT_USE;
}

// ---------------------------------------------------------------- state hash

static uint32_t mv_fnv(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n--)
    {
        h ^= *b++;
        h *= 16777619U;
    }
    return h;
}

#define H(v) (h = mv_fnv(h, &(v), sizeof(v)))

static uint32_t mv_hash(void)
{
    uint32_t h = 2166136261U;
    thinker_t *th;
    player_t *p = &players[0];
    int i;

    H(leveltime); H(prndindex);
    H(p->health); H(p->armorpoints); H(p->readyweapon); H(p->killcount);
    H(p->itemcount); H(p->ammo);
    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        if (th->function.acp1 == (actionf_p1) P_MobjThinker)
        {
            mobj_t *m = (mobj_t *) th;
            int st = (int)(m->state - states);
            H(m->type); H(m->x); H(m->y); H(m->z); H(m->momx); H(m->momy); H(m->momz);
            H(m->angle); H(m->health); H(m->flags); H(m->tics); H(st);
            H(m->movedir); H(m->movecount); H(m->reactiontime); H(m->threshold);
            H(m->target);               // a pointer: identical across forks by design
        }
    }
    for (i = 0; i < numsectors; i++)
    {
        H(sectors[i].floorheight); H(sectors[i].ceilingheight); H(sectors[i].lightlevel);
    }
    return h;
}

// ---------------------------------------------------------------- one tic

static void mv_tic(int tic, uint32_t seed, int child)
{
    mv_input(tic, seed, &mv_cmds[0]);
    if (child >= 0 && mv_nudge && tic == mv_fork)
    {
        // THE one difference: this child's marine turns by its own amount for a
        // single tic. Everything after is the same input stream.
        mv_cmds[0].angleturn += (short)((child + 1) * 0x40);
    }
    netcmds = mv_cmds;
    G_Ticker();
    gametic++;
}

static void mv_record(int child, int k)
{
    mv_rec_t *r = &mv_recs[(size_t)child * mv_run + k];
    player_t *p = &players[0];

    r->hash = mv_hash();
    r->x = p->mo ? p->mo->x >> FRACBITS : 0;
    r->y = p->mo ? p->mo->y >> FRACBITS : 0;
    r->health = (int16_t)p->health;
    r->kills = (int16_t)p->killcount;
}

// ---------------------------------------------------------------- collapse readout

static int mv_peek(pid_t pid, const void *addr, void *buf, size_t n)
{
    struct iovec l = { buf, n }, r = { (void *)addr, n };
    return process_vm_readv(pid, &l, 1, &r, 1, 0) == (ssize_t)n ? 0 : -1;
}

static void mv_collapse(pid_t *pids)
{
    thinker_t *th;
    int c, ancestors = 0, merged = 0, best = 0, best_c = -1, bad = 0, gone = 0;
    int *dead_in = calloc(mv_n, sizeof(int));
    int *selfreport = calloc(mv_n, sizeof(int));

    for (th = thinkercap.next; th != &thinkercap; th = th->next)
    {
        mobj_t *m = (mobj_t *) th;
        int any = 0;

        if (th->function.acp1 != (actionf_p1) P_MobjThinker)
            continue;
        if (!(m->flags & MF_COUNTKILL) || m->health <= 0)
            continue;
        ancestors++;

        for (c = 0; c < mv_n; c++)
        {
            mobj_t cm;

            if (mv_peek(pids[c], m, &cm, sizeof(cm)) != 0)
            {
                bad++;
                continue;
            }
            // Same address, same monster. A corpse stays allocated, so a kill
            // reads as health <= 0. But a monster whose death animation ends in
            // nothing (a lost soul bursting) is FREED, and its memory may already
            // hold another object: no longer a mobj of the same type at that
            // address. In vanilla a counted monster only disappears by dying, so
            // that counts as a kill too.
            if (cm.type != m->type || cm.health <= 0
                || cm.thinker.function.acp1 != (actionf_p1) P_MobjThinker)
            {
                dead_in[c]++;
                any = 1;
                if (cm.type != m->type
                    || cm.thinker.function.acp1 != (actionf_p1) P_MobjThinker)
                    gone++;
            }
        }
        merged += any;
    }

    for (c = 0; c < mv_n; c++)
    {
        int kc;

        if (mv_peek(pids[c], &players[0].killcount, &kc, sizeof(kc)) == 0)
            selfreport[c] = kc - players[0].killcount;   // kills since the fork
        if (dead_in[c] > best)
        {
            best = dead_in[c];
            best_c = c;
        }
    }

    printf("collapse: %d monsters alive at the fork\n", ancestors);
    printf("collapse: best single timeline killed %d (timeline %d)\n", best, best_c);
    printf("collapse: the MERGED world has %d dead (union over %d timelines)\n", merged, mv_n);
    {
        int agree = 0;
        for (c = 0; c < mv_n; c++)
            agree += (dead_in[c] == selfreport[c]);
        printf("collapse: readout vs each child's own kill counter: %d/%d agree, %d read errors, "
               "%d kills found as freed memory\n", agree, mv_n, bad, gone);
        for (c = 0; c < mv_n; c++)
            if (dead_in[c] != selfreport[c])
                printf("  timeline %d: memory says %d dead, its counter says %d\n",
                       c, dead_in[c], selfreport[c]);
    }
    free(dead_in);
    free(selfreport);
}

// ---------------------------------------------------------------- the run

static void mv_report(void)
{
    int c, k, first_split = -1, same_all = 1;
    int distinct_end = 0;

    // fidelity / divergence against timeline 0
    for (k = 0; k < mv_run; k++)
    {
        uint32_t h0 = mv_recs[k].hash;
        for (c = 1; c < mv_n; c++)
            if (mv_recs[(size_t)c * mv_run + k].hash != h0)
            {
                same_all = 0;
                if (first_split < 0)
                    first_split = k;
            }
    }
    for (c = 0; c < mv_n; c++)
    {
        uint32_t hc = mv_recs[(size_t)c * mv_run + mv_run - 1].hash;
        int seen = 0, d;
        for (d = 0; d < c; d++)
            if (mv_recs[(size_t)d * mv_run + mv_run - 1].hash == hc)
                seen = 1;
        distinct_end += !seen;
    }
    if (same_all)
        printf("fidelity: all %d timelines identical for all %d tics\n", mv_n, mv_run);
    else
        printf("divergence: first difference at tic %d after the fork; %d distinct worlds at the end\n",
               first_split, distinct_end);
    {
        int alive = 0;
        for (c = 0; c < mv_n; c++)
            alive += mv_recs[(size_t)c * mv_run + mv_run - 1].health > 0;
        printf("survival: %d of %d marines alive after %d tics\n", alive, mv_n, mv_run);
    }
}

static void mv_csv(const char *path)
{
    FILE *f = fopen(path, "w");
    int c, k;

    if (!f)
        return;
    fprintf(f, "tic,child,hash,x,y,health,kills\n");
    for (c = 0; c < mv_n; c++)
        for (k = 0; k < mv_run; k++)
        {
            mv_rec_t *r = &mv_recs[(size_t)c * mv_run + k];
            fprintf(f, "%d,%d,%08x,%d,%d,%d,%d\n", mv_fork + k, c, r->hash, r->x, r->y,
                    r->health, r->kills);
        }
    fclose(f);
}

void MV_Run(void)
{
    int p, c, tic;
    pid_t *pids;
    const char *mode = "same";

    if ((p = M_CheckParmWithArgs("-mvtimelines", 1))) mv_n = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvfork", 1)))      mv_fork = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvrun", 1)))       mv_run = atoi(myargv[p + 1]);
    if ((p = M_CheckParmWithArgs("-mvmode", 1)))      mode = myargv[p + 1];
    mv_nudge = !strcmp(mode, "nudge");
    if (!strcmp(mode, "tree"))
        MV_Tree();      // never returns: the bot forks the universe at its decisions

    mv_recs = mmap(NULL, (size_t)mv_n * mv_run * sizeof(mv_rec_t),
                   PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mv_recs == MAP_FAILED)
        I_Error("mv: no shared memory");
    pids = calloc(mv_n, sizeof(pid_t));

    // The trunk: one universe, up to the fork.
    for (tic = 0; tic < mv_fork; tic++)
        mv_tic(tic, 1, -1);
    printf("trunk: %d tics, hash %08x, %d monsters, marine at (%d,%d)\n", mv_fork, mv_hash(),
           totalkills, players[0].mo->x >> FRACBITS, players[0].mo->y >> FRACBITS);
    fflush(stdout);

    for (c = 0; c < mv_n; c++)
    {
        pid_t pid = fork();

        if (pid < 0)
            I_Error("mv: fork failed (%s)", strerror(errno));
        if (pid == 0)
        {
            int k;
            for (k = 0; k < mv_run; k++)
            {
                // A dead marine ends its timeline: the world freezes as it was at
                // the death. (Left running, Doom's single-player rule would
                // restart the level on the next Use press - a different universe
                // reallocated over the same addresses.)
                if (players[0].health > 0)
                    mv_tic(mv_fork + k, 1, c);
                mv_record(c, k);
            }
            raise(SIGSTOP);     // hold still: the ancestor reads this memory now
            _exit(0);
        }
        pids[c] = pid;
    }

    for (c = 0; c < mv_n; c++)
    {
        int st;
        waitpid(pids[c], &st, WUNTRACED);
    }

    printf("mode %s, %d timelines, %d tics each\n", mode, mv_n, mv_run);
    mv_report();
    mv_collapse(pids);
    if ((p = M_CheckParmWithArgs("-mvout", 1)))
        mv_csv(myargv[p + 1]);

    for (c = 0; c < mv_n; c++)
    {
        kill(pids[c], SIGKILL);
        waitpid(pids[c], NULL, 0);
    }
    fflush(stdout);
    exit(0);
}
