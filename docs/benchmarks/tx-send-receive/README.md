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
