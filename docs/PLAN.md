# Mario Party Together — Project Plan

## 1. Vision

One PC application that plays every mainline Mario Party title from MP1 to MP10 with:

- **Native online multiplayer.** The host's PC runs the game and owns the rules. Friends join through a lobby. Rooms can be listed publicly in a room browser so strangers can join.
- **Rulesets.** Built-in presets ("Mario Party 1 Only", "MP2 Only", …, "Greatest Hits") plus fully custom rulesets: minigame pool, boards, turn count, minigame time limits, star cost and count, starting coins, bonus stars, and so on.
- **One host "engine".** Each game keeps its original graphics. All of them run inside one shell that owns the window, audio, input, networking, rules and UI.
- **Unified controls.** Every title plays on keyboard/mouse or a standard controller. Titles built around motion or special hardware (MP8/MP9 Wii Remote, MP10 GamePad) get remapped control schemes.

The Switch titles, Super Mario Party and Mario Party Superstars, are out of scope (user decision SR-5, 2026-11-30, §10). They are dropped entirely, including their title IDs (user, 2026-12-01).

## 2. Ground rules (non-negotiable)

1. **Bring your own game.** The repo and releases never contain Nintendo code binaries, ROMs, ISOs, textures, models, audio or text dumps. Users point the app at dumps of games they own. The app verifies them by hash and builds the native runtime and assets locally on first run. This is how Ship of Harkinian, Zelda64Recomp and the decomp-based PC ports operate.
2. **No piracy tooling.** No key extraction, no DRM circumvention code, no download links to games.
3. **Original code only in the repo.** Recompiler configs, symbol maps, patches and our own C/C++ are fine. Copied disassembly or dumped data are not.
4. **Branding.** "Mario Party" is a Nintendo trademark. Before any public release, pick a non-infringing project name and avoid Nintendo logos and art in the launcher.
5. **License: GPL-3.0** (user decision SR-7, 2026-12-01; ADR 0012). Our code is GPL-3.0 (root `LICENSE`; SPDX `GPL-3.0-only`, user decision U-L1, 2026-12-01). Dependencies must be GPL-3.0-compatible (CC0, public domain, MIT, ISC, BSD, Zlib, Apache-2.0, LGPL, GPL-3.0 and the others ADR 0012 lists); every pinned dependency was checked on 2026-12-01 and is. GPL-3.0 projects such as `N64ModernRuntime` and the `n64hub` ports may be adapted, but the determinism rules still apply, so `N64ModernRuntime`'s host threads and wall-clock VI cannot be used as they are (ADR 0013). Users' game dumps and everything built from them locally are not part of the distribution, and the GPL grants nothing over Nintendo's code or data. The license grants no trademark rights: rule 4 still applies.

## 3. How "no emulators" actually works

There are three technical strategies. Which one a title uses depends on how much reverse engineering already exists for it:

| Strategy | What it is | Feasible for |
|---|---|---|
| **Static recompilation** | Translate the original MIPS/PowerPC machine code into C ahead of time and link it against our host libraries (e.g. N64Recomp + RT64 renderer). | N64: MP1, MP2, MP3 |
| **Decompilation port** | Use the community decomp's matching C source. Replace the console SDK (GX graphics, audio, pad, DVD) with PC implementations. | MP4 (fully decompiled, May 2025), built from upstream's CC0 PC port of the decomp, Party Board (ADR 0009). MP5–MP8 as their decomps mature. |
| **Embedded high-level emulation core** | Last resort: embed a CPU/GPU core as a library behind the same interface. The user never sees "an emulator", but it is one internally. | MP9 (Wii), MP10 (Wii U). |

Every title, whatever its strategy, sits behind the same two interfaces (§5). That is what makes the shell one engine.

### Title feasibility snapshot (verify at the start of each phase)

| Title | Platform | Strategy | Risk |
|---|---|---|---|
| MP1, MP2, MP3 | N64 | Recomp (N64Recomp + RT64) on our own deterministic libultra layer. Symbols: our own map, with the unlicensed `mariopartyrd` decomps as a read-only reference until licensed (SR-9) | Low–Med. Re-verified 2026-12-01 (Phase 3 plan): working GPL-3.0 recomps of all three exist (`n64hub`), so feasibility is shown; determinism, save states and netplay are ours to prove. |
| MP4 | GameCube | Decomp port, built from upstream's CC0 PC port (Party Board) of the 100% matching decomp (ADR 0009) | **Low–Med (first target).** Re-verified in P1-01: sources are complete and already run natively. Our determinism, save-state, audio and movie work keeps it above Low. |
| MP5, MP6, MP7 | GameCube | Decomp port (decomps in progress: mariopartyrd) | Med |
| MP8 | Wii | Decomp port + motion remap | Med–High |
| MP9 | Wii | Decomp if one exists, otherwise embedded core | High |
| MP10 | Wii U | Embedded core | High |
| Super Mario Party, Superstars | Switch | **Dropped** (SR-5, 2026-11-30 and 2026-12-01) | No decomps, and Nintendo has taken legal action against Switch emulation (Yuzu, 2024). |

