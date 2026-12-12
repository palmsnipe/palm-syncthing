#!/usr/bin/env python3
"""Measure PalmSyncthing against a disposable local Syncthing instance on macOS."""
import argparse
import csv
import hashlib
import json
import os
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
JOURNAL_DIR = "PSYNC.JRN"
SMALL_WORKLOADS = ("many-files", "flat-files")
SMALL_COUNTS = (512, 1024, 2048)
DELTA_FILE = "delta.bin"
DELTA_BLOCK = 128 * 1024
DELTA_BLOCKS = 64
DELTA_MTIME = 1704067200  # Fixed timestamps make same-size changes visible to Syncthing.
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
SCHEMAS[10] = SCHEMAS[9] + ("deferred_bytes", "scan_block_bytes", "check_bytes", "reuse_bytes")
SCHEMAS[11] = SCHEMAS[10] + ("combined_bytes",)
SCHEMAS[12] = SCHEMAS[11] + ("staged_bytes",)
SCHEMAS[13] = SCHEMAS[12] + ("known_changed_bytes",)
SCHEMAS[14] = SCHEMAS[13] + ("undo_bytes", "inplace_bytes", "patch_read_bytes")
SCHEMAS[15] = SCHEMAS[14] + ("journal_write_ticks", "journal_check_ticks",
                            "journal_rename_ticks", "journal_cleanup_ticks", "catalog_lookup_ticks",
                            "catalog_append_ticks", "patch_check_ticks", "patch_apply_ticks",
                            "patch_verify_ticks", "finished_ticks")
SCHEMAS[16] = SCHEMAS[15] + ("catalog_hits", "catalog_opens", "catalog_reads",
                            "verified_renames", "directory_probes")
SCHEMAS[17] = SCHEMAS[16] + ("patch_prefix_bytes",)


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


def make_share(share, workload="standard", file_count=512, replace_all=False):
    share.mkdir()
    if workload == "standard":
        sizes = {"large.bin": 2 * 1024 * 1024}
        sizes.update({f"notes/item-{i:02d}.txt": 4096 for i in range(16)})
    elif workload in SMALL_WORKLOADS:
        # Keep the payload at 8 MiB and each many-files directory at 64 files.
        size = 8 * 1024 * 1024 // file_count
        sizes = {(f"group-{i // 64:02d}/" if workload == "many-files" else "") +
                 f"item-{i:04d}.bin": size for i in range(file_count)}
    elif workload == "two-block":
        sizes = {f"item-{i:02d}.bin": 256 * 1024 for i in range(32)}
    elif workload == "delta":
        sizes = {DELTA_FILE: DELTA_BLOCKS * DELTA_BLOCK}
    elif workload == "aging":
        sizes = {f"note{i:02d}.txt": 4096 for i in range(16)}
    else:
        sizes = {f"item-{i:02d}.bin": 1024 * 1024 for i in range(8)}
    write_share(share, sizes, 0 if replace_all or workload in ("delta", "aging") else None)
    return sizes


def write_share(share, sizes, revision):
    # Fixed, distinct mtimes make same-size revisions visible to Syncthing.
    seed = (revision or 0) * len(sizes)
    for i, (name, size) in enumerate(sizes.items()):
        path = share / name
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(random.Random(seed + i).randbytes(size))
        if revision is not None:
            timestamp = DELTA_MTIME + revision * 60
            os.utime(path, (timestamp, timestamp))


def change_blocks(share, block, count):
    path = share / DELTA_FILE
    with path.open("r+b") as stream:
        stream.seek(block * DELTA_BLOCK)
        stream.write(random.Random(1).randbytes(DELTA_BLOCK * count))
    os.utime(path, (DELTA_MTIME + 60, DELTA_MTIME + 60))


def make_config(args, home, share):
    configure_syncthing(args.syncthing, home, args.palm_id, args.port,
                        {args.folder: share}, args.desktop_identity, args.compression,
                        "sendreceive" if args.send_receive else "sendonly", args.send_limit_kib)


def configure_syncthing(binary, home, palm_id, port, shares, desktop_identity=None,
                        compression="never", folder_type="sendonly", send_limit_kib=0):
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
    if send_limit_kib:
        options.find("maxSendKbps").text = str(send_limit_kib)
        options.find("limitBandwidthInLan").text = "true"
    for key, value in {"listenAddress": f"tcp://127.0.0.1:{port}",
                       "globalAnnounceEnabled": "false", "localAnnounceEnabled": "false",
                       "natEnabled": "false", "relaysEnabled": "false",
                       "crashReportingEnabled": "false", "urAccepted": "-1"}.items():
        options.find(key).text = value
    doc.write(path, encoding="utf-8")


