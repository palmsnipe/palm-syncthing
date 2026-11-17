#!/usr/bin/env python3
"""Fetch the default PalmTLS binary or verify a supported release binary."""

import argparse
import hashlib
import json
from pathlib import Path
from tempfile import TemporaryDirectory
from urllib.request import urlopen


ROOT = Path(__file__).resolve().parents[1]
RELEASES = "https://github.com/palmsnipe/palm-tls/releases/download"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("prc", nargs="?", type=Path, help="verify an existing PRC")
    parser.add_argument("--print-path", action="store_true",
                        help="print only the verified file path")
    args = parser.parse_args()
    release = json.loads((ROOT / "palm-tls.release.json").read_text())
    tag, asset, expected = (release[key] for key in ("tag", "asset", "sha256"))
    supported = {asset: expected, **release["compatible_assets"]}
    path = args.prc or ROOT / "build" / "deps" / "palm-tls" / tag / asset
    try:
        if args.prc is not None or path.exists():
            actual = hashlib.sha256(path.read_bytes()).hexdigest()
        else:
            with urlopen(f"{RELEASES}/{tag}/{asset}", timeout=30) as response:
                data = response.read()
            actual = hashlib.sha256(data).hexdigest()
            if actual == expected:
                path.parent.mkdir(parents=True, exist_ok=True)
                with TemporaryDirectory(dir=path.parent) as temporary:
                    downloaded = Path(temporary) / asset
                    downloaded.write_bytes(data)
                    downloaded.replace(path)
    except OSError as error:
        parser.exit(1, f"PalmTLS {tag}: {error}\n")
    if args.prc is not None:
        if actual not in supported.values():
            names = ", ".join(supported)
            parser.exit(1, f"{path} does not match a supported PalmTLS {tag} release PRC.\n"
                           f"Supported assets: {names}.\n")
    elif actual != expected:
        parser.exit(1, f"{path} does not match the official PalmTLS {tag} SHA-256.\n"
                       f"Expected {expected}; got {actual}.\n")
    print(path.resolve() if args.print_path else f"Verified PalmTLS {tag}: {path.resolve()}")


if __name__ == "__main__":
    main()
