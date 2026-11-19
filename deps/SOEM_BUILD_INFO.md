# SOEM Build Information

This file records the provenance required for the SOEM headers and prebuilt
libraries bundled with the GHand C++ SDK.

## Linux

- Architecture: x86_64
- Current archive: `deps/lib/linux/libsoem.a` (v2.0.0, not yet rebuilt).
- Required archive: Release build from official SOEM v2.0.1 commit
  `49fc34923b973c17700592319159af22157350c9`.
- Shared headers in `deps/include/soem` are already at v2.0.1.
  Rebuild and replace the Linux archive before building or distributing the
  Linux SDK.

## Windows

- Upstream tag: `v2.0.1`
- Commit: `49fc34923b973c17700592319159af22157350c9`
- Headers: `deps/include/soem`

- Architecture: x64
- Compiler: MSVC
- Compiler version: 19.44.35215.0
- CMake generator: Visual Studio 17 2022
- Build type: Release
- Output: `deps/lib/windows/soem.lib`
- Status: rebuilt from the clean official SOEM v2.0.1 source in this workspace
  and copied to the path above.

## Release Rule

Do not replace `libsoem.a`, `soem.lib`, or `deps/include/soem/` without updating
this file, `THIRD_PARTY_NOTICES.md`, and the release validation notes.
