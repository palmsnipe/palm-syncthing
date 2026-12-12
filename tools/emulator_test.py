#!/usr/bin/env python3
"""Exercise peer setup and multi-folder sync on an emulated Palm OS 5 device."""

import argparse
import csv
from contextlib import contextmanager, suppress
import json
import mmap
import os
from pathlib import Path
import platform
import plistlib
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
from urllib.error import URLError
from urllib.request import Request, urlopen
import xml.etree.ElementTree as ET

from benchmark import (JOURNAL_DIR, ROOT, Emulator, check_no_journal, cli_path,
                       configure_syncthing, journal_leftovers, stop, until)

FOLDERS = {
    "test-a": ("First", {"same.txt": b"first share\n", "nested/empty.txt": b""}),
    "test-b": ("Second", {"same.txt": b"second share\n", "nested/data.bin": bytes(range(256)) * 8}),
}
DEVICE_ID = re.compile(r"(?:[A-Z2-7]{7}-){7}[A-Z2-7]{7}")


@contextmanager
def mount_card(image, mount, readonly=False):
    command = ["hdiutil", "attach", "-plist", "-nobrowse", "-mountpoint", mount]
    if readonly:
        command.append("-readonly")
    attached = plistlib.loads(subprocess.check_output([*command, image], timeout=30))
    entities = attached["system-entities"]
    disk = entities[0]["dev-entry"]
    try:
        if not any(entry.get("mount-point") == str(mount) for entry in entities):
            raise RuntimeError(f"FAT image did not mount at {mount}")
        yield
    finally:
        subprocess.run(["hdiutil", "detach", disk], check=True, timeout=30,
                       stdout=subprocess.DEVNULL)


def tap(emulator, x, y):
    # These forms use 160x160 Palm coordinates on a 2x display.
    emulator.require(f"tap {2*x} {2*y}", "tap queued")
    time.sleep(0.5)


def type_text(emulator, value):
    for char in value:
        # Pace key presses to avoid dropping events in the Palm OS keyboard queue.
        emulator.require(f"key-code {ord(char)}", "key queued")
        time.sleep(0.16)


def screenshot(emulator, output, name):
    path = output / f"{name}.png"
    emulator.require(f"screenshot {cli_path(path)}", "screenshot saved")
    return path


def open_settings(emulator):
    tap(emulator, 50, 5)
    tap(emulator, 32, 21)


def launch_app(emulator, name):
    until(lambda: emulator.send(f"launch {name}", "launch successful", 2),
          30, f"Could not launch {name}")


def collect_stylus(emulator, output, label, device):
    open_settings(emulator)
    tap(emulator, 123, 93)  # Collect seed
    screenshot(emulator, output, f"{label}-warning")
    tap(emulator, 35, 146)  # Continue
    # A stroke command interpolates four events between each pair of points.
    # Allow for Palm OS coalescing move events within the gesture.
    loop = [(86, 106), (234, 106), (234, 211), (86, 211)]
    # The PXA270 emulator/ROM combination samples motion more reliably when
    # each corner is held briefly. Split the drawing into manageable commands.
    strokes, loops, dwell, duration = (1, 48, 1, 21) if device == "e2" else (3, 13, 6, 25)
    points = [str(value) for point in loop * loops for _ in range(dwell) for value in point]
    for _ in range(strokes):
        emulator.require("stroke " + " ".join(points), "stroke queued")
        time.sleep(duration)
    screenshot(emulator, output, f"{label}-captured")
    tap(emulator, 28, 149)  # Use seed
    time.sleep(2)
    screenshot(emulator, output, f"{label}-accepted")
    tap(emulator, 24, 149)  # Done


def get_palm_id(emulator, output):
    open_settings(emulator)
    tap(emulator, 74, 149)  # Show ID QR
    time.sleep(1.5)
    path = screenshot(emulator, output, "device-id")
    palm_id = subprocess.check_output(
        ["swift", ROOT / "tools/read_device_qr.swift", path], text=True, timeout=30).strip()
    if not DEVICE_ID.fullmatch(palm_id):
        raise RuntimeError("Palm QR did not contain a Syncthing Device ID")
    tap(emulator, 23, 149)  # Back
    tap(emulator, 24, 149)  # Done
    return palm_id


def make_shares(work):
    shares = {}
    for folder_id, (_, files) in FOLDERS.items():
        share = work / folder_id
        for relative, data in files.items():
            path = share / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        shares[folder_id] = share
    return shares


def loopback_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def local_ipv4():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        # Ask the routing table for the primary IPv4 address without sending data.
        sock.connect(("192.0.2.1", 9))
        return sock.getsockname()[0]


def import_settings(emulator, output):
    open_settings(emulator)
    tap(emulator, 132, 149)  # Import SD
    screenshot(emulator, output, "imported-settings")
    tap(emulator, 24, 149)  # Done
    # The subsequent transfer exercises the persisted credentials after a relaunch.
    launch_app(emulator, "Launcher")
    launch_app(emulator, "PalmSyncthing")
    time.sleep(1)


def add_folders(emulator, browse=False):
    tap(emulator, 79, 24)  # Folders
    for folder_id, (destination, _) in FOLDERS.items():
        tap(emulator, 22, 43)  # Add
        if browse:
            tap(emulator, 124, 23)  # Browse offered folders
            time.sleep(3)
            tap(emulator, 30, 39 if folder_id == "test-a" else 50)
        else:
            tap(emulator, 28, 39)
            type_text(emulator, folder_id)
        tap(emulator, 40, 74)
        type_text(emulator, destination)
        tap(emulator, 62, 99)  # SD card popup
        tap(emulator, 80, 96)  # First card
        tap(emulator, 24, 149)  # Save


def wait_for_sync(server_log, offset, timeout):
    def messages():
        with server_log.open("rb") as log:
            log.seek(offset)
            return log.read().decode("utf-8", errors="replace").splitlines()

    until(lambda: any("Lost device connection" in line and
                      "closed by remote: Sync complete" in line for line in messages()),
          timeout, "Sync All did not finish")
    lines = messages()
    end = next(i for i, line in enumerate(lines) if "Lost device connection" in line
               and "closed by remote: Sync complete" in line)
    return lines[:end]


def sync_all(emulator, server_log, timeout):
    offset = server_log.stat().st_size
    tap(emulator, 115, 149)  # Sync All on the Folders tab
    lines = wait_for_sync(server_log, offset, timeout)
    connections = [line for line in lines if "Established secure connection" in line]
    if len(connections) != 1:
        raise RuntimeError(f"Expected one TLS connection for Sync All, found {len(connections)}")
    if not any("New device connection" in line and 'remote.client=PalmSyncthing' in line
               for line in lines):
        raise RuntimeError("Syncthing did not identify the connection as PalmSyncthing")
    time.sleep(0.6)  # Let the Palm consume the close and redraw before another tap.
    return lines


def verify_files(mount, expected):
    for destination, files in expected.values():
        folder = mount / destination
        check_no_journal(folder, destination)
        actual = {}
        for path in folder.rglob("*"):
            relative = path.relative_to(folder)
            if path.is_dir() and ".stversions" not in relative.parts:
                check_no_journal(path, str(path.relative_to(mount)))
            if (path.is_file() and not path.name.upper().startswith("PSYNC.")
                    and ".stversions" not in relative.parts):
                actual[relative.as_posix()] = path.read_bytes()
        if actual != files:
            missing = sorted(files.keys() - actual.keys())
            extra = sorted(actual.keys() - files.keys())
            different = sorted(name for name in files.keys() & actual.keys()
                               if files[name] != actual[name])
            raise RuntimeError(f"{destination}: missing {missing}, extra {extra}, "
                               f"different bytes {different}")

def index_checkpoint(mount, destination):
    raw = (mount / destination / "PSYNC.IDX").read_bytes()
    record = struct.Struct(">4sIQQI")
    checkpoints = []
    for offset in (0, record.size):
        magic, end, index_id, sequence, _ = record.unpack_from(raw, offset)
        if magic == b"PSI4" and 2 * record.size <= end <= len(raw):
            checkpoints.append((sequence, index_id, end))
    if not checkpoints:
        raise RuntimeError(f"{destination}: no persisted index checkpoint")
    return max(checkpoints), len(checkpoints)


def edit_byte(data, offset):
    return data[:offset] + bytes([data[offset] ^ 0xff]) + data[offset + 1:]


def block_requests(lines, folder, name):
    # Stock Syncthing's protocol trace logs each incoming BEP block request.
    message = f'handle request for "{name}" in {folder} message'
    return sum(message in line for line in lines)


