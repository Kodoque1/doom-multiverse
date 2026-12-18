//
// Multiverse tracing: what the kernel does underneath the multiverse.
//
// -mvtrace PREFIX (with -mvmode tree) writes, next to the run's own logs:
//
//   (-mvtracedense N: every tic until tic N.)
//   PREFIX.regions.txt  the writable memory of a universe: one line per mapping
//                       ("R start end name"), and the addresses of a few objects
//                       ("S name address size") - the same in every universe
//   PREFIX.frames.bin   every `-mvtraceevery` tics (and around a collapse: tag
//                       -tic just before its reads, -(tic + 1000000) just after),
//                       for every living universe, the
//                       physical frame behind each of those pages (from
//                       /proc/PID/pagemap; 0 = not present). Two universes share
//                       a page exactly when they show the same frame there.
//                       Record: int32 tic, int32 n, int32 slot[n], then n arrays
//                       of uint32 frames, one per page, in region order.
//   PREFIX.writes.txt   for the universe in slot 0 (and only while it lives), the
//                       pages whose bytes changed during each tic: "tic page page ..."
//                       (found by hashing every present page after every tic)
//   PREFIX.ticks.csv    tic,slot,minflt,step_ns: page faults the universe took during
//                       the tic (a write to a shared page is one) and how long its
//                       tic took
//   PREFIX.cost.csv     tic,what,ns,detail: the coordinator's fork, merge and
//                       collapse operations, timed
//   PREFIX.reads.csv    tic,slot,addr,size,what: every read a collapse makes in a
//                       universe's memory (process_vm_readv), and what it then
//                       writes into the survivor's
//   PREFIX.ghosts.csv   tic,slot,source,entries,differ,drawn,pixels: each drawn
//                       world's ghosts (with -mvrecord or -mvdemo): whose list it
//                       read from the shared window, how many entries that list
//                       had, how many differ from its own, how many were drawn,
//                       the ghost pixels on view, and the wall-screen pixels on
//                       view with whose frame they show (the twin)
//

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

#include "mv_trace.h"

#define MVT_MAXREG 64

static struct { uintptr_t a, b; char name[64]; } reg[MVT_MAXREG];
static int      nreg, npages, every = 35, dense_until;
static FILE    *fregions, *fframes, *fwrites, *fticks, *fcost, *freads, *fghosts;
static uint32_t *frames;            // npages, scratch
static uint64_t *hashes;            // npages: slot 0's page hashes after the last tic
static int      hashes_ok;
static uint8_t  pagebuf[4096];

int MVT_On(void)
{
    return fframes != NULL;
}

// Every tic until `dense`, then every `trace_every` tics.
void MVT_Dense(int dense)
{
    dense_until = dense;
}

// An object, or an array of them, at the address it has in every universe:
//   "O kind address size"   "A name address element-size count"
void MVT_Object(const char *kind, const void *addr, size_t size)
{
    if (fregions)
        fprintf(fregions, "O %s %lx %lu\n", kind, (unsigned long) (uintptr_t) addr, (unsigned long) size);
}

void MVT_Array(const char *name, const void *addr, size_t elem, int count)
{
    if (fregions)
        fprintf(fregions, "A %s %lx %lu %d\n", name, (unsigned long) (uintptr_t) addr, (unsigned long) elem, count);
}

// Linux shows the frames in /proc/PID/pagemap only to root (CAP_SYS_ADMIN): to
// anyone else a present page reads as frame 0, which the trace takes for "not
// there". Checked on a page of this process that is certainly present.
static int frames_hidden(void)
{
    static volatile char probe;
    uint64_t e = 0;
    int fd = open("/proc/self/pagemap", O_RDONLY);

    if (fd < 0)
        return 1;
    probe++;
    if (pread(fd, &e, sizeof(e), (off_t) ((uintptr_t) &probe / 4096) * 8) != sizeof(e))
        e = 0;
    close(fd);
    return !((e >> 63) && (e & ((1ULL << 55) - 1)));
}