## 4. Architecture

```
┌──────────────────────── Host Shell (C++20, SDL3) ────────────────────────┐
│  UI / Launcher  │  Lobby & Room Browser client  │  Ruleset editor          │
│─────────────────┴───────────────────────────────┴──────────────────────────│
│  Party Director  — canonical party state (players, coins, stars, turns)  │
│                   — drives the session according to the active Ruleset    │
│─────────────────────────────────────────────────────────────────────────────│
│  Rules Engine │ Netplay (lockstep, host-authoritative) │ Input Mapper      │
│─────────────────────────────────────────────────────────────────────────────│
│        ITitleAdapter  (boards, minigames, rule hooks, results)            │
│        ITitleRuntime  (boot, step frame, input in, A/V out, save state)   │
│─────────────────────────────────────────────────────────────────────────────│
│  runtimes/n64 (recomp+RT64) │ runtimes/gc_wii (decomp+GX layer) │ modern  │
└─────────────────────────────────────────────────────────────────────────────┘
        ▲ built locally from the user's own dumps by asset-import
```

### Key design decisions

- **The Party Director owns the truth.** Each title's own party logic runs as normal, but the adapter mirrors its state into the Director and applies ruleset overrides through hooks (starting coins, star cost, turn count, minigame pool, timers).
- **Cross-game play is a later phase.** A board from game X triggering a minigame from game Y works like this:
  1. The Director suspends runtime X with a save state.
  2. It boots minigame Y directly through adapter Y's `launchMinigame()`.
  3. It collects the results and maps them into canonical coins and rankings.
  4. It resumes X and writes the results back through adapter X.
  
  Single-title rulesets come first. They need nothing beyond hooks.

  The user's goal for Phase 5 (2026-11-30): play one title's board, for example an MP4 board, while the minigame pick draws from other titles' minigames.
- **Netplay model: deterministic lockstep, host-authoritative.** Each title runs on every peer. Peers exchange only inputs, frame-locked with input delay (as in Dolphin netplay). The host owns the ruleset, the RNG seed and the "truth" for desync recovery. When a desync is detected, the host's save state is resent. Rollback can come later if latency is a problem. *Alternative considered:* stream video from the host. That is simpler to make correct but costs bandwidth and latency. Keep it as a fallback mode.
- **Room browser.** A tiny public listing service (`/server`) keeps room metadata and helps with NAT traversal (STUN, plus a TURN relay as fallback). Games always run on the host's PC, never on our server.
- **Determinism is a feature requirement.** Every runtime must produce identical frames from identical inputs plus seed. CI checks this.

## 5. Core contracts (owned by the architect; changed only via ADR)

```cpp
struct ITitleRuntime {
  virtual TitleId id() const = 0;
  virtual Result boot(const VerifiedDump&, const RuntimeConfig&) = 0;
  virtual void   stepFrame(const InputFrame& inputs) = 0;   // deterministic
  virtual FrameOutput video() = 0;  virtual AudioChunk audio() = 0;
  virtual SaveState saveState() = 0; virtual void loadState(const SaveState&) = 0;
  virtual uint64_t stateHash() = 0;                         // desync detection
};

struct ITitleAdapter {
  virtual Catalog catalog() = 0;                 // boards, minigames (stable IDs), characters
  virtual void applyRuleset(const ResolvedRuleset&) = 0;    // hooks/patches
  virtual PartySnapshot readParty() = 0;          // → Party Director
  virtual void writeParty(const PartySnapshot&) = 0;
  virtual void launchMinigame(MinigameId, const MinigameSetup&) = 0; // phase 5
  virtual std::optional<MinigameResult> pollMinigameResult() = 0;
};
```

Stable content IDs: `mp4.board.toads_midway_madness` and `mp2.minigame.bumper_balls`.

