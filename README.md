# Doom multiverse

Doom universes that `fork(2)` when the player hesitates, run side by side, merge
back when they become the same world, and collapse into one.

**[Watch the 34-second demo](media/highlights.mp4)**: Freedoom 2 MAP01 watched from inside the multiverse. The
screens on the walls show the view from the timeline that took the other way,
live; the automap shows every other timeline's marine; at a fork the picture
tears in two; at tic 4000 the 30 worlds, side by side, fold into one.
**[And the 26-second one](media/folding.mp4)**: the multiverse that folds again
and again: three worlds explore, fold into the one that saw the most, which
forks again.

## What it does

This is [Chocolate Doom](https://github.com/chocolate-doom/chocolate-doom) with a
`-multiverse` mode.

- **A bot that doubts.** It explores the level by itself (doors, lifts,
  switches, teleporters, the exit). When two goals are about as near as each
  other but lie in different directions, it hesitates, and the universe forks:
  the real system call, one process per timeline. Each copy remembers which way
  it went, and leaves the other way to its other self. Its turning is fitted
  to demos recorded by people: holds the view, turns in quick smooth sweeps,
  reacts after a fifth of a second.
- **Exact merges.** Every tic each timeline hashes its world (marine, monsters,
  random-number index, clock, the bot's memory). Two timelines with the same
  hash at a checkpoint are the same world, and one of them stops. A check mode
  replays the run without merging and confirms nothing was lost.
- **Collapse.** Every object sits at the same address in every timeline, since
  they all descend from one level load. The survivor reads the others' monsters
  and memories in place (`process_vm_readv`, the primitive behind whitequark's
  [unfork](https://github.com/whitequark/unfork)) and inherits their kills and
  every room they saw: only facts that cannot contradict each other, so the
  union never conflicts. It can fold again and again: grow, explore, fold, fork
  again.
- **Watching from inside.** A window on one timeline: wall screens that look
  into its twin (the marine stops to look at them), an automap with the other
  timelines' marines, and a director that cuts to whichever timeline is looking
  at a screen.

## Measured, Freedoom 2 MAP01, skill 3, at most 32 timelines

| | |
|---|---|
| timelines | 36 (35 forks); every one finished the level, none died |
| first exit | tic 3753; folding at 3 worlds, tic 2709; tic 4745 for one marine that never forks |
| collapse | 30 worlds into one: 552 memory reads, 18 ms |
| memory | 29 worlds in 25 MB; as 29 copies, 470 MB. A world costs ~82 pages of its own |
| moves like | the players in Freedoom's own demos: its view reverses 0.80 times a second, theirs 0.18 to 0.88 |

Runs are deterministic: the same command gives byte-identical logs, whether or
not anything is drawn.

## Also in this repository

- `viewer/index.html`: replays a run from outside, the automap and the timeline
  tree side by side.
- `viewer/underneath.html`: what the kernel does meanwhile (copy-on-write page
  by page, on the level in 3D), built from a traced run.
- [MULTIVERSE.md](MULTIVERSE.md): how everything works, every measurement, and
  every command.

## Build and run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_FluidSynth=ON
cmake --build build --target chocolate-doom -j
pip install numpy          # for the tools; zdbsp must be installed too

python3 tools/navmesh.py freedoom2.wad MAP01 maps/fd2map01.wad
build/src/chocolate-doom -iwad freedoom2.wad -file maps/fd2map01.wad -warp 1 -skill 3 -nosound -nomusic \
    -multiverse -mvmode tree -mvmax 32 -mvrun 14000 -mvcollapse 4000 -mvout run
python3 tools/screens.py maps/fd2map01.wad run
build/src/chocolate-doom -iwad freedoom2.wad -file maps/fd2map01.wad -warp 1 -skill 3 -nosound -nomusic \
    -multiverse -mvmode tree -mvmax 32 -mvrun 14000 -mvcollapse 4000 -mvdemo
```

Keys: Tab automap, left/right another timeline, A back to the automatic
director, Esc quit. `-mvrecord out.mp4` records instead of opening a window
(needs ffmpeg). Linux only: it is built on `fork`, shared memory and `/proc`.

The IWAD is not included. [Freedoom](https://freedoom.github.io/) is free.

## Licence

GPL-2.0, like Chocolate Doom; its own README is
[README.chocolate-doom.md](README.chocolate-doom.md). Built with Claude Code.
