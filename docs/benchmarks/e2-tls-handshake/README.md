# Pinned TLS 1.3 handshake on Tungsten E2

Median Palm OS seconds from three fresh and unchanged pairs per library.
CloudpilotEmu ran at 300 MIPS with a 64 MiB FAT card. Stock Syncthing v2.1.7
served the same 17 files (2,162,688 bytes) on loopback. Both runs used the same
instrumented PalmSyncthing PRC, based on `bcc4c91`. The baseline PalmTLS
revision was `05c4d12`. Both PalmTLS builds used the emulator test random
provider. The benchmark verified every installed file after every run.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Fresh sync | 7.50 s | 5.77 s |
| Fresh TLS handshake | 2.32 s | 0.47 s |
| Signature work in PalmTLS | 1.30 s | 0.14 s |
| Certificate processing | 0.12 s | 0.03 s |
| Other profiled handshake work | 0.73 s | 0.12 s |
| Fresh file processing | 4.65 s | 4.64 s |
| Unchanged sync | 5.42 s | 3.42 s |

The signature phase was the largest part of the original handshake.
PalmTLS now runs the Ed25519 field multiplication and squaring used by
wolfSSL in the ARMlet, with the original 68K implementation as a fallback.
The field operations also serve Ed25519 key and certificate handling, so
the speedup spans several profile categories. The session still uses
the pinned peer certificate and fresh mutual authentication.

Fresh sync took 23% less time and the handshake took 80% less time. All
fresh runs downloaded 32 blocks. Unchanged runs downloaded zero blocks.
The exclusive phase timers use the Palm clock at 100 Hz. These timings
apply to the emulator fixture.
