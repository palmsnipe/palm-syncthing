#!/usr/bin/env python3
"""Exercise peer setup and multi-folder sync on an emulated Palm OS 5 device."""

import argparse
from contextlib import contextmanager, suppress
import json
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
from urllib.error import URLError
from urllib.request import Request, urlopen
import xml.etree.ElementTree as ET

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
    # A foreground idle connection can resume just after the sync closes.
    end = next(i for i, line in enumerate(lines) if
               "Lost device connection" in line and "closed by remote: Sync complete" in line)
    lines = lines[:end]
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


def test_presence(emulator, output, palm_id, gui_port, api_key, server_log, timeout):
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
            log.write(json.dumps({"check": label, "connected": device["connected"]}) + "\n")
        return device

    time.sleep(2)
    check_state(False, "off by default")
    tap(emulator, 131, 24)  # Devices
    tap(emulator, 12, 149)  # Stay connected while open
    initial = check_state(True, "connected without syncing")
    time.sleep(1)
    screenshot(emulator, output, "presence-connected")
    # Keep the frontmost app idle longer than its nominal keepalive interval.
    time.sleep(35)
    idle = check_state(True, "connected after idle")
    if idle["address"] != initial["address"]:
        raise RuntimeError("The idle connection was replaced during the wait")
    screenshot(emulator, output, "presence-idle")
    tap(emulator, 12, 149)  # Disable the option
    check_state(False, "disconnected when disabled")
    tap(emulator, 12, 149)
    check_state(True, "connected when re-enabled")
    launch_app(emulator, "Launcher")
    check_state(False, "disconnected after quitting")
    launch_app(emulator, "PalmSyncthing")
    check_state(True, "reconnected after reopening")
    open_settings(emulator)
    check_state(False, "disconnected in peer settings")
    tap(emulator, 24, 149)  # Done
    before_sync = check_state(True, "reconnected after settings")
    tap(emulator, 80, 24)  # Folders
    sync_all(emulator, server_log, timeout)
    resumed = check_state(True, "idle connection resumed after sync")
    if resumed["address"] == before_sync["address"]:
        raise RuntimeError("The test did not observe a new idle session after sync")
    launch_app(emulator, "Launcher")
    check_state(False, "disconnected after quitting following sync")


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
    for prc in (args.library, args.prc):
        command = f"install {cli_path(prc)}"
        until(lambda: emulator.send(command, "installation successful", 2),
              30, f"Could not install {prc.name}")
    launch_app(emulator, "PalmSyncthing")
    time.sleep(1.5)
    if args.stylus:
        collect_stylus(emulator, output, "first-seed", args.device)
    palm_id = get_palm_id(emulator, output)

    home, mount = work / "syncthing", work / "mount"
    configure_syncthing(args.syncthing, home, palm_id, port, make_shares(work),
                        desktop_identity)
    if args.presence:
        path = home / "config.xml"
        config = ET.parse(path)
        gui = config.getroot().find("gui")
        gui_port = loopback_port()
        gui.set("enabled", "true")
        gui.find("address").text = f"127.0.0.1:{gui_port}"
        api_key = gui.findtext("apikey")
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
    else:
        add_folders(emulator)
        screenshot(emulator, output, "folders")
    with server_log.open("w") as log:
        server = subprocess.Popen([args.syncthing, "serve", f"--home={home}",
                                   "--no-browser", "--no-restart", "--no-upgrade"],
                                  stdout=log, stderr=log)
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
            if args.presence:
                test_presence(emulator, output, palm_id, gui_port, api_key, server_log, args.timeout)
            else:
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
    parser.add_argument("--device", choices=("e2", "tx", "zire72"), default="e2")
    parser.add_argument("--initial-tap", nargs=2, type=int, metavar=("X", "Y"),
                        help="dismiss a known startup dialog using emulator coordinates")
    parser.add_argument("--session", type=Path, required=True, help="initialized, unpaired session")
    parser.add_argument("--prc", type=Path, required=True, help="PalmSyncthing PRC")
    parser.add_argument("--library", type=Path, required=True, help="ARM PalmTLS TLS 1.3 PRC")
    parser.add_argument("--stylus", action="store_true",
                        help="collect stylus input using ordinary app and TLS builds")
    parser.add_argument("--reuse-stylus-seed", action="store_true",
                        help="require sync after relaunch without a second drawing")
    parser.add_argument("--presence", action="store_true",
                        help="verify foreground idle connection state via Syncthing's GUI API")
    parser.add_argument("--discovery", action="store_true",
                        help="select a peer announced by stock Syncthing instead of importing SD settings")
    parser.add_argument("--output", type=Path, help="new directory for logs and screenshots")
    parser.add_argument("--timeout", type=int, default=60, help="Sync All timeout in seconds")
    args = parser.parse_args()
    if platform.system() != "Darwin" or not shutil.which("swift"):
        parser.error("this runner uses macOS hdiutil and the Swift command line tools")
    if args.reuse_stylus_seed and not args.stylus:
        parser.error("--reuse-stylus-seed requires --stylus")
    if args.presence and args.discovery:
        parser.error("--presence uses the SD peer setup")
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
    print(f"PASS: {setup} and verified both folders byte-for-byte over one TLS connection"
          f"{reseed}.")


if __name__ == "__main__":
    main()
