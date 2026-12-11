# Combined verification and block reuse on Palm TX

For a middle edit to an 8 MiB file, the Palm read **4.125 MiB less** from
the original and finished **2.37 seconds sooner**. Both builds downloaded
exactly one 128 KiB block in every changed sync.

## Effect of the edit position

The baseline is `f3e8e6f`. It read the original once to check for local
edits and again to find reusable blocks, for a total of 16 MiB. The new
build shares reads through the first block that differs, including that
block. The later the edit, the more reads this saves.

| Changed block (zero-based) | File data read after | Reduction | Elapsed before | Elapsed after | Trials per build |
| --- | ---: | ---: | ---: | ---: | ---: |
| First (0) | 15.875 MiB | 0.8% | [27.66 s](before-first.csv) | [24.67 s](after-first.csv) | 1 |
| Middle (32) | 11.875 MiB | 25.8% | [24.77 s](../tx-delta-scans/after.csv) | [22.40 s](after-middle.csv) | 3 |
| Last (63) | 8 MiB | 50.0% | [25.62 s](before-last.csv) | [18.56 s](after-last.csv) | 1 |

The middle row uses medians. The 9.6% reduction in elapsed time includes
setup, TLS, indexing, and file processing. The first and last rows are
single observations. Host load varied even on fresh downloads, so the
first row's timing difference cannot reliably be attributed to saving
one block read.

With the desktop limited to 256 KiB/s, the middle edit took
[23.76 s before](../tx-delta-scans/capped-after.csv) and
[20.49 s after](after-capped.csv) in one trial per build.

## What the counters mean

In each changed sync, `scan_bytes` was zero and both `check_bytes` and
`reuse_bytes` were 8 MiB. Schema 11 records their overlap as
`combined_bytes`. Subtract that value once from the sum of the three
counters to get the file data read. The totals exclude metadata and
temporary writes. Versioning was off. The middle edit shared 33 blocks,
saving 264 reads with the 16 KiB buffer.

The shared digest work is timed under `download_sha256_ticks` while staging.
Only the separate verification work remains in `check_sha256_ticks`.
Use total elapsed time when comparing the two builds.

Until the first mismatch, the original and staged file share a running
SHA-256 digest. At that point the Palm saves the original's digest state,
rewinds the temporary file to the start of the differing block, and
checks the rest of the original before requesting the replacement.
Later blocks are read again for reuse. A shorter target also requires
verification of any discarded tail before the Palm can install it.

## Regression checks

In the three middle-edit trials, fresh downloads took a median 15.65 s
before and 15.89 s after. Unchanged syncs took 8.05 s and 8.49 s. Both
builds read the file once on an unchanged sync and requested no blocks.

The slower unchanged time did not repeat in an
[alternating comparison](unchanged-control.csv). After one fresh sync,
the same TX session, card, and desktop share stayed in place. Between
syncs, the test returned to Launcher and reinstalled the baseline and
new PRCs in turn, three times each. Median elapsed time was 8.16 s
before and 8.03 s after. All six scans made 512 reads of 16 KiB.

On an emulated Tungsten E2 with the production PRC and Trash Can versioning,
a local edit after a mismatching block and an edit in a truncated tail
both produced zero requests for the conflicted file. The original file
and its prior archive survived, the sibling file synced, and the temporary
file and journal were gone after each sync.

## Reproduction

Follow the [sync benchmark setup](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive --workload delta`.
Use `--delta-block 32 --runs 3` for the middle edit. For the endpoint
trials, use `--runs 1` and block 0 or 63. For the limited trial use
`--delta-block 32 --runs 1 --send-limit-kib 256`. Use the current runner for
both PRCs. Both support block reuse, so leave `--delta-baseline` off.

The middle and limited baselines come from the previous scan benchmark.
The baseline PRC matched a clean build of `f3e8e6f` apart from timestamps.
The emulator, PalmTLS, Syncthing, paired session, initial 64 MiB FAT16 card,
and file fixture had matching SHA-256 hashes across the comparisons.
Each trial began from copies of the same session and card. The runner
verified the saved file against the desktop source after every sync.

Measurements used CloudpilotEmu at 300 MIPS, PalmTLS 0.1.15 with
emulator-only randomness, and stock Syncthing v2.1.7 on loopback. These
times do not predict performance on a physical Palm or SD card.
