# Block-level downloads on Palm TX

Replacing one 128 KiB block in an 8 MiB file reduced the requested file
data from 64 blocks to one. The Palm reused 7.875 MiB from the SD card,
saving **98.44%** of the file payload. The byte counts exclude TLS, protocol
framing, and index traffic.

## Unrestricted loopback

Median Palm OS elapsed times across three trials per build. Each trial
started with a fresh copy of the paired session and card. The runner checked
the SHA-256 of the installed file against the desktop source after every sync.

| Sync | [Before](before.csv) | [After](after.csv) | Blocks before → after |
| --- | ---: | ---: | ---: |
| Fresh | 15.73 s | 16.25 s | 64 → 64 |
| Unchanged | 10.41 s | 10.88 s | 0 → 0 |
| Middle block replaced | 31.80 s | 34.74 s | 64 → 1 |

The changed sync took 2.94 s longer on unrestricted loopback. The Palm
still runs its Send & Receive scan and verifies the original under an
exclusive handle to protect local edits. It then reads candidate blocks
from the original, hashes them, and stages a complete replacement on the
card. A mismatching block is overwritten with peer data. Files with many
changed blocks can incur extra SD writes with little network savings.

## Desktop limited to 256 KiB/s

With `--send-limit-kib 256 --runs 1`, Syncthing applied its send limit to
LAN connections, including the emulator. The changed sync took **14.73 s
less (30.5%)**. This is a single trial per build, so the size of the speedup
is less certain than the block count.

| Sync | [Before](capped-before.csv) | [After](capped-after.csv) |
| --- | ---: | ---: |
| Fresh | 31.25 s | 32.65 s |
| Unchanged | 9.76 s | 11.29 s |
| Middle block replaced | 48.32 s | 33.59 s |

## Reproducing the comparison

Use the [sync benchmark setup](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive --workload delta`.
Use the same runner for both versions and add `--delta-baseline` for the
benchmark PRC built from `428cfd4`. The runner replaces zero-based block 32
of a deterministic file and waits for the desktop rescan before timing the
third sync. It checks the expected block and byte counts on every pass.

Both builds ran in CloudpilotEmu at 300 MIPS with the same 64 MiB FAT16
image, PalmTLS 0.1.15 with emulator-only randomness, and stock Syncthing
v2.1.7. The benchmark build suppresses outbound announcements and serving.
Elapsed times include setup, TLS, indexing, scans, and file processing.
They describe this emulator setup. Physical Palm and SD card speeds will vary.
