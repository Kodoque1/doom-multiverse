// mv_trace.h - tracing what the kernel does underneath the multiverse (see mv_trace.c)
#ifndef MV_TRACE_H
#define MV_TRACE_H

#include <stddef.h>
#include <sys/types.h>

int  MVT_Init(const char *prefix, int every);
int  MVT_On(void);
void MVT_Dense(int dense);
void MVT_Object(const char *kind, const void *addr, size_t size);
void MVT_Array(const char *name, const void *addr, size_t elem, int count);
void MVT_Regions(pid_t pid);
void MVT_Symbol(const char *name, const void *addr, size_t size);
void MVT_FramesTagged(int tag, int n, const int *slots, const pid_t *pids);
void MVT_Frames(int tic, int n, const int *slots, const pid_t *pids);
void MVT_Writes(int tic, pid_t pid);
void MVT_Tick(int tic, int slot, long minflt, long step_ns);
void MVT_Cost(int tic, const char *what, long ns, int detail);
void MVT_Read(int tic, int slot, const void *addr, size_t size, const char *what);
void MVT_Ghosts(int tic, int slot, int source, int entries, int differ, int drawn, int pixels, int screen, int twin);
void MVT_Close(void);

#endif
