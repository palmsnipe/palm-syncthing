# SD file verification on Palm TX

Median Palm OS seconds from three fresh/unchanged pairs per build. Both builds
used the same CloudpilotEmu TX session at 300 MIPS, a 64 MiB FAT16 card, the
PalmTLS 0.1.4 benchmark PRC with emulator-only randomness, and stock Syncthing
v2.1.7 on loopback with Metadata Only compression. The baseline was
`4f13248`. Each fresh run
downloaded 17 files (2,162,688 bytes in 32 blocks); each unchanged run verified
the same files and requested no blocks. The runner compared every SD file
with its source after every run.

| Measurement | [Before](before.csv) | [After](after.csv) |
| --- | ---: | ---: |
| Unchanged file processing | 19.48 s | 2.36 s |
| SHA-256 during unchanged sync | 18.15 s | 1.30 s |
| SD reads during unchanged sync | 2,112 | 144 |
| Entire unchanged sync | 20.64 s | 3.57 s |
| Entire fresh sync | 37.96 s | 6.82 s |

The old hash loader searched the latest resource database for `armc/1`,
which PalmTLS also uses. Give the app's hash code a distinct resource type
and search across the open databases. Most of the time saved came from
restoring the app's native ARM hash path. SD verification and local scans
also reuse the optional 16 KiB download buffer, with a 4 KiB fallback.
The app still hashes every byte. The TX storage probe verified that a
same-length local edit still prevents replacement.

These timings measure local emulator networking and the receive-only fixture.
They do not predict timings on a physical TX over Bluetooth LAP or measure
a full send-and-receive folder scan.
