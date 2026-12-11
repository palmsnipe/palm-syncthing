# Send & Receive file checks on Palm TX

The benchmark runs a manual sync against stock Syncthing v2.1.7, downloads
the share to an empty 64 MiB FAT16 card, then syncs again without changes.
Both sides use Send & Receive, with Metadata Only compression on the
desktop. CloudpilotEmu runs the TX at 300 MIPS over host loopback. The
benchmark uses the PalmTLS 0.1.4 PRC with emulator-only randomness used
in the previous benchmark. The baseline profiles the PalmSyncthing code
from `bd356a7` with the instrumentation committed in `a197952`.

The two workloads have the same 8 MiB of content: 512 files of 16 KiB
across eight directories, and eight files of 1 MiB. The runner verifies
the bytes of every file after both passes. On the unchanged pass it also
checks that the Palm scanned all files, had no local changes to offer, and
requested no blocks.

Median Palm seconds across three download/unchanged pairs per workload.

| Measurement | [512 small files](many-files.csv) | [8 large files](large-files.csv) |
| --- | ---: | ---: |
| Fresh sync | 62.25 s | 16.69 s |
| Unchanged sync | 61.59 s | 17.60 s |
| Scan Palm files | 22.56 s | 8.40 s |
| ↳ Compare with indexes and catalog | 15.53 s | 0.13 s |
| Check for deletions and replay local index | 9.31 s | 0.02 s |
| Walk peer index and prepare files | 18.29 s | 0.13 s |
| ↳ Check exact paths and load recorded baselines | 13.52 s | 0.10 s |
| Read and hash file contents across both passes | 10.23 s | 14.19 s |

The lookup optimization was measured with the same fixtures and settings.

| Measurement | Before | After |
| --- | ---: | ---: |
| 512 files, fresh sync | 62.25 s | 59.25 s |
| 512 files, unchanged sync | 61.59 s | 45.87 s |
| ↳ Compare local files with indexes and catalog | 15.53 s | 8.56 s |
| ↳ Walk peer index and prepare files | 18.29 s | 10.83 s |
| 8 files, fresh sync | 16.69 s | 16.69 s |
| 8 files, unchanged sync | 17.60 s | 17.65 s |
| ↳ Read and hash file contents across both passes | 14.19 s | 14.28 s |

See the [512-file rerun](many-files-after.csv) and the
[eight-file rerun](large-files-after.csv).

Send & Receive scans the SD card, computes two digests per file, and compares
the result with the Palm index, peer index, and installation catalog. The app
then checks for deletions, walks the local index for changes to offer, and
walks the peer index.

The lookup optimization uses an optional 24 KiB cache for validated links in the
local and peer indexes on larger folders. A cache hit for a different name
can advance to the next record without an SD read. A matching hash still
requires a full record read and name comparison. Catalog lookups read each
record and its checksum together and verify the checksum with the native
SHA-256 implementation when available. Both use the existing disk formats.

The next optimization remembers when the scan found a file whose contents
match the installed digest and whose peer version matches the catalog.
The peer pass can skip a second content read for that exact index entry
after checking the path, size, and version again. A peer update appends a
different entry. Storage still takes an exclusive handle and hashes the
file afresh before it can authorize a replacement. The 4 KiB cache lasts
for one folder pass and the original verification runs on a cache miss.

The lookup build at `8d27873` is the baseline for these reruns. The eight-file
workload still read all 8 MiB in the local scan but had zero content reads in
the peer pass in all three unchanged runs.

| Measurement | Lookup build | Reused scan results |
| --- | ---: | ---: |
| 8 files, fresh sync | 16.69 s | 17.35 s |
| 8 files, unchanged sync | 17.65 s | 10.85 s |
| ↳ Peer pass content reads | 512 | 0 |
| 512 files, fresh sync | 59.25 s | 56.37 s |
| 512 files, unchanged sync | 45.87 s | 38.34 s |
| ↳ Peer pass content reads | 512 | 58 |

[Eight-file rerun with scan reuse](large-files-scan-reuse.csv) and
[512-file rerun with scan reuse](many-files-scan-reuse.csv).

The benchmark build suppresses outgoing file announcements and block
serving. It measures local checks in a manual full pass, not uploading,
a scheduled scan on a retained connection, or Bluetooth LAP throughput.
Scheduled scans can skip the already applied part of the peer index.
Times come from a 100 Hz Palm clock; individual short operations can
round down to zero. Substeps are included in their parent rows.

## Reusing path and catalog checks

The `flat-files` workload puts all 512 files in the destination directory.
The `many-files` workload spreads the same 16 KiB files across eight
directories. On an unchanged pass, the Palm scan checks the exact FAT path,
hashes the file, and compares it with the catalog and the peer entry. The
peer pass now reuses that result for the same index entry after reopening
the regular file and confirming its size. A replacement goes through the
full path and catalog checks and hashes the current file under an exclusive
handle. The 4 KiB cache probes up to four slots per entry.

