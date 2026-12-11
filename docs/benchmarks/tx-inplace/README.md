# In-place updates on Palm TX

Changing one 128 KiB block of an 8 MiB file reduced file-data writes
from **8 MiB to 384 KiB** (95.3%). Changing eight blocks reduced them
to **3 MiB** (62.5%). Both builds downloaded exactly the changed blocks.

## Measurements

Each trial downloaded the same file to a fresh copy of a paired SD image,
synced it unchanged, then replaced the indicated blocks on the desktop.
The table shows the third sync. Block numbers start at zero.

| Changed blocks | Writes before → after | Reads before → after | Time before → after |
| --- | ---: | ---: | ---: |
| 0 | 8 → 0.375 MiB | 15.875 → 16.375 MiB | 24.88 → 17.77 s |
| 32 | 8 → 0.375 MiB | 11.875 → 16.375 MiB | 20.59 → 18.20 s |
| 63 | 8 → 0.375 MiB | 8 → 16.375 MiB | 18.50 → 17.62 s |
| 0–7 | 8 → 3 MiB | 15 → 19 MiB | 23.59 → 23.14 s |
| 0–8 | 8 → 8 MiB | 14.875 → 14.875 MiB | 25.40 → 23.59 s |
| 0–63 | 8 → 8 MiB | 8 → 8 MiB | 25.36 → 23.19 s |

The last two rows exercised the full-copy fallback. All fresh downloads
wrote 8 MiB. All unchanged syncs read 8 MiB, requested zero blocks and
wrote no file data. The [baseline CSV](before.csv) and [in-place CSV](after.csv)
include all 36 measurements, with the first block and change count added
to the raw output.

There was **one trial per case per build**. Times run from connection setup
through folder completion and vary with host load. Even the two fallback
controls varied by about 7–9% with identical byte counts. Small timing
differences are inconclusive. The measurements count successful Palm OS VFS
file-data operations. They exclude metadata, FAT allocation and writes
inside the SD card.

## Where the bytes go

For each changed byte the Palm saves the original, stages the verified
download and writes the installed file once. Peak payload space is twice
the changed data, plus a 52-byte header, two 322-byte journal records and
filesystem overhead. The catalog also needs space for one 288-byte row.

Readback is the tradeoff. The Palm checks the entire original before it
requests blocks, reads back both halves of the closed payload, reads the
new data again to apply it, and verifies the entire installed file. For
a first-block edit the previous build already read nearly the whole file
twice. For a last-block edit the extra reads are more noticeable.

- File-data writes are `staged_bytes + undo_bytes + inplace_bytes`.
- File-data reads are `scan_bytes + check_bytes + reuse_bytes - combined_bytes + patch_read_bytes`.
- The last three new counters are zero for the baseline, which uses schema 13.

## Power-loss and regression tests

A production build on an emulated Tungsten E2 received eight changed blocks
in a 25-block file. The test saved a FAT image while the first changed
sector held new bytes and the last changed sector still held old bytes,
then killed the writer. The saved file differed from the original in
32,633 byte positions. The image contained both journal markers and the
2,097,204-byte payload. An independent instance opened the folder through
Versions without connecting to the peer. It recovered the complete new
file, removed the journal and payload, and requested zero blocks for it
on the next sync.

The [storage probe](../../../tests/patch_probe.inc) separately checks
partial writes, a second interruption during replay, a lost commit
acknowledgement, short and torn catalog rows, interrupted cleanup, missing
or corrupt payloads and unexpected edits. The [E2 runner](../../../tools/emulator_test.py)
also checks that sparse updates keep the FAT allocation, including a
two-block change with only 1 MiB free for a file larger than 1.25 MiB.
Versioned replacements still archive the previous file. Local conflicts
preserve the SD copy and cause zero requests for that file.

These tests exercise persisted emulator images and failures at the Palm
VFS boundary. They cannot establish how a physical card handles controller
write caching, damaged sectors or corruption of the FAT itself.

## Reproduction

Follow the [benchmark setup](../../../README.md#sync-benchmark) with a
versioning-off Send & Receive folder. Build the baseline from `0008403`
and the candidate from this tree. Run the current runner with each PRC,
using `--device tx --compression metadata --send-receive` and
`--workload delta --runs 1`. Set `--delta-block` and `--delta-count` to
`0 1`, `32 1`, `63 1`, `0 8`, `0 9` and `0 64`, with a separate output
directory each time.

The runs used CloudpilotEmu at 300 MIPS, a 64 MiB FAT16 image, PalmTLS
0.1.15 with emulator-only randomness and Syncthing v2.1.7 on unrestricted
loopback. All trials used matching SHA-256 hashes for the emulator, peer,
PalmTLS, session, SD image and file fixture. The E2 tests used the
production PRCs. Run `--inplace-test`, `--inplace-power-test` and
`--delta-test` separately as described in the [emulator guide](../../../README.md#emulator).
