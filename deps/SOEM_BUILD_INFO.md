# SOEM Build Information

This file records the provenance required for the SOEM headers and prebuilt
libraries bundled with the GHand C++ SDK.

- Upstream tag: `v2.0.1`
- Commit: `49fc34923b973c17700592319159af22157350c9`
- Headers: `deps/include/soem`

## Linux

- Architecture: x86_64
- Build environment: Ubuntu 22.04.5 LTS, GCC 11.4.0, CMake 3.28.4
- CMake generator: Unix Makefiles
- Build type: Release
- Output: `deps/lib/linux/libsoem.a`
- Source: unmodified upstream SOEM v2.0.1.

From a clean checkout of the official tag, run:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
  -DSOEM_BUILD_SAMPLES=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build build --target soem
```

Copy `build/libsoem.a` to the SDK output path above. Position-independent code
allows the archive to link into the SDK's shared library.

Release validation: the generated `ec_options.h` matches the bundled header.
The Linux SDK and all examples, including the Qt tactile display, built in
Release mode. The basic connection example's `--help` ran successfully.

## Windows

- Architecture: x64
- Compiler: MSVC
- Compiler version: 19.44.35215.0
- CMake generator: Visual Studio 17 2022
- Build type: Release
- Output: `deps/lib/windows/soem.lib`
- Source: upstream SOEM v2.0.1 with
  [the SDO reply matching patch](soem-sdo-reply-matching.patch).
  The patch makes `ecx_SDOread` match the response subindex as well as the index.

From a clean checkout of the upstream commit listed above, run in PowerShell:

```powershell
$patch = 'E:\GHand-Cpp-SDK\deps\soem-sdo-reply-matching.patch'
git apply --check $patch
git apply $patch
cmake -S . -B build-patched -G "Visual Studio 17 2022" -A x64 `
  -DSOEM_BUILD_SAMPLES=OFF -DBUILD_SHARED_LIBS=OFF
cmake --build build-patched --config Release --target soem
```

Copy `build-patched/Release/soem.lib` to the SDK output path above.
The bundled library has SHA-256
`eff8f677b94d0cf9ae53ead88e73d6eb979e96edcec9277569071db12f814b7f`.

Hardware validation on December 11, 2026: the Windows SDK linked with this
library completed 58 EtherCAT firmware update loops on a GHand Lite 1 with no
FoE transfer failures before the test was stopped. The main controller reported
version `V3.0.2` before and after the test.

## Release Rule

Do not replace `libsoem.a`, `soem.lib`, or `deps/include/soem/` without updating
this file, `THIRD_PARTY_NOTICES.md`, and the release validation notes.