For each layout, both builds ran three unchanged passes against stock
Syncthing v2.1.7 on a CloudpilotEmu Palm TX at 300 MIPS, with a 64 MiB FAT16
card and Metadata Only compression. Each pass started from a copy of the
same session and card saved after a verified fresh sync for that layout. The
baseline used the app source at `3df3a27` and the same compiler flags and
linker layout as the optimized build. The same emulator-only PalmTLS library
was installed for both. The runner verified all 512 files byte-for-byte after
each pass and checked that both builds scanned 8 MiB and downloaded zero
blocks.

Median Palm seconds across the three unchanged passes.

| Measurement | Flat before | Flat after | Eight directories before | Eight directories after |
| --- | ---: | ---: | ---: | ---: |
| Total sync | 64.66 s | 37.52 s | 37.86 s | 30.26 s |
| File checking | 63.14 s | 35.78 s | 36.31 s | 28.66 s |
| ↳ Scan Palm files | 20.18 s | 20.47 s | 16.42 s | 16.27 s |
| ↳ Walk the peer index | 30.41 s | 5.59 s | 10.10 s | 4.50 s |
| ↳ Prepare peer files | 26.89 s | 2.05 s | 6.32 s | 0.55 s |
| Peer pass content reads | 59 | 0 | 58 | 0 |

Each baseline CSV includes the fresh sync used to seed the card as run 0.
[Flat baseline](flat-files-before-path-reuse.csv),
[flat optimized](flat-files-after-path-reuse.csv),
[eight-directory baseline](many-files-before-path-reuse.csv), and
[eight-directory optimized](many-files-after-path-reuse.csv).

## Local scan

The scan caches validated catalog buckets in up to 48 KiB of optional
memory. The first lookup in a bucket validates the complete rows on the
card. Later lookups compare the exact stored path in memory. Appending a
record invalidates its bucket, and an unavailable or full cache falls
back to the on-card lookup. The cache is released when the scan ends.

For files that fit in one Syncthing block, the block and whole-file
digests are the same SHA-256. The scan computes it once and stages the
block in the local index only when publishing a change. Larger files
stream their block hashes to the index.

The benchmark repeated the flat 512-file workload on the same 300 MIPS
Palm TX emulator, FAT16 card fixture, and stock Syncthing peer. It
restored a copy of the same session and populated card for each of
three unchanged runs per build. The baseline used the app source from
`c1ef5d5`, compiled with the same flags and linker layout as the new
build. All runs scanned 8 MiB, verified all 512 files byte-for-byte, and
downloaded zero blocks.

| Measurement | Before | After |
| --- | ---: | ---: |
| Total sync | 37.59 s | 32.01 s |
| File checking | 35.92 s | 30.40 s |
| ↳ Scan Palm files | 20.52 s | 15.19 s |
| ↳ Hash file contents | 5.18 s | 3.63 s |
| ↳ Stage block hashes | 1.12 s | 0.00 s |
| ↳ Compare with indexes and catalog | 11.78 s | 9.38 s |

Times are median Palm seconds. Scan substeps are included in the scan
total. The baseline CSV includes the fresh sync used to seed the card
as run 0. [Baseline CSV](flat-files-before-local-scan.csv) and
[optimized CSV](flat-files-after-local-scan.csv).

## Catalog reads

A separate timed pass attributed 4.85 seconds of the local scan to catalog
lookups, 3.79 seconds to local and peer index lookups, and 3.74 seconds to
hashing file contents. The catalog now reads up to four complete records per
VFS call using space within the existing 48 KiB scan cache. It computes
each record's SHA-256 in one ARM call and uses portable SHA-256 if the native
resource is unavailable. The instrumented catalog lookup time fell to
3.88 seconds.

The same 512 files in one directory were benchmarked on the same 300 MIPS
Palm TX emulator. Each build ran three unchanged passes from copies of the
same populated session and FAT16 card. The baseline was `42884d9`. Every
pass scanned 8 MiB, verified all 512 files byte-for-byte, and downloaded zero
blocks.

| Measurement | Before | After |
| --- | ---: | ---: |
| Total sync | 31.47 s | 31.29 s |
| File checking | 30.12 s | 29.63 s |
| ↳ Scan Palm files | 14.92 s | 14.41 s |
| ↳ Compare with indexes and catalog | 9.08 s | 8.44 s |

Times are medians. Local scan runs ranged from 14.90 to 15.09 seconds before
and from 14.33 to 15.06 seconds after. The baseline CSV contains the
fresh seed sync as run 0. [Baseline CSV](flat-files-before-catalog-batch.csv)
and [optimized CSV](flat-files-after-catalog-batch.csv).

