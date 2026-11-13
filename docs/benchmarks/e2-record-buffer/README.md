# Record-sized download buffer on Tungsten E2

Median Palm OS seconds from five fresh and unchanged pairs per build. Both
builds used PalmTLS `31557ef`, CloudpilotEmu at 300 MIPS, a 64 MiB FAT card,
and stock Syncthing v2.1.7 on loopback. The baseline was `a0328b2`. Each fresh
run installed 17 files (2,162,688 bytes in 32 blocks) to a fresh paired card.
The runner verified all file contents. Unchanged runs downloaded zero blocks.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 5.39 s | 4.57 s |
| Fresh file processing | 4.25 s | 3.42 s |
| Download hashing | 1.11 s | 1.08 s |
| Download TLS reads | 1.02 s | 0.76 s |
| Download SD writes | 1.10 s | 0.61 s |
| Download TLS read calls | 560 | 161 |
| NetLib calls after handshake | 1,264 | 1,262 |
| Unchanged sync | 3.61 s | 3.43 s |

Hashing and SD writes were nearly tied in the baseline. A 4 KiB application
buffer split larger TLS records into several operations, each with its own
read, parser pass, SD write, and hash update. Downloads now use a 16 KiB
buffer when the heap can spare it. The buffer is allocated at the first
file response, with a 64 KiB heap reserve, and freed when the job ends.
The app uses its existing 4 KiB buffer when memory is tight.

Fresh sync took 15.2% less time. Fresh runs ranged from 5.18 to 5.46 s before
and 4.46 to 4.60 s after. The read counts are application calls into PalmTLS.
NetLib still uses the library's own smaller transport chunks. Individual
phase counters use the emulator's 100 Hz clock.
