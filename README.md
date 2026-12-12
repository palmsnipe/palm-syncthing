# PalmSyncthing

PalmSyncthing is an independent, foreground Syncthing client for Palm OS 5. It syncs shared folders
from paired IPv4 peers to FAT SD cards. Folders default to receive-only and keep copies
of files removed on the desktop. Enable **Send & Receive** on individual folders to
publish Palm changes.

[Download the latest PalmSyncthing release](https://github.com/palmsnipe/palm-syncthing/releases/latest)

## Screenshots

| Automatic sync | Sync result | Connected devices |
| --- | --- | --- |
| ![The Sync tab shows the current file and a progress bar during an automatic download](docs/screenshots/syncing.png) | ![The Sync tab shows the results after the download finishes](docs/screenshots/complete.png) | ![The Devices tab shows a connected Syncthing peer with Stay connected while open enabled](docs/screenshots/devices.png) |

| Configured folders | Folder setup | Peer settings |
| --- | --- | --- |
| ![Two SD card folders with their latest sync status](docs/screenshots/folders.png) | ![Folder source, sync mode, SD destination, and versioning setting](docs/screenshots/folder-destination.png) | ![Peer address, LAN discovery, and Device ID settings](docs/screenshots/settings.png) |

The app screens show a Palm TX connected to stock Syncthing 2.1.7 in CloudpilotEmu.
The Tungsten E2 shows the Syncthing icon in the launcher
[grid view](docs/screenshots/launcher-grid.png) and [list view](docs/screenshots/launcher-list.png).

## Install

Install PalmSyncthing and one of the PalmTLS ARM packages listed in its release
notes into **internal memory**, then open **Syncthing** in the Palm launcher.
Choose Modern if your other apps need TLS 1.2. Installing a different PalmTLS
variant replaces the installed library.

`palmsnipe/palm-tls` is the upstream project for both the library and its source.
The release checksums are pinned in [palm-tls.release.json](palm-tls.release.json).
From a checkout of this repository, `make fetch-palm-tls` downloads and verifies
the default TLS13 PRC under `build/deps/palm-tls/`. Run
`python3 tools/fetch_palm_tls.py /path/to/PalmTLSArm-Modern.prc` to check an existing
ARM release package. Emulator and benchmark builds of PalmTLS can share the same filename.

## Build

Set up the [Palm OS toolchain](https://github.com/palmsnipe/palm-toolchain), then
check out the pinned source from the official [PalmTLS repository](https://github.com/palmsnipe/palm-tls).
The build uses its public header and the raw pen helper. It expects both
checkouts beside PalmSyncthing by default and uses Python 3 for the icons.

```sh
git clone https://github.com/palmsnipe/palm-tls.git ../palm-tls
git -C ../palm-tls checkout --detach "$(cat palm-tls.rev)"
make test
```

The app build writes `build/PalmSyncthing.prc`. If you already have a PalmTLS
checkout on another revision, create a detached worktree at the revision in
[palm-tls.rev](palm-tls.rev) and pass its path as `PALM_TLS_ROOT`.
See [releasing](docs/releases/README.md) for the public release layout.

### 68K code resources

The main resource (`code:1`) contains startup, forms, the sync job and
manifest compaction. Its
65,000-byte limit leaves room for HotSync. Two position-independent resources
hold the remaining 68K code. `ps68:1` contains the protocol, discovery, dashboard,
folder picker and sync activity. `ps68:2` contains SD storage, manifests,
retention and SHA-256. Each must stay below 32 KiB so its branch table can
reach every entry.

Add cross-resource functions to [bep_vectors.inc](src/bep_vectors.inc) or
[storage_vectors.inc](src/storage_vectors.inc). The assembler and the C callers
use the same lists. A normal launch locks both resources until the last job
and form close. Alarm, reset and time-change launches need only `ps68:1`.
`make test` compares these three resources and the native SHA-256 code
(`psha:2`) with their linked binaries and reports the space left in each.
To exercise the ARM code directly, run `make test-arm-sha256` with
[Unicorn installed](docs/benchmarks/arm-sha256-optimization#reproduce).
Use `PYTHON=/path/to/python` to select the interpreter.

## Pairing

The normal builds offer opt-in experimental pairing on the Tungsten E2,
Palm TX, and Zire 72. The Palm needs an IPv4 route to the Syncthing peer.
On the TX, use Wi-Fi or a configured Bluetooth LAN Access Profile (LAP)
connection. On the Zire 72, use a network connection configured in Palm OS,
such as Bluetooth dial-up networking through a gateway. If the
connection routes TCP but does not forward LAN broadcasts, enter the peer's
address and Device ID in Settings.
In **Options → Settings → Collect seed**, accept the trial prompt and draw loops or change direction until the
progress bar fills. Lift the stylus and tap **Use seed**. The Palm counts 256 move
samples whose raw position and timing change during drawing. PalmTLS uses
the seed to generate the device's private key during initial setup and fresh
key exchange secrets for TLS handshakes. The rolling seed stays in system
memory across app relaunches and ordinary sleep. A soft reset clears it, so
collect a new seed before syncing again. Your Device ID, paired devices, and
folders stay configured. The unpredictability of stylus input still needs to
be measured on physical hardware.

### Desktop certificates

PalmSyncthing uses pinned TLS 1.3 with the supported PalmTLS ARM packages.
These packages support Ed25519 device certificates from current Syncthing
installations and ECDSA P-384 certificates from some older installations.
If pairing fails with `TLS handshake failed (7/-313)` on an older PalmTLS
version, install the package listed in the PalmSyncthing release notes and retry
with the existing desktop certificate. If the error persists, check the
desktop's **device** certificate and Syncthing logs.

Replacing the desktop's device certificate changes its Device ID. If you
replace it, update the pairing and folder shares for that desktop on the
Palm and its other Syncthing devices.

For an intermittent TLS failure such as `7/-308`, open the failed folder's
**Details** and record the NetLib code and timings. If you have a packet capture
from the desktop, compare TCP completion with the first ClientHello for the
same attempt. This shows whether the handshake reached the desktop and how
long it took to start.

## Setup

When upgrading from a build before Send & Receive, re-add your peers and folders.
The saved Device ID and SD files are retained. Select the same peer, Folder ID,
card, and destination to reuse an existing sync directory.

Collect a seed as described above before syncing with the normal build.

1. On the Palm, open **Options → Settings → ID QR**. Scan the code with
   a QR reader and paste its text into **Add Remote Device** in Syncthing.
   Tap **Back** to see the Device ID as text. PalmSyncthing accepts incoming
   LZ4 messages with Syncthing's default **Metadata Only** setting. If the Palm
   reports low memory, set **Compression** to **Never** for the Palm in the
   desktop peer's advanced device settings.
2. Share one or more regular, unencrypted folders with that device.
3. With **Local Discovery** enabled in Syncthing, put both devices on the same
   IPv4 LAN and tap **Find LAN peers** in the Palm's Settings. Announcements may
   take up to a minute to appear. Tap the peer and compare the full Device ID
   with **Actions → Show ID** in Syncthing. Tap **Use peer**, then **Done**.
   You can also enter the desktop's IPv4 address and Device ID by hand, or use
   **Import SD**. The default TCP port is `22000`. Use `address:port` if needed.
   To keep another peer, use **Devices → Add** and repeat pairing. For a saved
   Device ID, saving a new address updates the entry and keeps its folder assignments.
4. Under **Folders → Add**, select the **Source** device, then tap **Browse**
   to choose a folder it offers, or enter the exact **Folder ID** shown in Syncthing.
   The Folders tab shows the name learned from Browse or sync, with the ID as
   a fallback.
   Choose a mounted FAT SD card and tap **Pick...** next to **SD destination**.
   Tap a folder to open it. To create a subfolder, enter its name next to
   **Create** and tap **Create**. Tap **Use Folder** at the desired destination,
   such as `/Palm/programs/Screenshots`. You can also type the path using the
   spelling shown in the picker, up to 63 characters excluding the leading
   slash. If the parent exists, the app creates a missing final folder when
   you save. Confirm when prompted
   before using an existing destination with files or subfolders. The same
   shared folder can reuse its binding. A destination cannot be inside or
   contain another bound folder on the same card.
5. Select a folder and tap **Sync Folder**, or tap **Sync All** to process up to eight
   folders, grouped by source device, with one authenticated connection per device.
   A failed peer does not block the next one. Folder errors appear on the
   **Folders** tab. Tap **Stop** to cancel the active folder and the rest of the queue.

PalmSyncthing accepts relative paths up to 191 bytes, with up to 63 bytes per
file or directory name. The sync report identifies names skipped for exceeding
the component limit.

To prepare the import file, mount the FAT SD card on the computer running Syncthing
and run this command, substituting the card's mount path and the desktop's LAN
IPv4 address. Add `--port` for a custom TCP port or `--home` for a custom Syncthing
home directory.

```sh
python3 tools/export_peer.py /Volumes/PALM_SD 192.168.1.20
```

You can also create `PALMSYNC.TXT` at the top of the card as a plain text file with
three lines. Use the header `PalmSyncthing Peer 1`, the desktop address, then its
Device ID from Syncthing's **Actions → Show ID**. Eject the card, insert it into the
Palm, and tap **Import SD**. Use a file you prepared yourself, since the imported
Device ID is used to verify the peer during sync.

An upgrade keeps your existing peer, folder assignments, destinations, and SD
bindings. To change a folder's source device, choose **Edit** and select a
new SD directory. This keeps the prior downloads and their sync history separate.
The same Folder ID can be configured on different devices with separate destinations.

The **Devices** tab shows up to six paired peers. The Palm remembers each name it
receives from an authenticated peer, and displays the device ID prefix and address
until that peer provides a name. Select a peer and tap **Name** to set an alias
on the Palm or clear the field to use the peer's name. Tap **Edit** to see its full
ID or update its address. Use **Options > My Device Name** to choose the name the
Palm sends to its peers. The connection
icon shows a check when connected, dots while connecting, and a dash when
there's no active connection. The selected peer shows its last connection
time since you opened the app. By default the desktop dashboard shows the Palm
as disconnected when idle. To keep one peer connected, select it and check
**Stay connected while open**. The app remembers your choice; checking it for
another peer switches to that peer. The idle connection uses the Palm's
configured network, so it can bring up Bluetooth LAP or Wi-Fi. PalmSyncthing
automatically syncs that peer's folders with an assigned SD destination when
you enable the option or open the app. It applies new index updates as the
peer sends them over the same connection. It scans **Send & Receive**
folders for Palm-side changes every five minutes while the app is open.
Clear **Auto sync** in a folder's edit screen to
run that folder manually. Tapping **Stop** during an automatic run pauses
automatic sync. Tap **Resume Auto** on the Sync tab to re-enable it.
**Sync All** is still available for syncing every peer on demand.

**Options > Schedule** sets an interval from one minute to four hours.
Scheduled runs use the bound folders with **Auto sync** enabled and can
launch PalmSyncthing through a Palm OS alarm while the handheld is asleep.
If an alarm fires while a settings screen or dialog is open, the run waits
until you return to the main screen.
When the run ends, PalmSyncthing releases the connection and requests
normal power-off. Sleep alarms can run later than the time shown. With
stylus seeding, a Palm reset requires a new seed before the next sync.
In **Options > Settings**, **Allow stylus seed** is on by default for
scheduled runs. Turning it off requires a PalmTLS build that reports a
qualified random source for pinned TLS. If you use a stylus seed on the TX,
leave this setting on for scheduled sync. Manual sync and pairing can still
use a stylus seed.
**Options > Sync History** stores the last 20 runs across launches, with
each run's duration, outcome, and time spent connecting, reading the peer
index, checking files, and transferring data.

The selected peer's connection can stay open after transfers and closes when
you quit. The Palm advertises verified copies from that session so Syncthing
can report them as up to date. If the peer requests a block, the Palm reads it
from the bound card and checks its SHA-256 again before sending it.
The Folders tab shows when the selected folder last finished without skips
or conflicts. **Details** opens a scrollable report with totals and affected
paths, plus a count of any paths beyond the report’s capacity.
**Remove** in the folder editor and **Forget** on the Devices tab remove
settings while leaving the downloaded files on the card.
On the **Sync** tab,
the progress bar tracks the active folder's entries and the screen shows the current file and its
transfer progress. During a Palm-side scan, the screen shows the current path and
the number of local files checked. The Palm's result covers the entire download. Desktop
completion also depends on what the Palm can serve, so it may still show
**Syncing** for skipped files and conflicts. The Palm streams long block lists
from the SD index in bounded chunks. It verifies a requested block through an
exclusive SD handle and sends it over that same handle in chunks of up to
16 KiB, using smaller buffers when memory is tight or other requests are
waiting in the input buffer. Requests for the same idle folder can reuse
its open indexes until the next index update, folder change or idle timeout.
The Palm finishes serving the current block before starting another folder pass.
The remote index checkpoint stays on the bound card, and
the Palm requests updates as long as the peer still has the same index. In receive-only
folders, a remote rename downloads the new path and leaves the old path on the card.
The client skips symlinks,
names incompatible with its FAT path rules, and files at or above 2 GiB.

When enough old revisions accumulate, the Palm can shrink the SD indexes
on the first folder pass of a connection. It retains the newest two records
for each exact spelling, including deletions. If an older block list is
no longer available, the Palm checks the SD bytes directly. During a two-way
scan it can also shorten catalog files to the latest baseline per path.
These rewrites use temporary space and a recovery record. The Palm verifies
the temporary copy before replacing the old one. Low memory, insufficient
staging space or a large index can leave compaction for a later sync.

When the peer updates a file at the same path, the Palm looks for the
installed revision in its saved peer index. If two blocks at the same
offset and length have different SHA-256 hashes, the Palm skips writing
the old block to the temporary file. It still checks the bytes of every
block it reuses. If the old hashes are unavailable or the block boundaries
changed, it stages candidate blocks and rewinds the temporary file on a
mismatch.

The Palm checks the entire original SD file against its last synced digest,
including any tail the peer removed. Until the first difference, the same
reads can also supply blocks for the temporary file. A local edit stops
replacement before the Palm requests any blocks for that file or archives
the original.

FAT can open a different capitalization or a short alias. The Palm checks
the spelling in the parent directory before accepting an existing file.
For a single-block replacement, it keeps the same exclusive handle from
that check through verification. It also uses one handle when serving a
block and when verifying and archiving a file for a remote deletion.

With versioning off, the Palm can update small edits **in place**. Both
files must have the same length and block boundaries, with verified index
history, at most 32 MiB and at most 256 blocks. Up to eight changed blocks
can qualify if they cover less than a third of the file. The Palm saves
both the old and the new bytes for those blocks. A single 128 KiB edit
needs about 256 KiB of temporary space plus metadata. Other replacements
still need room for a complete temporary copy. The Palm downloads only
missing or different blocks. Insertions that shift data and renames can
still require a full download.

Before writing in place, the Palm closes and checks the saved data and
publishes a recovery record. After writing, it reopens the file and checks
every block against the expected version before updating the catalog.
When two or more blocks before the first edit are unchanged, the Palm
resumes the whole-file SHA-256 calculation from that point using the
state saved during the original check. The saved state lives only in
memory. After a reset the Palm recomputes the digest from the beginning.
**Stop** cancels an uncommitted edit or finishes a committed edit locally.
If power is lost, the file may contain a partial update until PalmSyncthing
opens the folder again. Reinsert the same card and open the folder in
this version of PalmSyncthing before editing the file or downgrading.
Recovery works offline. It discards uncommitted data and completes a
committed update from the card. Leave the `PSYNC.*` files in place.
If the card filled, free space outside the sync folder and try again.
If recovery detects damaged saved data or an unexpected local change,
it stops and preserves the recovery files.

On the first write, PalmSyncthing creates a reserved `PSYNC.JRN`
directory in the sync folder. It keeps the per-file journal there so
frequent marker renames stay in a small directory. Temporary downloads
and backups stay next to their destination files. A short `PSYNC.J1`
in the sync folder blocks older versions from writing during recovery.
It disappears after a clean close. The empty directory can remain.
This version can also finish transactions left by earlier versions.
After an interrupted sync, reopen the folder in the latest version
before using an older PRC.

Each download checks for a leftover `PSYNC.NEW` before writing a journal
entry. Consecutive new files in the sync folder can share one check for
`PSYNC.OLD` after a clean install. Downloads in subdirectories and
replacements check both names. Closing the folder, aborting a transfer
or removing the card clears this shortcut.

To try two-way sync, configure the desktop share as **Send & Receive**, then turn on
**Send & Receive** in the Palm folder editor. Tap **Sync Folder** to see what the Palm
would send. Cancel the confirmation to inspect the paths under **Details**, or enable
the mode and sync again. New files and edits can then flow in either direction.
If both sides changed a file independently, the Palm reports a conflict and retains
each device's copy for manual resolution. The Palm only propagates deletions of files
it tracked in this mode, after scanning the bound SD card successfully. The Palm
publishes files and their contents. Empty directories created on the Palm are skipped,
and a remote folder removal can leave an empty directory on the card.

For tracked files larger than 128 KiB, the Palm can check the whole-file
digest before building an upload block list. If a same-length local edit
needs a new list, it reuses the first block's hash and rereads the rest
through the same exclusive handle. New and resized files get both hashes
in one pass. On a manual sync, a newer peer revision can take over the
local check when any Palm edit would be a conflict. The replacement still
requires a full digest match before the first block request.

New folder bindings use a compact catalog with up to 64 bucket files.
Existing bindings continue to use their original catalog layout. A folder
bound with the compact layout requires a PalmSyncthing build that supports it.
On larger folders the Palm can grow the catalog cache from 48 to 192 KiB
in 48 KiB steps. It can also use up to 32 KiB for scan results and 48 KiB
for index links. These caches are optional and last for one folder pass.
When memory is tight the Palm uses smaller tables or reads from the card.
Replacements and deletions still reload the affected catalog records from
the card and validate each complete record.

The folder editor also offers **Trash Can** (one previous copy per path), **Simple**
(three), and **Staggered** (thins older copies and expires them after a year). These
archive files before the Palm applies a remote replacement. The Palm also archives a
tracked file before applying a remote deletion, including a safety copy when
versioning is off. Archives live in `.stversions` on the
bound SD card. In **Folders > Versions**, enter the file's relative path, find a
version, and enter a different path for **Restore as Copy**. Set versioning on the
desktop separately to keep copies there when the Palm sends a change. [See the
versioning menu on the Palm TX](docs/screenshots/versioning.png).

LAN discovery listens for Syncthing's IPv4 broadcasts on UDP port 21027.
It fills in the desktop's address and Device ID. Adding the Palm's ID and
sharing folders still happen in Syncthing. The Palm starts the sync connection
and verifies the desktop's certificate against the saved Device ID.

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

On macOS with Python 3.11 or later and the Swift command line tools, run the SD import and
**Sync All** integration test with one command. Supply an initialized, unpaired
Tungsten E2 session, a stock Syncthing binary (tested with v2.1.7), and the
emulator-only PalmTLS PRC from the build above. If your PalmTLS checkout has
moved beyond `palm-tls.rev`, point `PALM_TLS_ROOT` at a checkout of the pinned
revision. The test builds its own PalmSyncthing PRC.

```sh
make test-emulator E2_SESSION=/path/to/clean-e2.img \
  SYNCTHING=/path/to/syncthing \
  EMU_TLS_PRC=/path/to/insecure-test-random/palm/PalmTLSArm-TLS13.prc
```

The test reads the Palm's Device ID from its QR screen, creates a temporary
Syncthing instance and FAT16 image, then imports the desktop settings through
the Palm UI. It relaunches PalmSyncthing before syncing two shares and checks
their exported files byte-for-byte and the desktop log for exactly one TLS
connection. The input session is copied. Logs and screenshots are kept under
`build/emulator-test-*`. Set `CP_UARM` if your CloudpilotEmu binary is elsewhere.

To exercise stylus pairing with the ordinary app and the verified official PalmTLS PRC, use
`make test-stylus-pairing E2_SESSION=/path/to/clean-e2.img SYNCTHING=/path/to/syncthing`.
Set `STYLUS_TLS_PRC` to test a downloaded Modern or Full release package.
It draws once, verifies the same Device ID across an app relaunch, and syncs
both folders on one connection without drawing again. It checks all files on
a disposable FAT image. For the same check on the TX, pass
`--device tx --stylus --reuse-stylus-seed` to `tools/emulator_test.py`.
Add `--presence` to verify automatic downloads on enable and relaunch, and
after a desktop file changes while the Palm stays open. The test also checks
the SD bytes, verifies that the remote index advances without a full reset,
and uses Syncthing's GUI API to verify the same connection before, during,
and after a desktop index update. Add `--compression metadata` to verify
that stock Syncthing sends compressed metadata and the Palm applies it on
the same connection. The test also checks manual sync on the live
connection, reconnect, and quit. Add `--live-scan-test` to restore a file as
a new Palm copy and verify that its bytes reach stock Syncthing on the same
connection at the five-minute scan. For example, pass
`EMU_SYNC_ARGS="--presence --live-scan-test"` to `make test-emulator`.
Add `--browse` to select both offered folders on the Palm and confirm that
removing a folder or forgetting its peer leaves the SD files in place.
Add `--serve-test` to have stock Syncthing restore a deleted file from the
Palm and compare the restored bytes on the same retained TLS connection.
Add `--serve-index-files 64 --serve-runs 3` to populate the folder with
64 extra files and time three restores in `serve-results.csv`.
Use `--upgrade-from /path/to/PalmSyncthing.prc` to verify that replacing a build
using the current settings format preserves the saved identity and both folders.
Use `--controls-test` with `--presence` to exercise **Stop**,
**Resume Auto**, rescanning the second folder on the same connection when
the first is manual-only, and manually syncing the first folder. Use `--conflict-test`
with the same option to check that a local file is preserved and the report
names it alongside a skipped symlink.
`--power-test` and `--card-test` exercise power cycling and card ejection.
CloudpilotEmu can reboot the TX during these tests, so they cannot establish
that a physical TX resumes a live Bluetooth LAP or Wi-Fi session.

Use `--send-receive` to exercise the preview, upload, file renames in both
directions, recreating deleted files with identical and changed contents,
and concurrent edits and recreations. It also checks that a middle-block
edit uploads from the Palm, a desktop tail edit needs one request, and a
subsequent conflict preserves both revisions without requesting any blocks.
Use `--versioning --versioning-mode` with
`simple`, `trash`, or `staggered` to check archive retention and Restore as Copy.
`--delta-test` counts requests from the Palm in the desktop log and checks the SD file
and Trash Can archive after edits, growth, truncation, full replacement,
emptying, and refilling. It covers consecutive and scattered changes,
including a short final block. It also checks that a local edit after a mismatched
block or in a truncated tail preserves the file and archive, leaves no
temporary files or journal, and lets a sibling file sync.
`--inplace-test` checks the original FAT allocation across same-size edits,
including a short tail and a card with too little space for a full copy.
It also exercises dense replacement and conflict handling with versioning
off. Run `--inplace-power-test` separately on a Tungsten E2. It captures
the SD image partway through writing blocks 12–19, kills the writer, then opens that
image in an independent session. The test checks offline recovery, journal
cleanup and zero repeat requests on the next sync. Combine it with
`--upgrade-from /path/to/previous.prc` to interrupt the previous build
and install the current one before opening the interrupted card.
`--device-name` checks that the Palm sends its saved name after relaunch.

To exercise LAN discovery, run `tools/emulator_test.py` with `--stylus --discovery`
and provide the regular app and PalmTLS PRCs. Use a CloudpilotEmu build that
forwards NetLib UDP binds in native network mode. The test listens on the host's
UDP port 21027, so it needs that port free. It uses a temporary stock Syncthing
instance and doesn't write a peer import file.

Pass `--device tx` or `--device zire72` to the same runner with an initialized
session for that model. The TX test attaches the card before launch. If the
test session opens Date & Time after boot, pass `--initial-tap 35 306` to tap
Done on the standard portrait display. The emulator's native networking
tests IPv4 and TLS without using the handheld's physical radio.

For the VFS recovery probe, run `make storage-probe` and install
`build/storage-probe/StorageProbe.prc` on a session with a **blank disposable FAT card**.
Launch StorageProbe and check for `Storage result: 0`. The probe injects failures between
renames and before backup removal. It also interrupts a remote deletion after
archiving and verifies that recovery can finish the deletion and restore the old bytes.
It checks that a failed SD read leaves the index available for retry, that
failed restores clean up their temporary files, and that a remote deletion
cannot remove a file through a differently capitalized parent directory.
It counts opens of a tracked file and checks that a case-only rename
blocks replacement, deletion and serving even when the bytes still match.
For delta downloads it checks that known mismatches cause no speculative
writes and that missing or unreadable history falls back to checking the SD
copy. It tests cancellation, short reads during staging and tail verification,
a short write, a failed rewind, and interrupted publication.
It also checks recovery when the shorter replacement is fully staged but
the discarded tail of the original has yet to be verified.
The in-place cases interrupt the commit marker, block writes, catalog
append, cleanup and recovery itself. They also cover a damaged payload,
edits inside and outside a patched range, and an orderly close mid-write.
The probe compares the full catalog digest after late edits and rejects
damage to the unchanged prefix between writing and verification.
The probe also checks native hashing against the portable implementation,
misreported journal renames, damaged markers, manifest compaction and a
second interruption during metadata recovery.

## Sync benchmark

By default the benchmark measures a fresh sync of one 2 MiB file and sixteen
4 KiB files, then repeats with the same card to measure an unchanged sync. It
runs against a temporary stock Syncthing instance on loopback and checks every
resulting file against the source after each run.

On macOS with Python 3.11 or later, prepare a disposable Palm session using the
emulator setup above. Pair it with a dedicated test Syncthing identity and an
empty FAT card. Set the Palm address to `127.0.0.1:22000` or the port passed
to the runner, use the same folder ID in both places, and set the SD destination
to `PalmSyncthing`. Leave **Stay connected while open** off. Save the session
and paired card image separately **before the first measured sync**, then stop the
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
and emulator settings in `metadata.json`. For a paired Palm TX session with
desktop Metadata Only compression, add `--device tx --compression metadata`.
To profile **Send & Receive**, enable that mode on the Palm using a temporary
empty share before saving the fixture. Use `--send-receive` with one of these
8 MiB workloads.

- `--workload flat-files` puts 512 files in a single directory.
- `--workload many-files` spreads the same 512 files across eight directories.
- `--workload two-block` uses 32 files of 256 KiB each to measure the cost
  of hashing the first and second 128 KiB blocks during local scans.
- `--workload large-files` uses eight 1 MiB files.
- `--workload delta` uses one 8 MiB file and adds a third sync after changing
  one 128 KiB block in the middle. Set `--delta-count` to replace several
  consecutive blocks. Use `--delta-block` to choose the first block from 0
  through 63 (default 32 for one block, 0 for multiple blocks). The runner
  requires exactly the changed blocks to be downloaded on that pass.
  Add `--delta-baseline` when testing an older build that
  downloads all 64 blocks. Use `--send-limit-kib 256` to limit the desktop
  peer to 256 KiB/s, including on loopback.

For `flat-files` and `many-files`, `--file-count` accepts 512, 1024 or 2048.
The total stays at 8 MiB. Each `many-files` subdirectory holds 64 files.
Add `--replace-all` to change every file without changing its size and
measure a third sync. The runner checks each file against the desktop
and requires one downloaded block per replacement. For a large trial,
use `--workload many-files --file-count 2048 --runs 1 --timeout 1200`.

For a smaller workload that exercises index history, use
`--workload aging --send-receive --revisions 11`. It rewrites sixteen
4 KiB files on the same card eleven times, then runs an unchanged pass.
The CSV reports the peer index, local index and catalog sizes after each sync.

The runner verifies that the unchanged pass scans all expected files and
downloads no blocks. It checks both journal layouts for leftover files.
Add `--require-journal-dir` when testing a build that uses `PSYNC.JRN`.
The benchmark build isolates local work by suppressing outbound file
announcements and block serving, so it does not measure upload performance.

Palm timings cover connection setup, TLS, index reception, and file processing
through folder completion. Use the same session, card, emulator speed, and
desktop peer when comparing builds. Emulator
wall time is a comparison baseline and does not predict physical Palm speeds.

For existing-file verification, the CSV records SD reads and time spent
reading, hashing, and waiting for events. For downloads, it also separates TLS
reads, SD writes, time for both download digests, event waits, and publishing.
In schema 10, `deferred_bytes` counts bytes left for the exclusive file
check instead of the local scan. `scan_block_bytes` counts data hashed
separately for upload blocks. `check_bytes` and `reuse_bytes` count bytes
read for the original-file check and for staging candidate blocks, respectively.
Schema 11 adds `combined_bytes` for reads serving both purposes. To count
file data read by the scan, check, and reuse steps, use
`scan_bytes + check_bytes + reuse_bytes - combined_bytes`.
Schema 12 adds `staged_bytes`, the bytes written to temporary download
files, including any bytes later overwritten. Schema 13 adds
`known_changed_bytes`, the bytes the Palm avoided staging from the old file
by comparing the two indexed block hashes.
Schema 14 adds `undo_bytes` for the original bytes saved before a patch,
`inplace_bytes` for writes to the installed file and `patch_read_bytes`
for payload checks, application and installed-file verification. For total
file-data writes, add `staged_bytes + undo_bytes + inplace_bytes`. Add
`patch_read_bytes` to the schema 11 read formula for total file-data reads.
These byte counts exclude metadata and any writes inside the SD controller.
Schema 15 times journal writes, checks, renames and cleanup, catalog
lookups and appends, and patch verification before and after installation.
`finished_ticks` lets the runner reject a stale result after a folder error.
Schema 16 counts catalog cache hits, bucket open attempts and reads during
lookups. It also counts journal renames confirmed after a generic VFS error
and directory entries examined when checking exact path spelling.
Schema 17 adds `patch_prefix_bytes` for the length of the unchanged prefix
whose whole-file SHA-256 state was reused during readback. The first block
already shared its hash with the file, so a nonzero value saves one block
less than that many bytes of hashing. File-data reads stay the same.
The storage timings overlap their parent phases. Avoid adding them to the total.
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
The [Palm TX file verification profile](docs/benchmarks/tx-file-verification)
measures native hashing and larger SD reads with Metadata Only compression.
The [Palm TX Send & Receive profile](docs/benchmarks/tx-send-receive) compares
file scanning and index work across file counts and directory layouts.
The [Palm TX delta download benchmark](docs/benchmarks/tx-delta-downloads)
compares file data transferred and elapsed time after a one-block edit.
The [follow-up scan benchmark](docs/benchmarks/tx-delta-scans) measures
the effect of skipping redundant SD reads and upload hashes.
The [combined verification benchmark](docs/benchmarks/tx-combined-verification)
compares edits to the first, middle, and last blocks.
The [multi-block replacement benchmark](docs/benchmarks/tx-multiblock)
measures temporary writes when replacing 1, 8, 32, or all 64 blocks.
The [in-place benchmark](docs/benchmarks/tx-inplace) compares total reads,
writes and sync time and records the power-loss recovery tests.
See the [TX small-file and aging measurements](docs/benchmarks/tx-small-files),
[E2 upload timings](docs/benchmarks/e2-serving) and
[ARM SHA-256 instruction counts](docs/benchmarks/arm-sha256-optimization)
for the subsequent optimizations.
The [TX journal directory comparison](docs/benchmarks/tx-journal-directory)
measures the cost of keeping recovery markers in a separate directory.
The [TX patch verification measurements](docs/benchmarks/tx-patch-verification)
compare first, middle and last block edits with the new ARM code and
whole-file hash reuse.
The [TX folder size comparison](docs/benchmarks/tx-catalog-cache)
covers 2,048-file scans and replacing 512 files in one directory.
The [FAT lookup measurements](docs/benchmarks/fat-lookups) isolate the
cost of reopening originals and repeat the 512-file replacement trial.
The [PalmTLS release comparison](docs/benchmarks/palmtls-0.1.16) measures
TX connection setup and E2 uploads with the published ARM TLS13 libraries.

## License

Copyright (c) 2026 Cyril Morales. PalmSyncthing's original software is licensed
under GPL-3.0-or-later. See [LICENSE](LICENSE) and the
[third-party notices](THIRD_PARTY.md), which cover the QR encoder, starter code,
launcher artwork, and PalmTLS.
