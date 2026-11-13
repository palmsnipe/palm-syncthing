#!/usr/bin/env python3
"""Write PALMSYNC.TXT to a mounted SD card for PalmSyncthing."""

import argparse
import ipaddress
from pathlib import Path
import re
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("card", type=Path, help="path to the mounted SD card")
    parser.add_argument("address", type=ipaddress.IPv4Address, help="desktop LAN IPv4 address")
    parser.add_argument("--port", type=int, default=22000, help="Syncthing TCP port (default: 22000)")
    parser.add_argument("--syncthing", default="syncthing", help="path to the Syncthing executable")
    parser.add_argument("--home", type=Path, help="Syncthing home directory, if customized")
    args = parser.parse_args()
    if not 1 <= args.port <= 65535 or not 0 < int(args.address) < 0xe0000000:
        parser.error("enter a usable IPv4 address and TCP port")

    command = [args.syncthing, "device-id"]
    if args.home is not None:
        command.append(f"--home={args.home}")
    try:
        device_id = subprocess.check_output(command, text=True).strip()
    except (OSError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Could not read the Syncthing Device ID: {error}\n")
    if not re.fullmatch(r"(?:[A-Z2-7]{7}-){7}[A-Z2-7]{7}", device_id):
        parser.exit(1, "Syncthing did not return a Device ID. Check the executable and home directory.\n")

    destination = args.card / "PALMSYNC.TXT"
    try:
        with destination.open("x", encoding="ascii", newline="\n") as output:
            address = str(args.address)
            if args.port != 22000:
                address += f":{args.port}"
            output.write(f"PalmSyncthing Peer 1\n{address}\n{device_id}\n")
    except FileExistsError:
        parser.exit(1, f"{destination} already exists. Remove it to generate a new file.\n")
    except OSError as error:
        parser.exit(1, f"Could not write the peer file: {error}\n")
    print(destination)


if __name__ == "__main__":
    main()
