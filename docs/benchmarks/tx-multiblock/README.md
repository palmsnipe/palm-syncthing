# Multi-block replacements on Palm TX

Replacing an entire 8 MiB file cut temporary-file writes from **16 MiB to
8 MiB**. With half the blocks changed, writes fell from 12 MiB to 8 MiB.
Both builds requested exactly the changed blocks from the peer.

## Measurements

Each comparison started with a fresh copy of the same paired session and SD
image, downloaded one 8 MiB file, synced it unchanged, then replaced the
first 1, 8, 32, or 64 consecutive 128 KiB blocks on the desktop. The
table shows the third sync. The [baseline CSV](before.csv) and
[optimized CSV](after.csv) include all three phases.

| Changed blocks | Writes before | Writes after | Write reduction | Time before | Time after |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 8.125 MiB | 8 MiB | 1.5% | 27.82 s | 24.56 s |
| 8 | 9 MiB | 8 MiB | 11.1% | 28.66 s | 23.68 s |
| 32 | 12 MiB | 8 MiB | 33.3% | 32.39 s | 23.39 s |
| 64 | 16 MiB | 8 MiB | 50.0% | 38.56 s | 22.88 s |

The full replacement took 15.68 s less in this test. Times include setup,
TLS, indexing, and file processing. There was **one trial per case per
build**. Host load varied, so the timings are illustrative, particularly
for the single-block edit. The byte counts measure successful file writes
through Palm OS VFS. They exclude metadata, archives, and writes internal
to the card. Versioning was off.

## Why writes fell

PalmSyncthing 0.5.0 wrote a candidate block to the temporary file as it
hashed it. On a mismatch, it rewound the file and overwrote those bytes
with the downloaded block. The new build finds the peer index entry that
matches the installed file's path, size, and saved block-list digest.
When the old and new hashes differ for the same range, it skips staging
the old data. Only the starting offset and count of the old block list
are kept in memory, eight bytes per transfer.

A matching hash in the index never authorizes copying unchecked bytes.
The Palm still verifies the entire original before requesting any data
and checks the contents of each block it reuses or downloads. With missing
history, a failed history read, or changed block boundaries, it checks
candidates as before. A complete temporary copy still needs to fit on the
card.

In the full replacement, the Palm read 8 MiB from the original for the
conflict check and read no candidate blocks a second time. The baseline
read 15.875 MiB from the original. Both transferred 8 MiB of file data.
Each unchanged sync read the file once and wrote no temporary data.

In an additional optimized run, changing blocks 32 through 39 downloaded
1 MiB and wrote 8 MiB. The Palm read 11 MiB from the original. It checked
all 8 MiB and reused 7 MiB, sharing the first 4 MiB of reads between those
two operations. The last three rows of the [optimized CSV](after.csv)
record this run.

## Reproduction

Follow the [benchmark setup](../../../README.md#sync-benchmark). For the
baseline, apply [the write counter patch](baseline.patch) to a clean copy
of tag `v0.5.0` before building the benchmark PRC. The patch adds only
instrumentation. Use the current runner with both builds and pass
`--device tx --compression metadata --send-receive` and
`--workload delta --delta-block 0 --runs 1`. Run each build with
`--delta-count` set to 1, 8, 32, and 64. For the additional middle edit,
use `--delta-block 32 --delta-count 8` on the optimized build. Use a
separate output directory for each trial.

The CSVs prepend the starting block and changed block count to the
runner's output. `staged_bytes` includes overwrites. On the optimized
build, `known_changed_bytes` counts the candidate bytes skipped using
index history. The runner checks these counts, network block counts, and
the SHA-256 of every exported file after every sync.

Tests used CloudpilotEmu at 300 MIPS, a paired Palm TX session, a 64 MiB
FAT16 image, PalmTLS 0.1.15 with emulator-only randomness, and stock
Syncthing v2.1.7 on unrestricted loopback. The emulator, library, peer,
session, card, and initial file had matching SHA-256 hashes across trials.
Physical handhelds and SD cards may have different timings.