def check_interrupted_patch(folder):
    # The staged payload stays beside delta.bin in both layouts. A root
    # guard blocks older PRCs from starting work over a nested journal.
    journal = folder / JOURNAL_DIR
    guard = folder / "PSYNC.J1"
    if guard.is_file() and guard.read_bytes() == b"PSYNCJR1":
        if (folder / "PSYNC.J0").exists() or (folder / "PSYNC.JT").exists():
            raise RuntimeError("interrupted update had incorrect root journal markers")
    else:
        if journal.is_dir() and any(journal.iterdir()):
            raise RuntimeError("interrupted update mixed root and nested journals")
        journal = folder
    if not (folder / "PSYNC.NEW").is_file() or not all(
            (journal / item).is_file() for item in ("PSYNC.J0", "PSYNC.J1")):
        raise RuntimeError("interrupted update was missing its journal or payload")
    return "root" if journal == folder else "nested"


def test_interrupted_patch(args, emulator, work, server_log, shares, expected, gui_port, api_key):
    """Recover a FAT image taken during a real write with no app memory carried over."""
    folder, name = "test-a", "delta.bin"
    destination, files = expected[folder]
    baseline, cut = work / "original.img", work / "interrupted.img"
    session, mount = work / "paired.session", work / "mount"
    scan = Request(f"http://127.0.0.1:{gui_port}/rest/db/scan?folder={folder}",
                   method="POST", data=b"", headers={"X-API-Key": api_key})

    def publish(data):
        (shares[folder] / name).write_bytes(data)
        with urlopen(scan, timeout=10):
            pass
        files[name] = data

    block = 128 * 1024
    rng = random.Random(183)
    original = rng.randbytes(25 * block)
    # Leave an unchanged prefix and suffix. The new process must finish
    # without the writer's in-memory SHA state for the first 12 blocks.
    begin, changed = 12 * block, 8 * block
    stop = begin + changed
    revision = original[:begin] + rng.randbytes(changed) + original[stop:]
    first_sector = slice(begin, begin + 512)
    last_sector = slice(stop - 512, stop)
    publish(original)
    if block_requests(sync_all(emulator, server_log, args.timeout), folder, name) != 25:
        raise RuntimeError("expected a complete initial download")
    launch_app(emulator, "Launcher")
    emulator.require(f"save-sd {cli_path(baseline)}", "wrote SD image to")
    emulator.send("unmount", "no sd card mounted", 1)
    time.sleep(1)
    emulator.require(f"save-session {cli_path(session)}", "wrote session to")
    with mount_card(baseline, mount, readonly=True):
        verify_files(mount, expected)
    # Locate two sectors by their random contents, so a fragmented file
    # also works. Detect an actual partial overwrite before killing the VM.
    with baseline.open("rb") as image, mmap.mmap(image.fileno(), 0, access=mmap.ACCESS_READ) as card:
        first = card.find(original[first_sector])
        last = card.find(original[last_sector])
    if min(first, last) < 0:
        raise RuntimeError("could not locate changed sectors on the SD image")

    publish(revision)
    with (args.output / "power.log").open("w", buffering=1) as log:
        writer = Emulator([str(args.emulator), "--device", args.device, "--net-native", "--no-sound",
                           "--mips", "180", str(session)], log)
        try:
            until(lambda: writer.send("automation-status", "automation ready", 1), 30,
                  "copy of the paired session did not start")
            time.sleep(1)
            writer.send(f"mount {cli_path(baseline)}", "CMD5", 3)
            time.sleep(2)
            launch_app(writer, "PalmSyncthing")
            time.sleep(1)
            tap(writer, 80, 24)
            offset = server_log.stat().st_size
            tap(writer, 115, 149)

            def messages():
                with server_log.open("rb") as trace:
                    trace.seek(offset)
                    return trace.read().decode(errors="replace").splitlines()

            until(lambda: block_requests(messages(), folder, name) >= 8, args.timeout,
                  "the interrupted sync never requested all eight blocks")
            for _ in range(50):
                writer.require(f"save-sd {cli_path(cut)}", "wrote SD image to")
                with cut.open("rb") as image:
                    image.seek(first)
                    start = image.read(512)
                    image.seek(last)
                    end = image.read(512)
                if start == revision[first_sector] and end == original[last_sector]:
                    writer.process.kill()
                    break
                if end == revision[last_sector]:
                    raise RuntimeError("missed the partial-write window")
                time.sleep(0.15)
            else:
                raise RuntimeError("failed to capture an interrupted in-place write")
        finally:
            writer.close()

    with mount_card(cut, mount, readonly=True):
        folder_path = mount / destination
        partial = (folder_path / name).read_bytes()
        if partial in (original, revision) or len(partial) != len(original):
            raise RuntimeError("the interrupted file was not a mix of old and new data")
        if partial[:begin] != original[:begin] or partial[stop:] != original[stop:]:
            raise RuntimeError("in-place update modified a block outside the patch")
        layout = check_interrupted_patch(folder_path)

    # The paired session and the interrupted write both used the original
    # PRC. Upgrade the independent recovery session with the card detached.
    if args.upgrade_from:
        emulator.require(f"install {cli_path(args.prc)}", "installation successful")

    # Find latest opens the bound folder without starting a sync. Recovery
    # must finish using only the saved card, before the peer is contacted.
    offset = server_log.stat().st_size
    emulator.send(f"mount {cli_path(cut)}", "CMD5", 3)
    time.sleep(2)
    launch_app(emulator, "PalmSyncthing")
    time.sleep(1)
    tap(emulator, 80, 24)
    tap(emulator, 29, 58)
    tap(emulator, 135, 43)
    tap(emulator, 30, 35)
    type_text(emulator, name)
    tap(emulator, 34, 52)
    recovered = work / "recovered.img"
    for _ in range(30):
        time.sleep(1)
        emulator.require(f"save-sd {cli_path(recovered)}", "wrote SD image to")
        with recovered.open("rb") as image:
            image.seek(last)
            if image.read(512) != revision[last_sector]:
                continue
        with mount_card(recovered, mount, readonly=True):
            if any(journal_leftovers(mount / destination)):
                continue
            verify_files(mount, expected)
            break
    else:
        raise RuntimeError("offline recovery did not finish")
    screenshot(emulator, args.output, "offline-recovered")
    if b"Established secure connection" in server_log.read_bytes()[offset:]:
        raise RuntimeError("the Palm contacted the peer during offline recovery")
    tap(emulator, 24, 147)  # Dismiss the no-archive alert
    tap(emulator, 118, 149)  # Back to Folders
    lines = sync_all(emulator, server_log, args.timeout)
    if block_requests(lines, folder, name):
        raise RuntimeError("the recovered file needed another download")
    stats = {"first_changed_block": begin // block, "changed_bytes": changed,
             "partial_bytes_different": sum(a != b for a, b in zip(partial, original)),
             "journal_layout": layout, "upgraded_before_recovery": bool(args.upgrade_from),
             "recovery_requests": 0}
    (args.output / "power-recovery.json").write_text(json.dumps(stats, indent=2) + "\n")


