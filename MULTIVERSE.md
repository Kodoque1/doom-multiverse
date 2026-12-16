# Doom multiverse

Doom universes that `fork(2)`, diverge, and collapse back into one.

This repository is [Chocolate Doom](https://github.com/chocolate-doom/chocolate-doom)
(GPL-2.0) with one addition: a headless `-multiverse` mode. The game runs tic by
tic with scripted input. At a chosen tic the process forks into N timelines. The
parent stays paused at that tic and is the **ancestor** every timeline shares.

- **Fork** is the real system call. Copy-on-write makes a copy of the universe
  cheap, and every object keeps its address in every copy.
- **Collapse** reads each timeline's memory at the same addresses as the
  ancestor's, with `process_vm_readv` (the primitive behind whitequark's
  [unfork](https://github.com/whitequark/unfork)), and merges what happened in
  all of them.

Built with Claude Code.

## Status: first proof (measured)

Freedoom 2, MAP01, skill 4. Fork at tic 105 (3 s), each timeline runs 1,050 tics (30 s).

| Check | Result |
|---|---|
| Fidelity: 256 timelines, identical input | identical state hash on all 1,050 tics (the hash changes every tic) |
| Divergence: one different input tic per timeline | differ from the first tic; 256 distinct worlds at the end |
| Collapse readout: ancestor reads each child's monsters | 0 read errors; matches every child's own kill counter (256/256) |
| Merge | 7 monsters dead in the merged world vs 4 in the best single timeline |
| Speed (headless, 2 cores) | 256 × 30 s of game time in 2.5 s, about 100k tics/s |

A dead marine ends its timeline. Left running, Doom's single-player rule restarts
the level on the next Use press, which rebuilds a whole world over the same
addresses.

The input is still a random walk, so the marines mostly mill around the start
rooms. Next: a bot whose choices are the fork points, and a map built for the tree.

## Build and run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_FluidSynth=ON
cmake --build build --target chocolate-doom -j

export SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy
build/src/chocolate-doom -iwad freedoom2.wad -warp 1 -skill 4 -nosound -nomusic \
    -multiverse -mvtimelines 256 -mvmode nudge -mvout nudge.csv
python3 tools/plot_trails.py freedoom2.wad nudge.csv trails.png
```

Options: `-mvtimelines N`, `-mvfork TIC`, `-mvrun TICS`, `-mvmode same|nudge`,
`-mvout FILE.csv`. `same` gives every timeline the same input (the fidelity
check); `nudge` changes one input tic per timeline, right after the fork.

The IWAD is not included. [Freedoom](https://freedoom.github.io/) is free; any
Doom 2 IWAD works.

## Where the code is

- `src/doom/mv.c`: the multiverse mode (trunk, fork, per-tic records, collapse readout)
- `src/doom/d_main.c`: three lines that enter it after `G_InitNew`
- `tools/plot_trails.py`: draws every timeline's trail over the map

The rest is upstream Chocolate Doom, see `README.md`.