## Index lookups

The Palm and peer indexes now seed the existing 24 KiB link cache as they
validate saved records. Each cache lookup probes up to four slots. A cache
miss reads the index on the card, and a matching hash still requires the
record checksum and exact path checks. The cache is optional. Early allocation
reserves space for compressed peer indexes and scan buffers, with a later
allocation attempt once the peer index has arrived.

The benchmark repeated the flat 512-file, 8 MiB workload on the 300 MIPS Palm
TX emulator against stock Syncthing. Both builds started each unchanged pass
from copies of the same populated FAT16 card and session. The baseline used
`647e835` with the same benchmark instrumentation, compiler flags, and
linker layout. All six unchanged passes verified every file byte-for-byte
and downloaded zero blocks.

| Measurement | Before | After |
| --- | ---: | ---: |
| Index lookups during the local scan | 3.50 s | 2.13 s |
| Local scan | 14.59 s | 11.78 s |
| Check Palm deletions | 4.33 s | 3.60 s |
| Replay the Palm index | 2.12 s | 1.45 s |
| Walk the peer index | 5.65 s | 4.33 s |
| Total unchanged sync | 31.38 s | 25.43 s |

Times are median Palm seconds across three runs per build. The
`scan_index_ticks` counter measures the two index lookups during each local
file comparison. The baseline CSV contains the fresh seed sync as run 0.
[Baseline CSV](flat-files-before-index-cache.csv) and
[optimized CSV](flat-files-after-index-cache.csv).

## File hashing

An instrumented baseline pass spent 3.42 seconds updating file digests,
2.55 seconds looking up catalog records, 1.97 seconds looking up indexes,
and 1.93 seconds reading file contents. Digest finalization was included in
the comparison stage in that profile.

The SHA-256 ARM resource now uses word loads for aligned input and byte
loads for other addresses. Files that fit in one read can compute and
finalize the digest in one ARM call. That call compresses complete blocks
directly from the read buffer. Larger files continue to hash streamed
reads, and the portable SHA-256 path handles a missing ARM resource.
The updated SHA-256 resource is built with `-O3` and occupies 12,276 bytes,
up from 6,864 bytes.

The comparison used the same 512 files in one directory, 300 MIPS Palm TX
emulator, FAT16 image, and stock Syncthing peer. Each build ran three
unchanged passes from copies of the same populated card and session. The
baseline used `feb31c5` with digest finalization included in the hash
counter for both builds. All runs verified every file byte-for-byte and
downloaded zero blocks.

| Measurement | Before | After |
| --- | ---: | ---: |
| File hashing during the local scan | 4.48 s | 3.66 s |
| Local scan | 11.89 s | 11.20 s |
| Full unchanged sync | 25.26 s | 24.72 s |

Times are median Palm seconds across three runs per build. Local scans
ranged from 11.38 to 12.35 seconds before and from 11.09 to 11.21 seconds
after. Total sync ranges overlapped. The baseline CSV contains the fresh
seed sync as run 0. [Baseline CSV](flat-files-before-file-hashing.csv)
and [optimized CSV](flat-files-after-file-hashing.csv).

## Catalog bucket reads

A separate instrumented pair measured catalog lookups during the local
scan. Opening the buckets accounted for about 90% of the baseline
catalog time and remained the largest cost. This pair did not show
a catalog speedup.

| Catalog profile, one pass per build | Before | After |
| --- | ---: | ---: |
| Open bucket files | 2.42 s | 2.38 s |
| Read bucket contents and query size when needed | 0.10 s | 0.14 s |
| Hash records for checksum validation | 0.05 s | 0.11 s |
| Entire catalog lookup | 2.66 s | 2.76 s |

Catalog lookups use the read's end-of-file result in place of a separate
size query. When the scan cache is available, a read can fill a buffer of
up to eight rows. Every complete row still passes checksum and path
validation before the bucket enters the cache. An incomplete append at
EOF is ignored. The 48 KiB cache reserves an additional 1,152 bytes for
the larger read buffer.

The baseline was `1c5bac9`. Both builds ran three unchanged passes on the
300 MIPS Palm TX emulator, with the same 512 files in one directory
(8 MiB) and copies of the same seeded FAT16 card and session. All six
passes verified every file byte-for-byte and transferred zero blocks.

| Median time | Before | After |
| --- | ---: | ---: |
| Local scan | 10.95 s | 10.65 s |
| Compare local files with indexes and catalog | 4.99 s | 4.86 s |
| Full unchanged sync | 24.26 s | 23.71 s |

Local scans ranged from 10.90 to 11.12 seconds before and from 10.56 to
11.05 seconds after. Full sync ranges also overlapped. The baseline CSV
contains the fresh seed sync as run 0.
[Baseline CSV](flat-files-before-catalog-streaming.csv) and
[optimized CSV](flat-files-after-catalog-streaming.csv).