def test_delta(args, emulator, work, server_log, shares, expected, gui_port, api_key):
    inplace = args.delta_test == "inplace"
    folder, name = "test-a", "delta.bin"
    destination, files = expected[folder]
    source = shares[folder] / name
    image, mount = work / "delta.img", work / "mount"
    scan = Request(f"http://127.0.0.1:{gui_port}/rest/db/scan?folder={folder}",
                   method="POST", data=b"", headers={"X-API-Key": api_key})
    requests = {}

    def insert_card(card):
        launch_app(emulator, "Launcher")
        emulator.send("unmount", "no sd card mounted", timeout=1)
        emulator.send(f"mount {cli_path(card)}", "sd card already mounted", timeout=2)
        time.sleep(2)
        launch_app(emulator, "PalmSyncthing")

    def sync(label, revision, previous=None, local=None):
        source.write_bytes(revision)
        with urlopen(scan, timeout=10):
            pass
        tap(emulator, 80, 24)  # Folders
        lines = sync_all(emulator, server_log, args.timeout)
        requests[label] = block_requests(lines, folder, name)
        screenshot(emulator, args.output, f"delta-{label}")
        if local is not None:
            if source.read_bytes() != revision:
                raise RuntimeError(f"{label}: the desktop revision changed during a conflict")
            if block_requests(lines, folder, "sibling.txt") != 1:
                raise RuntimeError(f"{label}: expected one request for the new sibling")
        files[name] = revision if local is None else local
        emulator.require(f"save-sd {cli_path(image)}", "wrote SD image to")
        with mount_card(image, mount, readonly=True):
            verify_files(mount, expected)
            if inplace:
                if (mount / destination / ".stversions").exists():
                    raise RuntimeError(f"{label}: unexpected archive with versioning off")
                # macOS derives a nonempty FAT16 file's inode from its first
                # cluster. A staged replacement must allocate a different one
                # while the original is still present, even for identical sizes.
                return (mount / destination / name).stat().st_ino
            if previous is not None:
                copies = list((mount / destination / ".stversions").glob("*/*"))
                if len(copies) != 1 or copies[0].read_bytes() != previous:
                    raise RuntimeError(f"{label}: expected the previous complete file in Trash Can")
                return copies[0].relative_to(mount)

    block = 128 * 1024
    rng = random.Random(73)
    if inplace:
        # An ordinary folder defaults to versioning off. First exercise
        # both sides of the sparse/dense cutoff on the same installed path.
        original = rng.randbytes(10 * block + 117)
        initial = sync("initial", original)
        refilled = rng.randbytes(len(original))
        installed = sync("replace", refilled)
        if installed == initial:
            raise RuntimeError("full replacement did not use a temporary copy")
        wanted = {"initial": 11, "replace": 11}
        scattered = refilled
        for label, offsets in (("first", (0,)), ("middle", (5 * block + 13,)),
                               ("last", (len(refilled) - 1,)),
                               ("scattered", (0, 7 * block, 8 * block, len(refilled) - 1)),
                               ("unchanged", ())):
            for offset in offsets:
                scattered = edit_byte(scattered, offset)
            wanted[label] = len(offsets)
            if sync(label, scattered) != installed:
                raise RuntimeError(f"{label}: the original FAT allocation was replaced")
        # Limit free space on a copy of the exported card. Two 128 KiB
        # edits and their backups fit, but a full 1.25 MiB copy cannot.
        limited = work / "low-space.img"
        image.rename(limited)
        with mount_card(limited, mount):
            with (mount / "reserve.bin").open("wb") as filler:
                filler.truncate(shutil.disk_usage(mount).free - 1024 * 1024)
            if shutil.disk_usage(mount).free >= len(scattered):
                raise RuntimeError("could not constrain free space on the FAT image")
        insert_card(limited)
        scattered = edit_byte(edit_byte(scattered, block + 1), 3 * block + 5)
        wanted["low-space"] = 2
        if sync("low-space", scattered) != installed:
            raise RuntimeError("low-space: the original FAT allocation was replaced")
    else:
        tap(emulator, 29, 58)  # First folder
        tap(emulator, 62, 43)  # Edit
        tap(emulator, 118, 132)
        tap(emulator, 109, 100)  # Trash Can keeps the last complete revision
        tap(emulator, 24, 149)
        original = rng.randbytes(2 * block + 257)
        middle = edit_byte(original, block + 13)
        grown = middle + rng.randbytes(block + 384)
        # The new partial tail is already present as a prefix of the old third block.
        truncated = grown[:2 * block + 117]
        first = edit_byte(truncated, 0)
        sync("initial", original)
        sync("middle", middle, original)
        sync("growth", grown, middle)
        sync("truncate", truncated, grown)
        sync("first", first, truncated)
        replaced = rng.randbytes(len(first))
        sync("replace", replaced, first)
        sync("empty", b"", replaced)
        refilled = rng.randbytes(10 * block + 117)
        sync("refill", refilled, b"")
        # Change blocks 0, 3, 7, 8 and the short final block. The Palm must
        # resume reuse across gaps as well as handle consecutive misses.
        scattered = refilled
        for offset in (0, 3 * block + 17, 8 * block - 1, 8 * block, len(refilled) - 1):
            scattered = edit_byte(scattered, offset)
        archive = sync("scattered", scattered, refilled)
        wanted = {"initial": 3, "middle": 1, "growth": 2, "truncate": 0, "first": 1,
                  "replace": 3, "empty": 0, "refill": 11, "scattered": 5}

    # Start each conflict from the same verified card. The local edit is
    # beyond all changed blocks or outside the new file.
    baseline = work / "before-conflicts.img"
    image.rename(baseline)
    if inplace:
        with mount_card(baseline, mount):
            (mount / "reserve.bin").unlink()
    local = edit_byte(scattered, len(scattered) - 1)
    multi = edit_byte(edit_byte(scattered, 0), 8 * block + 9)
    for label, revision in (("conflict", edit_byte(scattered, block + 9)),
                            ("multi-conflict", multi),
                            ("truncate-conflict", scattered[:block + 117])):
        card = work / f"{label}.img"
        shutil.copyfile(baseline, card)
        with mount_card(card, mount):
            target = mount / destination / name
            target.write_bytes(local)
            target.with_name("._" + name).unlink(missing_ok=True)
        insert_card(card)
        # A fresh sibling proves that the rest of the folder still synced.
        files["sibling.txt"] = f"desktop update alongside {label}\n".encode()
        (shares[folder] / "sibling.txt").write_bytes(files["sibling.txt"])
        result = sync(label, revision, refilled, local=local)
        if not inplace and result != archive:
            raise RuntimeError(f"{label}: a conflict replaced the archived revision")
    (args.output / "delta-requests.json").write_text(json.dumps(requests, indent=2) + "\n")
    wanted.update({"conflict": 0, "multi-conflict": 0, "truncate-conflict": 0})
    if requests != wanted:
        raise RuntimeError(f"Unexpected BEP block requests: {requests}, expected {wanted}")


def test_versioning(args, emulator, work, server_log, shares, expected, gui_port, api_key):
    folder, name = "test-a", "same.txt"
    destination, files = expected[folder]
    old = files[name]
    scan = Request(f"http://127.0.0.1:{gui_port}/rest/db/scan?folder={folder}",
                   method="POST", data=b"", headers={"X-API-Key": api_key})
    tap(emulator, 80, 24)
    tap(emulator, 29, 58)
    tap(emulator, 62, 43)
    tap(emulator, 118, 132)
    screenshot(emulator, args.output, "versioning-options")
    mode = args.versioning_mode
    tap(emulator, 109, {"trash": 100, "simple": 112, "staggered": 122}[mode])
    tap(emulator, 24, 149)
    sync_all(emulator, server_log, args.timeout)
    for i in range(5):
        data = f"desktop revision {i}\n".encode()
        (shares[folder] / name).write_bytes(data)
        with urlopen(scan, timeout=10):
            pass
        files[name] = data
        tap(emulator, 80, 24)
        sync_all(emulator, server_log, args.timeout)
    card = work / "archive-test.img"
    emulator.require(f"save-sd {cli_path(card)}", "wrote SD image to")
    with mount_card(card, work / "mount", readonly=True):
        copies = sorted((work / "mount" / destination / ".stversions").glob("*/*"))
        archived = [path.read_bytes() for path in copies]
        if mode == "trash":
            wanted = [b"desktop revision 3\n"]
        elif mode == "staggered":
            wanted = [old]
        else:
            wanted = [f"desktop revision {i}\n".encode() for i in (1, 2, 3)]
        if archived != wanted:
            raise RuntimeError(f"{mode} versioning stored {archived!r} instead of {wanted!r}")
    tap(emulator, 80, 24)
    tap(emulator, 29, 58)
    tap(emulator, 135, 43)
    tap(emulator, 30, 35)
    type_text(emulator, name)
    tap(emulator, 34, 52)
    screenshot(emulator, args.output, "latest-version")
    tap(emulator, 29, 107)
    type_text(emulator, "restored.txt")
    tap(emulator, 45, 149)
    screenshot(emulator, args.output, "restored-version")
    files["restored.txt"] = wanted[-1]


def set_test_device_name(emulator, output):
    tap(emulator, 50, 5)
    tap(emulator, 47, 32)
    tap(emulator, 90, 79)
    type_text(emulator, "\b" * len("PalmSyncthing") + "Palm TX Test")
    screenshot(emulator, output, "device-name")
    tap(emulator, 23, 106)


