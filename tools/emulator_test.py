#!/usr/bin/env python3
"""Exercise SD pairing import and multi-folder sync on an emulated Tungsten E2."""

import argparse
from contextlib import contextmanager, suppress
from pathlib import Path
import platform
import plistlib
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from benchmark import ROOT, Emulator, cli_path, configure_syncthing, stop, until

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
    # Palm resource coordinates are 160x160; the E2 emulator accepts 320x320.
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


def collect_stylus(emulator, output, label):
    open_settings(emulator)
    tap(emulator, 123, 93)  # Collect seed
    screenshot(emulator, output, f"{label}-warning")
    tap(emulator, 35, 146)  # Continue
    # A stroke command interpolates four events between each pair of points.
    # Allow for Palm OS coalescing move events within the gesture.
    loop = (86, 106, 234, 106, 234, 211, 86, 211)
    points = loop * 48 + loop[:2]
    emulator.require("stroke " + " ".join(map(str, points)), "stroke queued")
    time.sleep(21)
    screenshot(emulator, output, f"{label}-captured")
    tap(emulator, 28, 149)  # Use seed
    time.sleep(2)
    screenshot(emulator, output, f"{label}-accepted")
    tap(emulator, 24, 149)  # Done


def get_palm_id(emulator, output):
    open_settings(emulator)
    tap(emulator, 89, 149)  # Show ID QR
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


def import_settings(emulator, output):
    open_settings(emulator)
    tap(emulator, 124, 38)  # Import SD
    screenshot(emulator, output, "imported-settings")
    tap(emulator, 24, 149)  # Done
    # The subsequent transfer exercises the persisted credentials after a relaunch.
    emulator.require("launch Launcher", "launch successful")
    emulator.require("launch PalmSyncthing", "launch successful")
    time.sleep(1)


def add_folders(emulator):
    tap(emulator, 79, 24)  # Folders
    for folder_id, (destination, _) in FOLDERS.items():
        tap(emulator, 22, 43)  # Add
        tap(emulator, 28, 39)
        type_text(emulator, folder_id)
        tap(emulator, 40, 74)
        type_text(emulator, destination)
        tap(emulator, 62, 99)  # SD card popup
        tap(emulator, 80, 96)  # First card
        tap(emulator, 24, 149)  # Save


def sync_all(emulator, server_log, timeout):
    offset = server_log.stat().st_size

    def messages():
        with server_log.open("rb") as log:
            log.seek(offset)
            return log.read().decode("utf-8", errors="replace").splitlines()

    tap(emulator, 115, 149)  # Sync All on the Folders tab
    until(lambda: any("Lost device connection" in line and
                      "closed by remote: Sync complete" in line for line in messages()),
          timeout, "Sync All did not finish")
    lines = messages()
    connections = [line for line in lines if "Established secure connection" in line]
    if len(connections) != 1:
        raise RuntimeError(f"Expected one TLS connection for Sync All, found {len(connections)}")
    if not any("New device connection" in line and 'remote.client=PalmSyncthing' in line
               for line in lines):
        raise RuntimeError("Syncthing did not identify the connection as PalmSyncthing")


def verify_files(mount):
    for destination, files in FOLDERS.values():
        folder = mount / destination
        actual = {}
        for path in folder.rglob("*"):
            if path.is_file() and not path.name.upper().startswith("PSYNC."):
                actual[path.relative_to(folder).as_posix()] = path.read_bytes()
        if actual != files:
            missing = sorted(files.keys() - actual.keys())
            extra = sorted(actual.keys() - files.keys())
            different = sorted(name for name in files.keys() & actual.keys()
                               if files[name] != actual[name])
            raise RuntimeError(f"{destination}: missing {missing}, extra {extra}, "
                               f"different bytes {different}")