def start_server(args, home, server_log):
    with server_log.open("ab") as log:
        before = log.tell()
        server = subprocess.Popen([args.syncthing, "serve", f"--home={home}", "--no-browser",
                                   "--no-restart", "--no-upgrade"], stdout=log, stderr=log)

    def scanned():
        if server.poll() is not None:
            raise RuntimeError(f"Syncthing exited during startup, see {server_log}")
        with server_log.open("rb") as log:
            log.seek(before)
            return b"Completed initial scan" in log.read()

    try:
        until(scanned, 30, "Syncthing did not finish its initial scan")
        return server
    except BaseException:
        stop(server)
        raise


def read_record(dest, previous):
    path = dest / RECORD
    if not path.is_file() or not path.stat().st_size:
        raise ValueError(f"Missing or empty {RECORD}. A peer close does not guarantee folder "
                         "success. Check the Palm status for SD errors, skips or conflicts.")
    record = path.read_text().strip()
    values = [int(value) for value in record.split(",")]
    fields = next((fields for fields in SCHEMAS.values() if len(fields) == len(values)), None)
    if fields is None:
        raise ValueError(f"unexpected benchmark record: {record!r}")
    row = dict(zip(fields, values))
    if previous:
        # The previous row also includes host-side timing and trial labels.
        if row.keys() != (previous.keys() & SCHEMAS[max(SCHEMAS)]):
            raise ValueError(f"Inconsistent {RECORD} format within a run. Check for a short write.")
        if "finished_ticks" in row and row["finished_ticks"] == previous["finished_ticks"]:
            raise ValueError(f"Stale {RECORD} from the previous sync. Check the Palm folder status.")
    return row


def journal_leftovers(directory):
    for internal in ("PSYNC.NEW", "PSYNC.OLD", "PSYNC.J0", "PSYNC.J1", "PSYNC.JT",
                     "PSYNC.MET", "PSYNC.MBA"):
        path = directory / internal
        if path.exists():
            yield path
    journal = directory / JOURNAL_DIR
    if journal.is_dir():
        yield from journal.iterdir()
    elif journal.exists():
        yield journal


def check_no_journal(directory, label):
    leftover = next(journal_leftovers(directory), None)
    if leftover:
        raise RuntimeError(f"{label}: left {leftover.relative_to(directory)} on the card")


def index_sizes(dest):
    local = dest / "PSYNC.LOC"
    return {"peer_index_bytes": (dest / "PSYNC.IDX").stat().st_size,
            "local_index_bytes": local.stat().st_size if local.exists() else 0,
            "catalog_bytes": sum(p.stat().st_size for p in dest.glob("PSYNC.C[0-9A-F][0-9A-F]"))}


def read_card(image, mount, share, sizes, previous=None, aging=False, require_journal_dir=False):
    attach = subprocess.check_output(["hdiutil", "attach", "-readonly", "-nobrowse",
                                      "-mountpoint", mount, image], text=True, timeout=30)
    disk = attach.split()[0]
    try:
        dest = mount / "PalmSyncthing"
        row = read_record(dest, previous)
        if require_journal_dir and not (dest / JOURNAL_DIR).is_dir():
            raise RuntimeError(f"expected a dedicated {JOURNAL_DIR} directory on the card")
        directories = {dest}
        for name in sizes:
            path = dest / name
            if digest(path) != digest(share / name):
                raise ValueError(f"download differs from source: {name}")
            directories.add(path.parent)
        for directory in directories:
            check_no_journal(directory, directory.name)
        if aging:
            row.update(index_sizes(dest))
        return row
    finally:
        subprocess.run(["hdiutil", "detach", disk], check=True,
                       stdout=subprocess.DEVNULL, timeout=30)