def test_send_receive(args, emulator, work, server_log, shares, expected, gui_port, api_key):
    folder = "test-a"
    destination, files = expected[folder]
    sync_all(emulator, server_log, args.timeout)
    card = work / "send-receive.img"
    emulator.require(f"save-sd {cli_path(card)}", "wrote SD image to")
    payload = random.Random(31).randbytes(300000)
    fragmented = payload[:24577]
    # Palm VFS enumerates this FAT short name in uppercase. Match the
    # spelling Syncthing sees when counting individual block requests.
    tracked = shares[folder] / "TRACKED.BIN"
    original = random.Random(32).randbytes(len(payload))
    with mount_card(card, work / "mount"):
        local = work / "mount" / destination
        (local / "from-palm.bin").write_bytes(payload)
        (local / "fragmented.bin").write_bytes(fragmented)
        (local / tracked.name).write_bytes(original)
        (local / "same.txt").write_bytes(b"edited on Palm\n")
        (local / "empty.txt").write_bytes(b"")
        for sidecar in local.glob("._*"):
            sidecar.unlink()
    launch_app(emulator, "Launcher")
    emulator.send("unmount", "no sd card mounted", timeout=1)
    emulator.send(f"mount {cli_path(card)}", "sd card already mounted", timeout=2)
    time.sleep(2)
    launch_app(emulator, "PalmSyncthing")
    tap(emulator, 80, 24)
    tap(emulator, 22, 58)
    tap(emulator, 62, 43)
    tap(emulator, 75, 57)
    tap(emulator, 24, 149)
    tap(emulator, 31, 149)  # Sync Folder previews the upload
    time.sleep(12)
    screenshot(emulator, args.output, "send-receive-preview")
    if (shares[folder] / "from-palm.bin").exists():
        raise RuntimeError("The Palm uploaded a file during preview")
    tap(emulator, 32, 147)  # Enable Send & Receive
    time.sleep(3)
    tap(emulator, 80, 24)
    tap(emulator, 22, 58)
    tap(emulator, 31, 149)
    def uploaded():
        file = shares[folder] / "from-palm.bin"
        partial = shares[folder] / "fragmented.bin"
        empty = shares[folder] / "empty.txt"
        return (file.is_file() and file.read_bytes() == payload and
                partial.is_file() and partial.read_bytes() == fragmented and
                tracked.is_file() and tracked.read_bytes() == original and
                empty.is_file() and empty.stat().st_size == 0 and
                (shares[folder] / "same.txt").read_bytes() == b"edited on Palm\n")
    until(uploaded, args.timeout, "Stock Syncthing did not receive the new and edited Palm files")
    if (shares[folder] / "._same.txt").exists():
        raise RuntimeError("The Palm published a Finder sidecar")
    files["from-palm.bin"] = payload
    files["fragmented.bin"] = fragmented
    files["same.txt"] = b"edited on Palm\n"
    files["empty.txt"] = b""
    screenshot(emulator, args.output, "send-receive-complete")
    # Edit the middle block of a tracked file without changing its length.
    palm_edit = edit_byte(original, 128 * 1024 + 13)
    changed_card = work / "renamed.img"
    emulator.require(f"save-sd {cli_path(changed_card)}", "wrote SD image to")
    with mount_card(changed_card, work / "mount"):
        local = work / "mount" / destination
        (local / "from-palm.bin").rename(local / "renamed.bin")
        (local / tracked.name).write_bytes(palm_edit)
        (local / ("._" + tracked.name)).unlink(missing_ok=True)
    launch_app(emulator, "Launcher")
    emulator.send("unmount", "no sd card mounted", timeout=1)
    emulator.send(f"mount {cli_path(changed_card)}", "sd card already mounted", timeout=2)
    time.sleep(2)
    launch_app(emulator, "PalmSyncthing")
    tap(emulator, 80, 24)
    tap(emulator, 22, 58)
    offset = server_log.stat().st_size
    tap(emulator, 31, 149)
    until(lambda: (shares[folder] / "renamed.bin").is_file() and
          (shares[folder] / "renamed.bin").read_bytes() == payload and
          not (shares[folder] / "from-palm.bin").exists(), args.timeout,
          "Stock Syncthing did not apply the Palm rename")
    until(lambda: tracked.is_file() and tracked.read_bytes() == palm_edit, args.timeout,
          "Stock Syncthing did not receive the Palm's middle-block edit")
    del files["from-palm.bin"]
    files["renamed.bin"] = payload
    screenshot(emulator, args.output, "send-receive-rename")
    # Issue the reverse rename from the desktop after the Palm session closes.
    wait_for_sync(server_log, offset, args.timeout)
    time.sleep(0.8)
    # A desktop change to the short last block must preserve the Palm edit.
    desktop_edit = edit_byte(palm_edit, len(palm_edit) - 1)
    tracked.write_bytes(desktop_edit)
    renamed = next(path for path in shares[folder].iterdir() if path.name.lower() == "renamed.bin")
    renamed.rename(shares[folder] / "desktop-renamed.bin")
    (shares[folder] / "fragmented.bin").unlink()
    scan = Request(f"http://127.0.0.1:{gui_port}/rest/db/scan?folder={folder}",
                   method="POST", data=b"", headers={"X-API-Key": api_key})
    with urlopen(scan, timeout=10):
        pass
    offset = server_log.stat().st_size
    tap(emulator, 80, 24)
    tap(emulator, 22, 58)
    tap(emulator, 31, 149)
    lines = wait_for_sync(server_log, offset, args.timeout)
    requested = block_requests(lines, folder, tracked.name)
    if requested != 1:
        raise RuntimeError(f"Expected one request for the edited tail block, got {requested}")
    time.sleep(0.8)
    archive = work / "removed-with-archive.img"
    emulator.require(f"save-sd {cli_path(archive)}", "wrote SD image to")
    with mount_card(archive, work / "mount", readonly=True):
        versions = work / "mount" / destination / ".stversions"
        if not any(path.is_file() and path.read_bytes() == payload for path in versions.glob("*/*")):
            raise RuntimeError("The Palm did not archive the desktop-deleted version")
        if (versions.parent / "fragmented.bin").exists():
            raise RuntimeError("The Palm did not apply the desktop deletion")
        if (versions.parent / tracked.name).read_bytes() != desktop_edit:
            raise RuntimeError("The Palm did not combine both edits to the tracked file")
    del files["renamed.bin"]
    files["desktop-renamed.bin"] = payload
    screenshot(emulator, args.output, "desktop-rename")
    # Recreate two deleted paths on the Palm. The old catalog digest still
    # matches renamed.bin, while from-palm.bin now has different contents.
    recreated = {"renamed.bin": payload, "from-palm.bin": b"new Palm copy\n"}
    # Recreate a third path independently on both sides. The Palm copy
    # matches the pre-deletion digest and must survive the desktop edit.
    desktop_copy = b"recreated on desktop\n"
    (shares[folder] / "fragmented.bin").write_bytes(desktop_copy)
    (shares[folder] / "same.txt").write_bytes(b"conflicting desktop edit\n")
    # The last download is now the common baseline. An edit near EOF must
    # protect the Palm copy even when the desktop changed the first block.
    desktop_conflict = edit_byte(desktop_edit, 0)
    palm_conflict = edit_byte(desktop_edit, len(desktop_edit) - 2)
    tracked.write_bytes(desktop_conflict)
    with urlopen(Request(scan.full_url, method="POST", data=b"",
                         headers={"X-API-Key": api_key}), timeout=10):
        pass
    conflicted = work / "conflicted.img"
    emulator.require(f"save-sd {cli_path(conflicted)}", "wrote SD image to")
    with mount_card(conflicted, work / "mount"):
        local_file = work / "mount" / destination / "same.txt"
        local_file.write_bytes(b"conflicting Palm edit\n")
        local_file.with_name("._same.txt").unlink(missing_ok=True)
        edits = {**recreated, "fragmented.bin": fragmented, tracked.name: palm_conflict}
        for name, data in edits.items():
            (local_file.parent / name).write_bytes(data)
            (local_file.parent / ("._" + name)).unlink(missing_ok=True)
    launch_app(emulator, "Launcher")
    emulator.send("unmount", "no sd card mounted", timeout=1)
    emulator.send(f"mount {cli_path(conflicted)}", "sd card already mounted", timeout=2)
    time.sleep(2)
    launch_app(emulator, "PalmSyncthing")
    offset = server_log.stat().st_size
    tap(emulator, 80, 24)
    tap(emulator, 22, 58)
    tap(emulator, 31, 149)
    lines = wait_for_sync(server_log, offset, args.timeout)
    if block_requests(lines, folder, tracked.name):
        raise RuntimeError("The Palm requested blocks for a conflicting tracked file")
    if tracked.read_bytes() != desktop_conflict:
        raise RuntimeError("The Palm overwrote the conflicting multi-block desktop edit")
    if (shares[folder] / "same.txt").read_bytes() != b"conflicting desktop edit\n":
        raise RuntimeError("A concurrent edit overwrote the desktop file")
    if (shares[folder] / "fragmented.bin").read_bytes() != desktop_copy:
        raise RuntimeError("A concurrent recreation overwrote the desktop file")
    for name, data in recreated.items():
        target = shares[folder] / name
        if not target.is_file() or target.read_bytes() != data:
            raise RuntimeError(f"The Palm did not republish recreated file {name}")
    files.update(recreated)
    files[tracked.name] = palm_conflict
    files["same.txt"] = b"conflicting Palm edit\n"
    screenshot(emulator, args.output, "send-receive-conflict")


