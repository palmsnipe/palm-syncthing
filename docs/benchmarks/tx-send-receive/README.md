# Send & Receive file checks on Palm TX

The benchmark runs a manual sync against stock Syncthing v2.1.7, downloads
the share to an empty 64 MiB FAT16 card, then syncs again without changes.
Both sides use Send & Receive, with Metadata Only compression on the
desktop. CloudpilotEmu runs the TX at 300 MIPS over host loopback. The
benchmark uses the PalmTLS 0.1.4 PRC with emulator-only randomness used
in the previous benchmark and profiles the PalmSyncthing code from
`bd356a7`.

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

The first pass through an unchanged Send & Receive folder scans the SD
card, computes two digests per file, and compares the result with the
Palm index, peer index, and installation catalog. The app then checks
for deletions, walks the local index for changes to offer, and walks
the peer index. That last pass checks the exact FAT names and hashes
existing copies again before accepting or replacing them.

For folders with many small files, start by reducing metadata work. In
particular, profile the manifest bucket chains and catalog reads within
the comparison step. An index or cache for the current pass could reduce
repeated SD seeks without relying on FAT timestamps. Avoiding a second
full content read is a separate opportunity, particularly for large files;
a replacement still needs to verify the exact file it will overwrite.

The benchmark build suppresses outgoing file announcements and block
serving. It measures local checks in a manual full pass, not uploading,
a scheduled scan on a retained connection, or Bluetooth LAP throughput.
Scheduled scans can skip the already applied part of the peer index.
Times come from a 100 Hz Palm clock; individual short operations can
round down to zero. Substeps are included in their parent rows.
