# ARM SHA-256 schedule on Tungsten E2

Median Palm OS seconds from five fresh and unchanged pairs per build. Both
builds used PalmTLS `31557ef`, CloudpilotEmu at 300 MIPS, a 64 MiB FAT card,
and stock Syncthing v2.1.7 on loopback. The baseline was `6b16c39`. The runner
verified all 17 files (2,162,688 bytes in 32 blocks) on each fresh card.
Unchanged runs downloaded zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 4.47 s | 4.41 s |
| Fresh file processing | 3.40 s | 3.30 s |
| Download hashing | 1.13 s | 1.02 s |
| Download TLS reads | 0.77 s | 0.81 s |
| Download SD writes | 0.58 s | 0.56 s |
| Unchanged sync | 3.39 s | 3.44 s |
| Hashing during unchanged sync | 0.94 s | 0.83 s |

Download hashing remained the largest measured cost. The paired SHA-256
schedule now adds each round constant after expansion has finished using
that word, avoiding a separate pass over the first 48 words. Compiling the
ARM resource with `-O2` also reduced instruction counts in the single-digest
path. On a 2 KiB instruction-count sample, the combined changes saved 8%
of ARM instructions for one digest and 6% for two. The packaged resource
went from 6,188 to 6,112 bytes.

Measured download hashing time fell 9.7%. Fresh sync took 1.3% less time at
the median, with overlapping ranges of 4.24–4.64 s before and 4.29–4.64 s
after. The results show a faster hash routine and little change in overall
elapsed time on this emulator fixture.