## Reusing scans across the sync passes

The deletion pass reuses exact Palm index offsets for files found during
the directory scan. Entries outside that cache still get an existence
check before a deletion is recorded. The peer index pass can reuse the
scan's version comparison when the Palm index has the same end offset.
It still reopens the file and checks its size and attributes before using
the unchanged path.

The Palm skips replay when its validated local index contains only
private installation records. For an index with local changes, it can
reuse the scan's replay decisions while the peer index stays at the same
end offset. A peer update or a cache miss uses the ordinary replay checks.

New bindings use a compact catalog with up to 64 bucket files. Existing
bindings retain the legacy 256-bucket layout. Compact and legacy catalogs
use the same checksummed records and interrupted-append handling.

The combined comparison used the same 512 files in one folder, the 300 MIPS
Palm TX emulator, and a stock Syncthing peer. Each build ran three unchanged
passes from copies of the same FAT16 card and session, retaining the legacy
catalog layout. The baseline was `fcc4527`. Every run verified the 8 MiB
fixture byte-for-byte and transferred zero blocks.

| Median time with the existing card | Before | After |
| --- | ---: | ---: |
| Local scan | 11.03 s | 11.19 s |
| Detect Palm deletions | 3.59 s | 2.60 s |
| Replay the Palm index | 1.40 s | 0.00 s |
| Walk the peer index | 4.34 s | 3.95 s |
| Full unchanged sync | 24.85 s | 21.53 s |

The baseline CSV includes the fresh seed sync as run 0.
[Baseline CSV](flat-files-before-scan-passes.csv) and
[optimized CSV](flat-files-after-scan-passes.csv).

A separate instrumented pair split the peer pass into three parts.
Reading the next peer entry took 0.25 s before and 0.28 s after.
Looking up the Palm entry and comparing versions took 1.82 s before
and 0.03 s after. File rechecks and preparation took 1.69 s before and
2.01 s after. The pass also checks whether it needs to update its record
of the version installed on the Palm before acknowledging each file.

### Compact catalog layout

The same optimized PRC seeded and checked the flat 512-file workload
on both catalog layouts. The two FAT16 images started from the same
paired setup, with the compact format selected before populating the
card. The fixture spans 221 legacy buckets and all 64 compact buckets.
These timings compare one unchanged pass on the legacy layout with the
median of three unchanged passes on the compact layout. All four runs
verified every file byte-for-byte with zero transfers.

| Time by layout | Legacy | Compact |
| --- | ---: | ---: |
| Local scan | 11.02 s | 9.13 s |
| Compare local files with indexes and catalog | 5.24 s | 3.25 s |
| Full unchanged sync | 21.40 s | 18.95 s |

Each compact bucket can hold more records, which increases the work of
an uncached lookup. The storage probe checked interrupted-write recovery
with both formats. An in-place Tungsten E2 emulator upgrade from
`fcc4527` preserved the existing SD files and Palm Device ID and passed
two-way upload, rename, and conflict checks.
[Legacy layout CSV](flat-files-legacy-catalog-layout.csv) and
[compact layout CSV](flat-files-compact-catalog-layout.csv).

### Sharing the first 128 KiB of a local scan

The first block and the whole file start with the same SHA-256 state.
The scanner now hashes those bytes once, finalizes a copy for the first
block, and continues the original state for the file. This saves 4 MiB of
hashing across 32 two-block files and 1 MiB across eight 1 MiB files.
Both workloads still read and verify all 8 MiB from the card.

Each cell shows median Palm time from three fresh and unchanged sync pairs.
The baseline was `30f1af6`. Both builds used the same Palm TX session at
300 MIPS, FAT16 card image, Syncthing 2.1.7 on loopback with metadata
compression, and the emulator-only PalmTLS 0.1.12 build. The runner verified
all file bytes after every pass. Unchanged passes downloaded zero blocks.

| Workload | Fresh sync | Unchanged sync | Local scan | Scan hashing |
| --- | ---: | ---: | ---: | ---: |
| 32 × 256 KiB [before](two-block-before-first-block.csv) | 16.77 s | 10.30 s | 8.22 s | 6.07 s |
| 32 × 256 KiB [after](two-block-after-first-block.csv) | 16.81 s | 9.56 s | 7.44 s | 5.23 s |
| 8 × 1 MiB [before](large-files-before-first-block.csv) | 16.40 s | 10.41 s | 8.13 s | 5.99 s |
| 8 × 1 MiB [after](large-files-after-first-block.csv) | 16.25 s | 10.37 s | 8.04 s | 5.93 s |

The unchanged two-block workload finished 7.2% faster. The spread of
individual runs was larger than the median differences for fresh downloads
and for the eight-file workload. These measurements cover the full set of
changes in this build and apply to the emulator.
