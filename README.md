# Doom multiverse

Doom universes that `fork(2)` when the player hesitates, run side by side, merge
back when they become the same world, and collapse into one.

https://github.com/user-attachments/assets/218b90a6-ff59-442a-ba8b-35ec033be51a

**The 58-second demo** ([in 1080p](media/highlights.mp4)): Freedoom 2 MAP01 watched from inside the multiverse. The
picture is the fork tree: at a fork, that world's tile splits down the middle and
each half completes its own world; the watched world fills most of the screen,
and the further a world is in the tree, the smaller its tile;
the other timeline walks through this one as a ghost, cyan and shimmering, with
the monsters that are alive there and dead here; at tic 3400 the 15 worlds, side
by side, are crushed into the one that saw the most, which finishes the level alone.
Then the same run from above, on the level in 3D, ten times faster: every
world's marine, the forks, the fold.
**[And the 35-second one](media/folding.mp4)**: the multiverse that folds again
and again: three worlds explore, fold into the one that saw the most, which
forks again.
**[And what the kernel does meanwhile](https://kodoque1.github.io/doom-multiverse/)**,
in 3D in the browser: copy-on-write page by page, while 15 Dooms play one level.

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
- **Watching from inside.** A window on one timeline. The other self's world is
  drawn into this one as ghosts, wherever the two differ: nothing at the fork,
  more as they drift apart. A fork splits the picture, a collapse folds it back.
  An automap with the other timelines' marines, and a director that cuts to
  whichever timeline sees a ghost. (Wall screens that look into the twin's
  world are there too, for playing: the bot stops to look at them.)

## Measured, Freedoom 2 MAP01, skill 3, at most 32 timelines

| | |
|---|---|
| timelines | 35 (34 forks); every one finished the level, none died |
| first exit | tic 3569; folding at 3 worlds, tic 3193; tic 4505 for one marine that never forks |
| collapse | 15 worlds into one: 281 memory reads, 12 ms |
| memory | 15 worlds in 20.6 MB; as 15 copies, 243 MB. A world costs ~80 pages of its own |
| moves like | the players in Freedoom's own demos: its view reverses 0.97 times a second, theirs 0.18 to 0.88 (the old bot: 1.51) |

Runs are deterministic: the same command gives byte-identical logs, whether or
not anything is drawn.

## Also in this repository

- `viewer/index.html`: replays a run from outside, the automap and the timeline
  tree side by side.
- `viewer/underneath.html`: what the kernel does meanwhile (copy-on-write page
  by page, on the level in 3D), built from a traced run.
  [Open it online](https://kodoque1.github.io/doom-multiverse/).
- `viewer/session.src.html`: a played session on the level in 3D, as one page
  that opens from disk (`./play.sh view` makes it).
- [MULTIVERSE.md](MULTIVERSE.md): how everything works, every measurement, and
  every command.

## Build and run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_FluidSynth=ON
cmake --build build --target chocolate-doom -j
pip install numpy          # for the tools; zdbsp must be installed too

python3 tools/navmesh.py freedoom2.wad MAP01 maps/fd2map01.wad
build/src/chocolate-doom -iwad freedoom2.wad -file maps/fd2map01.wad -warp 1 -skill 3 -nosound -nomusic \
    -multiverse -mvmode tree -mvmax 32 -mvrun 14000 -mvcollapse 3400 -mvnoscreens -mvdemo
```

Keys: Tab automap, left/right another timeline, A back to the automatic
director, Esc quit. `-mvrecord out.mp4` records instead of opening a window
(needs ffmpeg). Linux only: it is built on `fork`, shared memory and `/proc`.

**Play it yourself.** One timeline at a time: F splits where you stand, Q opens
the treemap of timelines to switch (arrows, Enter), C twice folds every other
timeline into yours. The timelines you left replay as echoes beside you. The
session is recorded and replays exactly.

```sh
./play.sh                 # play, in a window; the session is saved in sessions/
./play.sh replay          # watch the last session again (or: ./play.sh replay sessions/FILE.mvp)
./play.sh video           # the same, as an .mp4 (needs ffmpeg)
./play.sh bot             # watch the bot play
./play.sh view            # the last session in 3D: a page in sessions/, opened in your browser
./play.sh play -skill 4   # Doom options after the command; a session replays with its own
```

Before the window opens, `play.sh` prints the keys, yours included (from your
Doom config), named as on your keyboard; Doom's own startup output goes to
`sessions/NAME.log`. Keys go by their place on the keyboard, as in Doom: on an
AZERTY keyboard, Q (timelines) is the A key. If it guesses the layout wrong:
`MV_KEYBOARD=azerty ./play.sh` (or `qwertz`, `qwerty`). Your Doom controls and
mouse are in `~/.local/share/chocolate-doom/` (`default.cfg`, `chocolate-doom.cfg`).

The first time, `play.sh` builds the game and the level, and says what is
missing: Freedoom 2, cmake, a C compiler, SDL2, zdbsp, python3 (numpy for the
screens on the walls). The commands it runs are in [MULTIVERSE.md](MULTIVERSE.md).

The IWAD is not included. [Freedoom](https://freedoom.github.io/) is free.

## Licence

GPL-2.0, like Chocolate Doom; its own README is
[README.chocolate-doom.md](README.chocolate-doom.md). Made by
[@KODOQUE](https://x.com/KODOQUE) with Claude Code.