The sketch above is simplified. The real headers are in `core/include/mpt/core/`; ADR 0002 records the v0 contract and how it differs from this sketch. Phase 1 defines contract v1 in ADRs 0003–0005 (Accepted): `frameRate()`, host-owned save media, `PartySnapshot::phase`, `Session` and `PartyDirector`. The headers land in Phase 1 work item P1-03.

## 6. Repository layout and ownership

| Path | Contents | Owner agent |
|---|---|---|
| `core/` | Shell, app lifecycle, Party Director, interfaces | `architect` |
| `rules/` | Ruleset schema, presets, validator | `rules-engine` |
| `net/`, `server/` | Netplay client, lobby, room-listing service | `netplay` |
| `input/` | Input abstraction, per-title mapping profiles | `input-mapping` |
| `ui/` | Launcher, lobby, room browser, ruleset editor | `frontend-ui` |
| `asset-import/` | Dump hashing/verification, local build and extraction | `asset-import` |
| `runtimes/n64/`, `adapters/mp1..mp3/` | N64 titles | `runtime-n64` |
| `runtimes/gc_wii/`, `adapters/mp4..mp8/` | GameCube/Wii titles | `runtime-gc-wii` |
| `runtimes/modern/`, `adapters/mp9, mp10/` | Feasibility research and runtimes (Switch titles dropped, SR-5) | `runtime-modern` |
| `runtimes/n64/<title>/` | Per-title recomp glue: N64Recomp and RSPRecomp configs, our own symbol map (option (c), SR-9), hooks and patches in our own C, and `n64.lock` (tool and source pins with SPDX licenses). It is the recipe asset-import runs (Phase 3 plan, P3-14). ROM-derived output (`RecompiledFuncs/`, generated symbols) is never in the repo. | `runtime-n64` |
| `runtimes/gc_wii/<title>/` | Per-title game-module glue: build recipe, shims, patches against pinned CC0/MIT/ISC sources, `decomp.lock` (ADR 0009). Game source itself (decomp or upstream port) is never in the repo. | `runtime-gc-wii` |
| `input/profiles/<title>/` | Per-title input profiles | `input-mapping` |
| `tests/`, `.github/`, `.githooks/`, `.gitignore` | Test harnesses, CI, determinism checks, compliance config | `qa-reviewer` |
| `tests/dump_lane/`, title-specific modes | `mpt_dump_lane` modes that only make sense for one title (ruling M4-H, `docs/phases/phase-1.md` §10). They stay dump-gated, write nothing from the dump into the repo and keep title logic out of `core/`. | The title's runtime owner, under `qa-reviewer` review |
| Root build files (`CMakeLists.txt`, `CMakePresets.json`, `vcpkg*.json`) and the root `LICENSE` | Top-level build and dependency pins; the project license (ADR 0012) | `architect` (owners request changes) |
| `docs/adr/`, `docs/titles/` | Decisions, per-title notes | everyone; ADRs approved by `architect` |
| `docs/PLAN.md` | This plan, including the ownership table and roadmap | `architect` |
| `docs/phases/` | Phase plans | `architect` |

## 7. Roadmap

