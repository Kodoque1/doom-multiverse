# Review of Underneath

Reviewed the [published source](https://github.com/Kodoque1/doom-multiverse/blob/76074b9b4c5fc30821981b5c6da55895e6d7013c/viewer/underneath.src.html) and its embedded recording. The [alternative](afterimage.html) uses the same recording. Open the HTML directly. Rebuild with `python3 tools/build_afterimage.py` after rebuilding the original. The builder checks the editorial checkpoints and stops if they no longer fit.

## What to keep

Putting memory squares beside moving bots makes an abstract cost visible. The best demonstration comes when two paths meet. The dots overlap before the frame count falls. Give readers time to compare the two fingerprints, then let them scrub across the checkpoint. Define a tic before asking them to interpret the gap. A separate chapter for collapse prevents readers from mistaking a policy for combining different outcomes for an equivalence check.

## Findings in priority order

1. **The closing number changes meaning.** In the [merge scene and ending](underneath.src.html#L197-L281), 31 is both a drop and a universal price. On Diamond, slots 0 and 2 have matching recorded fingerprints at tics 102–135. The count across live worlds falls from 3,970 at 135 to 3,939 at 136. At 399 the two private counts are 32 each. A frame disappearing from this sample does not establish that the kernel freed it. The paused ancestor is outside the sample.
2. **The comparison needs a denominator.** [The exporter](../tools/export_paths.py#L22-L46) counts distinct positive frame IDs across live worlds. Its last column is the largest resident count in one world. At MAP01 tic 3,780 the measured peak is 6,762 × 4 KiB = 26.41 MiB. The estimate is 32 × 4,138 × 4 KiB = 517.25 MiB. It assumes every world has the largest footprint and no sharing. The original also uses 4,136 in its scale. Neither figure includes total host or kernel memory.
3. **Collapse is selective.** [The coordinator](../src/doom/mv_tree.c#L568-L645) checks counted monsters, combines visited sectors in navigation mode and instructs the survivor. Its counter includes attempts to read other bots’ visited sectors and excludes monster checks in the survivor. A failed monster read returns the same value as “alive.” The reported 589 cannot establish 589 successful object reads. The export drops negative tags around the read phase. Regular samples at 3,990 and 4,025 bracket the event at 4,000. The original animation later reaches another fork while still drawing the collapse.
4. **Changed pages and writes differ.** [The tracer](../src/doom/mv_trace.c#L171-L216) hashes slot 0 once per tic. It can miss writes undone within a tic and count residency changes. The first row is a baseline. The original grid looks one row ahead. Its separate 3,894-page reading experiment is an animated interpolation from constants. The embedded data cannot verify that experiment, kernel-version generalizations or the reported timings. Keep those claims separate until the comparison logs and host configuration are available.

## Limits of this audit

I checked the recording against the collector, exporter and coordinator code. I did not rerun the engine or independently capture physical frames. The repo lacks the original frame dumps, comparison logs and IWAD. The [collector](../src/doom/mv_trace.c#L74-L147) fixes the first world's private writable ranges, assumes 4 KiB pages and stores frame numbers in 32 bits. Missing or masked IDs can look absent. The private counts compare corresponding page indices, which assumes no aliases at other indices. A 32-bit [canonical hash](../src/doom/mv_tree.c#L251-L362) can collide and deliberately omits some state.

For a reproducible follow-up, publish input checksums, kernel version, page size, frame visibility checks, raw tagged samples and failed-read counts. Compare paired runs with and without the reader. Retain the no-merge control and compare later states to test whether matching fingerprints predict matching futures.
