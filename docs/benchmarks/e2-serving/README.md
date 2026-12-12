# Serving blocks from a Tungsten E2

Stock Syncthing restored a file just over 6 MiB from the Palm in a median
**8.28 s** with the optimized build, down from **23.01 s** in one run
with 0.6.0. The Palm served all 49 blocks on the existing TLS connection.

| Production build | Host time | Throughput |
| --- | ---: | ---: |
| [0.6.0 at `6e16219`](before.csv) | 23.008 s | 267.05 KiB/s |
| [Optimized, median of three restores](after.csv) | 8.277 s | 742.37 KiB/s |

The optimized transfers took 8.255, 8.284 and 8.277 seconds on one connection.
This comparison covers several changes, including
reuse of the open folder index between requests. The Palm still checks
each requested block against its SHA-256 before sending it. The results
do not isolate the effects of individual changes or predict physical
handheld speeds.

## What the test measures

The runner creates two shares. The second has 66 files, including 64
extra small files to make index lookups more expensive. After the Palm
finishes its initial sync, the runner switches the desktop folder to
receive-only, removes the desktop copy of `nested/data.bin` and asks
Syncthing to scan the change. The timer starts when the runner requests
a revert and stops when the restored file matches all 6,291,713 expected
bytes. The runner polls every 200 ms. It checks the desktop log for 49
downloaded blocks and zero local blocks, verifies the same connection
remained open and compares both SD folders with the originals.

## Reproduction

Follow the [emulator setup](../../../README.md#emulator) with a disposable,
initialized E2 session. Use the ordinary PalmSyncthing build from
`make test` and the release PalmTLSArm-TLS13 0.1.15. Run the current
test script once for each PRC, choosing a new output directory each time.

```sh
python3 tools/emulator_test.py \
  --emulator /path/to/cp-uarm --syncthing /path/to/syncthing \
  --session /path/to/clean-e2.img --device e2 \
  --prc build/PalmSyncthing.prc --library /path/to/PalmTLSArm-TLS13.prc \
  --stylus --reuse-stylus-seed --compression metadata \
  --presence --serve-test --serve-index-files 64 --timeout 240 \
  --output build/e2-serving
```

The test used CloudpilotEmu at 300 MIPS and Syncthing 2.1.7 on loopback.
The SHA-256 prefixes of the tested PRCs were `3273f890fdf4` for 0.6.0
and `6f2f8531e3bd` for the optimized build. The runner writes
`serve-results.csv`. Add `--serve-runs 3` to repeat the restore three
times on the same connection.
