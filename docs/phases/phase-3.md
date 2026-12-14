# Phase 3 plan: the N64 trilogy (MP1, MP2, MP3)

**Status:** Approved by the user, 2026-12-01 (U-0, §10). Gate G3a (S-N1 may start) is met. S-N1 is done for MP1 (PR #125, `docs/titles/mp1.md` §10). Gate G3b (N64 runtime code) follows ADR 0013's acceptance, which is ready for its full-tier review (§6).
**Author:** architect, 2026-12-01. Adopts runtime-n64's research: `docs/phases/phase-3-feasibility.md` and `docs/titles/mp1.md`, `mp2.md`, `mp3.md` (merged in PR #118).
**Baseline:** `main` at `98162bb`.
**Parallel track (SR-1):** Phase 3 runs alongside the close of Phase 1 and alongside Phase 2. Everything up to milestone N64-M5 depends only on Phase 1's contracts and on our own work. Only these wait for Phase 2 (§2, §4, §6): online play (X1), desync recovery (the recovery half of X4), the Phase 2 save-state ADR (X10's last sentence), and the ruleset schema (X7, P3-17).

## 1. Goal and scope

From `docs/PLAN.md` §7:

> **Goal:** MP1–3 via recomp. Adapters and presets. Fix MP1's analog-stick-spin minigames for keyboard.
> **Exit:** MP1/2/3 Only presets playable online.

### In scope
- Static recompilation of the user's own USA ROMs with a pinned N64Recomp (and RSPRecomp for the audio microcode), built into a per-title game module **on the user's machine** by asset-import (ADR 0001, ADR 0009 D1).
- Our own deterministic libultra layer (`runtimes/n64/ultra/`) and Hudson-engine glue (`runtimes/n64/hudson/`), shared by the three titles, under ADR 0013.
- RT64 for presentation only, behind the shell's presenter. A null renderer for CI and headless replays.
- `Mp1Runtime`, `Mp2Runtime`, `Mp3Runtime` behind `ITitleRuntime`; `adapters/mp1..mp3` behind `ITitleAdapter` (catalog, `readParty`, ruleset hooks).
- N64 ROM verification and the recomp recipe in asset-import.
- Per-title input profiles, including the MP1 stick-spin profile that makes rotation minigames playable on a keyboard.
- "Mario Party 1 Only", "Mario Party 2 Only" and "Mario Party 3 Only" presets, on the Phase 2 ruleset schema.
- Online play of those presets through Phase 2's netplay.

### Non-goals (explicitly out of Phase 3)
- PAL and Japanese versions (no decomp targets them).
- Widescreen, frame interpolation, higher internal frame rates and any other patch that changes game memory (ADR 0013 rule 14). Native 4:3 only.
- `launchMinigame` and cross-title parties (Phase 5). The N64 approach is recorded (`mp1.md` §6) and the adapters keep the hooks it needs in mind, but nothing is built.
- MP3 Duel mode as a preset (Battle Royale only; Duel boards stay in the catalog). Decided by the user (U-6, 2026-12-01).
- Controller Pak data management, Rumble Pak output (rumble may be added later; it never feeds game state).
- Linux as an exit requirement (user, U-4, 2026-12-01). Linux follows the Phase 2 rule: no session with a Linux peer until its replay trails match Windows.
- More than 4 seats.

## 2. Starting point (2026-12-01)

