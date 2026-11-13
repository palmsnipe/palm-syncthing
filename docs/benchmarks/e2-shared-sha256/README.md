# Shared SHA-256 schedule on Tungsten E2

Median Palm OS seconds from three fresh and unchanged pairs per build. Both
builds used PalmTLS `1874267`, CloudpilotEmu at 300 MIPS, a 64 MiB FAT card,
and stock Syncthing v2.1.7 on loopback. Each fresh run downloaded 17 files
(2,162,688 bytes in 32 blocks) to a fresh paired card. The benchmark checked
all file contents. Unchanged runs downloaded zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 6.04 s | 5.45 s |
| Fresh file processing | 4.82 s | 4.35 s |
| Fresh SHA-256 updates for both digests | 1.98 s | 1.70 s |
| Download TLS reads | 1.15 s | 1.05 s |
| Download SD writes | 0.77 s | 0.76 s |
| TLS handshake | 0.48 s | 0.49 s |
| Unchanged sync | 3.59 s | 3.43 s |

Download hashing was the largest measured cost after the PalmTLS
optimization. With aligned SHA-256 input boundaries, the ARM code now
expands each 64-byte input block once and applies the resulting schedule to
the independent BEP block and whole-file digest states. Unaligned boundaries
use separate updates. The ARM code resource grew from 4,832 to 6,052 bytes.

The baseline hashing figure sums the separate update counters for each run.
The optimized build measures both updates together. The per-call counters
use the 100 Hz Palm clock. Fresh sync took 9.8% less time in this comparison,
with some of the total difference occurring outside file processing.
