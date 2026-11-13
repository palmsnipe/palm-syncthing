# ARM SHA-256 rounds on Tungsten E2

Median Palm OS seconds from three fresh/unchanged pairs per build. The
baseline was `192d94e`, with the event-loop optimization enabled. Both builds
used the same CloudpilotEmu E2 session at 300 MIPS, a 64 MiB FAT card, PalmTLS,
and stock Syncthing v2.1.7 on loopback. The runner verified all 17 files after
each sync. Fresh runs downloaded 2,162,688 bytes in 32 blocks; unchanged runs
downloaded zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 9.04 s | 7.68 s |
| Fresh file processing | 6.02 s | 4.74 s |
| Fresh SHA-256 updates, both digests | 2.93 s | 1.87 s |
| TLS handshake phase | 2.32 s | 2.32 s |
| TLS reads during block requests | 1.12 s | 1.13 s |
| SD writes | 0.98 s | 0.81 s |
| Unchanged sync | 5.92 s | 5.31 s |

The two SHA-256 updates together were the largest fresh-sync cost after the
event-loop change. The ARM routine now groups eight rounds at a time and
rotates the working variables by changing their roles, reducing register
shuffling and stack traffic. The rolling message schedule uses fixed
offsets in the expanded rounds. The portable 68K path, both digests, and the
on-card format stay the same. The ARM resource grew from 1,056 to 4,832 bytes
and has no runtime relocations.

Fresh sync took 15% less time; the combined hashing counter fell 36%. That
counter is the median of each run's combined block and whole-file update
times. The individual call timers use the Palm's 100 Hz clock; small shifts
in SD or TLS timing do not establish a change in those components. These are
emulator timings. The TLS handshake is now the largest measured phase.
