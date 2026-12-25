# ADR 0012: Project license is GPL-3.0

**Status:** Accepted
Author: architect, 2026-12-01. Decision by the user, 2026-12-01 (`docs/PLAN.md` §10, SR-7). Approved by: architect, 2026-12-01.

## Context
Until now the repository had no `LICENSE` file, so by default all rights were reserved. That blocked two things:
- **Phase 3 (N64).** The working N64 prior art is GPL-3.0: `N64Recomp/N64ModernRuntime` (libultra on the host) and the `n64hub` recompiled ports of MP1–MP3 (`docs/phases/phase-3-feasibility.md` §1, §4). Without a license decision we could only read them.
- **Any distribution beyond developers.** A program shipped without a license cannot be used or redistributed by anyone.

The user decided on 2026-12-01 that the project is licensed under the GNU General Public License, version 3.

## Decision
1. **Our code is GPL-3.0.** The root `LICENSE` holds the unmodified GPL-3.0 text (FSF, "Version 3, 29 June 2007"). Every file we write in this repository (code, CMake, scripts, configs, patches, docs) is covered by it unless a file says otherwise. The SPDX identifier is `GPL-3.0-only` (user decision U-L1, 2026-12-01, `docs/phases/phase-3.md` §10). Per-file SPDX headers are not required now.
2. **Dependencies must be GPL-3.0-compatible.** Acceptable: CC0-1.0, public domain (SQLite's blessing), MIT, ISC, BSD-2/3-Clause, Zlib, libpng, bzip2, Apache-2.0 (compatible with GPL-3.0, in either form, but not with GPL-2.0), the FreeType License (compatible with GPL-3.0; FreeType is also dual-licensed GPL-2.0-or-later), CC-BY-4.0 for headers and data (the FSF lists it as GPL-3.0-compatible), LGPL and GPL-3.0 itself. The license record is: for a source pinned in a lock file, the lock's `license` field; for a vcpkg port, the port's own `vcpkg.spdx.json` at our baseline (`vcpkg.json` has no per-dependency license field) together with the table below. A new dependency adds its row to that table in the same PR, and qa-reviewer checks it at review. `vcpkg.json`'s top-level `license` is `GPL-3.0-only`. A license not on this list needs an architect ruling first.
3. **GPL-3.0 code from the N64 community may now be used**, including `N64ModernRuntime` and the `n64hub` ports, on these conditions:
   - **Determinism rules still apply** (CLAUDE.md rule 4, ADR 0008, ADR 0013). `N64ModernRuntime` cannot be used as it is: every `OSThread` is a host `std::thread`, and its VI/timer events are driven from `std::chrono::high_resolution_clock` on a dedicated thread. We keep our own deterministic libultra layer (`runtimes/n64/ultra/`). Parts that do not touch scheduling or time (for example overlay bookkeeping, PI/SI register handling, EEPROM command decoding) may be adapted from it.
   - **Copied or adapted code keeps its copyright notices** and is recorded with its source repository and full commit hash, in the owning area's lock or README, like every other pin.
   - **Names derived from the unlicensed N64 decomps stay under the decomp rule.** `n64hub`'s committed symbol files and names tables come from the `mariopartyrd` N64 decomps, which have no license. Being inside a GPL-3.0 repository does not license them. Until the decomp authors answer the user's license request, committed symbol maps follow option (c) of the feasibility note (our own map, decomps as a read-only reference), whatever their source.
4. **Users' game dumps and everything built from them are not part of our distribution.** That covers the ROMs, ISOs and RVZs, the extracted assets, N64Recomp output (`RecompiledFuncs/`, generated symbol files), the compiled game modules and the build caches. They are made on the user's machine from the user's own dump (ADR 0001, ADR 0009 D1) and are never distributed by the project. The GPL grants nothing over Nintendo's code or data and cannot: ADR 0001 is unchanged.
5. **Branding note unchanged.** "Mario Party" is a Nintendo trademark. GPL-3.0 is a copyright license and grants no trademark rights. PLAN §2.4 still applies: pick a non-infringing project name before any public release.
6. **Binary releases** (none yet) must ship or offer the corresponding source, the license text and the third-party notices (for example the FreeType credit, the OFL text of the UI font, the BSD and MIT notices of Dawn, aurora and RT64). The MSVC C/C++ runtime and the Windows SDK libraries we link are covered by GPL-3.0's System Libraries exception (GPL-3.0 §1).

### Dependency check (2026-12-01)
Every source we currently pin or install, with its license. All are compatible with GPL-3.0.

| Dependency | Where pinned | License | Compatible |
|---|---|---|---|
| Party Board (`mariopartyrd/partyboard` @ `98ac07f`) | `runtimes/gc_wii/mp4/decomp.lock` | CC0-1.0 | Yes |
| MusyX (`AxioDL/musyx` @ `86851a3`) | `decomp.lock` | CC0-1.0 at our pin | Yes |
| aurora (`encounter/aurora` @ `5143394`) | `decomp.lock`, `runtimes/gc_wii/gx/aurora.lock` | MIT | Yes |
| Dawn (@ `13abc3b`) | `runtimes/gc_wii/gx/dawn.lock` | BSD-3-Clause | Yes |
| Dawn's fetched dependencies: abseil-cpp, SPIRV-Tools (Apache-2.0); SPIRV-Headers (MIT AND CC-BY-4.0); Vulkan-Headers (Apache-2.0 AND MIT); Vulkan-Utility-Libraries (Apache-2.0 AND MIT AND CC-BY-4.0); webgpu-headers (BSD-3-Clause); jinja2, markupsafe (BSD-3-Clause, build-time code generation only) | `dawn.lock` | as listed | Yes. Apache-2.0 is compatible with GPL-3.0 (either form), not with GPL-2.0. |
| SDL3 | `vcpkg.json` (baseline `9e593bb`) | Zlib (with some Apache-2.0 and MIT parts per vcpkg's SPDX) | Yes |
| nlohmann-json, doctest, fmt, RmlUi, itlib, robin-hood-hashing, brotli | `vcpkg.json` and transitive | MIT | Yes |
| json-schema-validator (`pboettch/json-schema-validator`, 2.4.0 at the baseline; validates ruleset files in `rules/`, P2-40) | `vcpkg.json` | MIT | Yes. Built on nlohmann-json (MIT, the row above), which `rules/` also links directly. |
| FreeType (RmlUi dependency) | transitive | FTL OR GPL-2.0-or-later | Yes (FTL is GPL-3.0-compatible; we may also elect GPL-2.0-or-later) |
| abseil (gc-wii feature; the MP4 game module builds its own from `dawn_abseil_cpp`, pinned in `decomp.lock` and `dawn.lock`, ADR 0009 item 8.5) | `vcpkg.json`; `decomp.lock`, `dawn.lock` | Apache-2.0 | Yes |
| xxhash | `vcpkg.json` | BSD-2-Clause | Yes |
| libsodium (netplay crypto, ADR 0015 §1; added with P2-31, row drafted by netplay, approved (architect, 2026-12-15)) | `vcpkg.json` (port 1.0.22 at baseline `9e593bb`) | ISC | Yes |
| miniupnpc (UPnP-IGD port mapping for netplay candidates, ADR 0015 §4.1; P2-37, row drafted by netplay, approved (architect, 2026-12-16); source download approved by the user, 2026-12-16) | `vcpkg.json` (port 2.3.2 at baseline `9e593bb`, tag `miniupnpc_2_3_2`, SHA512-pinned by the port) | BSD-3-Clause (checked against the downloaded source: `miniupnpc/LICENSE` links to the root `LICENSE`, BSD 3-Clause, Thomas Bernard) | Yes |
| zstd (netplay recovery and rejoin transfers, ADR 0014 rule 10; added with P2-35, row drafted by netplay, approved (architect, 2026-12-22)) | `vcpkg.json` (port 1.5.7 at baseline `9e593bb`) | BSD-3-Clause (dual-licensed BSD-3-Clause or GPL-2.0-only; we take BSD-3-Clause) | Yes |
| libpng, zlib, bzip2 | `vcpkg.json` and transitive | libpng-2.0, Zlib, bzip2-1.0.6 | Yes |
| sqlite3 | `vcpkg.json` | public domain (blessing) | Yes |
| winsqlite3 (the Windows build of the MP4 module's Dawn renderer, ADR 0009 item 8.3) | a Windows component: header and import library from the Windows SDK, `winsqlite3.dll` loaded from System32 | public domain (SQLite's blessing) | Yes. Part of Windows, not shipped or redistributed by us. |
| tracy (headers only) | `vcpkg.json` | BSD-3-Clause | Yes |
| Lato Latin font (`ui/assets/fonts/`) | committed with `OFL.txt` | OFL-1.1 | Yes as a separate data file shipped alongside (mere aggregation). It is not compiled into the program. Keep it a separate file. |
| libco API (`runtimes/gc_wii/mp4/include/libco/`) | our own implementation on the SDK coroutines; upstream libco is not a dependency | ours | Yes |
| cpp-httplib (HTTP front of the self-hosted room-listing server, ADR 0015 §5; added with P2-36, row drafted by netplay, accepted by architect, 2026-12-24; download approved by the user, 2026-12-24) | `vcpkg.json` (port 0.51.0 at baseline `9e593bb`, no features) | MIT | Yes. Only `server/` links it, not the app. |
| Unicode Character Database 15.1 (normalization, case folding and general category tables for room names, read from Python 3.13's `unicodedata`; P2-36, row drafted by netplay, accepted by architect, 2026-12-24) | generated files in `server/` (`src/unicode_data.inc`, `worker/src/unicode_ranges.ts`) and `net/` (`src/unicode_refused.inc`, compiled into the app); notice in `server/UNICODE-LICENSE.txt`, which a release of the app must include | Unicode-3.0 | Yes |
| The Worker's development packages: wrangler, miniflare, workerd, esbuild, TypeScript, type definitions and their dependencies (P2-36, row drafted by netplay, accepted by architect, 2026-12-24; download approved by the user, 2026-12-24) | `server/worker/package-lock.json` | MIT, Apache-2.0, BSD, ISC, 0BSD, LGPL-3.0-or-later (sharp's libvips, a dependency of miniflare) and similar | Yes. Used only to check, test and deploy. The deployed Worker has no runtime dependency. |
| Not yet pinned, Phase 3: N64Recomp/RSPRecomp (build tools, run locally), RT64 | to be pinned in N64-M1 | MIT | Yes. RT64's own submodules are checked when it is pinned (P3-03). |

**Not compatible or not usable**, and therefore not dependencies:
- `mariopartyrd/marioparty`, `marioparty2`, `marioparty3` (N64 decomps) and `mariopartyrd/mariopartylib` (the shared Hudson-engine code): **no license**. Read-only reference only. The user's license request (SR-9) covers all four; until it is answered, option (c) applies to anything committed. One exception inside them: `marioparty3`'s `tools/` directory holds files under MIT or Apache-2.0, which are licensed even though the repository as a whole is not; anything taken from there keeps its own notice and is pinned like any other source.
- Nintendo's code and data in any form: not ours to license, never in the repo or a release (ADR 0001).

`marioparty4` is CC0-1.0 since PR #663 merged on 2026-10-15 (merge commit `5b01c79b4910525e3fc5aa312eddd6d014e7f337`). It is not a build input (ADR 0009 D2), but it is now a licensed fallback (ADR 0009, amendment of 2026-12-01).

## Alternatives
- **A permissive license (MIT or similar).** Rejected by the user. It would also have kept `N64ModernRuntime` and the `n64hub` ports reference-only.
- **No license.** Rejected: it blocks any use beyond the authors and any reuse of GPL work.
- **GPL-2.0.** Not considered: it is incompatible with Apache-2.0, which Dawn's dependencies, abseil and parts of SDL3 use.

## Consequences
- runtime-n64 may adapt GPL-3.0 code from `N64ModernRuntime` and `n64hub`, within ADR 0013's rules, with notices and pins recorded.
- Every future dependency is checked against §2. A permissive-only dependency policy is no longer needed.
- Anyone who distributes a build must provide the source. The local game module and the user's dump are not part of that.
- The trademark question (PLAN §2.4) is unaffected and still blocks a public release.
- "Only" vs "or later" was settled by the user on 2026-12-01: `GPL-3.0-only` (U-L1).
