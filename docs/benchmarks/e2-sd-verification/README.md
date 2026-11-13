# SD verification on Tungsten E2

Median Palm OS elapsed seconds from three fresh/unchanged pairs per build.
All runs used the same CloudpilotEmu E2 session at 300 MIPS, a 64 MiB FAT card,
and stock Syncthing v2.1.7 on loopback. The fixture contained 17 files totaling
2,162,688 bytes. Each fresh run started from the same empty paired card. Each
unchanged run followed its fresh run and downloaded zero blocks. The runner
checked every destination file against its source.

| Build | Fresh sync | Unchanged sync | Unchanged file processing | Event waits | SD reads | SHA-256 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| [Original, instrumented](before.csv) | 43.35 s | 24.25 s | 21.40 s | 21.12 s | — | — |
| [Poll without waiting during verification](no-wait.csv) | 43.33 s | 21.67 s | 18.86 s | 0.12 s | 0.24 s | 18.22 s |
| [Poll without waiting and use native ARM SHA-256](native.csv) | 43.44 s | 5.96 s | 3.06 s | 0.19 s | 0.65 s | 1.62 s |

The original event loop scheduled a one-tick wait between 1 KiB verification
slices. Work performed between waits could fit within the same 10 ms clock
tick, so the original read and hash counters undercounted fast calls. After
removing the waits, SHA-256 dominated file processing. The native implementation
made the unchanged sync 75% shorter while preserving a full content hash and
the same 2,112 reads.

The read and hash figures sum individually timed calls at 100 ticks per second.
They are approximate, especially for short reads, and shifts in measured read
time do not demonstrate a change in SD throughput. These emulator timings do
not predict physical Palm performance.
