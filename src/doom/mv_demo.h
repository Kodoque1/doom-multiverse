// mv_demo.h - the multiverse, watched from inside (see mv_demo.c)
#ifndef MV_DEMO_H
#define MV_DEMO_H

#include "doomtype.h"

#define MVD_SLOTS_MAX 2048          // as many as the runner has

int  MVD_Init(int slots);               // before the trunk forks: 1 if the demo is on
int  MVD_On(void);
void MVD_Start(void);                   // the coordinator, once the trunk has forked
void MVD_Event(int tic, int kind, int slot, int other);
int  MVD_BeforeTic(int tic, const int *live, int nslots);   // 0: the viewer asked to stop
void MVD_AfterTic(int tic, const int *live, int nslots);
void MVD_Timeline(int me, int tic);     // a timeline, after its tic
void MVD_End(void);

enum { MVD_FORK, MVD_DEATH, MVD_EXIT, MVD_MERGE, MVD_COLLAPSE };

// the renderer asks for the screen texture's columns here
extern int mvd_screentex;
byte *MVD_ScreenColumn(int col);

#endif
