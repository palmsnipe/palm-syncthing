# PalmTLS 0.1.16 on PalmSyncthing

On the E2, the median time for the desktop to restore a 6 MiB file
from the Palm fell **7.5%** with the new library. On the TX, the
difference in median TLS setup time was one clock tick. The sync
measurements give little evidence of a change in connection time.

| Measurement | 0.1.15 | 0.1.16 |
| --- | ---: | ---: |
| E2 upload, median of three | 8.156 s | 7.543 s |
| E2 throughput | 753.33 KiB/s | 814.54 KiB/s |
| TX fresh sync, one pass | 4.86 s | 4.91 s |
| TX unchanged sync, median of seven | 2.69 s | 2.64 s |
| TX TLS setup on unchanged syncs, median of seven | 480 ms | 470 ms |

## What changed

Both tests used the published ARM TLS13 PRCs from
[0.1.15](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.15)
and [0.1.16](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.16).
The public header and raw pen helper were identical at the two tags.
The updated runtime is a separate installation. Rebuilding PalmSyncthing
alone leaves the installed TLS library unchanged.

## Palm TX

The [raw sync results](tx-sync.csv) include one fresh pass and seven
unchanged passes per library. Each pass opened a connection to Syncthing
2.1.7 on loopback. The standard fixture contained a 2 MiB file and
sixteen 4 KiB files. Each unchanged pass scanned all 2,162,688 bytes,
downloaded no blocks and uploaded nothing. The runner checked every file
on the exported FAT image after every pass.

The benchmark app, paired session, card image, desktop files, emulator
and Syncthing executable had matching SHA-256 hashes across trials.
Use the [sync benchmark](../../../README.md#sync-benchmark) with
`--device tx --compression metadata --send-receive --runs 1 --require-journal-dir`
and point `--library` at each release in turn. A temporary driver called
`collect_stylus` from [emulator_test.py](../../../tools/emulator_test.py)
after launching the app and before timing the fresh sync. It called
`benchmark.measure` seven times for the unchanged phase on the same
card, saving each row and passing it as the previous result to the next
call. The `tls_ticks` interval starts after TCP connects and ends when
the app begins the Syncthing protocol. One Palm tick was 10 ms.

## Tungsten E2

The [raw uploads](e2-serving.csv) used the ordinary production app.
Follow the [E2 serving test](../e2-serving) with `--serve-runs 3` and
each release library. Each transfer restored 6,291,713 bytes in 49
blocks over the existing connection. The desktop compared the
restored file with its original. The runner polls every 200 ms.

Both emulators ran at 300 MIPS. Each tested the newer library first.
The TX and E2 runs overlapped, and host load varied. These are local
emulator observations. The fresh pass has only one sample per version.

| Tested PRC | SHA-256 prefix |
| --- | --- |
| PalmSyncthing benchmark | `eef469d5bd00` |
| PalmSyncthing production | `29bb7293c5d9` |
| PalmTLSArm-TLS13 0.1.15 | `a6ff2552fec5` |
| PalmTLSArm-TLS13 0.1.16 | `cb8a6f70088c` |

## Upgrade check

A separate E2 test started with the published PalmSyncthing 0.6.0
and PalmTLS 0.1.15. After syncing two folders, the test returned to the
launcher and installed PalmTLS 0.1.16 and the new production app on the
same disposable session. The device ID stayed the same, both folders
synced again without another stylus drawing, and all file bytes matched.
