# Phase 3 feasibility: the N64 trilogy (MP1, MP2, MP3)

**Status:** Draft by runtime-n64, 2026-11-30. **This is runtime-n64's research input for architect, who owns `docs/phases/` and adopts what it accepts into the Phase 3 plan (`docs/PLAN.md` §9).** It is not a phase plan and not approved. No game code exists yet.
**Scope:** research only. Per-title detail is in `docs/titles/mp1.md`, `mp2.md` and `mp3.md`. This note holds what the three titles share: the toolchain, the runtime we would build, determinism and save states, licensing, the recommendation and the first milestone.

Everything below was gathered from public repositories and pages through read-only GitHub queries and web searches between **2026-11-30 and 2026-12-01 (UTC)**. Nothing was downloaded or built, and nothing from a ROM is in this repo or this note.

---

## 1. Ecosystem status (checked 2026-11-30 to 2026-12-01 UTC)

| Project | What it is | Head seen (date) | License | Use for us |
|---|---|---|---|---|
| [N64Recomp/N64Recomp](https://github.com/N64Recomp/N64Recomp) | Static recompiler: MIPS function by function into C, plus RSPRecomp for RSP microcode | `598ce20` (2026-11-03) | MIT | **Build tool.** Run locally by asset-import on the user's ROM. Its output is ROM-derived and never committed. |
| [N64Recomp/N64ModernRuntime](https://github.com/N64Recomp/N64ModernRuntime) | `ultramodern` (libultra on the host: threads, message queues, VI, timers, audio) and `librecomp` (overlays, PI/SI, saves, mods) | `e4342ae` (2026-11-03) | **GPL-3.0** | **Reference only, by default** (§4). Its `events.cpp` drives VI from `std::chrono::high_resolution_clock` on a dedicated thread, and every `OSThread` is a host `std::thread`. Both break our determinism rules (CLAUDE.md rule 4). |
| [rt64/rt64](https://github.com/rt64/rt64) | N64 display-list renderer (D3D12/Vulkan/Metal through plume), F3D-family HLE | `d9817c6` (2026-10-24) | MIT | **Renderer**, presentation only, behind the shell's presenter (`FrameOutput::gpu_texture` or `cpu_rgba8`). |
| [Zelda64Recomp/Zelda64Recomp](https://github.com/Zelda64Recomp/Zelda64Recomp) | The reference recomp (Majora's Mask), latest release v1.2.2 (2025-08-27) | 2026-09-25 | GPL-3.0 | Shows the user-ROM model, as its README stated when read on 2026-11-30 (UTC): prebuilt binaries contain the recompiled code, and the user's US ROM is selected at first run and accepted only if it is the expected version; assets are read from it at runtime. **Our model is stricter** (ADR 0001, ADR 0009 D1): the recompiled code itself is generated and compiled on the user's machine. |
| [mariopartyrd/marioparty](https://github.com/mariopartyrd/marioparty) | MP1 US decomp (successor of the older `gamemasterplc/mpsource`, now 404) | `26dca4f` (2026-06-28) | **None** | Symbols, struct layouts, overlay table. Read-only until licensed. |
| [mariopartyrd/marioparty2](https://github.com/mariopartyrd/marioparty2) | MP2 US decomp | `020a95a` (2026-04-26) | **None** | As above. |
| [mariopartyrd/marioparty3](https://github.com/mariopartyrd/marioparty3) | MP3 US decomp, the most active of the three | `00e1059` (2026-10-23) | **None** (only `tools/` carries MIT/Apache files) | As above. |
| [mariopartyrd/mariopartylib](https://github.com/mariopartyrd/mariopartylib) | Shared Hudson engine code | `0560407` (2024-10-21) | None | Reference. |
| [n64hub/mario-party-recomp](https://github.com/n64hub/mario-party-recomp), [-2-recomp](https://github.com/n64hub/mario-party-2-recomp), [-3-recomp](https://github.com/n64hub/mario-party-3-recomp), [mario-party-engine](https://github.com/n64hub/mario-party-engine) | Working N64Recomp ports of all three games (USA), "AI-written", BYO ROM, releases v0.2.x on 2026-11-30/12-01 | 2026-11-30 to 2026-12-01 | GPL-3.0 | **Proof of feasibility and a reference** (read-only unless §4 changes). |
| [Rainchus/MarioParty3-Recomp](https://github.com/Rainchus/MarioParty3-Recomp) | A second MP3 recomp by a decomp contributor; README is still its template's | default `main` `538f3fc` (2025-03-17); `dev` `c879790` (2025-10-05); `process` `a8cb928` (2026-02-06) | GPL-3.0 | Reference. n64hub's process doc says another MP3 recomp runs Hudson processes as minicoro coroutines. **Which repo that is, is unverified**: a code search of this one for "minicoro" found nothing. |

Decomp completion: none of the three N64 decomps is on decomp.dev, and none publishes a percentage. Each has a matching build from a US ROM, with unmatched functions still as `INCLUDE_ASM`. **For recompilation that does not matter**: N64Recomp needs function boundaries, names, sections and relocations, which the decomp's split config and ELF provide whether or not a function is matched. Tree sizes on 2026-11-30: MP1 616 `.c` files (237 overlay files), MP2 422 (118), MP3 582 (240).

### What the n64hub ports prove (and what they do not)
- All three games boot and play boards and minigames through N64Recomp + N64ModernRuntime + RT64, USA only.
- **Symbols**: they build the decomp's ELF from the ROM (Docker), then generate an N64Recomp symbols TOML into `syms/` and commit names and addresses only. MP1's config states the code is stored uncompressed in the ROM (main plus 131 overlays), so nothing needs decompressing before recompiling.
- **Audio**: the RSP audio microcode (`aspMain`) is recompiled with RSPRecomp (an `aspMain.us.toml` config).
- **The one hard engine problem is the Hudson process scheduler**, which switches between dozens of processes with the game's own `setjmp`/`longjmp` onto per-process stacks in RDRAM. A recompiled C call chain cannot be `longjmp`ed. n64hub runs each process on its own host thread with a baton (one at a time); per n64hub's docs, another MP3 port (unidentified) uses coroutines. We will use coroutines (§3).
- **Not proved**: determinism, replay, save states into a fresh process, netplay, or running without a GPU. Their widescreen and frame-interpolation patches enlarge game display lists and write extra commands into them, so they change game-visible memory.

## 2. Strategy (all three titles)

1. **asset-import** verifies the user's ROM (normalising `.v64`/`.n64` byte order to `.z64` first), then runs a pinned N64Recomp on it with our committed config and symbol map, and compiles the output with Clang into a per-title **game module**, as the MP4 recipe does (ADR 0009 §3). Nothing ROM-derived leaves the machine it was built on.
2. **`runtimes/n64/ultra/`**: our own deterministic libultra layer (threads, messages, events, VI, PI/SI DMA, EEPROM, timers, SP task dispatch, controller reads). It replaces N64ModernRuntime's role. Shared by all three titles.
3. **`runtimes/n64/hudson/`**: the shared Hudson-engine glue (process scheduler as coroutines, overlay bookkeeping, party struct readers), written against a short per-title names header, as n64hub does.
4. **RT64** draws graphics tasks for presentation only. A null renderer runs in CI and headless replays.
5. **Audio**: RSPRecomp'd `aspMain` runs synchronously on the game thread when the game submits an audio task, producing PCM for `audio()`.
6. **Patches** (ruleset hooks, minigame launch) are N64Recomp function hooks and replacements, written in our own C against our own headers. We avoid copying the unlicensed decomp headers into the repo.

## 3. Determinism and save states (proposed ADR, analogous to ADR 0008)

Recompiled N64 code is easier to make deterministic than a decomp port in one important way: **all game state lives in RDRAM as console addresses**, and the recompiler accesses it through byte-swapping macros. There are no host pointers, no host struct padding and no host `long` in game memory. Proposed rules:

1. **One host thread.** Each `OSThread` and each Hudson process is a coroutine with its stack in a runtime arena at a fixed address. Switches happen only inside libultra calls (`osRecvMesg` blocking, `osStartThread`, `osYieldThread`, priority changes) and the Hudson process scheduler's calls, under libultra's own priority rules. The VI retrace is the frame boundary: **one `stepFrame` = one VI field** (NTSC 60000/1001, ADR 0003). The games run their logic at 30 or 60 Hz on top of that.
2. **Virtual time.** CP0 `Count`, `osGetCount` and `osGetTime` come from a virtual clock counting at 46,875,000 Hz (half the 93.75 MHz CPU clock), with a seed-derived epoch.
   - **Field floor, exact.** One NTSC field is 46,875,000 × 1001 / 60000 = 782,031.25 ticks, which is not an integer. The floor at the start of frame `n` is therefore `R_n = epoch + floor(n × 3128125 / 4)`, computed in 64-bit integers (3,128,125 / 4 = 782,031.25). At the start of each frame, `now = max(now, R_n)`, as in the ADR 0008 amendment after P1-13, point 2.
   - **Fixed quantum per query.** Each game-code read of `Count` (through `osGetCount`, `osGetTime` or an inlined `mfc0`) adds a fixed quantum before returning. Proposed value: **469 ticks** (10 µs at 46.875 MHz, rounded up), to be confirmed against the games' busy-waits in S-N1. The value feeds every golden trail, so changing it is an ADR amendment.
   - **Only game code queries time.** As in ADR 0008 §2, our `ultra` layer's internals and every presentation path (renderer, audio output, null vs real backends) never call the public time API, so they cannot change the number of queries.
   - Timers (`osSetTimer`) fire at libultra call boundaries in deadline order, with ties broken by a fixed source order.
3. **I/O completes at fixed points.** PI DMA copies in the call and posts its message at once. SI controller reads return this frame's `InputFrame`. EEPROM reads and writes complete synchronously against the host-owned image (ADR 0004). SP graphics tasks post their "done" messages at a fixed point whatever the renderer does. Audio tasks run in full when submitted.
4. **Numerics.** The game's own math (libultra `sinf`/`cosf`, the game's tables) is recompiled MIPS code, so no host libm is involved except IEEE-exact `sqrt`. Game module built with Clang everywhere, `-ffp-contract=off`, no fast-math (ADR 0008 §4). Float-to-int conversions go through N64Recomp's helpers with the FCSR rounding mode; out-of-range cases get the UBSan run from ADR 0008 §5.
   - **S-N1 check: how the generated code applies FCSR rounding.** If N64Recomp's output sets the host rounding mode (`fesetround` or MXCSR) when the game writes FCSR, the host mode is per-thread CPU state that a coroutine switch does not carry. It must then be saved and restored at every coroutine switch, and included in `SaveState`. If the output applies the mode per operation in software, no host state is involved. Either way the answer is recorded in the ADR.
5. **State hash = RDRAM + small runtime state.** Because RDRAM holds no host addresses, the hash can cover RDRAM by value, plus the virtual clock, scheduler queues, pending timers and events, controller and SI state, and the EEPROM image. This is much simpler than MP4's manifest and needs no pointer translation.
   - **Excluded regions** (framebuffers, the Z-buffer, audio output buffers the game never reads) are allowed only under these rules: each region is derived from **game-visible state** (for example the framebuffer address the game passes to `osViSwapBuffer`, or its color-image commands) or is a **per-build constant**, never from anything the renderer reports. The exclusion list is part of the **build fingerprint**. A region the game CPU writes (for example a framebuffer the CPU clears or draws into) is **never** excluded.
   - **Condition:** RT64 must never write back into game RDRAM in a deterministic session. If a game reads the framebuffer on the CPU (screenshots for transitions, fades), we need a deterministic CPU-side fallback for that read. This is per-title audit work (titles' open questions).
6. **Save states.** RDRAM, EEPROM and the virtual hardware state are portable. The suspended coroutines are not: each one holds a native C call chain of recompiled functions. So N64 work starts with the ADR 0008 §10/§11 model (same build, same platform, fixed module and arena bases), **subject to the Phase 2 ADR that closes ADR 0008 §10**. That exception expires at Phase 2 entry, and the Phase 3 exit is online play, so the N64 runtime must meet whatever that ADR decides for netplay desync recovery (§7, architect question). Two ways to do better than same-build states are worth a spike: restoring only at points where every coroutine is parked in a known libultra or Hudson process scheduler wait (and rebuilding the chain by re-entering from that wait); or recompiling the wait-callers as resumable functions.
7. **Presentation patches are game state.** Widescreen, frame interpolation tags and display-list resizing all change RDRAM. Phase 3 runs the games at native 4:3 with no such patches. Any later presentation patch is part of the build fingerprint, and all peers in a session must use the same set.

## 4. Licensing (needs decisions, see §7)

- **This repo has no `LICENSE` file.** Linking N64ModernRuntime (GPL-3.0) into the shell, or copying from the n64hub ports (GPL-3.0), would make the distributed program GPL-3.0. N64Recomp is MIT; its license places no obligation on the generated code, which is ROM-derived and stays local. RT64 (MIT) carries no such obligation either. **Default in this note: write our own `ultra` layer**, using N64ModernRuntime and n64hub only as references for behaviour, not as code sources. We need our own layer anyway for determinism.
- **The three N64 decomps have no license**, the same position as `marioparty4` before ADR 0009. The same organisation licensed its GameCube/Wii decomps (MP4–MP9) and Party Board CC0. Until a license lands, we can read the decomps, but our committed symbol maps and patch headers should not copy them wholesale. Options:
  - (a) ask mariopartyrd to add CC0 to `marioparty`, `marioparty2` and `marioparty3` (the user or the coordinator would have to send that request);
  - (b) generate symbols on the user's machine at import time from a pinned decomp checkout, so only a short list of our own hook names and addresses is committed;
  - (c) build our own symbol map independently (addresses are facts; names our own), with the decomps as a read-only reference.

  **(c) is the option that matches the MP4 precedent**: under ADR 0009 (D2, §5) the unlicensed `marioparty4` is a read-only reference and never a build input. **(b) goes further than the MP4 rule**, because it makes an unlicensed decomp a build input on the user's machine, so it needs its own decision (user and architect) before we rely on it. (a) removes the question for all options. Until then, the working assumption is (c) for anything committed, with (b) used only in local, developer-only spikes if that decision allows it.
- The CC0 or GPL grants never cover Nintendo's rights; ADR 0001 is unchanged.

## 5. Recommendation

**Do MP1 first.** Then MP2, then MP3, all on the same `ultra` and `hudson` layers.

- MP1 is the smallest of the three and the oldest version of Hudson's engine. MP2 is a direct evolution of it (n64hub's names table shows MP1 and MP2 share the scheduler names, while MP3 renamed them), so MP1 work carries to MP2 almost unchanged.
- MP1's analog-stick-spin minigames are an explicit Phase 3 exit item (`docs/PLAN.md` §7). Starting there puts the input-mapping work on the critical path early instead of last.
- MP1's decomp is in good shape (616 files, updated June 2026) and its symbols are already proven by a working recomp.
- MP3 has the most active decomp and the richest content (Duel mode, items, 8 characters), so it is the best **second** check of the shared layers, and the right title for a later "Greatest Hits" pool. If the MP1 symbol pass turns out weaker than expected, MP3 is the fallback first title.

### First milestone (N64-M1): MP1 boots to the title screen behind `ITitleRuntime`
Scope: developer-only build, USA ROM only, Windows first.
1. Spike S-N1 (local, nothing committed but configs and notes): N64Recomp on the user's MP1 ROM with a symbol map chosen under §4 (our own, or a local decomp build if option (b) is allowed); the output compiles with Clang into a game module.
2. `runtimes/n64/ultra` minimum: threads as coroutines, message queues, VI retrace per `stepFrame`, PI DMA, virtual time, SI controller reads with an all-released pad, EEPROM against a blank host image, SP task dispatch with a null renderer.
3. `runtimes/n64/hudson`: the Hudson process scheduler on coroutines.
4. `Mp1Runtime : ITitleRuntime` passes the conformance suite and reaches the title screen headless.
5. Determinism: two headless runs of the same input replay give the same `stateHash()` trail over at least 3,600 fields (RDRAM-based hash, §3.5).
6. RT64 presents the title screen through the shell's presenter.

N64-M2: menus driven by input, a full 4-player party on one board, audio on. N64-M3: adapter `readParty`, ruleset hooks and the stick-spin input profile. Then MP2 and MP3.

## 6. Key risks

| Risk | Likelihood / impact | Mitigation |
|---|---|---|
| Hudson processes on coroutines: the game's `setjmp`/`longjmp` replaced by native switches | Med / High | Prior art in two ports. Reuse the audited context switch from the GC SDK layer if architect agrees to share it. |
| CPU reads of framebuffer memory make logic depend on the renderer | Unknown / High | Per-title audit in S-N1. Exclude renderer-only regions from the hash and add a CPU-side path where the game really reads them. |
| Save states into a fresh process (native call chains in coroutines) | High / Med | Start with the ADR 0008 §10/§11 model, subject to the Phase 2 ADR that closes §10. Research checkpoint-at-wait restores for Phase 3 netplay recovery (Phase 2 is MP4 only). |
| License: GPL-3.0 runtime and the unlicensed decomps | Med / High | Own `ultra` layer; our own symbol map (§4 option c) unless (b) is approved; ask upstream for CC0. User decision on project license. |
| RT64 and Dawn (MP4's GPU stack) in one process, and RT64 wanting its own swap chain | Med / Med | Render RT64 offscreen and hand a texture to the presenter (`FrameOutput::gpu_texture`), or `cpu_rgba8` readback first. Spike before N64-M1 step 6. |
| Symbol generation needs a Linux decomp toolchain (WSL2/Docker), which the current development environment does not have | High / Med | Spike whether a splat-only pass (Python, no IDO compile) gives N64Recomp enough; otherwise the user installs WSL2. |
| Stick-spin minigames on keyboard | Med / Med | Input profile only (no gameplay change): a held key emits a deterministic stick rotation at a capped rate, recorded in `InputFrame`. With input-mapping. |
| AVX/SSE4.1 assumptions in N64Recomp output or RT64 vs our SSE2 baseline | Low / Low | Check generated code flags in S-N1. |

## 7. What we need

### From the user
- **ROM dumps you own** (only MP1 for N64-M1; MP2 and MP3 later). All three: **USA, the single retail revision, 32 MiB cartridge dumps**, `.z64` (big-endian) preferred; `.v64` and `.n64` are fine because asset-import will normalise the byte order.
  - *Mario Party* (USA)
  - *Mario Party 2* (USA)
  - *Mario Party 3* (USA)

  asset-import verifies them against public No-Intro records and records the hashes in `known_dumps.json`. PAL and Japanese versions are out of scope: none of the decomps targets them. Tell the coordinator where the files are; runtime-n64 never reads or handles them itself.
- **Project license.** Is GPL-3.0 acceptable for the distributed program? If not, we write our own libultra layer (the default here). If yes, we may still prefer our own for determinism, but could reuse code.
- **Upstream license request.** Are you willing to ask mariopartyrd (or let the coordinator draft a request for you to send) for a CC0 license on the three N64 decomps, as they did for the GameCube ones?
- **Linux toolchain.** Symbol generation probably needs WSL2 or Docker, which the current development environment does not have yet.
- **Decomp as a build input.** Whether option (b) in §4 (an unlicensed decomp used as a local build input) is acceptable, given that ADR 0009 kept `marioparty4` out of the build.

### From the architect
- A Phase 3 plan, and an ADR for N64 runtime determinism and state (§3), including whether the coroutine context switch and virtual-time code move out of `runtimes/gc_wii/` into a shared place.
- How the Phase 2 ADR that closes ADR 0008 §10 applies to N64 save states (§3.6): Phase 3 exits on online play, so same-build, same-platform states may not be enough for desync recovery.
- A ruling on §4 option (b) versus (c) for symbols.
- Whether `launchMinigame` for N64 can be designed now (Phase 5 contract) or only noted.

### From other agents
- **asset-import:** N64 ROM verification (byte-order normalisation, No-Intro records), a recomp recipe step (N64Recomp + RSPRecomp + Clang), symbol generation.
- **input-mapping:** an `mp1` stick-spin profile (§6).
- **qa-reviewer:** compliance-scanner rules for N64Recomp output (`RecompiledFuncs/`, `funcs_*.c`) and generated symbol files.
