# Verifying in-place updates on Palm TX

Changing one 128 KiB block halfway through an 8 MiB file took **15.24 s**
with the new code, down from **17.29 s** at `ac572ce` (11.9%). The Palm
still checked the original file, downloaded one block and read back the
entire installed file. File-data traffic stayed at **16.375 MiB read**
and **384 KiB written** per edit.

## Middle-block edit

| Median of three trials per build | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Initial download | 15.28 s | 14.96 s |
| Unchanged sync | 7.87 s | 7.40 s |
| Sync after changing block 32 | 17.29 s | 15.24 s |
| Original file SHA-256 during the edit | 3.83 s | 3.36 s |
| Installed file readback and verification | 7.58 s | 6.26 s |

The last two rows are parts of the changed sync. Readback includes SD
reads, hashing, catalog publication and cleanup. The three changed syncs
took 17.26–17.53 s before and 15.21–16.02 s after. Initial download
times overlapped, so the small difference there is inconclusive.

## What changed

The [ARM implementation](../arm-sha256-optimization) uses fewer
instructions for both single and paired SHA-256 updates. A second
optimization avoids repeating whole-file hashing before the first edit.
During the original file check the Palm saves the running SHA-256 state
at that boundary. It keeps this state in the scratch space later used
for the ordered block hashes, with four extra bytes to record the offset.
The saved state is usable only after the complete original digest matches.

On reopen, the Palm still computes a new hash for **every block** and
checks the ordered list against the target version before updating the
catalog. For the catalog digest it resumes the saved calculation at the
first changed block. The first block alone already shared its calculation
with the file digest. A 4 MiB prefix therefore saves 3.875 MiB of SHA-256
input. The saved state never goes to disk. Recovery starts at byte zero.

| First changed block | Reused prefix | Extra hashing avoided | Sync before → after |
| ---: | ---: | ---: | ---: |
| 0 | 0 | 0 | 18.76 → 15.70 s |
| 32 | 4 MiB | 3.875 MiB | 17.29 → 15.24 s |
| 63 | 7.875 MiB | 7.75 MiB | 19.41 → 14.37 s |

Blocks 0 and 63 had **one trial per build** to check the boundaries.
Host load varied, including during the original check, which hashes the
same 8 MiB for all three offsets. The timings combine both optimizations
and do not isolate their individual effects.

## Integrity and recovery

The [storage probe](../../../tests/patch_probe.inc) exercises the boundary
after a single block, a buffered SHA-256 tail, a short final block and
an interrupted write. It checks the stored digest against a fresh hash.
Corrupting a byte in the unchanged prefix after the write stopped
publication and kept recovery pending until the byte was restored.

On an emulated Tungsten E2 the production build started replacing blocks
12–19 in a 25-block file. The [power-loss test](power-recovery.json)
captured a partial write with 244,776 bytes different from the original
and no changes outside those blocks. A second instance recovered the
exact target file offline, cleared the journal and downloaded zero
blocks on the next sync.

Separate E2 runs passed the low-space, versioning and local conflict
tests. A TX control changing nine blocks starting at block 32 exceeded
the in-place limit. It downloaded nine blocks, staged a full 8 MiB copy
and reported zero bytes of prefix reuse during patch verification.

## Reproduction

Use the [sync benchmark](../../../README.md#sync-benchmark) with a paired,
versioning-off Send & Receive folder. Build the baseline from `ac572ce`
and the candidate from this tree. Run the current runner with both PRCs
and separate output directories. Use `--device tx --compression metadata
--send-receive --require-journal-dir --workload delta --delta-block 32
--runs 3`. Repeat with `--delta-block 0` and `--delta-block 63`, each with
`--runs 1`. The CSVs contain all 30 syncs with the first block and change
count added. Schema 17 reports the reused prefix as `patch_prefix_bytes`.

The runs used CloudpilotEmu at 300 MIPS, PalmTLS 0.1.15 with emulator-only
randomness and Syncthing 2.1.7 on unrestricted loopback. The emulator,
peer, PalmTLS, starting session, FAT image and source fixture had matching
SHA-256 hashes. The benchmark PRC hash prefixes were `72307494ab62` and
`03dec9ad080e`. Each trial used a new copy of the session and card.
The runner checked the resulting files against the source, exact byte
counts and journal cleanup. Physical handheld speeds may differ.

For the fallback control use `--delta-block 32 --delta-count 9 --runs 1`.
Run the [E2 tests](../../../README.md#emulator) separately with
`--inplace-test`, `--inplace-power-test` and `--delta-test`.
