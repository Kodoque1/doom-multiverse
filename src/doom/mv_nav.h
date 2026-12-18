#ifndef MV_NAV_H
#define MV_NAV_H

#include "d_ticcmd.h"
#include "p_mobj.h"

#define NAV_MAXOPT 2
#define NAV_MAXSEC 1024

enum { NAVEV_NONE, NAVEV_DECISION, NAVEV_JOIN, NAVEV_DEAD, NAVEV_DOUBT, NAVEV_EXIT };

int      Nav_Load(void);                      // 1 if the map carries an MVNAV lump
int      Nav_Think(ticcmd_t *cmd, mobj_t *target, int *k);
void     Nav_Take(int option, int k);         // after a fork into k: this copy's choice
int      Nav_Goal(void);
int      Nav_Doubting(void);                  // hesitating between two ways right now
int      Nav_Depth(void);
uint32_t Nav_Hash(uint32_t h);               // the bot's state, folded into the equivalence
const uint8_t *Nav_Visited(void);            // the rooms it remembers (NAV_MAXSEC flags)
int      Nav_Inherit(const uint8_t *visited); // add another self's memories; returns how many were new

const void *Nav_Brain(size_t *size);
int      Nav_Screens(void);                  // the wall screens it glances at

#endif
