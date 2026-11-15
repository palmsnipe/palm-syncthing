# PalmSyncthing releases

Publish the app on `palmsnipe/palm-syncthing` and direct users to the official
PalmTLS release for the library. A public PalmSyncthing download contains
`PalmSyncthing.prc`, installation instructions, and the app's license and
notices. Publish the archive's SHA-256 alongside it. PalmTLS remains a
separate download. The earlier local test ZIPs included a PalmTLS PRC for
convenience and have their own build records.

## PalmTLS provenance

| Purpose | Canonical input |
| --- | --- |
| App build | Official `palmsnipe/palm-tls` source at [palm-tls.rev](../../palm-tls.rev) |
| Device installation and release testing | [Official ARM TLS 1.3 PRC](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.6) verified against [palm-tls.release.json](../../palm-tls.release.json) |
| Tests that use deterministic random input | Explicit test build from the pinned PalmTLS source, installed in a disposable emulator session |

`make test` builds and validates the normal app from a pinned source checkout.
`make fetch-palm-tls` retrieves the production library from GitHub and checks
its SHA-256 before saving it. Install both PRCs on a disposable emulator copy
and verify the release's intended device and upgrade paths. Keep historical
previews, benchmark PRCs, and emulator sessions in local build output.

When updating PalmTLS, check that the upstream tag resolves to the source
commit in `palm-tls.rev`. Check the selected asset digest against the upstream
release manifest and update `palm-tls.release.json` alongside the source pin.

## Source and notices

Use the exact app source tag for each binary release. Provide access from the
release notes to the corresponding source, including the build scripts,
icon generator, pinned PalmTLS header and raw pen source, and the toolchain
revision used for the build. Include `LICENSE`, `LICENSE.starter`,
`THIRD_PARTY.md`, and `licenses/` with the app ZIP. Link to the
[PalmTLS release's corresponding-source information](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.6)
for the separately installed library, including wolfSSL and the Palm patches.
If a future release mirrors the PalmTLS binary, preserve its upstream notices
and provide its corresponding source with that distribution.

Keep PalmSyncthing identified as an independent client in the GitHub
description and release notes. For the public release, prefer a distinct
launcher icon and a short label that identifies this Palm client. A
[Syncthing maintainer's guidance](https://forum.syncthing.net/t/using-syncthing-logo/21626/2)
supports use of the upstream logo in open-source integrations and recommends
the original or grayscale logo over a remix.