def measure(args, emulator, phase, work, share, sizes, server_log, previous=None):
    before = server_log.stat().st_size
    start = time.monotonic()
    emulator.require("tap 61 297", "tap queued")

    def completed():
        with server_log.open() as log:
            log.seek(before)
            return "closed by remote: Sync complete" in log.read()

    until(completed, args.timeout, f"{phase} sync did not complete")
    wall = time.monotonic() - start
    # The server sees BEP Close just before the Palm finishes the event and writes the row.
    time.sleep(1)
    image = work / f"{phase}.img"
    emulator.require(f"save-sd {cli_path(image)}", "wrote SD image to")
    aging = args.workload == "aging"
    row = read_card(image, work / "mount", share, sizes, previous, aging, args.require_journal_dir)
    cold = phase == "fresh"
    downloading = phase in ("fresh", "changed")
    total_bytes = sum(sizes.values())
    expected_bytes = total_bytes if downloading else 0
    single_block = aging or args.workload in SMALL_WORKLOADS
    if single_block and row["blocks"] != (len(sizes) if downloading else 0):
        raise ValueError(f"expected one block per changed file for {phase}: {row}")
    if args.workload == "delta":
        if phase == "changed" and not args.delta_baseline:
            expected_bytes = DELTA_BLOCK * args.delta_count
        if row["blocks"] != expected_bytes // DELTA_BLOCK:
            raise ValueError(f"unexpected network block count for {phase}: {row}")
    if (row["downloaded"], row["unchanged"], row["bytes"]) != (
            len(sizes) if downloading else 0, 0 if downloading else len(sizes), expected_bytes):
        raise ValueError(f"unexpected workload result for {phase}: {row}")
    if ((row["blocks"] > 0) != downloading or row["ticks_per_second"] <= 0 or
            row["total_ticks"] != sum(row[field] for field in FIELDS[1:5])):
        raise ValueError(f"inconsistent timings or block count: {row}")
    delta_edit = args.workload == "delta" and phase == "changed"
    deferred = total_bytes if delta_edit and args.send_receive and "deferred_bytes" in row else 0
    if args.replace_all and phase == "changed":
        # A cache miss can force an immediate scan. Every replaced file
        # still needs a complete original check under its exclusive handle.
        deferred = row.get("deferred_bytes", 0)
        if not 0 <= deferred <= total_bytes or deferred % (total_bytes // len(sizes)) or (
                deferred and not args.send_receive):
            raise ValueError(f"unexpected deferred scan bytes for {phase}: {row}")
        if "check_bytes" in row and row["check_bytes"] != total_bytes:
            raise ValueError(f"expected every original to be verified for {phase}: {row}")
    if args.send_receive and (row.get("scanned_files"), row.get("scan_bytes"),
                              row.get("deferred_bytes", 0), row.get("uploads")) != (
            0 if cold else len(sizes), 0 if cold else total_bytes - deferred, deferred, 0):
        raise ValueError(f"expected a Send & Receive scan without local changes: {row}")
    # The paired fixture has versioning off, an intact peer index, and fixed
    # block boundaries. Require eligible edits to exercise the in-place path.
    patch = ("inplace_bytes" in row and delta_edit and
             args.delta_count <= 8 and 3 * expected_bytes < total_bytes)
    if "inplace_bytes" in row:
        payload = expected_bytes if patch else 0
        if (row["undo_bytes"], row["inplace_bytes"]) != (payload, payload):
            raise ValueError(f"unexpected undo or in-place write count for {phase}: {row}")
        # Read back undo and replacement data, replay the replacement, and
        # verify the installed file. Metadata is excluded from these counts.
        patch_reads = total_bytes + 3 * payload if patch else 0
        if row["patch_read_bytes"] != patch_reads:
            raise ValueError(f"unexpected in-place read count for {phase}: {row}")
        # The first block already shares the whole-file hash. Only longer
        # unchanged prefixes reuse saved SHA state during full readback.
        if "patch_prefix_bytes" in row:
            prefix = args.delta_block * DELTA_BLOCK if patch and args.delta_block > 1 else 0
            if row["patch_prefix_bytes"] != prefix:
                raise ValueError(f"unexpected reused SHA prefix length for {phase}: {row}")
    if args.workload == "delta" and "check_bytes" in row:
        checked = total_bytes if phase == "changed" or (not cold and not args.send_receive) else 0
        # The fixture retains the peer index and every block has the same
        # geometry. Every replaced block should be identifiable from history.
        history = "known_changed_bytes" in row
        skipped = expected_bytes if history and phase == "changed" else 0
        if row.get("known_changed_bytes", 0) != skipped:
            raise ValueError(f"unexpected bytes skipped using prior block hashes: {row}")
        copied = total_bytes - skipped if phase == "changed" and not patch else 0
        if (row["check_bytes"], row["reuse_bytes"], row["scan_block_bytes"]) != (checked, copied, 0):
            raise ValueError(f"unexpected SD verification or block hashing for {phase}: {row}")
        if "combined_bytes" in row:
            # Without history the first mismatch is also read and staged.
            prefix_blocks = args.delta_block if history else args.delta_block + 1
            combined = prefix_blocks * DELTA_BLOCK if phase == "changed" and not patch else 0
            if row["combined_bytes"] != combined:
                raise ValueError(f"unexpected number of shared verification and reuse bytes: {row}")
    if "staged_bytes" in row and row["staged_bytes"] != expected_bytes + row["reuse_bytes"]:
        raise ValueError(f"unexpected temporary file write count for {phase}: {row}")
    return {"case": phase, **row, "host_seconds": round(wall, 3)}


