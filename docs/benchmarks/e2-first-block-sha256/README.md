# First-block digest reuse on Tungsten E2

Median Palm OS seconds from three fresh and unchanged pairs per build. Both
builds used PalmTLS `1874267`, CloudpilotEmu at 300 MIPS, a 64 MiB FAT card,
and stock Syncthing v2.1.7 on loopback. The baseline was `f5abbf4`. Each fresh
run downloaded 17 files (2,162,688 bytes in 32 blocks) to a fresh paired card.
The benchmark checked all file contents. Unchanged runs downloaded zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 5.56 s | 5.37 s |
| Fresh file processing | 4.39 s | 4.26 s |
| Download hashing | 1.65 s | 1.53 s |
| Download TLS reads | 1.07 s | 1.11 s |
| Download SD writes | 0.78 s | 0.79 s |
| Unchanged sync | 3.53 s | 3.51 s |

Hashing remained the largest measured cost. The first block's bytes are
also the file's initial bytes. The receiver now finalizes a copy of the
running file digest to verify that block, then continues the file digest
while verifying later blocks independently. This also avoids duplicate
streaming updates for each single-block file.

The median fresh run took 3.4% less time and the hashing counter fell 7.3%.
The three fresh runs ranged from 5.33 to 5.62 s before and 5.26 to 5.50 s
after. The elapsed ranges overlap. These measurements use the emulator's
100 Hz Palm clock and the fixture's mix of small files and one large file.
