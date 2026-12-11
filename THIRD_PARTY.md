# Third-party notices

- **PalmTLS** provides the public header and raw pen ARM helper used to build
  PalmSyncthing. The runtime library is a separate PRC from the same
  [upstream 0.1.15 release](https://github.com/palmsnipe/palm-tls/releases/tag/v0.1.15).
  PalmTLS is GPL-3.0-or-later. Its runtime also incorporates wolfSSL and an
  inversion schedule from Go. See the
  [PalmTLS third-party notices](https://github.com/palmsnipe/palm-tls/blob/v0.1.15/THIRD_PARTY.md)
  for their terms and the exact sources.
- **Project Nayuki's QR Code generator 1.8.0** is included under
  `src/vendor/qrcodegen/` and compiled into the app. Copyright (c) Project
  Nayuki. See the [MIT notice](licenses/qrcodegen-MIT.txt).
- **Palm OS starter code** retains its original MIT terms. See the
  [starter code notice](licenses/palm-os-starter-MIT.txt).
- **Launcher artwork** adapts the
  [Syncthing logo](https://github.com/syncthing/syncthing/blob/v2.1.7/assets/logo-only.svg)
  by the Syncthing Authors. The Palm adaptation and its generator
  (`tools/make_launcher_icons.py`) are available under the
  [Mozilla Public License 2.0](licenses/MPL-2.0.txt). The icon previews show
  that artwork. PalmSyncthing is an independent client. The license notice
  does not grant trademark rights.
- **GitHub mark** beside the GitHub repository link uses the
  [GitHub Octicon](https://github.com/primer/octicons/blob/41c780575654fe4fef3fc4e91a46c8c0e91b233b/icons/mark-github-16.svg),
  rasterized for Palm OS. The mark is subject to the
  [GitHub logo policy](https://docs.github.com/en/site-policy/other-site-policies/github-logo-policy).

The Palm OS SDK and toolchain are separate build prerequisites with their
own terms. The stock Syncthing desktop program is a separate peer used for
interoperability tests.
