# Small-file sync on Palm TX

The [raw results](results.csv) compare two 8 MiB folders in Send & Receive
mode. One has 2,048 files of 4 KiB across 32 directories. The other has
512 files of 16 KiB in a single directory. Each trial starts empty and
syncs again without any changes. The flat trial then replaces every file
with new contents of the same length.

**The unchanged 2,048-file sync fell from 375.52 s to 25.10 s** in
one paired trial. The Palm still scanned all 8 MiB and requested zero
blocks. The first download took about the same time in both builds.

| 2,048 files in 32 directories | Baseline | Optimized |
| --- | ---: | ---: |
| Fresh sync | 167.74 s | 165.82 s |
| Fresh catalog open attempts | 1,534 | 64 |
| Fresh catalog reads | 5,862 | 0 |
| Unchanged sync | 375.52 s | 25.10 s |
| Unchanged catalog reads | 43,141 | 346 |
| Index lookups during the scan | 80.51 s | 6.21 s |
| Directory entries checked on the unchanged pass | 48,074 | 660 |
| File data reread after scanning | 4 MiB | 0 |

An intermediate check with `--workload many-files --file-count 1024`
exercised the middle scan table size. It downloaded all 1,024 files in
64.76 s. The 20.47 s unchanged pass opened 64 catalog buckets, read each
file once and downloaded zero blocks.

## The flat folder

The first 512-file comparison overlapped the larger trials. Fresh times
were 46.93 s and 95.02 s. Time spent hashing downloads more than doubled
even though both builds hashed the same payload with the same code.
We repeated the comparison sequentially on the same card image.

| 512 files in one directory, sequential repeat | Baseline | Optimized |
| --- | ---: | ---: |
| Fresh sync | 44.06 s | 49.99 s |
| File setup during fresh sync | 10.49 s | 10.54 s |
| Unchanged sync | 12.22 s | 12.28 s |
| Replacing all files | 108.36 s | 103.58 s |
| Catalog reads on replacement | 7,309 | 1,723 |
| Catalog lookup time on replacement | 4.56 s | 3.77 s |
| Directory entries checked on replacement | 161,891 | 161,899 |

The repeated fresh sync was 5.93 s slower. Setup time changed little.
Publishing, TLS reads and hashing each took longer. This trial provides
no evidence of a net speedup for the first download to a flat folder.

Both pairs recorded 76.4% fewer catalog reads on replacement. Both
builds verified all 8 MiB of original data. Replacement took 4.78 s less
in the sequential repeat and 27.93 s more in the overlapping trial.
The timing effect remains uncertain. Exact filename checks still visit
about 162,000 directory entries when replacing all 512 files.

## What the cache saves

The baseline filled its 48 KiB catalog cache after about a quarter of the
large folder. Its two 1,024-slot scan tables could remember at most half
the files. The unchanged sync read 8 MiB in the directory scan and
another 4 MiB during the peer pass. It also spent 49.94 seconds checking
for deletions. The optimized run matched every original local entry to
a distinct scan result, so it could skip that second walk. The timers
overlap and should not be added together.

The new build sizes the scan tables from the peer entry count. It can
remember up to 4,096 scan offsets and 2,048 index links per side. The
catalog grows one 48 KiB page at a time up to four pages. It checks for
160 KiB of remaining free heap before adding each extra page. If a
bucket cannot fit, the Palm keeps reading that bucket from the card for
the pass. It can still use other cached buckets.

A replacement or deletion always reloads its catalog from SD. With
the cache available it reads up to eight rows per call, checks each
complete row and verifies the original file before changing it.
Consecutive new files at the root can reuse a successful check for
`PSYNC.OLD` after the preceding journal has cleared. The `PSYNC.NEW`
check still runs before the first journal marker for every download.

The [E2 recovery test](power-recovery.json) interrupted a 1 MiB edit on
the preceding build, upgraded the app and completed the transaction
offline. The next sync requested no blocks. The
[storage probe](../../../tests/metadata_probe.inc) also checks for
unexpected temporary files after an abort, deletion, close or unmount.

## Why keep 64 catalog files?

The experimental build ran on two empty bindings with different hash
masks. The 16-file layout reduced directory probes during replacement
but required more catalog data to be revalidated on each update.

| 512 files in one directory | 64 buckets | 16 buckets |
| --- | ---: | ---: |
| Fresh catalog open attempts | 64 | 16 |
| Directory entries checked on replacement | 162,085 | 141,456 |
| Catalog reads on replacement | 1,723 | 3,981 |
| Catalog lookup time on replacement | 7.83 s | 19.84 s |

The 16-bucket trial also installed all 2,048 files in the larger folder.
We stopped that trial after verifying the fresh pass. At that size, 16
buckets average 128 paths each. Catalog compaction accepts at most 64
distinct paths per bucket. The shipping format stays at 64 buckets for
new bindings, and older 256-bucket bindings keep their original mapping.
The [legacy card trial](aging.csv) installed sixteen files, replaced them
eleven times and finished with zero downloads on its last unchanged sync.
The catalog shrank from 49,536 bytes to 5,184 bytes on that last pass.

## Reproduction

Use the [sync benchmark](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive --require-journal-dir --runs 1 --timeout 1200`.
Add `--workload many-files --file-count 2048` for the large folder or
`--workload flat-files --replace-all` for the replacement trial.
The sequential pair runs the entire flat trial on each build in turn.
For the older card use `--workload aging --revisions 11`.

The baseline is `b714535`. SHA-256 prefixes for the benchmark PRCs are
`03dec9ad080e` (baseline), `c0d273f01947` (optimized) and `4aab3feaf8ab`
(experiment). The final build, `8b63881d73e0`, also invalidates the backup
check on intervening journal transactions such as deletions. It runs the
optimized half of the sequential pair and the 1,024-file check. Both versions
of each main workload use the same paired session, FAT image, fixture
hashes, CloudpilotEmu at 300 MIPS, PalmTLS with test randomness and
Syncthing 2.1.7 on loopback.
The runner compares every file with the desktop after each sync and
checks that no temporary files or active journal markers remain.

Each row is one observation. The first trials overlapped other tests.
We repeated the flat comparison after finishing the other tests in this
suite. Another emulator process was active during parts of the repeat.
Host load varied, so use the operation counts to compare the work
performed. Elapsed times describe these emulator runs only.
