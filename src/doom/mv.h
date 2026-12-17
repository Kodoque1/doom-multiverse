#ifndef MV_H
#define MV_H
void MV_Run(void);
void MV_Tree(void);

// what a timeline does that the others may not have: a counted monster killed
// (MV_NOTE_KILL, a = type, at x y) or a line special the marine set off by use,
// crossing or shot (MV_NOTE_USE/CROSS/SHOOT, a = line number, x = special).
// Logged in the run's events; nothing of it enters the game.
enum { MV_NOTE_KILL = 1, MV_NOTE_USE, MV_NOTE_CROSS, MV_NOTE_SHOOT };
void MV_Note(int kind, int a, int x, int y);
#endif
