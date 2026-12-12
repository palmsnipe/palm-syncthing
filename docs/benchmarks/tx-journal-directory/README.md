# A dedicated recovery journal directory on Palm TX

The median time to download 512 files of 16 KiB each fell **17.6%**,
from 54.36 to 44.77 seconds. The new layout saved 9.51 seconds of
journal work. The unchanged pass was 0.19 seconds slower in these trials.

| Median of three passes | [Root markers at `570766c`](before.csv) | [Dedicated directory](after.csv) |
| --- | ---: | ---: |
| Fresh download | 54.36 s | 44.77 s |
| Setting up files | 12.94 s | 10.45 s |
| Publishing files | 18.11 s | 11.14 s |
| Journal operations | 14.46 s | 4.95 s |
| Unchanged sync | 13.27 s | 13.46 s |

Journal time sums the write, check, rename and cleanup counters within
each trial. These counters overlap setup and publication. The new layout
still creates a temporary payload in the original directory and checks for
unexpected files before starting a transfer. The 40-second target remains
open. The small difference in unchanged times is inconclusive.

## Recovery and compatibility

Each folder has one reserved `PSYNC.JRN` directory. The first write of a
pass creates the directory if needed, then publishes an eight-byte
`PSYNCJR1` guard as `PSYNC.J1` in the root of the sync folder. Older
builds require a full-length J1 and stop if they see this guard. The
per-file checksummed J0 and J1 records and their JT staging file now use
the dedicated directory. Payloads and backups stay beside the destination.
A clean close removes the guard and leaves the directory empty.

Recovery checks both locations before choosing a transaction. A legacy
transaction can still run to completion with an empty directory present.
Missing guards with active nested records, conflicting markers and
unreadable records stop recovery. An identical duplicate of the guard at
JT can be discarded on retry. The [storage probe](../../../tests/metadata_probe.inc)
checks these cases on a disposable FAT card.

## Reproduction

Use the [sync benchmark](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive --workload flat-files --runs 3`.
For the new layout add `--require-journal-dir`. The runner verifies every
file after each pass and rejects leftover markers or payloads. All six
fresh passes downloaded exactly 512 blocks and all six unchanged passes
read the full 8 MiB without requesting any blocks.

Both sets used the same paired compact-catalog session and FAT image,
CloudpilotEmu at 300 MIPS, PalmTLS 0.1.15 with test randomness and stock
Syncthing 2.1.7 on loopback. The benchmark PRC SHA-256 prefixes were
`c81b61a97933` and `68c3b3a67bbd`. A short E2 probe overlapped part of
each set. Host load varied. These measurements describe the emulator.

The timed prototype preceded two recovery refinements. The final build
can discard an exact duplicate guard after an interrupted rename and
avoids a second lookup when the root J1 was absent. The per-file write
path is unchanged.

## Power-loss tests

The [two interruption tests](power-recovery.json) used a production
Tungsten E2 build (PRC SHA-256 prefix `3d992dd0ae8d`) on CloudpilotEmu.
Each test stopped the writer between changed sectors of a 1 MiB edit to
a 25-block file. One interrupted the root layout in `570766c` and installed
the new PRC on a copy of the paired session before mounting the card. The
other interrupted the nested layout and checked the guard and both markers.
Both recovered the complete file offline, cleared the recovery files and
needed zero requests for the file when reconnecting.

Use the [emulator runner](../../../README.md#emulator) with
`--inplace-power-test` for the nested case. Add
`--upgrade-from /path/to/570766c/PalmSyncthing.prc` for the root case.

## Final build verification

The [final benchmark PRC](validation.csv) (`10031ddf06e5`) passed a
fresh and unchanged sync in both directory arrangements on each catalog
layout. The compact card's flat run took 41.17 s fresh and 12.49 s
unchanged. This is one additional pair, separate from the median comparison.
The eleven-revision aging workload also passed with an empty journal
directory after each sync. The 40-second target was not reached.
