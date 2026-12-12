# PalmSyncthing releases

Publish `PalmSyncthing.prc` both as a standalone asset and inside a ZIP with
installation instructions, the app's license, and third-party notices.
`SHA256SUMS` covers both downloads. Link directly to the exact PalmTLS PRC in
the official PalmTLS release. The earlier local test ZIPs included a PalmTLS
PRC for convenience and have their own build records.

## PalmTLS provenance

| Purpose | Canonical input |
| --- | --- |
| App build | Official `palmsnipe/palm-tls` source at [palm-tls.rev](../../palm-tls.rev) |
| Device installation and release testing | [Official ARM TLS 1.3 PRC](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.16) verified against [palm-tls.release.json](../../palm-tls.release.json) |
| Tests that use deterministic random input | Explicit test build from the pinned PalmTLS source, installed in a disposable emulator session |

`make test` builds and validates the normal app from a pinned source checkout.
`make fetch-palm-tls` retrieves the production library from GitHub and checks
its SHA-256 before saving it. Install both PRCs on a disposable emulator copy
and verify the release's intended device and upgrade paths. Keep historical
previews, benchmark PRCs, and emulator sessions in local build output.

When updating PalmTLS, check that the upstream tag resolves to the source
commit in `palm-tls.rev`. Check the selected asset digest against the upstream
release manifest and update `palm-tls.release.json` alongside the source pin.

## GitHub Actions

The [build and release workflow](../../.github/workflows/build-release.yml)
uses the same pinned private SDK image as CanWeather. Configure the
`PALM_TOOLCHAIN_REGISTRY_TOKEN` Actions secret with read access to that
package before the first run. The SDK stays in the private image.

Pushes to `main` and manual runs on a branch build, test, and upload the release
assets as a workflow artifact. Untagged packages use the current PalmTLS
pin for installation instructions. Only tagged packages include the
version-specific release notes and upgrade advice.

To stage a release:

1. Set `AppVersionText` in [`resources/resource.h`](../../resources/resource.h).
   Write `docs/releases/X.Y.Z.md` with the changes, upgrade steps, and any known
   testing limits. The packager requires these notes for a tagged release.
2. Commit the version and notes, then push a `vX.Y.Z` tag on that commit. The
   workflow builds and verifies the PRC, checks that its version matches the
   tag, and creates a draft with the PRC, ZIP, and `SHA256SUMS`.
3. Review the generated notes and test the draft PRC. Share the downloaded ZIP
   directly for private testing. Publish the GitHub draft when it is ready for
   public download.

These commands preview the current build with its pinned PalmTLS packages.

```sh
make test
python3 tools/package_release.py
(cd build/github-release && shasum -a 256 -c SHA256SUMS)
```

After updating the app version and writing the release notes, add
`--tag vX.Y.Z` to check the version and include the upgrade instructions.
An untagged preview omits advice about the previous release's PalmTLS version.
Add `--include-source` when sharing the ZIP before the matching source commit
is public. The ZIP then includes a source archive from that commit.

## Source and notices

Use the exact app source tag for each binary release. Provide access from the
release notes to the corresponding source, including the build scripts,
icon generator, and pinned PalmTLS header and raw pen source. The ZIP's
`BUILD-INFO.txt` records the source commits and the CI toolchain image digest.
Include `LICENSE`, `THIRD_PARTY.md`, and `licenses/` with the app ZIP. Link to the
[PalmTLS release's corresponding-source information](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.16)
for the separately installed library, including wolfSSL and the Palm patches.
If a future release mirrors the PalmTLS binary, preserve its upstream notices
and provide its corresponding source with that distribution.

Keep PalmSyncthing identified as an independent client in the GitHub
description and release notes. For the public release, prefer a distinct
launcher icon and a short label that identifies this Palm client. A
[Syncthing maintainer's guidance](https://forum.syncthing.net/t/using-syncthing-logo/21626/2)
supports use of the upstream logo in open-source integrations and recommends
the original or grayscale logo over a remix.
