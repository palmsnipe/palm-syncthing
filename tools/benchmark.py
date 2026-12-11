#!/usr/bin/env python3
"""Measure PalmSyncthing against a disposable local Syncthing instance on macOS."""
import argparse
import csv
import hashlib
import json
import platform
import queue
import random
import shutil
import statistics
import subprocess
import tempfile
import threading
import time
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RECORD = "PSYNC.BEN"
FIELDS = ("ticks_per_second", "setup_ticks", "tls_ticks", "index_ticks",
          "files_ticks", "total_ticks", "downloaded", "unchanged", "blocks", "bytes",
          "check_read_ticks", "check_sha256_ticks", "check_event_ticks", "check_reads",
          "download_tls_read_ticks", "download_sd_write_ticks", "download_sha256_ticks",
          "download_event_ticks", "download_publish_ticks",
          "file_ready_event_ticks", "file_blocked_event_ticks", "file_tls_stalls",
          # PalmTlsHandshakePhase enum order.
          "hs_other_ticks", "hs_context_ticks", "hs_trust_ticks", "hs_key_share_ticks",
          "hs_key_agreement_ticks", "hs_certificate_ticks", "hs_signature_ticks",
          "hs_kdf_ticks", "hs_finished_ticks", "hs_record_ticks", "hs_network_ticks",
          "hs_ticket_ticks", "hs_idle_ticks", "download_tls_read_calls",
          "post_tls_network_ticks", "post_tls_network_calls", "post_tls_record_ticks",
          "post_tls_record_calls", "post_tls_other_ticks")
SCAN_FIELDS = ("scan_ticks", "scan_read_ticks", "scan_hash_ticks", "scan_stage_ticks",
               "scan_compare_ticks", "scan_reads", "scan_bytes", "scanned_files",
               "local_open_ticks", "delete_ticks", "replay_ticks", "apply_ticks",
               "file_begin_ticks", "uploads")
SCHEMAS = {7: FIELDS, 8: FIELDS + SCAN_FIELDS, 9: FIELDS + SCAN_FIELDS + ("scan_index_ticks",)}


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def until(predicate, timeout, what):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.2)
    raise TimeoutError(what)


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


class Emulator:
    def __init__(self, command, log):
        self.process = subprocess.Popen(command, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        text=True, bufsize=1)
        self.messages = queue.Queue()
        self.log = log
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()

    def read(self):
        for line in self.process.stdout:
            self.log.write(line)
            self.messages.put(line)
        self.messages.put(None)

    def send(self, command, expected, timeout=10):
        self.process.stdin.write(command + "\n")
        self.process.stdin.flush()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = self.messages.get(timeout=deadline - time.monotonic())
            except queue.Empty:
                break
            if line is None:
                raise RuntimeError("emulator exited")
            if expected in line:
                return True
        return False

    def require(self, command, expected, timeout=10):
        if not self.send(command, expected, timeout):
            raise TimeoutError(f"emulator command timed out: {command}")

    def close(self):
        stop(self.process)
        self.reader.join()
        self.process.stdin.close()
        self.process.stdout.close()


def cli_path(path):
    if any(ch in str(path) for ch in ('"', "\r", "\n")):
        raise ValueError("emulator paths cannot contain quotes or line breaks")
    return f'"{path}"'


def make_share(share, workload="standard"):
    share.mkdir()
    if workload == "standard":
        sizes = {"large.bin": 2 * 1024 * 1024}
        sizes.update({f"notes/item-{i:02d}.txt": 4096 for i in range(16)})
    elif workload in ("many-files", "flat-files"):
        sizes = {(f"group-{i // 64:02d}/" if workload == "many-files" else "") +
                 f"item-{i:04d}.bin": 16384 for i in range(512)}
    elif workload == "two-block":
        sizes = {f"item-{i:02d}.bin": 256 * 1024 for i in range(32)}
    else:
        sizes = {f"item-{i:02d}.bin": 1024 * 1024 for i in range(8)}
    for i, (name, size) in enumerate(sizes.items()):
        path = share / name
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(random.Random(i).randbytes(size))
    return sizes


def make_config(args, home, share):
    configure_syncthing(args.syncthing, home, args.palm_id, args.port,
                        {args.folder: share}, args.desktop_identity, args.compression,
                        "sendreceive" if args.send_receive else "sendonly")