def test_presence(args, emulator, work, palm_id, gui_port, api_key, shares, expected, server_log):
    output, timeout = args.output, args.timeout
    def api(path, method="GET", data=None):
        operation = Request(f"http://127.0.0.1:{gui_port}/rest/{path}",
                            headers={"X-API-Key": api_key, "Content-Type": "application/json"},
                            method=method, data=data)
        with urlopen(operation, timeout=10) as response:
            return response.read()

    def api_post(path):
        api(path, "POST", b"")

    request = Request(f"http://127.0.0.1:{gui_port}/rest/system/connections",
                      headers={"X-API-Key": api_key})

    def connection():
        try:
            with urlopen(request, timeout=2) as response:
                return json.load(response)["connections"][palm_id]
        except (URLError, TimeoutError):
            return None

    def check_state(connected, label):
        def matches():
            device = connection()
            if not device or device["connected"] != connected:
                return None
            if connected and device.get("startedAt", "0001").startswith("0001"):
                return None
            return device

        device = until(matches, timeout, f"{label}: expected connected={connected}")
        with (output / "presence-results.jsonl").open("a") as log:
            log.write(json.dumps({"check": label, "connected": device["connected"],
                                  **({key: device[key] for key in ("address", "startedAt")}
                                     if connected else {})}) + "\n")
        return device

    def same_session(device, initial, label):
        if (not device or not device["connected"] or
                any(device[key] != initial[key] for key in ("address", "startedAt"))):
            raise RuntimeError(f"{label}: Syncthing replaced or lost the live session")
        return device

    def folder_completion(folder):
        return json.loads(api(f"db/completion?device={palm_id}&folder={folder}"))

    def check_completion(label, timeout):
        def complete():
            for folder in expected:
                request = Request(
                    f"http://127.0.0.1:{gui_port}/rest/db/completion?device={palm_id}&folder={folder}",
                    headers={"X-API-Key": api_key})
                try:
                    with urlopen(request, timeout=2) as response:
                        status = json.load(response)
                except (URLError, TimeoutError):
                    return None
                if (status.get("completion") != 100 or status.get("needItems") != 0
                        or status.get("remoteState") != "valid"):
                    return None
            return True
        until(complete, timeout, label)
        with (output / "presence-results.jsonl").open("a") as log:
            log.write(json.dumps({"check": label, "completion": 100}) + "\n")

    time.sleep(2)
    check_state(False, "off by default")
    if args.live_scan_test:
        # Enable Send & Receive via its preview and archive the first remote
        # revision. Restore as Copy will then make a real on-Palm edit while
        # the same TLS session stays open, without swapping the SD image.
        tap(emulator, 80, 24)
        tap(emulator, 29, 58)
        tap(emulator, 62, 43)
        tap(emulator, 75, 57)
        tap(emulator, 118, 132)
        tap(emulator, 109, 100)  # Trash Can versioning
        tap(emulator, 24, 149)
        tap(emulator, 31, 149)  # Sync Folder preview
        time.sleep(9)
        screenshot(emulator, output, "scheduled-scan-preview")
        tap(emulator, 32, 147)  # Enable Send & Receive
        time.sleep(2)
        check_state(False, "two-way preview closed")

    tap(emulator, 131, 24)  # Devices
    time.sleep(1)
    tap(emulator, 131, 24)  # Also works if the preview return consumed the first tap.
    screenshot(emulator, output, "before-enable-live")
    tap(emulator, 12, 149)  # Stay connected while open
    check_completion("initial sync is up to date on the desktop", timeout)
    initial = check_state(True, "automatic initial sync complete")
    first_pass = time.monotonic()
    image = work / "initial.img"
    emulator.require(f"save-sd {cli_path(image)}", "wrote SD image to")
    with mount_card(image, work / "mount", readonly=True):
        verify_files(work / "mount", expected)
        first, _ = index_checkpoint(work / "mount", expected["test-a"][0])
    time.sleep(1)
    screenshot(emulator, output, "presence-connected")
    if args.conflict_test:
        expected["test-a"][1]["local-conflict.txt"] = b"Palm-only bytes"
        (shares["test-a"] / "local-conflict.txt").write_bytes(b"Desktop version")
        (shares["test-a"] / "skip-link").symlink_to("same.txt")
        api_post("db/scan?folder=test-a")
        modified = work / "local-conflict.img"
        shutil.copyfile(image, modified)
        with mount_card(modified, work / "mount"):
            file = work / "mount" / expected["test-a"][0] / "local-conflict.txt"
            file.write_bytes(b"Palm-only bytes")
            (file.parent / ("._" + file.name)).unlink(missing_ok=True)
        # The card test covers physical removal. This fixture swaps the image
        # after the retained session is closed, then tests the conflict UI.
        tap(emulator, 12, 149)
        check_state(False, "disconnected before editing the SD fixture")
        emulator.send("unmount", "no sd card mounted", timeout=1)
        emulator.send(f"mount {cli_path(modified)}", "sd card already mounted", timeout=1)
        until(lambda: emulator.send("automation-status", "automation ready", 1),
              35, "Palm OS did not settle after reinserting the card")
        if args.initial_tap:
            time.sleep(2)
            emulator.require(f"tap {args.initial_tap[0]} {args.initial_tap[1]}", "tap queued")
            time.sleep(1)
        launch_app(emulator, "PalmSyncthing")
        tap(emulator, 132, 24)  # Devices
        device = connection()
        if device and device["connected"]:
            tap(emulator, 12, 149)  # Disable presence if it was restored by the emulator
        check_state(False, "ready for manual conflict check")
        tap(emulator, 80, 24)
        sync_all(emulator, server_log, timeout)
        tap(emulator, 80, 24)
        tap(emulator, 38, 58)
        tap(emulator, 108, 43)
        screenshot(emulator, output, "conflict-and-skip-report")
        tap(emulator, 132, 149)  # Down
        screenshot(emulator, output, "conflict-and-skip-scrolled")
        tap(emulator, 25, 149)  # Done
        return
    if args.controls_test:
        # Leave only preference index 1 on the live connection. Its live
        # slot is 0, so a manual rescan must translate the index correctly.
        tap(emulator, 80, 24)  # Folders
        tap(emulator, 38, 58)  # First shared folder
        tap(emulator, 62, 43)  # Edit
        tap(emulator, 18, 132)  # Auto sync off for the first folder
        screenshot(emulator, output, "manual-only-folder")
        tap(emulator, 24, 149)  # Save
        for folder in expected:
            data = random.Random(folder).randbytes(2 * 1024 * 1024)
            expected[folder][1]["pending.bin"] = data
            (shares[folder] / "pending.bin").write_bytes(data)
            api_post(f"db/scan?folder={folder}")
        tap(emulator, 27, 24)  # Sync
        # Editing the folder configuration reconnects; its next delta starts the transfer.
        def started_sync():
            device = connection()
            return device and device["connected"] and device["address"] != initial["address"] and (
                folder_completion("test-b").get("remoteState") == "valid")

        def complete(folder):
            state = folder_completion(folder)
            return state.get("remoteState") == "valid" and state.get("needItems") == 0

        until(started_sync, 100, "The next automatic run did not start")
        tap(emulator, 88, 149)  # Stop
        screenshot(emulator, output, "auto-sync-paused")
        time.sleep(3)
        tap(emulator, 109, 149)  # Resume Auto
        until(lambda: complete("test-b"), timeout, "Automatic sync did not resume")
        partial = work / "manual-only.img"
        emulator.require(f"save-sd {cli_path(partial)}", "wrote SD image to")
        with mount_card(partial, work / "mount", readonly=True):
            if (work / "mount" / expected["test-a"][0] / "pending.bin").exists():
                raise RuntimeError("Automatic sync downloaded into the manual-only folder")
        time.sleep(2)  # Let the active automatic pass finish and show its buttons.
        resumed = check_state(True, "connected after resuming automatic sync")
        tap(emulator, 80, 24)  # Folders
        tap(emulator, 36, 72)  # Second folder, the only live slot
        tap(emulator, 36, 149)  # Sync Folder
        time.sleep(3)
        same_session(connection(), resumed, "manual rescan of second folder")
        tap(emulator, 80, 24)  # Folders
        tap(emulator, 36, 58)  # First folder, manual only
        tap(emulator, 36, 149)  # Sync Folder
        def installed():
            emulator.require(f"save-sd {cli_path(partial)}", "wrote SD image to")
            with mount_card(partial, work / "mount", readonly=True):
                target = work / "mount" / expected["test-a"][0] / "pending.bin"
                if not target.is_file() or any(journal_leftovers(target.parent)):
                    return False
                verify_files(work / "mount", expected)
                return True

        until(installed, timeout, "Manual-only folder did not finish syncing")
        check_state(True, "live connection restored after manually syncing a folder")
        return
    if args.serve_test:
        # A receive-only desktop keeps the global version when its local copy is
        # deleted. Revert must fetch it from the Palm, its only connected peer.
        api("config/folders/test-b", "PATCH", b'{"type":"receiveonly"}')
        target = shares["test-b"] / "nested/data.bin"
        data = expected["test-b"][1]["nested/data.bin"]
        blocks = (len(data) + 131071) // 131072

        def downloaded_from_peer():
            with server_log.open() as log:
                log.seek(log_start)
                return re.search(r"Synced file .*file.name=nested/data.bin .*blocks.local=0 blocks.download=([0-9]+)",
                                 log.read())

        with (output / "serve-results.csv").open("w", newline="") as report:
            writer = csv.writer(report)
            writer.writerow(("run", "device", "index_files", "blocks", "bytes", "host_seconds", "kib_per_second"))
            for run in range(1, args.serve_runs + 1):
                target.unlink()
                api_post("db/scan?folder=test-b&sub=nested/data.bin")
                changed = json.loads(api("db/localchanged?folder=test-b"))["files"]
                if not any(file["name"] == "nested/data.bin" and file["deleted"] for file in changed):
                    raise RuntimeError("Desktop did not record the local deletion")
                log_start = server_log.stat().st_size
                started = time.monotonic()
                api_post("db/revert?folder=test-b")
                until(lambda: target.is_file() and target.read_bytes() == data, timeout,
                      "Syncthing could not restore the deleted desktop file from the Palm")
                elapsed = time.monotonic() - started
                transfer = until(downloaded_from_peer, 5, "Syncthing did not log a download from the Palm")
                if int(transfer[1]) != blocks:
                    raise RuntimeError(f"Expected {blocks} blocks from the Palm, got {transfer[1]}")
                label = f"restored the desktop file from verified SD blocks, run {run}"
                same_session(check_state(True, label), initial, label)
                rate = len(data) / (1024 * elapsed)
                writer.writerow((run, args.device, len(expected["test-b"][1]), blocks, len(data),
                                 round(elapsed, 3), round(rate, 2)))
                report.flush()
                print(f"Palm upload {run}/{args.serve_runs}: {elapsed:.2f} s, {rate:.2f} KiB/s", flush=True)
        return
    if args.power_test:
        emulator.require("press-power", "power button queued")
        until(lambda: emulator.send("display-status", "display off", 1), 20, "Palm did not sleep")
        # The previous key is still held briefly after the panel goes dark.
        time.sleep(1)
        emulator.require("press-power", "power button queued")
        until(lambda: emulator.send("display-status", "display on", 1), 35, "Palm did not wake")
        screenshot(emulator, output, "after-wake")
        if args.initial_tap:
            # TX ROMs that restart on wake return to the startup preferences form.
            until(lambda: emulator.send("automation-status", "automation ready", 1),
                  35, "Palm OS did not settle after wake")
            time.sleep(2)
            device = connection()
            if not device or not device["connected"]:
                emulator.require(f"tap {args.initial_tap[0]} {args.initial_tap[1]}", "tap queued")
                time.sleep(1)
                launch_app(emulator, "PalmSyncthing")
                check_completion("up to date after wake-triggered restart", timeout)
                return
        check_state(True, "connected after wake")
        check_completion("up to date after wake", timeout)
        return
    if args.card_test:
        emulator.send("unmount", "no sd card mounted", timeout=1)
        until(lambda: (device := connection()) and
              (not device["connected"] or device["address"] != initial["address"]),
              20, "Palm kept serving the removed card's index")
        screenshot(emulator, output, "card-ejected")
        with (output / "presence-results.jsonl").open("a") as log:
            log.write(json.dumps({"check": "advertised session closed on SD ejection"}) + "\n")
        emulator.send(f"mount {cli_path(image)}", "sd card already mounted", timeout=1)
        until(lambda: emulator.send("automation-status", "automation ready", 1),
              30, "Palm OS did not settle after reinserting the card")
        if args.initial_tap:
            time.sleep(2)
            emulator.require(f"tap {args.initial_tap[0]} {args.initial_tap[1]}", "tap queued")
            time.sleep(1)
        launch_app(emulator, "PalmSyncthing")
        check_completion("up to date after reinserting SD card", timeout)
        initial = check_state(True, "connected after reinserting SD card")
        screenshot(emulator, output, "card-reinserted")
    # Keep the frontmost app idle longer than the keepalive interval.
    time.sleep(35)
    same_session(check_state(True, "connected after idle"), initial, "idle")
    screenshot(emulator, output, "presence-idle")
    new_bytes = random.Random(79).randbytes(2 * 1024 * 1024)
    (shares["test-a"] / "automatic.bin").write_bytes(new_bytes)
    expected["test-a"][1]["automatic.bin"] = new_bytes
    # Deliver a second folder's delta while the download may still be active.
    second = b"Desktop update to the other share.\n"
    (shares["test-b"] / "automatic.txt").write_bytes(second)
    expected["test-b"][1]["automatic.txt"] = second
    if args.compression == "metadata":
        for i in range(12):
            name = f"automatic-metadata-{i:02}.txt"
            (shares["test-a"] / name).write_bytes(b"")
            expected["test-a"][1][name] = b""
    original = expected["test-a"][1]["same.txt"]
    if args.live_scan_test:
        replacement = b"New desktop revision used for version restore.\n"
        (shares["test-a"] / "same.txt").write_bytes(replacement)
        expected["test-a"][1]["same.txt"] = replacement
    before_update = check_state(True, "before desktop update")
    same_session(before_update, initial, "before desktop index update")
    log_start = server_log.stat().st_size
    api_post("db/scan?folder=test-a")
    def pending():
        same_session(connection(), initial, "while processing desktop index")
        return folder_completion("test-a")["needBytes"] >= len(new_bytes)

    until(pending, 15, "Syncthing did not show the desktop update pending")
    same_session(check_state(True, "during desktop update"), initial, "during desktop update")
    api_post("db/scan?folder=test-b")
    check_completion("automatic update is up to date on the desktop", 100)
    same_session(check_state(True, "after desktop update"), initial, "after desktop update")
    with server_log.open() as log:
        log.seek(log_start)
        messages = log.read()
        if "Established secure connection" in messages:
            raise RuntimeError("Desktop logged another TLS handshake during the update")
        if args.compression == "metadata":
            if not re.search(r"message \(\d+ uncompressed\)", messages):
                raise RuntimeError("Syncthing did not send compressed metadata during live sync")
            with (output / "presence-results.jsonl").open("a") as results:
                results.write(json.dumps({"check": "desktop sent compressed metadata for live update",
                                          "compression": "metadata"}) + "\n")
    image = work / "automatic-update.img"
    emulator.require(f"save-sd {cli_path(image)}", "wrote SD image to")
    with mount_card(image, work / "mount", readonly=True):
        verify_files(work / "mount", expected)
        updated, slots = index_checkpoint(work / "mount", expected["test-a"][0])
        if slots != 2 or updated[0] <= first[0] or updated[1] != first[1] or updated[2] <= first[2]:
            raise RuntimeError("The automatic update did not advance the existing SD index")
    if args.live_scan_test:
        tap(emulator, 80, 24)
        tap(emulator, 29, 58)
        tap(emulator, 135, 43)
        tap(emulator, 30, 35)
        emulator.require("type-text same.txt", "text queued")
        time.sleep(3)
        tap(emulator, 34, 52)
        tap(emulator, 29, 107)
        emulator.require("type-text from-palm.txt", "text queued")
        time.sleep(4)
        tap(emulator, 45, 149)
        screenshot(emulator, output, "scheduled-scan-restored")
        tap(emulator, 24, 147)  # Dismiss the success alert
        tap(emulator, 114, 149)  # Back
        expected["test-a"][1]["from-palm.txt"] = original
        restored = work / "restore-before-scan.img"
        emulator.require(f"save-sd {cli_path(restored)}", "wrote SD image to")
        with mount_card(restored, work / "mount", readonly=True):
            verify_files(work / "mount", expected)
        received = shares["test-a"] / "from-palm.txt"
        def uploaded():
            same_session(connection(), initial, "waiting for the five-minute Palm scan")
            return received.is_file() and received.read_bytes() == original

        if uploaded():
            raise RuntimeError("The Palm edit uploaded before the scheduled scan")
        # Avoid Palm OS auto-off while waiting, without triggering any sync control.
        started = time.monotonic()
        while not uploaded() and time.monotonic() - started < 350:
            tap(emulator, 81, 24)  # Folders, already selected
            time.sleep(4)
        if not uploaded():
            raise TimeoutError("The five-minute Palm scan did not upload the restored file")
        elapsed = round(time.monotonic() - first_pass, 1)
        if not 280 <= elapsed <= 390:
            raise RuntimeError(f"Expected the first scheduled upload near five minutes, got {elapsed}s")
        with (output / "presence-results.jsonl").open("a") as log:
            log.write(json.dumps({"check": "scheduled Palm upload", "elapsedSeconds": elapsed}) + "\n")
        same_session(check_state(True, "after scheduled Palm upload"), initial, "Palm scan")
        check_completion("up to date after the scheduled Palm scan", timeout)
        with server_log.open() as log:
            log.seek(log_start)
            if "Established secure connection" in log.read():
                raise RuntimeError("Desktop logged another TLS handshake during the Palm scan")
        launch_app(emulator, "Launcher")
        check_state(False, "disconnected after the scheduled scan when quitting")
        return
    tap(emulator, 132, 24)  # Devices
    tap(emulator, 12, 149)  # Disable the option
    check_state(False, "disconnected when disabled")
    time.sleep(1)
    tap(emulator, 132, 24)  # Restore the Devices tab if Palm OS redrew it.
    tap(emulator, 12, 149)
    check_state(True, "connected when re-enabled")
    launch_app(emulator, "Launcher")
    check_state(False, "disconnected after quitting")
    launch_app(emulator, "PalmSyncthing")
    check_completion("up to date after reopening", timeout)
    check_state(True, "automatically synced after reopening")
    open_settings(emulator)
    check_state(False, "disconnected in peer settings")
    time.sleep(1)  # The disconnect can be visible before the form is ready.
    tap(emulator, 24, 149)  # Done
    check_completion("both folders ready after settings", timeout)
    before_sync = check_state(True, "reconnected after settings")
    tap(emulator, 80, 24)  # Folders
    tap(emulator, 115, 149)  # Sync All
    time.sleep(3)
    check_completion("up to date after manual Sync All", timeout)
    same_session(check_state(True, "after manual Sync All"), before_sync, "manual Sync All")
    api_post(f"system/pause?device={palm_id}")
    check_state(False, "desktop dropped connection")
    api_post(f"system/resume?device={palm_id}")
    check_state(True, "recovered after desktop disconnected")
    launch_app(emulator, "Launcher")
    check_state(False, "disconnected after quitting following sync")
    if args.browse:
        launch_app(emulator, "PalmSyncthing")
        time.sleep(1)
        tap(emulator, 132, 24)  # Devices
        tap(emulator, 12, 149)  # Disable auto sync before editing
        check_state(False, "idle connection disabled for folder management")
        tap(emulator, 80, 24)  # Folders
        tap(emulator, 62, 43)  # Edit
        tap(emulator, 126, 149)  # Remove
        tap(emulator, 25, 148)  # Confirm
        screenshot(emulator, output, "folder-removed")
        tap(emulator, 132, 24)  # Devices
        tap(emulator, 109, 43)  # Forget
        tap(emulator, 25, 148)  # Confirm
        screenshot(emulator, output, "device-forgotten")


