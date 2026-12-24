# Building

## Requirements
- CMake ≥ 3.25 and Ninja
- A C++20 compiler: MSVC 2022+ on Windows, GCC 13+ or Clang 17+ on Linux
- To build MP4 from your own dump: **exactly LLVM 22.1.3** (clang-cl on Windows). See [The pinned LLVM](#the-pinned-llvm).
- vcpkg. Point `VCPKG_ROOT` at it. Dependencies (SDL3, nlohmann-json, doctest) are declared in `vcpkg.json` and pinned by the baseline in `vcpkg-configuration.json`.
- Python 3 (compliance checks)
- Linux only: the X11/Wayland/audio dev packages listed in `.github/workflows/ci.yml`

## Build and test
Windows (from a "x64 Native Tools" prompt, or after running `vcvars64.bat`):

```bat
cmake --preset windows-debug
cmake --build --preset windows-debug
ctest --preset windows-debug
```

Linux:

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

The `ci-*` presets match CI and treat warnings as errors.

Visual Studio 2022+ ships CMake, Ninja and vcpkg. Set `VCPKG_ROOT` to `<VS install>\VC\vcpkg` if you don't have a standalone vcpkg.

## The pinned LLVM
The MP4 game module is compiled on your machine from your own dump (ADR 0009). It must be compiled with **LLVM 22.1.3**, exactly. Any other version, older or newer, is refused before anything is built, with a message such as:

```
This build needs LLVM 22.1.3, but the compiler found is clang 22.1.4. Install LLVM 22.1.3 and try again (docs/BUILDING.md, "The pinned LLVM").
```

**Why exactly one version:** the compiler version is part of the module's `build_id` (ADR 0009), because numerics and code generation can change between versions (ADR 0008). Two players can only play online together when their `build_id`s match (phase 2 plan §3.2), so everyone has to build with the same compiler. Saved states and replays are tied to the `build_id` too.

The app never downloads or bundles a compiler. You install it yourself:

**Windows, option A: the one bundled with Visual Studio.** Visual Studio 18's "C++ Clang tools for Windows" component installs clang-cl into `<VS install>\VC\Tools\Llvm\x64\bin`, and the build finds it there first. Use it only while it is 22.1.3: check with

```bat
"<VS install>\VC\Tools\Llvm\x64\bin\clang-cl.exe" --version
```

The first line must read `clang version 22.1.3`. A Visual Studio update can change this version. The build then refuses until you switch to option B.

**The revision is checked too.** clang prints the upstream source revision it was built from after the version, for example `clang version 22.1.3 (https://github.com/llvm/llvm-project e9846648…)` for Visual Studio 18's clang-cl. When the compiler prints a revision, it must match the pinned one as well; a compiler that prints none is checked by version only. If the LLVM release from option B prints another revision than Visual Studio's, the reproducible-build test (O5) decides whether both are allowed. Until then, only the pinned revision builds.

**Windows, option B: the LLVM release.** Install LLVM 22.1.3 for Windows x64 from the LLVM project's release page (the `llvmorg-22.1.3` release of `llvm/llvm-project` on GitHub), for example to `C:\Program Files\LLVM`. Then point the build at it when you configure (a new build folder, or delete `CMakeCache.txt` first):

```bat
cmake --preset windows-release ^
  -DMPT_MP4_RECIPE_CLANG_CL="C:/Program Files/LLVM/bin/clang-cl.exe" ^
  -DMPT_GC_WII_CLANG_CXX="C:/Program Files/LLVM/bin/clang-cl.exe"
```

Other parts of the toolchain still come from Visual Studio (lld-link, the Windows SDK and the MSVC runtime), so build from a "x64 Native Tools" prompt as above.

**Both players need the same Visual Studio update and Windows SDK.** The MP4 game module's `build_id` holds the MSVC runtime (CRT and STL) libraries and headers and the Windows SDK libraries it links, by content (ADR 0009, P2-21 amendment item 7). Two Visual Studio updates can ship different runtime files in a folder with the same version number, and they produce a different module. If you and the host differ, joining is refused with a build mismatch, even when both sides use clang 22.1.3. Update Visual Studio (and the Windows SDK component) to the same version on both PCs, then let the app rebuild the module.

**Linux:** not supported for online play in Phase 2 (decision D-2). When it is, the same rule applies: clang 22.1.3, installed by you.

**For developers:** the pin is named by the MP4 recipe (`BuildRecipe::toolchain_pin`, checked by asset-import on every build). Changing it is an ADR 0009 amendment, and it changes every `build_id`, so cached builds are rebuilt and recorded golden trails, save states and replays from the old compiler no longer match.

## Run
```
build/<preset>/core/mario-party-together            # opens the (empty) shell window
build/<preset>/core/mario-party-together --headless --frames 120
build/<preset>/core/mario-party-together --identify path/to/your/dump.z64
```

## Compliance hook
Enable the pre-commit check once per clone. It rejects dumps, extracted assets and binaries:

```bash
git config core.hooksPath .githooks
```