def run(args, work, emulator):
    output = args.output
    until(lambda: emulator.send("automation-status", "automation ready", 1), 30,
          "Palm OS did not become ready")
    time.sleep(3)
    # Remove any card remembered by the supplied emulator session.
    emulator.send("unmount", "no sd card mounted", timeout=1)
    emulator.require("launch Launcher", "launch successful")
    for prc in (args.library, args.prc):
        emulator.require(f"install {cli_path(prc)}", "installation successful")
    emulator.require("launch PalmSyncthing", "launch successful")
    time.sleep(1.5)
    if args.stylus:
        collect_stylus(emulator, output, "first-seed")
    palm_id = get_palm_id(emulator, output)

    home, mount = work / "syncthing", work / "mount"
    mount.mkdir()
    port = loopback_port()
    configure_syncthing(args.syncthing, home, palm_id, port, make_shares(work))
    card = work / "card.dmg"
    subprocess.run(["hdiutil", "create", "-size", "64m", "-fs", "MS-DOS FAT16",
                    "-volname", "PALMSYNC", "-layout", "MBRSPUD", card],
                   check=True, stdout=subprocess.DEVNULL, timeout=30)
    with mount_card(card, mount):
        subprocess.run([sys.executable, ROOT / "tools/export_peer.py", mount, "127.0.0.1",
                        "--port", str(port), "--home", home, "--syncthing", args.syncthing],
                       check=True, stdout=subprocess.DEVNULL, timeout=30)
    emulator.require(f"mount {cli_path(card)}", "CMD5")
    time.sleep(2)
    # Inserting the card can switch to the launcher.
    emulator.require("launch PalmSyncthing", "launch successful")
    time.sleep(1)
    import_settings(emulator, output)
    if args.stylus:
        if get_palm_id(emulator, output) != palm_id:
            raise RuntimeError("The Palm Device ID changed after relaunch")
        # The identity persists, but a fresh capture seeds this app launch.
        collect_stylus(emulator, output, "second-seed")
    add_folders(emulator)
    screenshot(emulator, output, "folders")

    server_log = output / "syncthing.log"
    with server_log.open("w") as log:
        server = subprocess.Popen([args.syncthing, "serve", f"--home={home}",
                                   "--no-browser", "--no-restart", "--no-upgrade"],
                                  stdout=log, stderr=log)
        try:
            until(lambda: server_log.read_text().count("Completed initial scan") >= len(FOLDERS),
                  30, "Syncthing did not scan all test folders")
            sync_all(emulator, server_log, args.timeout)
            result = work / "result.img"
            emulator.require(f"save-sd {cli_path(result)}", "wrote SD image to")
            with mount_card(result, mount, readonly=True):
                verify_files(mount)
            # The peer can log BEP Close before the Palm redraws the summary.
            screenshot(emulator, output, "sync-all")
        finally:
            stop(server)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emulator", type=Path, required=True, help="CloudpilotEmu cp-uarm binary")
    parser.add_argument("--syncthing", type=Path, required=True, help="stock Syncthing binary")
    parser.add_argument("--session", type=Path, required=True, help="initialized, unpaired E2 session")
    parser.add_argument("--prc", type=Path, required=True, help="PalmSyncthing PRC")
    parser.add_argument("--library", type=Path, required=True, help="ARM PalmTLS TLS 1.3 PRC")
    parser.add_argument("--stylus", action="store_true",
                        help="collect stylus input using ordinary app and TLS builds")
    parser.add_argument("--output", type=Path, help="new directory for logs and screenshots")
    parser.add_argument("--timeout", type=int, default=60, help="Sync All timeout in seconds")
    args = parser.parse_args()
    if platform.system() != "Darwin" or not shutil.which("swift"):
        parser.error("this runner uses macOS hdiutil and the Swift command line tools")
    if args.timeout < 1:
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
        session = work / "e2.img"
        shutil.copyfile(args.session, session)
        with (args.output / "emulator.log").open("w", buffering=1) as log:
            emulator = Emulator([str(args.emulator), "--device", "e2", "--net-native",
                                 "--no-sound", "--mips", "300", str(session)], log)
            try:
                run(args, work, emulator)
            except Exception:
                with suppress(Exception):
                    screenshot(emulator, args.output, "failure")
                raise
            finally:
                emulator.close()
    print("PASS: Saved SD import and verified both folders byte-for-byte over one TLS connection.")


if __name__ == "__main__":
    main()
