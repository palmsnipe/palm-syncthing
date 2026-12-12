# Small files and repeated edits on Palm TX

Three fresh downloads of 512 files completed on a compact-catalog card.
Each file was 16 KiB, for a total of 8 MiB. The next pass read all 8 MiB
from the card and requested zero blocks. The runner compared every file
with the desktop after each pass and checked for leftover recovery files.

| Median of three trials | [Baseline with rename workaround](before.csv) | [Optimized](after.csv) | Time saved |
| --- | ---: | ---: | ---: |
| Fresh download | 78.71 s | 56.45 s | 28.3% |
| Unchanged sync | 21.15 s | 12.78 s | 39.6% |
| Local scan on unchanged sync | 10.26 s | 7.67 s | 2.59 s |
| Deletion walk on unchanged sync | 2.79 s | 0.00 s | 2.79 s |
| Peer processing on unchanged sync | 4.24 s | 2.09 s | 2.15 s |

The original 0.6.0 build at `6e16219` stopped before finishing the flat
workload on both card layouts. On one exported FAT image all 256 directory
slots were occupied. Garnet reported a generic error renaming `PSYNC.JT`
to `PSYNC.J1`. The last slot contained the expected checksummed J1, the
temporary name was absent, and the staged payload matched the marker.
The timed baseline allowed that error only for an ordinary marker whose
destination could be read back, validated and matched to the expected record
with the source name gone. It included no other optimization.

The optimized build compares the complete marker, including its digest.
It keeps the recovery files if the outcome is uncertain. See the
[metadata fault tests](../../../tests/metadata_probe.inc) for both missing
and conflicting evidence, and interruptions during metadata replacement.

## What changed

The Palm draws progress on the existing timer, batches adjacent index
reads, and writes a one-block record with its header. It retains validated
catalog buckets through the peer pass and still reloads baselines from SD
before overwriting or deleting an existing file. If the optional cache is
unavailable, it performs ordinary card lookups. An unchanged folder can
skip the deletion walk when every original local record has a distinct
scan hit and the local index has not grown. A collision, missing name or
extra history can force the full walk.

In the median fresh run, writing, checking, renaming and clearing journal
files took 14.31 s combined. Catalog lookups took 0.12 s and appends took
1.80 s. These timers overlap setup and publication. Fresh times ranged from
48.92 to 60.41 s on the optimized build. Host load varied and one trial
overlapped a short E2 probe. The changes were measured together.

## Catalog layouts

The [schema 16 regression runs](layouts.csv) covered both catalog layouts.
All fresh passes installed all 512 files and every unchanged pass requested
zero blocks. These runs overlapped other tests and used different paired
fixtures for the two layouts. Use the times as a check on the workloads.

| Card and directory layout | Pairs | Fresh median | Unchanged median | Cache hits on fresh pass |
| --- | ---: | ---: | ---: | ---: |
| Compact, eight directories | 3 | 32.63 s | 11.26 s | 448 of 512 |
| Legacy, one directory | 2 | 61.40 s | 14.34 s | 291 of 512 |
| Legacy, eight directories | 1 | 34.48 s | 11.94 s | 285 of 512 |

Each flat legacy pass confirmed six successful marker renames after a
generic VFS error. The eight-directory trials saw no such errors. The
compact layout needed only 64 catalog open attempts per pass.

## Index history

The aging workload installed sixteen 4 KiB files, synced unchanged, rewrote
all sixteen eleven times and finished with an unchanged sync. Each edit
requested exactly sixteen blocks. The two indexes and catalog used **84.6%
less space** after the final pass. Sizes are logical bytes before FAT
allocation rounding.

| Final file sizes | [Stock 0.6.0](aging-before.csv) | [Optimized](aging.csv) |
| --- | ---: | ---: |
| Peer index | 89,912 | 15,032 |
| Local index | 81,080 | 13,560 |
| Catalog | 55,296 | 6,336 |
| Total | 226,288 | 34,928 |

The fourteen syncs took 42.76 s on stock and 32.39 s with the changes,
including the cost of compaction. This was one sequence per build.

Only the first non-preview folder pass may renumber index offsets. A
manifest needs 32 to 2,048 records and at most 2 MiB. A cheap estimate of
at least 25% old history triggers exact comparisons. The rewrite must save
at least 20% of the records or bytes. It retains two revisions per exact
name and keeps unnamed records. Older block lists can fall back to SD
verification. A fully cached catalog bucket qualifies at 12 or more rows,
at most 64 names and at least three rows per name on average. Catalog
rewrites run one bucket per event-loop step.

## Sparse edit

In a [separate trial](delta.csv) the desktop changed block 32 of an 8 MiB
file. The Palm fetched 128 KiB and wrote 384 KiB of file data, including
the undo copy. Total time was 16.98 s. It spent 0.18 s checking the staged
payload, 0.09 s applying the change and 7.61 s verifying the installed file
and finishing the transaction. TLS reads during the download took 0.06 s.
The [earlier middle-block result](../tx-inplace) was 18.20 s. A single
run per build and differences in host load make this timing inconclusive.

## Reproduction

Follow the [benchmark setup](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive` at 300 MIPS. The
tests used CloudpilotEmu, stock Syncthing 2.1.7 on loopback and PalmTLS
0.1.15 with emulator randomness. The flat comparison used the same
session, card, desktop identity and file hashes throughout. Baseline
trials came from two invocations and were numbered consecutively.

- Use `--workload flat-files --runs 3` for a single directory.
- Use `--workload many-files --runs 3` for eight groups of 64 files.
- Use `--workload aging --runs 1 --revisions 11` to measure metadata growth.
- Use `--workload delta --runs 1 --delta-block 32` for the sparse edit.

The benchmark PRC SHA-256 prefixes were `87139e6bb28b` for the baseline
and `049ff4409499` for the schema 15 measurements. The schema 16 build
(`ef69d1f6c174`) added VFS counters and included final recovery checks,
receive-only caching and native hashing of patch preflight lists.
The runner suppresses outbound announcements and serving for these tests.
See [production E2 uploads](../e2-serving) for the send path.
Emulator results do not predict physical SD or network speeds.
