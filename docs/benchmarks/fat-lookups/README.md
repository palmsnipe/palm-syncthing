# Opening originals on FAT

The Palm can check the exact long name, verify the file and read its
contents through one exclusive open. [The storage probe](../../../tests/storage_probe.c)
counts opens of the original on a disposable FAT card. It also checks
that a directory read error releases the file and that a case-only rename
blocks replacement, serving and deletion even if all the bytes still match.

| Operation on a tracked file | Opens at `e4d245e` | Opens after reuse |
| --- | ---: | ---: |
| Prepare a single-block replacement | 2 | 1 |
| Verify and serve a block | 2 | 1 |
| Verify and archive a remote deletion | 3 | 1 |

These counts cover the original payload only. The Palm still opens the
parent and enumerates its entries. If another reader prevents exclusive
access, a shared open can establish a naming conflict. The Palm closes
that handle before reading any file data. Updates eligible for in-place
patching still choose their access mode after reading the catalog.

## Isolated E2 measurements

In the [six timed rounds](lookup-ticks.csv), the median time to look up
160 files fell **21.8%**, from 413 to 323 Palm ticks. Using a single open
with the original string comparison took 325 ticks. The difference between
the two single-open variants is small and inconsistent across rounds.

A temporary test PRC created 160 empty files named `item-0000.bin` through
`item-0159.bin` in order in a new directory on a blank FAT16 image.
On a CloudpilotEmu E2 at 300 MIPS it ran all six orders of three variants
within one launch. Each pass timed the loop from the first path format
through the last close with `TimGetTicks`. Each lookup checked attributes,
walked the parent from the start, checked the size and closed the file.
Creation, data hashing, network traffic and journal writes were outside
the timed loop.

- A used the original `exact_existing` and reopened the file exclusively.
- B opened exclusively once and retained `StrCompare` in the directory walk.
- C used the same single open and compared the validated ASCII name byte by byte.

The test used the uncontended lookup code before the shared-reader
fallback was added. The percentages describe this directory test only.

## Replacing 512 files on the TX

| Build | Fresh | Unchanged | Replace all | Replacement setup | Directory entries on replacement |
| --- | ---: | ---: | ---: | ---: | ---: |
| Baseline, first run | 43.07 s | 14.50 s | 165.83 s | 42.33 s | 161,960 |
| Single open | 41.23 s | 12.98 s | 106.24 s | 23.98 s | 161,982 |
| Baseline, repeat | 43.45 s | 13.63 s | 110.95 s | 26.50 s | 162,103 |
| With deletion reuse | 42.98 s | 12.43 s | 97.93 s | 22.55 s | 162,029 |
| Final build | 41.42 s | 12.20 s | 98.86 s | 22.46 s | 161,888 |

Each [TX trial](results.csv) used one flat folder with 512 files of
16 KiB each. The Palm downloaded 8 MiB, synced without changes, then
replaced all files with different bytes of the same length. Every
replacement pass checked all 8 MiB of originals, downloaded 512 blocks
and uploaded nothing. The runner compared each file against the desktop
after each phase and checked that no temporary files or active recovery
markers remained.

The first baseline took 165.83 s to replace all files. An early build
with handle reuse took 106.24 s. Download hashing alone went from 4.98 s
to 3.25 s with the same code and bytes. In the repeat, file setup took
26.50 s on the baseline and 22.46 s in the final build. Download hashing
also fell from 3.42 s to 2.73 s. Some trials overlapped other emulator
tests and host load varied between phases. The observed 12.09 s difference
in total time includes this variation. The measurements cannot establish
how much faster a complete sync will be on a handheld.

The number of directory entries checked stays near 162,000. The change
saves 512 duplicate payload opens in this workload. It leaves the full
directory walk in place to detect FAT aliases. A discarded prototype
kept a parent directory open across file replacements. The TX repeatedly
stalled during the replacement pass, including while checking for a
leftover backup. The production code closes the directory before writing.
There is no persistent name cache or on-card format change.

## Reproduction

Use the [sync benchmark](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive --require-journal-dir --workload flat-files --replace-all --runs 1 --timeout 420`.
The trials used the same TX session and FAT image, both sets of file
hashes, CloudpilotEmu at 300 MIPS, PalmTLS with test randomness and
Syncthing 2.1.7 on loopback. The first single-open trial also captured
emulator progress every 25 seconds.

| Benchmark PRC SHA-256 prefix | Build |
| --- | --- |
| `8b63881d73e0` | Baseline at `e4d245e` |
| `03b9bdd55c68` | Single open for verification and serving |
| `bbc3a1aff625` | Also retains the original through archiving on deletion |
| `cadd2564b3d5` | Final build with shared-reader handling |

The [E2 upgrade test](power-recovery.json) interrupted a 1 MiB edit on
the preceding build, installed the new production PRC and recovered
offline. The next sync requested zero blocks.
