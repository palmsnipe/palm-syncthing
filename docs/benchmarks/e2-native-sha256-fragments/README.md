# SHA-256 across TLS fragments on Tungsten E2

Median Palm OS seconds from three fresh and unchanged pairs per build. Both
builds used PalmTLS `1874267`, CloudpilotEmu at 300 MIPS, a 64 MiB FAT card,
and stock Syncthing v2.1.7 on loopback. The baseline was `f229b9e`. Each fresh
run installed 17 files (2,162,688 bytes in 32 blocks) to a fresh paired card.
The runner checked all file contents. Unchanged runs downloaded zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 5.46 s | 5.45 s |
| Fresh file processing | 4.33 s | 4.24 s |
| Download hashing | 1.66 s | 1.08 s |
| Download TLS reads | 1.01 s | 1.24 s |
| Download SD writes | 0.73 s | 0.95 s |
| Index exchange | 0.66 s | 0.73 s |
| Unchanged sync | 3.55 s | 3.49 s |

Download hashing was the largest measured cost before the change. When an
incoming fragment filled a partially buffered SHA-256 block, the 68K code
compressed that block before handing the remaining full blocks to ARM. The
ARM call now handles the completed buffered block too. If both digest
contexts have the same buffered bytes, ARM shares the message schedule for
that block. Each context still has its own chaining state.

Measured hashing time fell 35%. Overall fresh sync remained effectively
flat. The TLS read and SD write counters rose in this sample, and the totals
do not establish an end-to-end speedup. The phase counters sum calls timed
with a 100 Hz Palm clock, so short calls are sensitive to tick boundaries.