def configure_syncthing(binary, home, palm_id, port, shares, desktop_identity=None,
                        compression="never", folder_type="sendonly"):
    subprocess.run([binary, "generate", f"--home={home}"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=30)
    if desktop_identity is not None:
        for name in ("cert.pem", "key.pem"):
            shutil.copyfile(desktop_identity / name, home / name)
    desktop_id = subprocess.check_output(
        [binary, "device-id", f"--home={home}"], text=True, timeout=30).strip()
    path = home / "config.xml"
    doc = ET.parse(path)
    root = doc.getroot()
    for elem in list(root):
        if elem.tag in ("folder", "device"):
            root.remove(elem)
    for ident in (desktop_id, palm_id):
        device = ET.SubElement(root, "device", id=ident, compression=compression)
        ET.SubElement(device, "address").text = "dynamic"
    for folder_id, share in shares.items():
        folder = ET.SubElement(root, "folder", id=folder_id, path=str(share), type=folder_type,
                               fsWatcherEnabled="false")
        for ident in (desktop_id, palm_id):
            ET.SubElement(folder, "device", id=ident)
    root.find("gui").set("enabled", "false")
    options = root.find("options")
    for key, value in {"listenAddress": f"tcp://127.0.0.1:{port}",
                       "globalAnnounceEnabled": "false", "localAnnounceEnabled": "false",
                       "natEnabled": "false", "relaysEnabled": "false",
                       "crashReportingEnabled": "false", "urAccepted": "-1"}.items():
        options.find(key).text = value
    doc.write(path, encoding="utf-8")


def read_card(image, mount, share, sizes):
    attach = subprocess.check_output(["hdiutil", "attach", "-readonly", "-nobrowse",
                                      "-mountpoint", mount, image], text=True, timeout=30)
    disk = attach.split()[0]
    try:
        dest = mount / "PalmSyncthing"
        record = (dest / RECORD).read_text().strip()
        values = [int(value) for value in record.split(",")]
        fields = next((fields for fields in SCHEMAS.values() if len(fields) == len(values)), None)
        if fields is None:
            raise ValueError(f"unexpected benchmark record: {record!r}")
        for name in sizes:
            if digest(dest / name) != digest(share / name):
                raise ValueError(f"download differs from source: {name}")
        return dict(zip(fields, values))
    finally:
        subprocess.run(["hdiutil", "detach", disk], check=True,
                       stdout=subprocess.DEVNULL, timeout=30)


def measure(args, emulator, phase, work, share, sizes, server_log):
    before = server_log.stat().st_size
    start = time.monotonic()
    emulator.require("tap 61 297", "tap queued")

    def completed():
        with server_log.open() as log:
            log.seek(before)
            return "closed by remote: Sync complete" in log.read()

    try:
        until(completed, args.timeout, f"{phase} sync did not complete")
    except TimeoutError:
        failed = args.output / f"{phase}-failed.png"
        emulator.send(f"screenshot {cli_path(failed)}", "screenshot saved", timeout=5)
        raise
    wall = time.monotonic() - start
    # The server sees BEP Close just before the Palm finishes the event and writes the row.
    time.sleep(1)
    image = work / f"{phase}.img"
    emulator.require(f"save-sd {cli_path(image)}", "wrote SD image to")
    row = read_card(image, work / "mount", share, sizes)
    cold = phase == "fresh"
    if (row["downloaded"], row["unchanged"], row["bytes"]) != (
            len(sizes) if cold else 0, 0 if cold else len(sizes), sum(sizes.values()) if cold else 0):
        raise ValueError(f"unexpected workload result for {phase}: {row}")
    if ((row["blocks"] > 0) != cold or row["ticks_per_second"] <= 0 or
            row["total_ticks"] != sum(row[field] for field in FIELDS[1:5])):
        raise ValueError(f"inconsistent timings or block count: {row}")
    if args.send_receive and (row.get("scanned_files"), row.get("scan_bytes"), row.get("uploads")) != (
            0 if cold else len(sizes), 0 if cold else sum(sizes.values()), 0):
        raise ValueError(f"expected a Send & Receive scan without local changes: {row}")
    return {"case": phase, **row, "host_seconds": round(wall, 3)}


def run(args):
    args.output.mkdir(parents=True, exist_ok=False)
    server_log = args.output / "syncthing.log"
    with tempfile.TemporaryDirectory(prefix="palmsyncthing-bench-") as temporary:
        work = Path(temporary)
        (work / "mount").mkdir()
        share, home = work / "share", work / "syncthing"
        sizes = make_share(share, args.workload)
        make_config(args, home, share)
        inputs = ("emulator", "syncthing", "session", "card", "prc", "library")
        metadata = {name + "_sha256": digest(getattr(args, name)) for name in inputs}
        metadata.update({"mips": args.mips,
                         "device": {"e2": "Tungsten E2", "tx": "Palm TX"}[args.device],
                         "compression": args.compression, "workload": args.workload,
                         "send_receive": args.send_receive,
                         "runs": args.runs, "host": platform.platform(), "files": sizes,
                         "fixture_sha256": {name: digest(share / name) for name in sizes},
                         "revision": subprocess.check_output(["git", "rev-parse", "HEAD"],
                                                              cwd=ROOT, text=True).strip(),
                         "dirty": bool(subprocess.check_output(["git", "status", "--porcelain"],
                                                               cwd=ROOT))})
        (args.output / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
        for key in ("prc", "library"):
            shutil.copyfile(getattr(args, key), work / f"{key}.prc")
        with server_log.open("w") as log:
            server = subprocess.Popen([args.syncthing, "serve", f"--home={home}", "--no-browser",
                                       "--no-restart", "--no-upgrade"], stdout=log, stderr=log)
        rows = []
        try:
            until(lambda: "Completed initial scan" in server_log.read_text(), 30,
                  "Syncthing did not finish its initial scan")
            for run_number in range(1, args.runs + 1):
                session, card = work / "session.img", work / "card.img"
                shutil.copyfile(args.session, session)
                shutil.copyfile(args.card, card)
                with (args.output / f"emulator-{run_number}.log").open("w", buffering=1) as log:
                    # The TX can warm boot when a card is inserted after launch.
                    sd = ["--sd", str(card)] if args.device == "tx" else []
                    emulator = Emulator([str(args.emulator), "--device", args.device, "--net-native",
                                         "--no-sound", "--mips", str(args.mips), *sd, str(session)], log)
                    try:
                        until(lambda: emulator.send("automation-status", "automation ready", 1),
                              30, "Palm OS not ready")
                        if not sd:
                            emulator.require(f"mount {cli_path(card)}", "CMD5")
                        time.sleep(2)
                        emulator.require('launch "Launcher"', "launch successful")
                        for key in ("library", "prc"):
                            emulator.require(f"install {cli_path(work / (key + '.prc'))}",
                                             "installation successful")
                        emulator.require('launch "PalmSyncthing"', "launch successful")
                        time.sleep(1)
                        for phase in ("fresh", "unchanged"):
                            row = measure(args, emulator, phase, work, share, sizes, server_log)
                            if not rows:
                                metadata["schema"] = next(schema for schema, fields in SCHEMAS.items()
                                                          if len(fields) + 2 == len(row))
                                (args.output / "metadata.json").write_text(
                                    json.dumps(metadata, indent=2) + "\n")
                            row = {"run": run_number, **row}
                            with (args.output / "results.csv").open(
                                    "a", newline="") as csv_file:
                                writer = csv.DictWriter(csv_file, fieldnames=row)
                                if not rows:
                                    writer.writeheader()
                                writer.writerow(row)
                            rows.append(row)
                            elapsed = row["total_ticks"] / row["ticks_per_second"]
                            print(f"Run {run_number}/{args.runs} {phase}: {elapsed:.2f} s",
                                  flush=True)
                    finally:
                        emulator.close()
        finally:
            stop(server)
    for phase in ("fresh", "unchanged"):
        samples = [r for r in rows if r["case"] == phase]
        total = statistics.median(r["total_ticks"] / r["ticks_per_second"] for r in samples)
        file_time = statistics.median(r["files_ticks"] / r["ticks_per_second"] for r in samples)
        print(f"{phase}: {total:.2f} s total, {file_time:.2f} s checking/transferring files")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("emulator", "syncthing", "session", "card", "desktop-identity",
                 "prc", "library", "output"):
        parser.add_argument(f"--{name}", type=lambda value: Path(value).resolve(), required=True)
    parser.add_argument("--palm-id", required=True)
    parser.add_argument("--folder", required=True)
    parser.add_argument("--port", type=int, default=22000)
    parser.add_argument("--mips", type=int, default=300)
    parser.add_argument("--device", choices=("e2", "tx"), default="e2")
    parser.add_argument("--compression", choices=("never", "metadata"), default="never")
    parser.add_argument("--workload", default="standard",
                        choices=("standard", "many-files", "flat-files", "two-block", "large-files"))
    parser.add_argument("--send-receive", action="store_true",
                        help="require a fixture already set to Send & Receive on the Palm")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=180, help="seconds per sync")
    args = parser.parse_args()
    if min(args.mips, args.runs, args.timeout, args.port) < 1 or args.port > 65535:
        parser.error("MIPS, runs, timeout, and port must be positive, and port must fit in 16 bits")
    if platform.system() != "Darwin":
        parser.error("the benchmark uses macOS hdiutil to verify exported FAT images")
    run(args)


if __name__ == "__main__":
    main()