int MVT_Init(const char *prefix, int trace_every)
{
    char path[512];

    if (trace_every > 0)
        every = trace_every;
    snprintf(path, sizeof(path), "%s.regions.txt", prefix);
    fregions = fopen(path, "w");
    snprintf(path, sizeof(path), "%s.frames.bin", prefix);
    fframes = fopen(path, "wb");
    snprintf(path, sizeof(path), "%s.writes.txt", prefix);
    fwrites = fopen(path, "w");
    snprintf(path, sizeof(path), "%s.ticks.csv", prefix);
    fticks = fopen(path, "w");
    snprintf(path, sizeof(path), "%s.cost.csv", prefix);
    fcost = fopen(path, "w");
    snprintf(path, sizeof(path), "%s.reads.csv", prefix);
    freads = fopen(path, "w");
    snprintf(path, sizeof(path), "%s.ghosts.csv", prefix);
    fghosts = fopen(path, "w");
    if (!fregions || !fframes || !fwrites || !fticks || !fcost || !freads || !fghosts)
        return 0;
    if (frames_hidden())
        fprintf(stderr, "mv: this user cannot see the physical frames in /proc/PID/pagemap (Linux shows "
                "them only to root): %s.frames.bin will hold no page and %s.writes.txt no write. "
                "The other files are complete.\n", prefix, prefix);
    fprintf(freads, "tic,slot,addr,size,what\n");
    fprintf(fghosts, "tic,slot,source,entries,differ,drawn,pixels,screen,twin\n");
    fprintf(fticks, "tic,slot,minflt,step_ns\n");
    fprintf(fcost, "tic,what,ns,detail\n");
    return 1;
}

// The writable, private memory of the first universe: its statics, its heap,
// the zone Doom allocates the level in. Every universe descends from it, so the
// same list holds for all of them.
void MVT_Regions(pid_t pid)
{
    char path[64], line[512];
    FILE *f;

    snprintf(path, sizeof(path), "/proc/%d/maps", (int) pid);
    if (!(f = fopen(path, "r")))
        return;
    while (fgets(line, sizeof(line), f) && nreg < MVT_MAXREG)
    {
        unsigned long a, b;
        char perms[8], name[256] = "";

        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255[^\n]", &a, &b, perms, name) < 3)
            continue;
        if (perms[0] != 'r' || perms[1] != 'w' || perms[3] != 'p')
            continue;               // writable and private only: the shared mailbox is not a world
        if (strstr(name, "[stack]") || strstr(name, "[vvar"))
            continue;
        reg[nreg].a = a;
        reg[nreg].b = b;
        snprintf(reg[nreg].name, sizeof(reg[nreg].name), "%s", name[0] ? name : "anon");
        fprintf(fregions, "R %lx %lx %s\n", a, b, reg[nreg].name);
        npages += (int) ((b - a) / 4096);
        nreg++;
    }
    fclose(f);
    frames = calloc(npages, sizeof(*frames));
    hashes = calloc(npages, sizeof(*hashes));
    fflush(fregions);
}

void MVT_Symbol(const char *name, const void *addr, size_t size)
{
    if (fregions)
    {
        fprintf(fregions, "S %s %lx %lu\n", name, (unsigned long) (uintptr_t) addr, (unsigned long) size);
        fflush(fregions);
    }
}

static void read_frames(pid_t pid)
{
    char path[64];
    int fd, r, p = 0;
    static uint64_t buf[8192];

    snprintf(path, sizeof(path), "/proc/%d/pagemap", (int) pid);
    memset(frames, 0, npages * sizeof(*frames));
    if ((fd = open(path, O_RDONLY)) < 0)
        return;
    for (r = 0; r < nreg; r++)
    {
        uintptr_t v;
        for (v = reg[r].a; v < reg[r].b; )
        {
            int n = (int) ((reg[r].b - v) / 4096), i;
            ssize_t got;
            if (n > 8192)
                n = 8192;
            got = pread(fd, buf, n * 8, (off_t) (v / 4096) * 8);
            for (i = 0; i < n; i++)
            {
                uint64_t e = i * 8 < got ? buf[i] : 0;
                frames[p + i] = (e >> 63) ? (uint32_t) (e & ((1ULL << 55) - 1)) : 0;
            }
            p += n;
            v += (uintptr_t) n * 4096;
        }
    }
    close(fd);
}

