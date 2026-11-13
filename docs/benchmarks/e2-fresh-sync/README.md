# Fresh sync on Tungsten E2

Median Palm OS seconds from three fresh/unchanged pairs per build. Both builds
used the same CloudpilotEmu E2 session at 300 MIPS, a 64 MiB FAT card, PalmTLS,
and stock Syncthing v2.1.7 on loopback. Each fresh run started with an empty
paired card and downloaded 17 files (2,162,688 bytes, 32 blocks). The runner
verified each file against its source after every run. Unchanged runs downloaded
zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 43.28 s | 9.60 s |
| Fresh file processing | 40.39 s | 6.69 s |
| Whole-file SHA-256 updates | 16.02 s | Below timer resolution |
| Block SHA-256 updates | 18.90 s | Below timer resolution |
| TLS reads during block requests | 0.28 s | Below timer resolution |
| SD writes | 0.60 s | Below timer resolution |
| Event waits during downloads | 3.56 s | 6.23 s |
| Publishing files | 0.14 s | 0.17 s |
| Unchanged sync | 5.94 s | 5.99 s |

SHA-256 accounted for 34.92 s of fresh file processing before the change.
The updated build uses the existing ARM SHA-256 routine for both digests,
including when a TLS fragment starts in the middle of a SHA-256 block. It
still checks every advertised block before publishing and records the full
installed file's digest for later verification. Fresh sync took 78% less time.

The component counters sum individually timed calls at 100 ticks per second.
Short calls can register as zero, especially when they run between event waits.
The larger share of measured event wait time points to the next area to profile;
the scheduler was unchanged in this comparison. These are emulator timings,
not physical Palm transfer rates.
