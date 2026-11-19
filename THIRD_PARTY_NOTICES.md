# Third-Party Notices

GHand C++ SDK includes or links against third-party software. Each third-party component remains subject to its own license terms.

## SOEM

- Name: Simple Open EtherCAT Master (SOEM)
- Windows: v2.0.1, commit 49fc34923b973c17700592319159af22157350c9
- Project: https://github.com/OpenEtherCATsociety/SOEM
- Linux release tag: `v2.0.0`
- Linux commit: `304d1c05eab77dc0d426f1a5cf09c8cc7dc03713`
- Linux release short SHA: `304d1c0`
- License: GPLv3 / Commercial dual license
- Usage in this distribution: GPLv3 option
- Integration: statically linked into `ghand` (`libsoem.a` / `soem.lib`)
- Local modifications for release builds: None

The original SOEM copyright notices and license terms are preserved. See
`LICENSES/SOEM-LICENSE.md` and `deps/SOEM_BUILD_INFO.md`.

When distributing binaries built with SOEM, provide the corresponding official
SOEM source code for the platform identified above. Release binaries must be built from an
unmodified checkout of the corresponding official SOEM tag.

## libmodbus

- Name: libmodbus
- Version: system package on Linux; Windows binary distribution version must be verified with the shipped DLL/import library
- Project: https://github.com/stephane/libmodbus
- License: LGPL-2.1-or-later
- Integration: dynamically linked
- Local modifications: None expected

Linux:
- Source builds use system libmodbus. The Linux bundle includes its shared
  runtime, with versions in `dist/linux/PACKAGES.tsv` and distribution
  notices in `dist/linux/LICENSES/packages/`.
- Debian/Ubuntu package: `libmodbus-dev`

Windows:
- Windows release packages may include `modbus.dll` and `libmodbus.lib`.
- If libmodbus binaries are included in a Windows binary distribution, the
  applicable license notice, verified version, and corresponding source
  information must be provided with that distribution.

libmodbus remains licensed under LGPL-2.1-or-later. See `LICENSES/LGPL-2.1-or-later.txt` and `LICENSES/libmodbus-NOTICE.txt`.

Users must be able to replace the dynamically linked libmodbus binary with an
ABI-compatible modified version. When distributing libmodbus binaries, provide
the corresponding libmodbus source code, including any local modifications if
present.

## nlohmann/json

- Name: JSON for Modern C++
- Project: https://github.com/nlohmann/json
- License: MIT
- Integration: header-only (`deps/include/nlohmann/json.hpp`)

See `LICENSES/nlohmann-json-MIT.txt`.

## WinPcap

- Name: WinPcap Developer Pack components
- Project: https://www.winpcap.org/
- License: WinPcap BSD-style license and incorporated component notices
- Integration: Windows EtherCAT build dependency

Distributed components include WinPcap-compatible headers and import libraries such as `wpcap.lib` and `Packet.lib`.

See `LICENSES/WinPcap.txt`.

## Qt (optional tactile display)

- Version: 6.9.1, Windows x64/MSVC 2022 runtime subset.
- Location: `dist/windows/`.
- Integration: dynamically linked Core, Gui and Widgets, with Network and Svg
  dependencies deployed by windeployqt; the bundled DLLs and
  plugins retain their own upstream license terms and notices.
- Project and licensing: https://doc.qt.io/qt-6/licensing.html
- Corresponding upstream source: https://download.qt.io/archive/qt/6.9/6.9.1/submodules/
- Original license texts are retained in `dist/windows/LICENSES/Qt/`;
  deployment is documented in `dist/README.md`.
- Runtime files are deployed from the local Qt 6.9.1 MSVC 2022 x64 installation
  using windeployqt. Building the GUI requires a local Qt development installation.

## OpenSSL

On Linux, GHand uses OpenSSL for hashing support. The Linux bundle includes
its shared runtime and distribution notices in `dist/linux/LICENSES/packages/`.

Exact binary/source versions are recorded in `dist/linux/PACKAGES.tsv`.


## Linux runtime bundle

`scripts/package_linux.py` deploys local Qt 6 libraries, plugins and shared
library dependencies to `dist/linux/`. They remain dynamically linked and
replaceable. Exact Debian/Ubuntu binary and source package versions are in
`PACKAGES.tsv`; copyright notices, license terms and source locations are in
`LICENSES/packages/`, with referenced license texts in `LICENSES/common-licenses/`.
Matching distribution sources can be obtained using
`apt-get source <source>=<source_version>` with distribution deb-src repositories.
The host glibc and ELF loader are not bundled.
