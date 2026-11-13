# PalmSyncthing

PalmSyncthing is a foreground Syncthing client for Palm OS 5. It downloads one shared folder
from a configured IPv4 peer to a FAT SD card. It keeps files removed on the desktop and
reports a conflict when a destination already exists or a previously installed copy has
changed on the Palm.

## Screenshots

| Sync in progress | Devices | Sync settings |
| --- | --- | --- |
| ![Sync progress bar and current file transfer](docs/screenshots/syncing.png) | ![Paired desktop and its connected icon](docs/screenshots/devices.png) | ![Peer, folder, SD card, and Palm Device ID settings](docs/screenshots/settings.png) |

Captured on a Tungsten E2 in CloudpilotEmu using the emulator test build.

## Build

Use the [Palm OS toolchain](https://github.com/palmsnipe/palm-toolchain) and the
[PalmTLS](https://github.com/palmsnipe/palm-tls) revision recorded in `palm-tls.rev`.
By default both checkouts are expected beside this project. The pinned revision is
available in the local PalmTLS repository.

```sh
make test PALM_TOOLCHAIN_ROOT=../palm-toolchain PALM_TLS_ROOT=../palm-tls
```

The installable app is `build/PalmSyncthing.prc`. Install the ARM PalmTLS PRC with TLS 1.3
and pinned-client support as a separate library.

PalmTLS requires a qualified cryptographic random provider to generate a device identity
and open a pinned TLS session. The Tungsten E2's built-in provider has not been qualified.
Production builds display a setup error on devices without a qualified provider.

## Setup

1. On the Palm, open **Options → Settings** from the menu bar and tap **My Device ID**.
   Add that ID as a device in the desktop Syncthing app. In
   the device's advanced settings, set **Compression** to **Never**.
2. Share a regular, unencrypted folder with that device. Use its **Folder ID**.
3. On the Palm, enter the desktop's IPv4 address (optionally followed by `:port`,
   default `22000`), the folder ID, and the desktop's Device ID.
4. Choose the card, tap **Done**, then tap **Sync Now** on the main screen.
   The card uses the `/PalmSyncthing` directory.
   The directory is bound to the pairing. Use a different card or move the old directory
   out of the way before pairing it with a different peer or folder.

The **Devices** tab shows the paired peer's name, address, and Device ID. The
connection icon shows a check when connected, dots while connecting, and a cross when offline.
This release supports one paired peer. On the **Sync** tab,
the progress bar tracks the share's entries and the screen shows the current file and its
transfer progress. The Palm reports completion because it does not advertise its local
files to the peer. A remote rename
downloads the new path and leaves the old path on the card. The client skips symlinks,
names incompatible with its FAT path rules, and files at or above 2 GiB.

## Emulator

Use a disposable Tungsten E2 session with CloudpilotEmu's `cp-uarm --device e2 --net-native`
and a disposable FAT SD image. Use a separate Syncthing v2.1.7 configuration and share for
test data. For interoperability tests on unqualified emulator hardware, build the explicitly
test-only library and app. These builds use test identities that must stay in the test session.

```sh
make -C ../palm-tls bootstrap
make -C ../palm-tls/library TLS_PROFILE=tls13 PALM_TLS_TEST_RANDOM=1 test-prc
make EMULATOR_TEST=1 test
```

Install `../palm-tls/library/build/insecure-test-random/palm/PalmTLSArm-TLS13.prc` and
`build/emulator/PalmSyncthing.prc` in that session. Build and install the ordinary PRCs to
exercise the production provider check.

For the VFS recovery probe, run `make storage-probe` and install
`build/storage-probe/StorageProbe.prc` on a session with a **blank disposable FAT card**.
Launch StorageProbe and check for `Storage result: 0`. The probe injects failures between
renames and before backup removal.

## Sync benchmark

The benchmark measures a fresh sync of one 2 MiB file and sixteen 4 KiB files,
then repeats with the same card to measure an unchanged sync. It runs against a
temporary stock Syncthing instance on loopback and checks every resulting file
against the source after each run.

On macOS with Python 3.11 or later, prepare a disposable E2 session using the
emulator setup above. Pair it with a dedicated test Syncthing identity and an
empty FAT card. Set the Palm address to `127.0.0.1:22000` or the port passed
to the runner, and use the same folder ID in both places. Save the session and
the paired card image separately **before the first sync**, then stop the
test Syncthing instance so the runner can use its port. The runner creates
its own share and uses copies of the session, card, and test desktop keys.

```sh
make EMULATOR_TEST=1 BENCHMARK=1 test
python3 tools/benchmark.py \
  --emulator /path/to/cp-uarm --syncthing /path/to/syncthing \
  --session /path/to/paired-e2.img --card /path/to/empty-paired-card.img \
  --desktop-identity /path/to/test-syncthing-config \
  --palm-id YOUR_TEST_PALM_DEVICE_ID --folder YOUR_TEST_FOLDER_ID \
  --prc build/benchmark/PalmSyncthing.prc \
  --library ../palm-tls/library/build/insecure-test-random/palm/PalmTLSArm-TLS13.prc \
  --output build/benchmark-baseline
```

The runner defaults to three fresh/unchanged pairs at 300 MIPS. It writes raw
Palm tick counts and host wall time to `results.csv`, with hashes of the inputs
and emulator settings in `metadata.json`. Palm timings cover connection setup,
TLS, index reception, and file processing through BEP Close. Use the same
session, card, emulator speed, and desktop peer when comparing builds. Emulator
wall time is a comparison baseline and does not predict physical Palm speeds.

For existing-file verification, the CSV records SD reads and time spent
reading, hashing, and waiting for events. For downloads, it also separates TLS
reads, SD writes, time for both download digests, event waits, and publishing.
After the index arrives, the CSV distinguishes event waits after a TLS stall
from waits when sync can still make progress. The `hs_*` columns record
PalmTLS's exclusive handshake timings. The `post_tls_*` columns include
socket and record activity after the handshake. Calls shorter than one Palm system
tick can register as zero. See the E2 profiles for
[unchanged syncs](docs/benchmarks/e2-sd-verification),
[fresh downloads](docs/benchmarks/e2-fresh-sync), and
[event waits](docs/benchmarks/e2-event-waits), plus the follow-up
[ARM SHA-256 profile](docs/benchmarks/e2-sha256-rounds) and
[TLS handshake profile](docs/benchmarks/e2-tls-handshake). The
[shared SHA-256 profile](docs/benchmarks/e2-shared-sha256) and
[first-block digest profile](docs/benchmarks/e2-first-block-sha256) measure
download hashing with the optimized PalmTLS build. The
[fragmented SHA-256 profile](docs/benchmarks/e2-native-sha256-fragments)
measures moving the remaining fragment-boundary compression to ARM. See the
[TLS read profile](docs/benchmarks/e2-tls-reads) and
[record buffer profile](docs/benchmarks/e2-record-buffer) for the receive path.
The [ARM SHA-256 schedule profile](docs/benchmarks/e2-arm-sha256-schedule)
measures the remaining hashing cost with the record buffer enabled.