Phases are ordered by dependency, not run strictly one after another (SR-1, §10). Work that does not depend on an unfinished phase may start early, as a parallel track, once its own gate is met (for a title, its `docs/titles/<id>.md` notes). A phase still closes only when its own exit criteria are met. Current parallel tracks:
- **runtime-n64:** MP1–3 feasibility notes (`docs/titles/mp1.md`–`mp3.md`, the Phase 3 gate) are merged (PR #118) and accepted by architect (2026-12-01). Phase 3 runs alongside the close of Phase 1 and Phase 2 ([plan](phases/phase-3.md)): spike S-N1 may start now; N64 runtime code starts when ADR 0013 is Accepted (gate G3b). Only the Phase 3 items that need Phase 2 wait for it: online play (X1), desync recovery and the save-state ADR (X4, X10), and the ruleset schema (X7, P3-17).
- **Phase 2** has started ([plan](phases/phase-2.md), 2026-12-13). Phase 1 closed on Windows (PR #143).
- **Linux track (SR-11):** E1 on Linux, E3c, the `replay_mp4_full_party` fixture and the `check_full_party` wiring start when WSL2 is installed. They are not part of any phase exit.

| Phase | Goal | Exit criteria |
|---|---|---|
| **0. Foundations** | CMake/vcpkg, SDL3 shell, CI, interfaces, asset-import skeleton, compliance checks | Empty shell boots on Windows/Linux. CI blocks commits containing binaries or dumps. |
| **1. Vertical slice: MP4** ([plan](phases/phase-1.md)) | MP4 decomp running behind `ITitleRuntime` with a PC GX layer | Full local 4-player party on keyboard/controller. Deterministic replay test passes. Detailed, testable criteria E1–E11 in the phase plan. Closes on Windows: the Linux parts move to Phase 2 (SR-2). |
| **2. Online + rulesets (single-title)** ([plan](phases/phase-2.md)) | Lobby, lockstep netplay, room browser, ruleset schema + MP4 presets and custom options | An MP4 party with a custom ruleset, played online to the end with no desync: the host plus one remote PC over the internet, 2 humans + 2 CPUs, 20 turns, plus an automated four-peer run on one machine with simulated latency and loss (D-1). Windows only (SR-11). Detailed criteria O1–O12 in the phase plan. **Entry blocker for recovery work:** ADR 0014, which closes the ADR 0008 save-state portability exception. **Linux items from Phase 1** are a separate track (SR-11): netplay refuses a Linux peer until E3c is met. |
| **3. N64 trilogy** ([plan](phases/phase-3.md)) | MP1–3 via recomp. Adapters and presets. Fix MP1's analog-stick-spin minigames for keyboard. | MP1/2/3 Only presets playable online. Detailed criteria X1–X12 in the phase plan. Depends on Phase 2's netplay and ruleset schema, and on the Phase 2 ADR that closes the ADR 0008 §10 save-state exception. |
| **4. GameCube/Wii rest** | MP5, 6, 7 (decomp-gated), MP8 with motion remap | Each title playable as its own preset. **Entry requirement:** RVZ input in asset-import before MP8 (and before MP9 in Phase 6), per Phase 1 plan §12. |
| **5. Cross-game parties** | Party Director suspend/launch/resume; mixed minigame pools and "Greatest Hits" presets | Mixed-pool ruleset across ≥3 titles playable online. |
| **6. Wii/Wii U** | MP9 and MP10 feasibility study, then integration | Go/no-go ADR, then playable if go. |
| ~~7. Switch titles~~ | **Dropped** (SR-5). Super Mario Party and Superstars are not part of the project. | — |

## 8. Working agreement for agents

- Every change stays inside its owner's paths. Cross-boundary changes go through the owner, or through `architect` for interfaces.
- Interface changes require an ADR in `docs/adr/NNNN-title.md`.
- Each title keeps a living `docs/titles/<id>.md` (strategy, decomp status, hooks found, known issues).
- `qa-reviewer` reviews before merge. Determinism and compliance checks must pass.
- **Review tiers (SR-3).** Docs-only and test-only changes get one qa review round. Changes to game logic, determinism, save states, netplay or `core/` keep the full review, with as many rounds as it takes. All other code changes keep the normal review. A change that fits both tiers gets the full review. Changes to determinism or conformance checks (`tests/conformance/`, `tests/dump_lane/`, golden trails) count as determinism. In every tier, blocking findings are fixed and re-checked before merge.
- **Batched PRs (SR-4).** Related changes in one owner area go into fewer, larger PRs. Each PR still stays in one owner area, and PRs are never stacked.
- **Parallel tracks (SR-1).** Independent work runs at the same time (§7). An agent may start work for a later phase when it depends on nothing unfinished and its gate is met.
- **Bug policy (SR-6).** Minigame-specific and cosmetic bugs are GitHub issues and do not gate a phase. A bug still gates its phase if it breaks the game, ruins a run (crash, soft-lock, wrong result) or can cause a desync or a determinism difference.

## 9. Phase plans

Each phase gets a plan in `docs/phases/phase-<N>.md`, written by `architect` before the phase starts. It holds the scope and non-goals, testable exit criteria, work items (one owner each, with files, contract, dependencies and test), the proposed ADRs, risks and the decisions needed from the user. Re-check the §3 feasibility snapshot for the phase's titles when the plan is written.

| Phase | Plan | Status |
|---|---|---|
| 1 | [phase-1.md](phases/phase-1.md) | **Complete on Windows** (P1-22 exit review, 2026-12-13, PR #143). E1–E11 met on Windows; Linux parts are a separate track (SR-2, SR-11). |
| 2 | [phase-2.md](phases/phase-2.md) | Draft, 2026-12-13. The user's kickoff decisions D-1 to D-3 are recorded (phase plan §10); awaiting approval (U-0). ADRs 0014–0016 to write. |
| 3 | [phase-3.md](phases/phase-3.md) | Approved by the user 2026-12-01 (all recommendations accepted, phase plan §10). Gate G3a met (S-N1 may start); G3b follows ADR 0013's acceptance. Parallel track (SR-1). Adopts runtime-n64's research ([feasibility note](phases/phase-3-feasibility.md)). ADR 0012 Accepted, ADR 0013 Proposed. |

## 10. Project-wide user decisions

| # | Date | Decision |
|---|---|---|
| SR-1 | 2026-11-30 | **Parallel tracks.** Independent work runs at the same time instead of strictly in phase order (§7, §8). First tracks: runtime-n64 starts the MP1–3 feasibility notes now, and netplay and Phase 2 planning start before Phase 1's Linux items close. |
| SR-2 | 2026-11-30 | **Linux deferred.** Phase 1 closes on Windows. Its Linux parts move to Phase 2 entry/exit: E1 on Linux, E3c, committing the `replay_mp4_full_party` fixture (M4-F), and the M4-13 follow-up that wires `check_full_party` into the committed-fixture runner. WSL2 is not installed yet. |
| SR-3 | 2026-11-30 | **Review tiers.** One qa round for docs-only and test-only changes. Full, multi-round review for game logic, determinism, save states, netplay and `core/`. All other code changes keep the normal review (§8). |
| SR-4 | 2026-11-30 | **Batched PRs.** Related changes in one owner area are batched into fewer, larger PRs. Still one owner area per PR, and no stacked PRs (§8). |
| SR-5 | 2026-11-30 | **Switch titles cut.** Super Mario Party and Mario Party Superstars are out of scope (§1, §3, §7). On 2026-12-01 the user dropped them entirely, including the title IDs `smp` and `mpss`. |
| SR-6 | 2026-11-30 | **Bug policy.** Minigame-specific or cosmetic bugs are tracked as GitHub issues and do not gate a phase, unless they break the game, ruin a run (crash, soft-lock, wrong result) or can cause a desync or determinism difference (§8). The unproven controls of the 7 MP4 rows accepted under M4-E Option C are no longer Phase 2 entry work: they are retested later, manual play is acceptable, and they are tracked as issue #110 (Phase 1 plan §10, M4-E). |
| SR-7 | 2026-12-01 | **Project license: GPL-3.0.** Root `LICENSE` with the standard GPL-3.0 text. GPL-compatible dependencies are fine, including `N64ModernRuntime` and the `n64hub` ports where useful, but the determinism rules still apply. Users' dumps and locally built output are not part of the distribution. The branding note (§2.4) is unchanged. Details and the dependency check: ADR 0012 (§2.5). |
| SR-8 | 2026-12-01 | **N64 dumps.** The user owns *Mario Party*, *Mario Party 2* and *Mario Party 3* (USA) `.z64` dumps. Their location is known to the coordinator and is never named in committed files. |
| SR-9 | 2026-12-01 | **N64 decomp license request.** The user is sending a license request to the `mariopartyrd` N64 decomps (`marioparty`, `marioparty2`, `marioparty3`) and the shared Hudson-engine code (`mariopartylib`). Until they answer, the working assumption for anything committed stays option (c): our own symbol map, with the decomps as a read-only reference (`docs/phases/phase-3-feasibility.md` §4, `docs/phases/phase-3.md` §2). |
| SR-10 | 2026-12-01 | **Phase 3 plan approved** with every architect recommendation (`docs/phases/phase-3.md` §10): SPDX `GPL-3.0-only`; no unlicensed decomp as a build input, even locally (option (c) only); WSL2/Docker only if S-N1 needs it; Phase 3 online exit = host + 1 remote PC, 2 humans + 2 CPUs, 10 turns per title, stick-spin cap matching a strong human on a pad; Windows-only Phase 3 exit, Linux following Phase 2's rule; MP3 Duel mode out of Phase 3; `marioparty4` PR #663 answers Phase 1 D2/A1. |
| SR-11 | 2026-12-13 | **Phase 2 kickoff decisions** (`docs/phases/phase-2.md` §10). D-1: the Phase 2 online exit is the host + 1 remote PC over the internet, 2 humans + 2 CPUs, 20 turns, custom ruleset, plus an automated four-peer run on one machine with simulated latency and loss. D-2: Phase 2 exits on Windows. E1 on Linux, E3c, the fixture commit and the `check_full_party` wiring become a separate track that starts when WSL2 is installed (amends SR-2), and netplay refuses Linux peers until E3c is met. D-3: free hosting only, with no TURN relay in Phase 2. |
