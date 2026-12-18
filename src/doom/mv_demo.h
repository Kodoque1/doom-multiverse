// mv_demo.h - the multiverse, watched from inside (see mv_demo.c)
#ifndef MV_DEMO_H
#define MV_DEMO_H

#include "doomtype.h"
#include "m_fixed.h"

#define MVD_SLOTS_MAX 2048          // as many as the runner has

int  MVD_Init(int slots);               // before the trunk forks: 1 if the demo is on
int  MVD_On(void);
void MVD_Start(void);                   // the coordinator, once the trunk has forked
void MVD_Event(int tic, int kind, int slot, int other);
int  MVD_BeforeTic(int tic, const int *live, int nslots);   // 0: the viewer asked to stop
void MVD_AfterTic(int tic, const int *live, int nslots);
void MVD_Timeline(int me, int tic);     // a timeline, after its tic
void MVD_FoldAt(int tic);
void MVD_AddGhosts(void);               // renderer: project the twin's differing things as ghosts               // the next collapse will be at that tic (-1: none known)
void MVD_FoldResult(int into, int worlds, int rooms, int kills);
void MVD_End(void);
void MVD_Play(int active);              // play mode: the watched world is the one played
void MVD_Show(int slot, int shown);     // play mode: a timeline not born yet at this game tic is hidden
void MVD_Name(int slot, int number);    // play mode: the timeline a slot holds, as shown
#include "d_ticcmd.h"
int  MVD_Human(void);                   // play mode: a window to play in (-mvdemo)
void MVD_Input(ticcmd_t *cmd, int *split, int *switch_to, int *collapse, int *quit);
void MVD_PickNext(void);                // the active timeline is over: open the timelines

enum { MVD_FORK, MVD_DEATH, MVD_EXIT, MVD_MERGE, MVD_COLLAPSE };

// the wall renderer: is there a screen on this sidedef, and draw one column of it
// (u: distance along the line from its first vertex; yl..yh: the wall's rows)
extern int mvd_wall_screen;
int  MVD_ScreenOfSide(int side);
void MVD_ScreenColumn(int screen, int x, int u, int yl, int yh, fixed_t scale);

#endif
