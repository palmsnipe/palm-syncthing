# TLS reads on Tungsten E2

Median Palm OS seconds from three fresh and unchanged pairs per build.
The same instrumented PalmSyncthing PRC based on `5d077d6` used stock
Syncthing v2.1.7 on loopback, CloudpilotEmu at 300 MIPS, and a 64 MiB FAT
card. The PalmTLS baseline was `1874267`. Every fresh run installed 17
files (2,162,688 bytes in 32 blocks). The runner verified all file contents.
Unchanged runs downloaded zero blocks.

| Measurement | [Before](before.csv) | [Read-ahead](read-ahead.csv) | [Read-ahead and native copy](after.csv) |
| --- | ---: | ---: | ---: |
| Fresh sync | 5.48 s | 5.42 s | 5.30 s |
| Download TLS reads | 1.29 s | 1.23 s | 1.04 s |
| Other work in PalmTLS after handshake | 0.63 s | 0.37 s | 0.28 s |
| Socket calls after handshake | 1,426 | 1,265 | 1,264 |
| Record crypto after handshake | 0.38 s | 0.47 s | 0.44 s |
| Unchanged sync | 3.46 s | 3.20 s | 3.54 s |

The largest exclusive PalmTLS bucket was the work outside the socket and
record crypto callbacks, which includes buffering and copying plaintext.
PalmTLS enables wolfSSL read-ahead after pinned authentication, reusing the
record buffer and coalescing headers with payload when both are available.
The existing 2 KiB NetLib call limit remains in place. The ARM-enabled
engine uses Palm OS `MemMove` to copy plaintext, including when it begins
at an odd address.

Measured download TLS read time fell 19.4%. Fresh sync took 3.3% less time
at the median, with overlapping run times. The after-handshake PalmTLS
counters include index exchange and outgoing records. Per-call timings use
the emulator's 100 Hz Palm clock.
