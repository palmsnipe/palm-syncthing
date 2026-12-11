#!/usr/bin/env python3
"""Package the verified production PRC for the PalmSyncthing GitHub release."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
from zipfile import ZIP_DEFLATED, ZipFile


ROOT = Path(__file__).resolve().parents[1]
APP_REPO = "https://github.com/palmsnipe/palm-syncthing"
TLS_REPO = "https://github.com/palmsnipe/palm-tls"


def prc_version(prc, version_id):
    # A Palm database header ends with the resource count and a 10-byte entry per resource.
    resource_count = int.from_bytes(prc[76:78], "big")
    entries = list(struct.iter_unpack(">4sHI", prc[78:78 + 10 * resource_count]))
    for i, (kind, resource_id, offset) in enumerate(entries):
        if kind == b"tver" and resource_id == version_id:
            end = entries[i + 1][2] if i + 1 < len(entries) else len(prc)
            return prc[offset:end].split(b"\0", 1)[0]
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prc", type=Path, default=ROOT / "build/PalmSyncthing.prc")
    parser.add_argument("--output", type=Path, default=ROOT / "build/github-release")
    parser.add_argument("--tag", help="require this Git tag to match the app version")
    parser.add_argument("--source-revision", default=None, help="app commit (defaults to HEAD)")
    parser.add_argument("--include-source", action="store_true",
                        help="bundle the source commit for sharing before publication")
    parser.add_argument("--toolchain-image", help="toolchain image including its digest")
    args = parser.parse_args()

    header = (ROOT / "resources/resource.h").read_text()
    version = re.search(r'^#define AppVersionText "(\d+\.\d+\.\d+)"$', header, re.M)[1]
    version_id = int(re.search(r"^#define AppVersion (\d+)$", header, re.M)[1])
    if args.tag is not None and args.tag != f"v{version}":
        parser.error(f"tag {args.tag!r} does not match app version {version} (expected v{version})")
    prc = args.prc.read_bytes()
    if prc[60:68] != b"applPSyn" or prc_version(prc, version_id) != version.encode("ascii"):
        parser.error(f"{args.prc} is not a PalmSyncthing {version} PRC")

    tls = json.loads((ROOT / "palm-tls.release.json").read_text())
    tls_revision = (ROOT / "palm-tls.rev").read_text().strip()
    app_revision = args.source_revision or subprocess.check_output(
        ["git", "-C", ROOT, "rev-parse", "HEAD"], text=True
    ).strip()
    tls_release = f"{TLS_REPO}/releases/tag/{tls['tag']}"
    tls_downloads = f"{TLS_REPO}/releases/download/{tls['tag']}"
    tls_download = f"{tls_downloads}/{tls['asset']}"
    tls_alternatives = " or ".join(
        f"[`{asset}`]({tls_downloads}/{asset})" for asset in tls["compatible_assets"]
    )
    # An untagged build can retain the previous version number after its
    # PalmTLS pin changes. Keep historical upgrade advice with its release.
    changes = ""
    if args.tag:
        changes_path = ROOT / "docs" / "releases" / f"{version}.md"
        if changes_path.is_file():
            changes = changes_path.read_text(encoding="utf-8").strip()
        if not changes:
            parser.error(f"release notes are required in {changes_path.relative_to(ROOT)}")
        changes += "\n\n"
    source_name = f"PalmSyncthing-{version}-source.tar.gz"
    if args.include_source:
        source = subprocess.check_output(
            ["git", "-C", ROOT, "archive", "--format=tar.gz",
             f"--prefix=PalmSyncthing-{version}/", app_revision]
        )
        setup = f"See `README.md` in the bundled `{source_name}` for setup.\n\n"
        app_source = f"{source_name} (Git commit {app_revision})"
        app_source_link = ""
    else:
        setup = ("See the [setup instructions]"
                 f"({APP_REPO}/blob/{app_revision}/README.md#pairing) for pairing and folder setup.\n\n")
        app_source = f"{APP_REPO}/tree/{app_revision}"
        app_source_link = f"[PalmSyncthing corresponding source]({app_source}) · "
    notes = (
        f"# PalmSyncthing {version}\n\n"
        "PalmSyncthing is an independent Syncthing client for Palm OS 5. "
        "Pairing with a stylus-generated seed is experimental.\n\n"
        "Install `PalmSyncthing.prc` into internal memory. Use the standalone PRC or extract "
        "it from the ZIP, which also includes the license and third-party notices. "
        f"Use one of the [PalmTLS {tls['tag']} ARM packages]({tls_release}). "
        f"Choose [`{tls['asset']}`]({tls_download}) for TLS 1.3, "
        f"or {tls_alternatives} if your other Palm apps need TLS 1.2. "
        f"Keep your existing PalmTLS installation if it is one of these packages. {setup}"
        f"{changes}"
        f"{app_source_link}"
        f"[PalmTLS source used by the app]({TLS_REPO}/tree/{tls_revision})\n"
    )
    provenance = (
        f"PalmSyncthing source: {app_source}\n"
        f"PalmTLS build source: {TLS_REPO}/tree/{tls_revision}\n"
        f"PalmTLS runtime: {tls_download}\n"
        f"PalmTLS release and notices: {tls_release}\n"
        f"PalmTLS runtime SHA-256: {tls['sha256']}\n"
    )
    if args.toolchain_image:
        provenance += f"Palm toolchain image: {args.toolchain_image}\n"

    args.output.mkdir(parents=True, exist_ok=True)
    binary = args.output / "PalmSyncthing.prc"
    binary.write_bytes(prc)
    archive = args.output / f"PalmSyncthing-{version}.zip"
    with ZipFile(archive, "w", compression=ZIP_DEFLATED) as bundle:
        bundle.writestr(binary.name, prc)
        bundle.writestr("INSTALL.md", notes)
        bundle.writestr("BUILD-INFO.txt", provenance)
        if args.include_source:
            bundle.writestr(source_name, source)
        for name in ("LICENSE", "THIRD_PARTY.md"):
            bundle.write(ROOT / name, name)
        for license_file in sorted((ROOT / "licenses").glob("*.txt")):
            bundle.write(license_file, license_file.relative_to(ROOT))

    checksums = [
        f"{hashlib.sha256(asset.read_bytes()).hexdigest()}  {asset.name}\n"
        for asset in (archive, binary)
    ]
    (args.output / "SHA256SUMS").write_text("".join(checksums))
    (args.output / "RELEASE-NOTES.md").write_text(notes)
    print(archive)


if __name__ == "__main__":
    main()
