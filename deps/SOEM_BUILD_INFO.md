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
- Status: rebuilt from the clean official SOEM v2.0.1 source in this workspace
  and copied to the path above.

## Release Rule

Do not replace `libsoem.a`, `soem.lib`, or `deps/include/soem/` without updating
this file, `THIRD_PARTY_NOTICES.md`, and the release validation notes.