void MVT_FramesTagged(int tag, int n, const int *slots, const pid_t *pids)
{
    int32_t h[2] = { tag, n }, i;

    if (!fframes)
        return;
    fwrite(h, sizeof(h), 1, fframes);
    fwrite(slots, sizeof(int32_t), n, fframes);
    for (i = 0; i < n; i++)
    {
        read_frames(pids[i]);
        fwrite(frames, sizeof(*frames), npages, fframes);
    }
}

void MVT_Frames(int tic, int n, const int *slots, const pid_t *pids)
{
    if (fframes && (tic % every == 0 || tic < dense_until))
        MVT_FramesTagged(tic, n, slots, pids);
}

// Which pages of universe `pid` changed since the last call: hash every present
// page, read in place from outside.
void MVT_Writes(int tic, pid_t pid)
{
    int r, p = 0, mem;
    char path[64];

    if (!fwrites)
        return;
    // Not process_vm_readv: since Linux 5.19 it pins what it reads, and pinning a
    // page shared with another universe makes the kernel copy it first. Reading
    // every page that way would give this universe a private copy of everything.
    // /proc/PID/mem reads without pinning, and copies nothing.
    snprintf(path, sizeof(path), "/proc/%d/mem", (int) pid);
    if ((mem = open(path, O_RDONLY)) < 0)
        return;
    read_frames(pid);
    fprintf(fwrites, "%d", tic);
    for (r = 0; r < nreg; r++)
    {
        uintptr_t v;
        for (v = reg[r].a; v < reg[r].b; v += 4096, p++)
        {
            uint64_t hsh = 1469598103934665603ULL;
            int i;

            if (!frames[p])
            {
                if (hashes_ok && hashes[p])
                    fprintf(fwrites, " %d", p);
                hashes[p] = 0;
                continue;
            }
            if (pread(mem, pagebuf, 4096, (off_t) v) != 4096)
                continue;
            for (i = 0; i < 4096; i += 8)
            {
                hsh ^= *(uint64_t *) (pagebuf + i);
                hsh *= 1099511628211ULL;
            }
            hsh |= 1;
            if (hashes_ok && hashes[p] != hsh)
                fprintf(fwrites, " %d", p);
            hashes[p] = hsh;
        }
    }
    fprintf(fwrites, "\n");
    close(mem);
    hashes_ok = 1;
}

void MVT_Tick(int tic, int slot, long minflt, long step_ns)
{
    if (fticks)
        fprintf(fticks, "%d,%d,%ld,%ld\n", tic, slot, minflt, step_ns);
}

void MVT_Cost(int tic, const char *what, long ns, int detail)
{
    if (fcost)
        fprintf(fcost, "%d,%s,%ld,%d\n", tic, what, ns, detail);
}

void MVT_Read(int tic, int slot, const void *addr, size_t size, const char *what)
{
    if (freads)
        fprintf(freads, "%d,%d,%lx,%lu,%s\n", tic, slot, (unsigned long) (uintptr_t) addr, (unsigned long) size, what);
}

void MVT_Ghosts(int tic, int slot, int source, int entries, int differ, int drawn, int pixels, int screen, int twin)
{
    if (fghosts)
        fprintf(fghosts, "%d,%d,%d,%d,%d,%d,%d,%d,%d\n", tic, slot, source, entries, differ, drawn, pixels, screen, twin);
}

void MVT_Close(void)
{
    if (freads) fclose(freads);
    if (fghosts) fclose(fghosts);
    freads = fghosts = NULL;
    if (fregions) fclose(fregions);
    if (fframes) fclose(fframes);
    if (fwrites) fclose(fwrites);
    if (fticks) fclose(fticks);
    if (fcost) fclose(fcost);
    fregions = fframes = fwrites = fticks = fcost = NULL;
}
