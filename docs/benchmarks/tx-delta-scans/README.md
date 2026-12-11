# SD reads and upload hashes on Palm TX

This follow-up compares the block-level download build `d532e2d` with the
optimized Send & Receive scan. Both versions fetch one 128 KiB block for a
middle edit to an 8 MiB file. The difference is how much work the Palm does
before that request.

## Elapsed time on unrestricted loopback

Medians of three trials per build. Each trial starts with clean copies of
the same paired session and SD image, syncs again without changes, then
replaces block 32 of 64 on the desktop. Times include connection setup.

| Sync | [Before](before.csv) | [After](after.csv) | Change in elapsed time |
| --- | ---: | ---: | ---: |
| Fresh download | 15.59 s | 15.65 s | +0.4% |
| Unchanged | 10.52 s | 8.05 s | −23.5% |
| One block replaced | 33.06 s | 24.77 s | −25.1% |

The changed sync saved 8.29 s. The old build spent a median 8.10 s
scanning this file before checking it again for replacement. The new
build deferred that work in all three trials. On the unchanged pass,
median scan hashing time fell from 6.36 s to 4.17 s. Fresh downloads
still requested all 64 blocks. Their timings overlapped across builds.

## Desktop limited to 256 KiB/s

The changed sync took [33.59 s before](../tx-delta-downloads/capped-after.csv)
and [23.76 s after](capped-after.csv), a 29.3% reduction. This comparison
uses one trial per build. The baseline is the previous delta benchmark's
optimized run. Its PRC, emulator, PalmTLS, session, card, and fixture hashes
match the baseline used above. To repeat it, add
`--send-limit-kib 256 --runs 1` to the command below.

## What the Palm reads

| File data read for a one-block desktop edit | Before | After |
| --- | ---: | ---: |
| Local upload scan | 8 MiB | 0 |
| Exclusive check against the catalog | 8 MiB | 8 MiB |
| Candidate blocks for the temporary file | 8 MiB | 8 MiB |
| **Total** | **24 MiB** | **16 MiB** |

The change saves 512 reads of 16 KiB each. The totals exclude catalog
and index metadata. Versioning was off. The earlier CSV records scan
bytes and check calls. Its candidate read size follows from the same-size
fixture and the baseline's sequential copy loop. The new CSV measures
all three byte counts directly.

On an unchanged sync both builds read the file once. The optimized scan
computes the whole-file SHA-256 and saves the hash state at the end of
block zero. A match avoids a second SHA-256 stream for the remaining
63 blocks and avoids writing an unused upload list to the local index.
If a same-size Palm edit needs an upload, the Palm rereads those remaining
blocks under the same exclusive handle. New and resized files still use
one pass to prepare both hashes.

## Conflict protection

For a previously installed file, a manual sync can defer the scan to
the replacement check only when the peer revision is newer and a local
edit would be concurrent with it. The Palm checks the entire SD file
against its saved digest before staging or requesting data. A second peer
revision that supersedes a deferred check is reported as skipped. If
the scan cache has no room for a protected entry, the normal scan runs.

In a separate production test on a Tungsten E2, the desktop changed
`CHECK.BIN` again during a 24-block transfer of `AHEAD.BIN`. The Palm
finished that transfer, requested no stale blocks for `CHECK.BIN`, kept
its original bytes, and [named the skipped file in Details](superseded.png).

## Reproduction

Follow the [sync benchmark setup](../../../README.md#sync-benchmark).
Use the same paired TX and 64 MiB FAT16 image with both benchmark PRCs,
and pass `--device tx --compression metadata --send-receive --workload delta`.
Both builds already support delta downloads. Leave `--delta-baseline` off.
The runner compares every exported file to the desktop source by SHA-256.

The measurements use CloudpilotEmu at 300 MIPS, PalmTLS 0.1.15 with
emulator-only randomness, and stock Syncthing v2.1.7. Palm OS elapsed time
includes setup, TLS, indexing, and file processing. Emulated times vary
with host load and cannot predict performance on a physical TX.