def make_card(args, work, home, port):
    card = work / "card.dmg"
    subprocess.run(["hdiutil", "create", "-size", "64m", "-fs", "MS-DOS FAT16",
                    "-volname", "PALMSYNC", "-layout", "MBRSPUD", card],
                   check=True, stdout=subprocess.DEVNULL, timeout=30)
    if not args.discovery:
        with mount_card(card, work / "mount"):
            subprocess.run([sys.executable, ROOT / "tools/export_peer.py", work / "mount",
                            "127.0.0.1", "--port", str(port), "--home", home,
                            "--syncthing", args.syncthing], check=True,
                           stdout=subprocess.DEVNULL, timeout=30)
    return card


def run(args, work, emulator, port, startup_card, desktop_identity):
    output = args.output
    until(lambda: emulator.send("automation-status", "automation ready", 1), 30,
          "Palm OS did not become ready")
    time.sleep(3)
    if args.initial_tap:
        x, y = args.initial_tap
        emulator.require(f"tap {x} {y}", "tap queued")
        time.sleep(1)
    # Remove any card remembered by the supplied emulator session.
    if not startup_card:
        emulator.send("unmount", "no sd card mounted", timeout=1)
    launch_app(emulator, "Launcher")
    for prc in (args.library, args.upgrade_from or args.prc):
        command = f"install {cli_path(prc)}"
        until(lambda: emulator.send(command, "installation successful", 2),
              30, f"Could not install {prc.name}")
    launch_app(emulator, "PalmSyncthing")
    time.sleep(1.5)
    if args.stylus:
        collect_stylus(emulator, output, "first-seed", args.device)
    palm_id = get_palm_id(emulator, output)
    if args.device_name:
        set_test_device_name(emulator, output)

    home, mount = work / "syncthing", work / "mount"
    shares = make_shares(work)
    expected = {folder: (dest, files.copy()) for folder, (dest, files) in FOLDERS.items()}
    if args.serve_test:
        # Exceed the old 28-block limit and the Palm's outbound index buffer.
        data = random.Random(0).randbytes(48 * 131072 + 257)
        expected["test-b"][1]["nested/data.bin"] = data
        (shares["test-b"] / "nested/data.bin").write_bytes(data)
        for i in range(args.serve_index_files):
            name = f"file{i:04d}.txt"
            content = f"Index fixture {i}\n".encode()
            expected["test-b"][1][name] = content
            (shares["test-b"] / name).write_bytes(content)
    configure_syncthing(args.syncthing, home, palm_id, port, shares, desktop_identity)
    if args.compression == "metadata":
        config_path = home / "config.xml"
        config = ET.parse(config_path)
        config.getroot().find(f"device[@id='{palm_id}']").set("compression", "metadata")
        config.write(config_path, encoding="utf-8")
    if args.presence or args.versioning or args.send_receive or args.delta_test:
        path = home / "config.xml"
        config = ET.parse(path)
        gui = config.getroot().find("gui")
        gui_port = loopback_port()
        gui.set("enabled", "true")
        gui.find("address").text = f"127.0.0.1:{gui_port}"
        api_key = gui.findtext("apikey")
        if args.send_receive or args.live_scan_test:
            config.getroot().find("folder[@id='test-a']").set("type", "sendreceive")
        config.write(path, encoding="utf-8")
    if args.discovery:
        path = home / "config.xml"
        config = ET.parse(path)
        options = config.getroot().find("options")
        options.find("listenAddress").text = f"tcp4://{local_ipv4()}:{port}"
        options.find("localAnnounceEnabled").text = "true"
        config.write(path, encoding="utf-8")
    if not startup_card:
        card = make_card(args, work, home, port)
        emulator.send(f"mount {cli_path(card)}", "CMD5", 3)
        time.sleep(2)
        # Inserting the card can switch to the launcher.
        launch_app(emulator, "PalmSyncthing")
        time.sleep(1)
    if not args.discovery:
        import_settings(emulator, output)
    if args.stylus:
        if args.discovery:
            launch_app(emulator, "Launcher")
            launch_app(emulator, "PalmSyncthing")
            time.sleep(1)
        if get_palm_id(emulator, output) != palm_id:
            raise RuntimeError("The Palm Device ID changed after relaunch")
        if not args.reuse_stylus_seed:
            collect_stylus(emulator, output, "second-seed", args.device)
    server_log = output / "syncthing.log"
    if args.discovery:
        open_settings(emulator)
        tap(emulator, 110, 38)  # Find LAN peers
    elif not args.browse:
        add_folders(emulator)
        screenshot(emulator, output, "folders")
    env = None
    if args.compression == "metadata" or args.delta_test or args.send_receive:
        env = {**os.environ, "STTRACE": "protocol"}
    with server_log.open("w") as log:
        server = subprocess.Popen([args.syncthing, "serve", f"--home={home}",
                                   "--no-browser", "--no-restart", "--no-upgrade"],
                                  stdout=log, stderr=log, env=env)
        try:
            until(lambda: server_log.read_text().count("Completed initial scan") >= len(FOLDERS),
                  30, "Syncthing did not scan all test folders")
            if args.discovery:
                # The fresh Syncthing process announces when its listener is ready.
                time.sleep(5)
                screenshot(emulator, output, "discovered-peers")
                tap(emulator, 60, 40)  # First peer
                screenshot(emulator, output, "confirm-peer")
                tap(emulator, 29, 146)  # Use peer
                screenshot(emulator, output, "discovered-settings")
                tap(emulator, 24, 149)  # Done
                add_folders(emulator)
                screenshot(emulator, output, "folders")
            elif args.browse:
                add_folders(emulator, browse=True)
                screenshot(emulator, output, "offered-folders-configured")
            if args.upgrade_from and args.delta_test != "power":
                sync_all(emulator, server_log, args.timeout)
                before = work / "before-upgrade.img"
                emulator.require(f"save-sd {cli_path(before)}", "wrote SD image to")
                with mount_card(before, mount, readonly=True):
                    verify_files(mount, expected)
                launch_app(emulator, "Launcher")
                emulator.require(f"install {cli_path(args.prc)}", "installation successful")
                launch_app(emulator, "PalmSyncthing")
                if get_palm_id(emulator, output) != palm_id:
                    raise RuntimeError("The Palm Device ID changed after upgrade")
                tap(emulator, 80, 24)  # Folders
                screenshot(emulator, output, "upgraded-folders")
                (output / "upgrade-result.txt").write_text(
                    "Verified SD bytes before upgrade and the same Device ID after upgrade.\n")
            if args.delta_test == "power":
                test_interrupted_patch(args, emulator, work, server_log, shares, expected, gui_port, api_key)
            elif args.delta_test:
                test_delta(args, emulator, work, server_log, shares, expected, gui_port, api_key)
            elif args.versioning:
                test_versioning(args, emulator, work, server_log, shares, expected, gui_port, api_key)
            elif args.send_receive:
                test_send_receive(args, emulator, work, server_log, shares, expected, gui_port, api_key)
            elif args.presence:
                test_presence(args, emulator, work, palm_id, gui_port, api_key, shares, expected, server_log)
            else:
                sync_all(emulator, server_log, args.timeout)
            if args.device_name and 'remote.name="Palm TX Test"' not in server_log.read_text():
                raise RuntimeError("Syncthing did not receive the configured Palm device name")
            result = work / "result.img"
            emulator.require(f"save-sd {cli_path(result)}", "wrote SD image to")
            with mount_card(result, mount, readonly=True):
                verify_files(mount, expected)
            # The peer can log BEP Close before the Palm redraws the summary.
            screenshot(emulator, output, "sync-all")
        finally:
            stop(server)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emulator", type=Path, required=True, help="CloudpilotEmu cp-uarm binary")
    parser.add_argument("--syncthing", type=Path, required=True, help="stock Syncthing binary")
    parser.add_argument("--device", choices=("e2", "tx", "zire72"), default="e2")
    parser.add_argument("--initial-tap", nargs=2, type=int, metavar=("X", "Y"),
                        help="dismiss a known startup dialog using emulator coordinates")
    parser.add_argument("--session", type=Path, required=True, help="initialized, unpaired session")
    parser.add_argument("--prc", type=Path, required=True, help="PalmSyncthing PRC")
    parser.add_argument("--upgrade-from", type=Path,
                        help="start on an older PRC and upgrade before the final sync or offline patch recovery")
    parser.add_argument("--library", type=Path, required=True, help="ARM PalmTLS TLS 1.3 PRC")
    parser.add_argument("--stylus", action="store_true",
                        help="collect stylus input using ordinary app and TLS builds")
    parser.add_argument("--reuse-stylus-seed", action="store_true",
                        help="require sync after relaunch without a second drawing")
    parser.add_argument("--compression", choices=("never", "metadata"), default="never",
                        help="set the desktop's compression mode for the Palm")
    parser.add_argument("--presence", action="store_true",
                        help="verify foreground idle connection state via Syncthing's GUI API")
    parser.add_argument("--live-scan-test", action="store_true",
                        help="exercise the real five-minute Palm scan with --presence")
    parser.add_argument("--power-test", action="store_true",
                        help="exercise emulator power-off/wake with --presence")
    parser.add_argument("--serve-test", action="store_true",
                        help="restore a deleted desktop file from the Palm with --presence")
    parser.add_argument("--serve-runs", type=int, default=1,
                        help="repeat --serve-test transfers on the same connection")
    parser.add_argument("--serve-index-files", type=int, default=0,
                        help="extra small files to index in the --serve-test folder")
    parser.add_argument("--conflict-test", action="store_true",
                        help="exercise a named SD conflict and a skipped symlink with --presence")
    parser.add_argument("--controls-test", action="store_true",
                        help="exercise Stop, Resume Auto, and a manual-only folder with --presence")
    parser.add_argument("--card-test", action="store_true",
                        help="exercise SD ejection and reinsertion with --presence")
    parser.add_argument("--browse", action="store_true",
                        help="select offered folders on the Palm after SD peer import")
    parser.add_argument("--discovery", action="store_true",
                        help="select a peer announced by stock Syncthing instead of importing SD settings")
    parser.add_argument("--versioning", action="store_true",
                        help="verify archive retention and restoring a copy")
    parser.add_argument("--versioning-mode", choices=("trash", "simple", "staggered"), default="simple")
    parser.add_argument("--device-name", action="store_true",
                        help="verify stock Syncthing receives the persisted Palm name")
    parser.add_argument("--send-receive", action="store_true",
                        help="verify preview and actual uploads to stock Syncthing")
    deltas = parser.add_mutually_exclusive_group()
    deltas.add_argument("--delta-test", action="store_const", const="versioned",
                        help="verify changed-block downloads, archives, and local edit protection")
    deltas.add_argument("--inplace-test", dest="delta_test", action="store_const", const="inplace",
                        help="verify sparse edits keep the FAT allocation and preserve local conflicts")
    deltas.add_argument("--inplace-power-test", dest="delta_test", action="store_const", const="power",
                        help="interrupt an E2 emulator during a write and verify offline SD recovery")
    parser.add_argument("--output", type=Path, help="new directory for logs and screenshots")
    parser.add_argument("--timeout", type=int, help="sync timeout in seconds (600 for --serve-test, otherwise 60)")
    args = parser.parse_args()
    if platform.system() != "Darwin" or not shutil.which("swift"):
        parser.error("this runner uses macOS hdiutil and the Swift command line tools")
    if args.reuse_stylus_seed and not args.stylus:
        parser.error("--reuse-stylus-seed requires --stylus")
    scenarios = sum((args.serve_test, args.power_test, args.card_test, args.controls_test, args.conflict_test,
                     args.live_scan_test))
    if scenarios and not args.presence:
        parser.error("the selected scenarios require --presence")
    if args.serve_runs < 1 or args.serve_index_files < 0:
        parser.error("--serve-runs must be positive and --serve-index-files must be nonnegative")
    if (args.serve_runs != 1 or args.serve_index_files) and not args.serve_test:
        parser.error("--serve-runs and --serve-index-files require --serve-test")
    if args.serve_test and (args.versioning or args.send_receive):
        parser.error("run --serve-test separately from --versioning and --send-receive")
    if scenarios > 1:
        parser.error("run the selected scenarios separately")
    if args.delta_test and (args.presence or args.versioning or args.send_receive or
                            (args.upgrade_from and args.delta_test != "power")):
        parser.error("run a delta test separately from other sync scenarios")
    if args.delta_test == "power" and args.device != "e2":
        parser.error("--inplace-power-test requires an E2 session")
    if args.upgrade_from:
        args.upgrade_from = args.upgrade_from.resolve()
        if not args.upgrade_from.is_file() or args.browse or args.discovery:
            parser.error("--upgrade-from requires a previous PRC and SD peer setup without --browse")
    if args.presence and args.discovery:
        parser.error("--presence uses the SD peer setup")
    if args.browse and args.discovery:
        parser.error("--browse uses the SD peer setup")
    if args.timeout is None:
        args.timeout = 600 if args.serve_test else 60
    elif args.timeout < 1:
        parser.error("timeout must be positive")
    for key in ("emulator", "syncthing", "session", "prc", "library"):
        value = getattr(args, key)
        if key in ("emulator", "syncthing") and value.parent == Path("."):
            value = Path(shutil.which(str(value)) or value)
        path = value.resolve()
        if not path.is_file():
            parser.error(f"missing --{key}: {path}")
        setattr(args, key, path)
    if args.output is None:
        build = ROOT / "build"
        build.mkdir(exist_ok=True)
        args.output = Path(tempfile.mkdtemp(prefix="emulator-test-", dir=build))
    else:
        args.output = args.output.resolve()
        args.output.mkdir(parents=True, exist_ok=False)
    print(f"Emulator test artifacts: {args.output}", flush=True)
    # Resolve the workspace path through macOS's /var symlink before mounting.
    with tempfile.TemporaryDirectory(prefix="palmsyncthing-test-") as temporary:
        work = Path(temporary).resolve()
        session = work / "palm.img"
        shutil.copyfile(args.session, session)
        (work / "mount").mkdir()
        port = loopback_port()
        startup_card = desktop_identity = None
        if args.device == "tx":
            # The TX emulator can warm boot when a card is inserted after launch.
            if not args.discovery:
                desktop_identity = work / "desktop-identity"
                subprocess.run([args.syncthing, "generate", f"--home={desktop_identity}"],
                               check=True, stdout=subprocess.DEVNULL, timeout=30)
            startup_card = make_card(args, work, desktop_identity, port)
        sd_args = ["--sd", str(startup_card)] if startup_card else []
        with (args.output / "emulator.log").open("w", buffering=1) as log:
            emulator = Emulator([str(args.emulator), "--device", args.device, "--net-native",
                                 "--no-sound", "--mips", "300", *sd_args, str(session)], log)
            try:
                run(args, work, emulator, port, startup_card, desktop_identity)
            except Exception:
                with suppress(Exception):
                    screenshot(emulator, args.output, "failure")
                raise
            finally:
                emulator.close()
    setup = "Selected a LAN peer" if args.discovery else "Saved SD import"
    reseed = " after relaunch without redrawing" if args.reuse_stylus_seed else ""
    if args.delta_test == "power":
        print("PASS: Captured a partial write, recovered offline, and synced without a repeat download.")
    elif args.delta_test == "inplace":
        print("PASS: In-place edits, low space, full replacement fallback, block requests, and local conflicts.")
    elif args.delta_test:
        print("PASS: Verified delta block requests, SD contents, archived revisions, and local conflict.")
    elif args.send_receive:
        print("PASS: Preview, uploads, two-way block edits, renames, recreation, and conflict preservation.")
    elif args.versioning:
        print(f"PASS: {args.versioning_mode} retention and Restore as Copy.")
    elif args.serve_test:
        print(f"PASS: {setup}, verified both SD folders, and restored the desktop file from the Palm{reseed}.")
    elif args.conflict_test:
        print(f"PASS: {setup}, preserved the local file and skipped the symlink.")
    elif args.presence:
        print(f"PASS: {setup}, verified desktop completion and both SD folders{reseed}.")
    else:
        print(f"PASS: {setup} and verified both folders byte-for-byte over one TLS connection{reseed}.")


if __name__ == "__main__":
    main()