- **S-N1 done for MP1 (2026-12-01, PR #125).** Option (c) carries N64Recomp over the whole ROM with no Linux toolchain; Clang builds one module; every ADR 0013 open item has an MP1 answer. architect's rulings on it are folded into ADR 0013 (§10, "Rulings on S-N1").
- **Research done.** runtime-n64's feasibility note and three title notes are merged (PR #118). **Architect accepts them as the Phase 3 gate** (`docs/PLAN.md` §7) with the rulings in this plan. No N64 code exists.
- **Dumps.** The user owns MP1, MP2 and MP3 (USA) `.z64` dumps. Their location is known to the coordinator and is never written into committed files (Phase 1 plan §10, "Local dump locations": tools use `MPT_DUMP_DIR`). runtime-n64 never reads the dumps itself; the dump lane and asset-import do.
- **License.** The project is GPL-3.0 (ADR 0012). `N64ModernRuntime` and the `n64hub` ports may be adapted, within ADR 0013's determinism rules.
- **Decomps.** The three `mariopartyrd` N64 decomps and the shared Hudson-engine code (`mariopartylib`) have no license. The user is sending a license request covering all four. Until they answer, **option (c)** applies to everything committed: our own symbol map, written by us, with the decomps as a read-only reference (feasibility note §4). This also covers symbol files copied from `n64hub`, because their names come from the decomps (ADR 0012 §3).
- **Phase 1** is closing on Windows (E4, E6–E11 open). Its contracts (core v1, ADRs 0003–0011, the conformance suite, the replay format) are what Phase 3 builds on.
- **Phase 2** has no plan yet. `net/`, `server/` and `rules/` do not exist. The ADR that closes the ADR 0008 §10 save-state exception (Phase 2 entry blocker) is not written. *Update 2026-12-13: the Phase 2 plan is `docs/phases/phase-2.md`; that ADR is ADR 0014 (gate G2b there).*

## 3. Architecture

```
asset-import (user's machine)                          repo (committed, ours)
  ROM ─▶ normalise to .z64 ─▶ verify hash              runtimes/n64/<title>/recomp.toml, rsp/*.toml,
        ─▶ N64Recomp + RSPRecomp (pinned)  ◀────────── symbols (option c), hooks, patches (our C), <title>/n64.lock
        ─▶ Clang (ADR 0008 §4 flags)
        ─▶ <title> game module + build fingerprint ─▶ user cache (never committed, never distributed)

shell ─▶ Mp1Runtime : ITitleRuntime ─▶ game module (fixed base)
                                         ├─ recompiled game code (RDRAM at console addresses)
                                         ├─ runtimes/n64/hudson   (Hudson processes on coroutines)
                                         ├─ runtimes/n64/ultra    (threads, messages, VI, timers, PI/SI, EEPROM, SP tasks, virtual time)
                                         └─ runtimes/common/coro  (shared context switch + clock floor, P3-02)
      ─▶ presenter ◀─ RT64 (reads RDRAM display lists, never writes RDRAM) | null renderer
      ─▶ adapters/mp1 : ITitleAdapter (reads RDRAM by value; hooks as N64Recomp function replacements)
```

- **No core contract change.** Everything fits `ITitleRuntime`/`ITitleAdapter` v1. If a change turns out to be needed, it goes through an ADR first.
- **Title-specific logic stays in `runtimes/n64/<title>/` and `adapters/<title>/`.** `ultra` and `hudson` are shared engine layers with a per-title names header; nothing title-specific leaks into `core/`, `net/`, `rules/` or `ui/`.
- **The N64 recipe follows the MP4 pattern** (ADR 0009 §3, PLAN §6): everything title-specific about the build lives in `runtimes/n64/<title>/` (configs, symbol map, hooks, patches, `n64.lock`) and is owned by runtime-n64. asset-import owns the generic step that verifies the dump, runs that recipe and manages the cache. PLAN §6 has the `runtimes/n64/<title>/` row.
- **New path:** `runtimes/common/` (shared context switch and clock arithmetic). Owner runtime-gc-wii, runtime-n64 a required reviewer. Added to PLAN §6 when ADR 0013 is accepted.

## 4. Exit criteria

Phase 3 is done when all of these hold. "Each title" means MP1, MP2 and MP3.

| # | Criterion | How it is verified |
|---|---|---|
| X1 | **Online presets.** For each title, its "Only" preset is played online to the end: the host plus one remote peer on a separate PC, 2 human seats and 2 CPU seats, at least 10 turns, through to the final results, with no desync and no crash or soft-lock (user, U-3, 2026-12-01). | Manual sign-off checklist in each `docs/titles/<id>.md`; the host's replay and both peers' hash trails kept locally as evidence; the Director reports `phase == finished`. **Needs Phase 2's lobby, lockstep and ruleset schema.** |
| X2 | **Replay determinism.** For each title, a recorded full-party replay played back headless gives a hash trail (every 60 frames) identical to the live trail and across 2 runs in separate processes, on Windows. Cross-platform per the Phase 2 rule (before any session with a Linux peer). | Dump lane `mpt_dump_lane` replay mode, per title. |
| X3 | **Hash coverage.** Changing the seed, or flipping one input bit at frame N that the game consumes at frame N (for example a menu confirm on a frame where the menu reads it), changes the trail at the first checkpoint after N. Every runtime-state item in ADR 0013 rule 11, and RDRAM itself, has a perturbation test. Excluded RDRAM regions are listed in the title notes with their derivation rule. | Synthetic tests for `ultra` state items in public CI; dump-gated `n64_hash_perturbation_*` per title. |
| X4 | **Save states and recovery.** In-process round trip (save, destroy, recreate, load, continue) matches an uninterrupted run, for each title. Desync recovery works the way the Phase 2 save-state ADR specifies, shown by a forced desync in a two-peer session. | Dump-gated round-trip test; netplay simulation run with an injected divergence. **Recovery half needs the Phase 2 ADR.** |
| X5 | **Presentation independence.** The trail is identical with the null renderer and RT64, and at internal scale 1 and 2. | Dump-gated test matrix per title. |
| X6 | **Input.** Every party-eligible minigame of each title has a working mapping on keyboard and on a standard controller. Every stick-spin minigame is playable on keyboard through the stick-spin profile, with the rotation rate capped to match a strong human on a pad (U-3b). Minigame-specific bugs follow SR-6. | Coverage table in each title note (as `mp4.md` §18), filled from manual or scripted dump-lane runs; synthetic tests of the profile in public CI. |
| X7 | **Rulesets.** The three "Only" presets validate against the Phase 2 schema. Starting coins, star cost, turn count and minigame pool are applied through adapter hooks and confirmed by `readParty` during a party. Any option a title cannot support is reported as unsupported by validation, not silently ignored. | rules-engine validation tests; dump-gated hook tests per title; hook rows in each title note §8. |
| X8 | **Import.** `.z64`, `.v64` and `.n64` dumps of each USA ROM are normalised and verified; unknown, truncated, wrong-title, PAL and JP dumps are rejected with their own message. A verified ROM builds once into the cache and is rebuilt only when its inputs change (dump hash, pins, committed configs, toolchain). | asset-import tests on synthetic images; dump lane for the real build. |
| X9 | **Compliance.** CI's scanner passes on every Phase 3 commit. No ROM, N64Recomp output, generated symbol file, game module or decomp-derived file is tracked. No wall-clock, unseeded RNG or thread-timing reads in `runtimes/n64/`, `runtimes/common/` or `adapters/mp1..mp3/`. | CI compliance job with the P3-18 rules; qa review. |
| X10 | **Contracts and ADRs.** `Mp1Runtime`, `Mp2Runtime` and `Mp3Runtime` pass the shared conformance suite. ADR 0013 is Accepted. The Phase 2 save-state ADR is Accepted and ADR 0013 rule 17 is resolved against it. | Dump lane (conformance), `docs/adr/`. |
| X11 | **Performance.** On the reference machine (Phase 1 D7), with RT64: p99 frame time under one field (16.68 ms) and no audio underruns over a 10-turn party, for each title. | Shell `--stats` from a replay run. |
| X12 | **Licensing.** Every external we build from is pinned by full commit hash with its SPDX license (N64Recomp, RSPRecomp, RT64 and RT64's submodules). Code adapted from GPL-3.0 projects keeps its notices and is recorded with its source and commit (ADR 0012 §3). | qa review of the locks and notices. |

**Dependence on Phase 2.** X1 needs Phase 2's netplay (lobby, lockstep, room join) and ruleset schema; X7 (and P3-17) needs the ruleset schema; X4's recovery half and X10's last sentence need the Phase 2 ADR that closes ADR 0008 §10. All other criteria can be met before Phase 2 exits.

## 5. Work items

One owner each. "Test" says how the item is accepted.

### architect (`docs/adr/`, `docs/phases/`, `docs/PLAN.md`, `core/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-01 | ADR 0012 (license, Accepted) and ADR 0013 (N64 determinism and state, Proposed). Move 0013 to Accepted after S-N1; add the `runtimes/common/` row to PLAN §6. | ADR format | S-N1 | qa docs review |
| P3-21 | N64 toolchain and local-build ADR (the ADR 0009 analogue): pins of N64Recomp, RSPRecomp, RT64 (with its DXC DLLs), the recipe, the build fingerprint and the symbol-map rule. **Basis (S-N1, ADR 0013 rules 18–20):** symbols are derived at import time on the user's machine by our own Python derivation script from ROM facts (header entry point and entry code, main text end, the game's overlay table address and count, opaque ranges under rule 19). Committed: the script, its per-title constants, the ignore/replace list (replaced libultra functions under their public API names, rule 18) and the hook names and addresses. Never committed: the generated symbol file, N64Recomp output, the module. The script never decodes a rule 19 range. The build fingerprint covers the script, its constants and the seed boot hook. | ADR 0001, 0009, 0012, 0013 | S-N1 (done), P3-03 | qa docs review |
| P3-22 | Rulings for Phase 2 interplay: apply the Phase 2 save-state ADR to N64 (ADR 0013 rule 17), with S-N2's result as input. | ADR 0008 §10, 0013 | Phase 2 ADR, S-N2 | ADR amendment |

### runtime-gc-wii (`runtimes/gc_wii/`, `runtimes/common/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-02 | Move the audited context switch (and the virtual-clock floor arithmetic) from `runtimes/gc_wii/sdk` to `runtimes/common/coro/`, with no behaviour change. | ADR 0008 amendment after P1-13 point 1; ADR 0013 rule 1 | ADR 0013 Accepted | Existing switch tests run from the new place on both CI OSes; MP4 golden trails unchanged (dump lane) |

### runtime-n64 (`runtimes/n64/`, `adapters/mp1..mp3/`, `docs/titles/mp1..mp3.md`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| S-N1 | **Spike** (§6.1). Local only; commits configs and notes, nothing ROM-derived. | ADR 0001, 0012 §3, option (c) | G3a | Answers in `mp1.md` and ADR 0013's open list |
| P3-03 | Pin N64Recomp, RSPRecomp and RT64 (and RT64's submodules) in `runtimes/n64/mp1/n64.lock` with SPDX licenses (MP2 and MP3 carry the same pins in their own locks). | ADR 0012 §2 | S-N1 | qa review; X12 |
| P3-04 | `runtimes/n64/ultra/` minimum: threads as coroutines, message queues, VI per `stepFrame`, PI DMA, virtual time (ADR 0013 rules 3–6), SI with a released pad, EEPROM on a host image, SP task dispatch with a null renderer, fixed hardware answers. | ADR 0013 rules 1–7 | G3b | Synthetic public-CI tests: priority scheduling, `R_n` exactness over 10^6 frames, quantum, timer ordering, PI/SI/EEPROM completion |
| P3-05 | `runtimes/n64/hudson/`: Hudson processes on coroutines, names header per title, jmp_buf register seeding. **Precondition:** MP1's fifth scheduler entry point (process creation) is located and recorded in `mp1.md` §8 (S-N1 found four of five). | ADR 0013 rules 1, 18 | P3-04 | Synthetic tests of process create/sleep/wait/end ordering |
| P3-06 | `Mp1Runtime` reaches the title screen headless (N64-M1), including the MP1 seed boot hook (ADR 0013 rule 3) with its Debug dump-lane write watch (§6.2 preconditions, including its window) and the rule 19 fault stub for the 64DD island. | `ITitleRuntime` v1, ADR 0011, ADR 0013 rules 3, 19 | P3-04, P3-05, P3-14 | §6.2 |
| P3-07 | RT64 behind the presenter: offscreen render to `FrameOutput::gpu_texture`, `cpu_rgba8` readback first if simpler; RDRAM write-back off. Includes spike S-N3 (RT64 and Dawn in one process). | ADR 0013 rule 8; presenter contract | P3-06 | X5 matrix; title screen presented in the shell |
| P3-08 | N64-M2 for MP1: menus by input, full 4-seat party on one board, audio (RSPRecomp'd microcode), in-process save states. | ADR 0013 rules 7, 15, 16 | P3-06, P3-15 | X2 and X4 (in-process) for MP1 |
| P3-09 | `adapters/mp1` (N64-M3): the overlay 002 screen-capture decision (ADR 0013 rule 8: presentation-only substitution unless the game reads the pixels); catalog with stable IDs, `readParty` by value from RDRAM, hooks for starting coins, star cost, turn count and minigame pool; hook rows in `mp1.md` §8. | `ITitleAdapter` v1; option (c) | P3-08 | Dump-gated hook tests; X7 for MP1 |
| P3-10 | MP2 runtime and adapter on the shared layers (N64-M4). | as P3-06–P3-09 | P3-09 | X2–X8 for MP2 |
| P3-11 | MP3 runtime and adapter, Battle Royale (N64-M5). | as above | P3-10 | X2–X8 for MP3 |
| P3-12 (S-N2) | **Spike:** checkpoint-at-wait save states (ADR 0013 rule 17 α): load a state into a fresh process without transferring host stacks. Input to the Phase 2 ADR. | ADR 0013 rule 17 | P3-08 | A report and a dump-lane run: fresh-process load matches an uninterrupted run, or the reason it cannot |

### asset-import (`asset-import/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-13 | N64 ROM verification: detect byte order from the header and normalise `.v64`/`.n64` to `.z64` in memory; hash the normalised image; `known_dumps.json` entries for the three USA ROMs from public No-Intro records (hashes only); distinct messages for PAL, JP, unknown, truncated and wrong-title images. | ADR 0001; `VerifiedDump` | none (can start now) | Synthetic images (generated headers and padding, no game bytes) in public CI; X8 |
| P3-14 | Generic N64 build step: after verification, run the per-title recipe from `runtimes/n64/<title>/` (pinned N64Recomp and RSPRecomp, committed configs and symbol map; runtime-n64 owns that content) and compile with Clang under ADR 0008 §4 flags into the game module in the user cache; build fingerprint covers the dump hash, pins, configs, toolchain and ADR 0013 constants; rebuild only when one changes. | ADR 0009 §3 pattern; P3-21 | S-N1, P3-03 | Dump lane build; rebuild-trigger tests on synthetic inputs |

### input-mapping (`input/`, `input/profiles/mp1..mp3/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-15 | N64 pad profiles (stick, C-buttons, Z/L/R, Start) for keyboard and a standard controller, per title. | `InputFrame`; title profile loader | P3-06 | Synthetic tests; X6 tables |
| P3-16 | **Stick-spin profile:** a held key (or button) emits a stick angle that advances by a fixed step per field up to a capped rotation rate; the `InputFrame` carries ordinary stick values, so replays stay deterministic and no game patch is needed. List of affected minigames built with runtime-n64 from the catalog (P3-09). | `InputFrame`; ADR 0013 rule 7 | P3-15, P3-09 | Synthetic tests: exact angle sequence, cap; MP1 rotation minigames playable on keyboard (X6) |

### rules-engine (`rules/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-17 | "Mario Party 1/2/3 Only" presets and any title-specific options on the Phase 2 schema; resolution against installed titles; validation reports unsupported options. | Phase 2 ruleset schema | Phase 2 schema, P3-09 | Validation tests; X7 |

### netplay (`net/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-19 | N64 titles in netplay: join check compares the dump hash and the N64 build fingerprint; the netplay simulation runs an N64 runtime; desync recovery per the Phase 2 ADR. | Phase 2 netplay; ADR 0013 rule 17 | Phase 2 netplay, P3-08 | Simulation with an injected divergence (X4); X1 sessions |

### qa-reviewer (`tests/`, `.github/`, compliance)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-18 | Compliance rules for N64 work: forbid `.z64`, `.v64`, `.n64`, `.rom` files and N64 ROM header signatures in any byte order; reject N64Recomp output paths and patterns (`RecompiledFuncs/`, `funcs_*.c`, `recomp_overlays.inl`, `funcs.h`, generated `*.syms.toml` and RSPRecomp output); extend the no-wall-clock/thread-timing check to `runtimes/n64/`, `runtimes/common/`, `adapters/mp1..mp3/`. | CLAUDE.md rules 1, 4 | none (can start now) | Scanner unit tests with synthetic headers and file names |
| P3-20 | Conformance suite and dump-lane modes for N64 runtimes; synthetic `ultra` tests in public CI on both OSes. | ADR 0011; ADR 0013 | P3-04, P3-06 | CI; X10 |

### frontend-ui (`ui/`)
| # | Item | Contract | Depends on | Test |
|---|---|---|---|---|
| P3-23 | Library and import flow show the N64 titles and their import messages (from P3-13); the preset picker lists the three "Only" presets. Only if the Phase 1/2 screens do not already cover them generically. | ADR 0010 | P3-13, P3-17 | UI-model tests |

## 6. Order, gates and milestones

```
G3a ─ S-N1 ─┬─ P3-01 (ADR 0013 Accepted) = G3b ─ P3-02, P3-04, P3-05 ─ P3-06 = N64-M1 ─ P3-07
            ├─ P3-03, P3-21, P3-14                                       └─ P3-08 = N64-M2 ─ P3-09 = N64-M3 ─ P3-10 = N64-M4 ─ P3-11 = N64-M5
            │                                                                   └─ S-N2 ───────────────▶ Phase 2 save-state ADR ─ P3-22
P3-13, P3-18 start now                                                    Phase 2 netplay + schema ─ P3-17, P3-19 ─ X1 sessions = N64-M6 (exit)
```

- **G3a (met 2026-12-01):** feasibility notes accepted; S-N1 may run, locally, committing configs and notes only.
- **G3b:** ADR 0013 Accepted after S-N1. N64 runtime code (P3-04 on) starts then. S-N1 is done for MP1 and ADR 0013 is ready for acceptance review (full tier, 2026-12-01).
- P3-13 (ROM verification) and P3-18 (compliance rules) depend on nothing and start now, in parallel with Phase 1 and Phase 2 work.
- Phase 2 items are consumed, not waited for, until N64-M6.

### 6.1 Spike S-N1 (runtime-n64; local; MP1 first)
Questions it must answer, each recorded in `mp1.md` or ADR 0013:
1. **Symbols under option (c):** can our own map (addresses as facts, names ours) carry N64Recomp for the whole ROM? Does a splat-only pass (Python, no IDO compile) give enough section and relocation data, so users need no Linux toolchain? Option (b) is not allowed, not even locally (user, U-1, 2026-12-01).
2. The generated code compiles with Clang under ADR 0008 §4 flags into one module; required stubs and renames (`mp1.md` §3).
3. **FCSR:** case (a) or (b) of ADR 0013 rule 10.
4. Whether generated code or RT64 assumes instructions above SSE2.
5. Busy-waits on `Count`/`osGetTime` and the quantum (469 ticks proposed).
6. Where MP1 seeds its RNG; EEPROM size; RDRAM size and Expansion Pak probe; pak probes.
7. A first audit of CPU reads of framebuffer or depth memory.

Done when: the questions are answered in writing, nothing ROM-derived is committed, and architect has accepted ADR 0013 or amended it.

**Done for MP1, 2026-12-01** (PR #125, `docs/titles/mp1.md` §10). All seven questions are answered. architect has ruled on the proposed amendment and folded it into ADR 0013, which awaits its full-tier acceptance review. MP2 and MP3 answer the same per-title questions (ADR 0013, "Still per title") before N64-M4 and N64-M5.

### 6.2 First milestone N64-M1: MP1 boots to the title screen behind `ITitleRuntime`
Developer-only build, USA ROM only, Windows first.

**Preconditions (from S-N1):** ADR 0013 Accepted (G3b); MP1's fifth Hudson scheduler entry point (process creation) located and recorded in `mp1.md` §8, because the coroutine scheduler cannot start processes without it; the libultra replacement list (about 60–80 entry points, identified by shape under ADR 0013 rule 18) recorded in `mp1.md` §8; **the seed-hook write watch** (ADR 0013 rule 3; `mp1.md` §8): no CPU store and no DMA writes the main RNG state word between the seed boot hook and the RNG's first use. S-N1's absolute-address audit cannot rule out stores through computed pointers or DMAs with computed destinations, so this is closed by a Debug dump-lane write watch on the word's 4 bytes (instrumented `MEM_*` store macros in the generated code, and a destination-range check in our PI DMA replacement), armed from the hook for the whole 3,600-field boot run of criterion 4, and extended, if either comes later, to the RNG's first use or to the frame at which criterion 4's check runs (`mp1.md` §9, open question 9: if MP1 draws nothing before the title screen, that check moves to the first frame where it does), with the result recorded in `mp1.md` §8. A hit before the first RNG call fails the precondition; a hit after it is recorded too. Either means the hook moves or is re-applied, which is an amendment to ADR 0013 rule 3. Criterion 4's different-seed check means nothing until this holds. *Added 2026-12-02 (architect, from qa-reviewer's review of PR #128).*

Accepted when all of these hold:
1. asset-import builds the MP1 game module from the user's ROM with the pinned tools and committed configs (P3-14); a second import with unchanged inputs does not rebuild.
2. `Mp1Runtime` passes the conformance suite (ADR 0011 status included).
3. Headless with the null renderer, it reaches the title screen; the frame at which it does is recorded in `mp1.md`.
4. Two headless runs in separate processes with the same seed and an all-released input replay give the same `stateHash()` trail over at least 3,600 fields. A different seed changes more than the clock: by the last checkpoint, the RDRAM part of the deep hash differs **in a block other than the one holding the main RNG state word** (the seed boot hook, ADR 0013 rule 3, writes that word at boot, so a difference there alone proves nothing). That shows the game has drawn from the seeded RNG and stored a result. In addition, in both runs the RNG state word at that checkpoint differs from the value the hook wrote, which shows the RNG itself advanced (a store derived only from `Count` would pass the first test alone). If MP1 draws nothing before the title screen, the check runs at the first frame where it does, recorded in `mp1.md`. *Amended 2026-12-01 (architect, S-N1 ruling):* was "the game has read `Count` and seeded its RNG"; MP1's main RNG is not seeded from `Count`.
5. The synthetic `ultra` and `hudson` tests pass in public CI on Windows and Linux (they need no ROM).
6. RT64 presents the title screen in the shell (P3-07 may land just after M1 if S-N3 needs more time; the null-renderer trail must equal the RT64 trail when it does).

Later milestones: **N64-M2** (MP1 local party, audio, in-process save states), **N64-M3** (MP1 adapter, hooks, stick-spin profile), **N64-M4** (MP2), **N64-M5** (MP3 Battle Royale), **N64-M6** (online presets, exit).

## 7. ADRs

| ADR | Subject | Status |
|---|---|---|
| 0012 | Project license GPL-3.0; dependency compatibility | Accepted (user decision SR-7) |
| 0013 | N64 determinism and state: one host thread, coroutines, virtual time with the exact `R_n` rule, the seed boot hook, RDRAM-by-value hash with renderer-independent exclusions, FCSR rounding, symbol naming and run-time-decoded code, save states subject to the Phase 2 ADR | Proposed, S-N1 answers folded in; ready for acceptance review (full tier) |
| P3-21 | N64 toolchain pins and local build (number assigned when written) | To write after S-N1 |
| 0014 | Closes the ADR 0008 §10 save-state exception (netplay recovery, fresh process, stack guards); Phase 2 item P2-01 | Not written; Phase 2 gate G2b and Phase 3 exit dependency |

## 8. Test strategy
- **Public CI (no ROM):** synthetic tests of `ultra` (scheduler order, `R_n` exactness, quantum, timers, PI/SI/EEPROM), `hudson` (process ordering), the context switch from its new place, the stick-spin profile, ROM verification on synthetic headers, and the scanner rules.
- **Dump lane (manual, local, per title):** build, conformance, title-screen and party replays, two-process trails, perturbation, renderer matrix, save-state round trips, hook tests. Results go in the title notes; dump-derived files never leave the user cache.
- **Netplay simulation** (Phase 2 harness) with N64 runtimes and an injected divergence.
- **Manual sign-off** for X1 and X6, as in Phase 1.

## 9. Risks

| # | Risk | Likelihood / impact | Mitigation |
|---|---|---|---|
| R3-1 | Hudson processes on coroutines: replacing the game's `setjmp`/`longjmp` switch. | Med / High | Prior art in two ports; shared, audited switch (P3-02); synthetic ordering tests (P3-05). |
| R3-2 | CPU reads of framebuffer memory make logic depend on the renderer. | Low / Med for MP1 (one read, a screen-capture effect); unknown for MP2/MP3 | S-N1 audit; RT64 never writes RDRAM; presentation-only substitution where the game only draws what it read, a CPU-side path only if logic reads pixels (ADR 0013 rule 8); the dump-lane trap mode finishes each title's audit. |
| R3-3 | Phase 2 is late or its save-state ADR picks something the N64 runtime cannot meet in time. | Med / High | Everything but X1/X4-recovery runs ahead; S-N2 gives the Phase 2 ADR an N64 option that avoids host stacks. |
| R3-4 | Option (c) symbol map costs more than expected, or splat-only data is insufficient and users would need a Linux toolchain. | **Closed for MP1 (S-N1, 2026-12-01):** our own derivation script (no splat, no IDO, no Linux toolchain) gave 7,418 functions in 5 s with 0 jump-table failures. Low / Med for MP2 and MP3 until their runs. | The same script approach per title; the user's license request would allow (a); WSL2 or Docker not needed for MP1 (U-2). |
| R3-5 | The decomp authors decline a license, or do not answer. | Med / Low | (c) is already the working assumption; nothing committed depends on their answer. |
| R3-6 | RT64 and Dawn in one process; RT64 wanting its own swap chain. | Med / Med | Offscreen render or CPU readback first (S-N3 in P3-07). |
| R3-7 | Provenance of adapted GPL code: `n64hub` describes itself as AI-written, and its names come from unlicensed decomps. | Med / Low | Adapt only code we review line by line; keep notices and pins; never copy its symbol files (ADR 0012 §3). |
| R3-8 | Stick-spin on keyboard is unfair online (too fast) or unplayable (too slow). | Med / Med | Rate cap set with input-mapping to a strong human on a pad (U-3b); the cap is part of the ruleset/build fingerprint so all peers use the same one. |
| R3-9 | N64Recomp output assumes AVX/SSE4.1. | **Closed (S-N1):** nothing above SSE2 in generated code or RT64 (`tzcnt` only). | Rechecked when a pin moves. |
| R3-10 | Per-frame RDRAM hash cost (4–8 MiB). | Low / Low | Hash only at trail checkpoints; exclusions under rule 12; measure in X11. |

## 10. Decisions

### Recorded (user, 2026-12-01)
- **SR-7: project license GPL-3.0** (`docs/PLAN.md` §10, ADR 0012).
- **SR-8: the user owns MP1, MP2 and MP3 (USA) `.z64` dumps.** The location is known to the coordinator and is never written into committed files.
- **SR-9: the user is sending a license request to the `mariopartyrd` N64 decomps and `mariopartylib`.** Until they answer, option (c) (our own symbol map) is the working assumption for everything committed.

### Rulings (architect, 2026-12-01)
- The feasibility notes are accepted as the Phase 3 gate. Title order MP1, MP2, MP3.
- Our own `ultra` layer, not `N64ModernRuntime` (ADR 0013, Alternatives); its non-scheduling parts may be adapted (ADR 0012 §3).
- The coroutine switch and clock arithmetic move to `runtimes/common/` (P3-02).
- MP3 Duel mode is not in the Phase 3 presets.
- `launchMinigame` for N64 is noted (title notes §6), not designed, until Phase 5.

### Rulings on S-N1 (architect, 2026-12-01)
On runtime-n64's proposed ADR 0013 amendment; all are now in ADR 0013's body.
- **Names (rule 18):** replaced libultra functions take the SDK's public API names; which ROM function is which is our own finding by shape, recorded with evidence. Everything else is `f_<vram>`/`o<NNN>_<vram>` with our own labels. Never unlicensed decomp names (U-1).
  - **Follow-up for runtime-n64:** check each Hudson scheduler name in `mp1.md`, `mp2.md` and `mp3.md` against `marioparty4`'s CC0 names, and relabel any that come only from the N64 decomps (rule 18). **Done (PR #128, merged 2026-12-02):** the Hudson scheduler and overlay names in all three notes are relabelled to roles, since none had been matched by our own analysis; qa-reviewer's grep found no N64-decomp names left.
- **Seed boot hook (rule 3):** MP1's runtime writes a seed-derived value into the main RNG state at boot, before the entry point runs. N64-M1 criterion 4 is redefined around it (§6.2).
- **Overlay 002 screen capture (rule 8):** presentation-only substitution unless the game reads the pixels; decided by N64-M3 at the latest (P3-09). A dump-lane trap mode finishes each title's framebuffer audit.
- **Run-time-decoded code (rule 19):** opaque, stubbed to an ADR 0011 fault, never decoded by our tools (hard rule 2).
- **Fixed answers (rule 7):** 64DD absent; Controller Pak and Rumble Pak not inserted (a later rumble answer is a per-session constant); EEPROM 4 Kbit for MP1; `osContInit`'s 500 ms wait preserved.
- **Folded answers:** FCSR case (a) in practice with the (b) mechanism and a fault on non-nearest modes; SSE2 is enough; quantum 469 stays; HI/LO/FP condition are dead at switch points, and α needs per-call-site resume entries; AI `f` computed exactly as libultra does; the hash stays x86-64-only until the `NAN_CHECK` run.

### Decided by the user (2026-12-01)
The user accepted every recommendation on 2026-12-01.

| # | Question | Decision (user, 2026-12-01) |
|---|---|---|
| U-0 | Approve this plan. | **Approved.** |
| U-L1 | SPDX form of the license. | **`GPL-3.0-only`** (ADR 0012, PLAN §2.5). |
| U-1 | May an unlicensed decomp be a local, developer-only build input (option b)? | **No.** Option (c) only: our own symbol map, decomps as a read-only reference. Nothing from an unlicensed decomp is a build input, not even locally in S-N1. |
| U-2 | Install WSL2 or Docker for a Linux toolchain? | **Only if S-N1 shows it is needed.** |
| U-3 | Online exit shape for X1. | **Host plus 1 remote PC, 2 humans + 2 CPUs, 10 turns per title.** |
| U-3b | Stick-spin rate cap. | **Match a strong human on a pad**; input-mapping proposes the number in P3-16. |
| U-4 | Linux in Phase 3 exit? | **No. Windows-only exit**; Linux follows Phase 2's rule (no session with a Linux peer until its trails match Windows). |
| U-6 | MP3 Duel mode. | **Out of Phase 3.** |
| U-7 | Does PR #663 (CC0) answer Phase 1 D2/A1? | **Yes.** |
