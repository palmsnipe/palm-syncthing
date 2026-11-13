# Event waits on Tungsten E2

Median Palm OS seconds from three fresh/unchanged pairs per build. Both builds
used CloudpilotEmu at 300 MIPS, the same 64 MiB FAT card image, and stock
Syncthing v2.1.7 on loopback. The runner verified all 17 files (2,162,688 bytes)
after each sync. Fresh runs downloaded 32 blocks; unchanged runs downloaded zero.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 9.72 s | 8.98 s |
| Fresh file processing | 6.74 s | 6.04 s |
| Fresh event wait when sync could advance | 6.41 s | 0.07 s |
| Fresh event wait after a TLS stall | 0.00 s | 0.00 s |
| Unchanged sync | 6.23 s | 6.05 s |

The baseline scheduled a one-tick event wait between most file steps, even
while the TLS library could supply data or local work could proceed. The
updated loop polls for UI events without sleeping during that work, and
restores the one-tick backoff after a TLS call makes no progress.

The stock loopback peer did not cause TLS stalls. A separate test peer held
back a block for three seconds; the Palm backed off, resumed, and installed
the correct bytes. In a separate run, Stop during a stalled transfer left
no published file or staging file on the card.

Fresh elapsed time fell by 0.74 s (7.6%). The Palm clock counts at 100 Hz.
Many short operations that shared a tick with an event wait counted as zero
in the original per-call timings; removing the waits changes where the ticks
are counted. Compare total elapsed time to measure the speedup. These figures
are from the emulator and do not predict physical Palm performance.