def run(args):
    args.output.mkdir(parents=True, exist_ok=False)
    server_log = args.output / "syncthing.log"
    delta = args.workload == "delta"
    aging = args.workload == "aging"
    phases = ("fresh", "unchanged")
    if delta or args.replace_all:
        phases += ("changed",)
    if aging:
        phases += ("changed",) * args.revisions + ("aged",)
    with tempfile.TemporaryDirectory(prefix="palmsyncthing-bench-") as temporary:
        work = Path(temporary)
        (work / "mount").mkdir()
        share, home = work / "share", work / "syncthing"
        sizes = make_share(share, args.workload, args.file_count, args.replace_all)
        make_config(args, home, share)
        inputs = ("emulator", "syncthing", "session", "card", "prc", "library")
        metadata = {name + "_sha256": digest(getattr(args, name)) for name in inputs}
        metadata.update({"mips": args.mips,
                         "device": {"e2": "Tungsten E2", "tx": "Palm TX"}[args.device],
                         "compression": args.compression, "workload": args.workload,
                         "send_limit_kib": args.send_limit_kib,
                         "send_receive": args.send_receive,
                         "require_journal_dir": args.require_journal_dir,
                         "runs": args.runs, "host": platform.platform(), "files": sizes,
                         "fixture_sha256": {name: digest(share / name) for name in sizes},
                         "revision": subprocess.check_output(["git", "rev-parse", "HEAD"],
                                                              cwd=ROOT, text=True).strip(),
                         "dirty": bool(subprocess.check_output(["git", "status", "--porcelain"],
                                                               cwd=ROOT))})
        if delta:
            metadata.update(delta_baseline=args.delta_baseline, changed_block=args.delta_block,
                            changed_blocks=args.delta_count, block_bytes=DELTA_BLOCK)
        if aging:
            metadata["revisions"] = args.revisions
        if args.workload in SMALL_WORKLOADS:
            metadata.update(file_count=len(sizes), replace_all=args.replace_all, phases=phases)
        metadata_path = args.output / "metadata.json"
        metadata_path.write_text(json.dumps(metadata, indent=2) + "\n")
        for key in ("prc", "library"):
            shutil.copyfile(getattr(args, key), work / f"{key}.prc")
        rows = []
        server = start_server(args, home, server_log)
        try:
            for run_number in range(1, args.runs + 1):
                if "changed" in phases and run_number > 1:
                    # Never carry an edited file or an old peer index into the next trial.
                    stop(server)
                    share, home = work / f"share-{run_number}", work / f"syncthing-{run_number}"
                    sizes = make_share(share, args.workload, args.file_count, args.replace_all)
                    make_config(args, home, share)
                    server = start_server(args, home, server_log)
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
                        revision = 0
                        for phase in phases:
                            if phase == "changed":
                                # Retain the index within a trial. A new initial scan of the
                                # edited share completes before we start measuring the Palm.
                                stop(server)
                                revision += 1
                                if delta:
                                    change_blocks(share, args.delta_block, args.delta_count)
                                else:
                                    write_share(share, sizes, revision)
                                if args.replace_all and run_number == 1:
                                    metadata["changed_fixture_sha256"] = {
                                        name: digest(share / name) for name in sizes}
                                    metadata_path.write_text(json.dumps(metadata, indent=2) + "\n")
                                server = start_server(args, home, server_log)
                            try:
                                previous = rows[-1] if phase != "fresh" else None
                                row = measure(args, emulator, phase, work, share, sizes, server_log, previous)
                            except Exception as error:
                                failed = args.output / f"{phase}-failed.png"
                                try:
                                    emulator.require(f"screenshot {cli_path(failed)}", "screenshot saved", 5)
                                    error.add_note(f"Palm status for run {run_number}, {phase}: {failed}")
                                except Exception as screenshot_error:
                                    error.add_note(f"Could not capture the Palm status: {screenshot_error}")
                                raise
                            if not rows:
                                metadata["schema"] = max(schema for schema, fields in SCHEMAS.items()
                                                         if row.keys() >= set(fields))
                                metadata_path.write_text(json.dumps(metadata, indent=2) + "\n")
                            row = {"run": run_number, **row}
                            if aging:
                                row["revision"] = revision
                            with (args.output / "results.csv").open(
                                    "a", newline="") as csv_file:
                                writer = csv.DictWriter(csv_file, fieldnames=row)
                                if not rows:
                                    writer.writeheader()
                                writer.writerow(row)
                            rows.append(row)
                            elapsed = row["total_ticks"] / row["ticks_per_second"]
                            label = f"{phase} (revision {revision})" if aging else phase
                            print(f"Run {run_number}/{args.runs} {label}: {elapsed:.2f} s",
                                  flush=True)
                    finally:
                        emulator.close()
        finally:
            stop(server)
    for phase in dict.fromkeys(phases):
        samples = [r for r in rows if r["case"] == phase]
        total = statistics.median(r["total_ticks"] / r["ticks_per_second"] for r in samples)
        file_time = statistics.median(r["files_ticks"] / r["ticks_per_second"] for r in samples)
        print(f"{phase}: {total:.2f} s total, {file_time:.2f} s checking/transferring files, "
              f"{samples[0]['blocks']} blocks / {samples[0]['bytes']} bytes downloaded")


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
    parser.add_argument("--send-limit-kib", type=int, default=0,
                        help="limit the desktop peer's send rate in KiB/s, including LAN (default unlimited)")
    parser.add_argument("--workload", default="standard",
                        choices=("standard", "many-files", "flat-files", "two-block", "large-files", "delta", "aging"))
    parser.add_argument("--file-count", type=int, choices=SMALL_COUNTS,
                        help="spread 8 MiB over this many files in flat-files or many-files (default 512)")
    parser.add_argument("--replace-all", action="store_true",
                        help="rewrite every flat-files or many-files file after the unchanged sync")
    parser.add_argument("--require-journal-dir", action="store_true",
                        help=f"require an empty {JOURNAL_DIR} directory after each sync")
    parser.add_argument("--revisions", type=int,
                        help="number of 16-file rewrites on the same card for --workload aging (default 10)")
    parser.add_argument("--delta-baseline", action="store_true",
                        help="expect the pre-optimization PRC to download all 64 blocks on the changed pass")
    parser.add_argument("--delta-block", type=int,
                        help="first zero-based block to replace (default 32, or 0 for multi-block edits)")
    parser.add_argument("--delta-count", type=int,
                        help="number of consecutive blocks to replace for --workload delta (default 1)")
    parser.add_argument("--send-receive", action="store_true",
                        help="require a fixture already set to Send & Receive on the Palm")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=180, help="seconds per sync")
    args = parser.parse_args()
    if (args.file_count is not None or args.replace_all) and args.workload not in SMALL_WORKLOADS:
        parser.error("--file-count and --replace-all require --workload flat-files or many-files")
    if args.file_count is None:
        args.file_count = 512
    if args.revisions is not None and (args.workload != "aging" or args.revisions < 1):
        parser.error("--revisions requires --workload aging and a positive count")
    if args.revisions is None:
        args.revisions = 10
    if args.delta_baseline and args.workload != "delta":
        parser.error("--delta-baseline requires --workload delta")
    if args.workload != "delta" and (args.delta_block is not None or args.delta_count is not None):
        parser.error("--delta-block and --delta-count require --workload delta")
    if args.delta_count is None:
        args.delta_count = 1
    if args.delta_block is None:
        args.delta_block = DELTA_BLOCKS // 2 if args.delta_count == 1 else 0
    if args.delta_count < 1 or args.delta_block < 0 or args.delta_block + args.delta_count > DELTA_BLOCKS:
        parser.error("the replacement must cover at least one block within blocks 0 through 63")
    if args.send_limit_kib < 0:
        parser.error("--send-limit-kib must be nonnegative")
    if min(args.mips, args.runs, args.timeout, args.port) < 1 or args.port > 65535:
        parser.error("MIPS, runs, timeout, and port must be positive, and port must fit in 16 bits")
    if platform.system() != "Darwin":
        parser.error("the benchmark uses macOS hdiutil to verify exported FAT images")
    run(args)


if __name__ == "__main__":
    main()
