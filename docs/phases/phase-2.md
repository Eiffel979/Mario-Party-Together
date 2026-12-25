# Phase 2 plan: online play and rulesets (MP4)

**Status:** Approved by the user, 2026-12-13 (U-0, §10). Gate G2a is met. The kickoff decisions D-1 to D-3 and the room-name decision U-1 are recorded in §10.
**Author:** architect, 2026-12-13.
**Baseline:** `main` at `7b71fe7` (Phase 1 closed on Windows, PR #143).
**Parallel tracks (SR-1):** Phase 3 (N64) keeps running alongside. It consumes three things from this phase: the netplay stack, the ruleset schema and ADR 0014. The Linux items carried over from Phase 1 are a separate track that starts when WSL2 is installed (§2, D-2).

## 1. Goal and scope

From `docs/PLAN.md` §7, with the exit amended by D-1:

> **Goal:** Lobby, lockstep netplay, room browser, ruleset schema + MP4 presets and custom options.
> **Exit:** an MP4 party with a custom ruleset, played online to the end with no desync (§4 O1, O2).

### In scope
- **Netplay (`net/`):** a UDP transport, a session handshake, host-authoritative deterministic lockstep over the existing `Session` (ADR 0005), input delay, desync detection by `stateHash()` checkpoints, desync recovery and rejoin as ADR 0014 decides, and clean disconnect handling.
- **Room-listing service (`server/`):** a small standalone service that lists public rooms and passes the peers' endpoints to each other for UDP hole punching. It runs on a free tier and also runs self-hosted as one process (D-3).
- **NAT traversal:** public STUN, UDP hole punching, UPnP-IGD, and a manual port-forward or direct-address fallback. Join by invite code as well as from the browser.
- **Rulesets (`rules/`):** the JSON Schema v1 in `rules/schema/`, a validator, resolving a ruleset against the installed titles, and a canonical ruleset hash for the handshake. The built-in "Mario Party 4 Only" preset and at least two custom MP4 presets.
- **MP4 rule hooks:** board, turn count, starting coins, star cost, bonus stars, starting stars (handicap) and minigame pool, applied through `Mp4Adapter::applyRuleset` and confirmed by `readParty`. Options MP4 cannot support are reported as unsupported by validation and never silently ignored.
- **Reproducible local builds:** two machines with the same app version and the same dump build an MP4 module with the same `build_id`, so they can join each other (§3.3).
- **UI (`ui/`):** room browser, host-a-room, join by code, lobby (seats, ready, ping, ruleset summary), preset picker and ruleset editor, and the in-game netplay overlay (waiting for a peer, ping, desync and resync progress, disconnect).
- **The save-state ADR (ADR 0014)** that closes ADR 0008 §10, including the stack-guard question (ADR 0008 amendment "Stack guard values in save states").

### Non-goals (explicitly out of Phase 2)
- **Linux as an exit requirement** (user, D-2). Netplay refuses a Linux peer until E3c is met. The Linux items are a separate track (§2).
- **A TURN relay** (user, D-3). Peers behind two strict (symmetric) NATs cannot connect. Such a peer is told so, and can use a manual port-forward.
- Rollback netcode. Lockstep with input delay first (PLAN §4). Rollback is reconsidered only if O1 or O2 show it is needed.
- Video-streaming mode (the PLAN §4 fallback).
- Spectators, more than 4 seats, and more than 4 peers. `kMaxPlayers` stays 4 (§10, ruling R-4).
- Free-text chat, voice and accounts. Room names are short, filtered free text (user, U-1).
- Other titles. N64 netplay is Phase 3's X1 and uses this phase's stack unchanged.
- Cross-title rulesets and `launchMinigame` (Phase 5).
- Bundling a compiler or any other end-user delivery path. Phase 2 testers are still developers who install the pinned LLVM themselves (ADR 0009, D1).
- A public release. The branding rule (PLAN §2.4) still applies before one.

## 2. Starting point (2026-12-13)

- **Phase 1 is closed on Windows.** E1–E11 are met (P1-22 exit review, PR #143). Core contract v1 (ADRs 0003–0011), `Session`, `PartyDirector`, the replay format, the conformance suite and the MP4 hash manifest (`docs/titles/mp4.md` §26) are what Phase 2 builds on.
- **Nothing online exists yet.** `net/`, `server/` and `rules/` do not exist. `ResolvedRuleset` is in `core/` (`ruleset.h`), and `Mp4Adapter::applyRuleset` accepts only an empty ruleset.
- **Save states** are same-build, same-platform and in-process only (ADR 0008 §10, Phase 1 ruling M4-D). A state loaded into a fresh process can fail fast in the stack guard (ruling M4-I). No shipped path loads a state from another process.
- **Gates already filed:** #111 (ASan and bounds sweep of every MP4 minigame) is labelled `blocks-netplay`. Non-blocking MP4 issues: #108, #109, #112, #113, #114, #115, #137.
- **Builds are keyed by toolchain** (ADR 0009, "The toolchain is part of the build key"). Two users with different Clang versions get different `build_id`s and could not join each other today.
- **Linux track (carried over from Phase 1 under SR-2, separated by D-2):** E1 on Linux (M4-14), E3c (M4-13), committing the `replay_mp4_full_party` fixture and its golden trail (M4-F), and wiring `check_full_party` into the committed-fixture runner. These start when the user says WSL2 is ready. They are no longer due by Phase 2 exit. Until E3c is met, the handshake refuses any peer whose platform differs from the host's (O4).

## 3. Architecture

```
        Room-listing service (server/, free tier or self-hosted)
          ▲ publish room / heartbeat           ▲ list rooms, join by code
          │ endpoint exchange (signalling)     │
  ┌───────┴──────── Host PC ──────────┐   ┌────┴──────── Peer PC ─────────────┐
  │ ui: lobby, overlay                 │   │ ui: room browser, lobby, overlay  │
  │ net: NetSession (lockstep, host)   │◀─▶│ net: NetSession (lockstep, peer)  │  UDP: STUN, hole punch,
  │   ├─ handshake, seats, ruleset     │   │   ├─ handshake                    │  UPnP or manual port
  │   ├─ input exchange + input delay  │   │   ├─ input exchange               │
  │   ├─ checkpoint hashes (every 60)  │   │   ├─ checkpoint hashes            │
  │   └─ recovery (ADR 0014)           │   │   └─ recovery (ADR 0014)          │
  │ core: Session ─ Mp4Runtime/Adapter │   │ core: Session ─ Mp4Runtime/Adapter│
  │ rules: ruleset ─▶ ResolvedRuleset  │   │ (host's ruleset, seed, build_id)  │
  └────────────────────────────────────┘   └───────────────────────────────────┘
```

### 3.1 Lockstep over `Session`
- **`Session` is not changed.** Netplay drives `Session::step()` with complete `InputFrame`s exactly as the shell does today. A frame is stepped only when every seat's input for it is known. Every peer runs the same title, and only inputs cross the network (PLAN §4).
- **Host authority (CLAUDE.md rule 5).** The host chooses the ruleset, the seed (`ResolvedRuleset::seed` and `RuntimeConfig::seed`, ADR 0005), the seat layout and the input delay. When trails disagree, the host's trail is the truth.
- **CPU seats need no input.** The game runs them on every peer. A CPU seat's pad is all released in the `InputFrame`.
- **Pacing.** The shell's pacer (P1-24) keeps the frame rate. When remote input is late, the frame waits instead of guessing. Waits are counted separately from frame-time stalls in `--stats` (O9).
- **Replays.** The host records the session as an ordinary ADR 0006 replay (P2-38). The replay header carries the resolved ruleset as canonical bytes plus its hash, so `--verify-replay` re-applies it (ADR 0006 amendment, in ADR 0016's scope). Playing it back must reproduce the host's trail (O8).
- **Input delay is a session constant.** The host fixes it at session start from the measured RTT and may change it only at a frame it announces in advance. A peer's own RTT measurement never changes the frame an input applies to, so wall-clock time stays out of lockstep.
- **Save media (ADR 0004, Phase 1 plan §11).** Every peer runs on the host's save image, or on blank media if the host chooses. The host sends its image at session start and its hash is a handshake field. Peers never write it back to their own saves.

### 3.2 What crosses the handshake
Before seats are assigned, the host checks that each peer has: the same app version and core contract version (`kCoreContractVersion`); the same title and dump hash; the same MP4 module `build_id` (which covers pins, patches, recipe and toolchain, ADR 0009) and the same SHA-256 of the loaded module file (#189); the same platform until E3c (D-2); at session start, the same canonical ruleset hash; and the session's save media (the host's image, sent to peers, or blank media), checked by hash. Any mismatch is a refusal with a message that names it. An `unpinned` build never joins (ADR 0009).

### 3.3 Reproducible module builds
Two users can only play together if their machines build the same module. Phase 2 makes `build_id` a function of the inputs only: the exact pinned LLVM version (checked, not only recorded), no install path, user name or temporary folder in the output (`-ffile-prefix-map` and friends), and no time stamps. It is checked by building twice under different paths and users, and in practice by the remote PC in O1. This amends ADR 0009 (P2-21).

### 3.4 Ownership
No new paths. `net/` and `server/` belong to netplay, `rules/` to rules-engine, and `ui/` to frontend-ui (PLAN §6). Any change to `core/` (for example `ResolvedRuleset` v1) goes through an ADR first (ADR 0016).

## 4. Exit criteria

Phase 2 is done when all of these hold. "Windows" is enough for each of them (D-2).

| # | Criterion | How it is verified |
|---|---|---|
| O1 | **Online party** (user, D-1). The host plus one remote peer on a separate PC, on a different network and connected over the internet. 2 human seats (one on each PC) and 2 CPU seats. 20 turns, through to the final results. A custom ruleset that sets at least three options to non-default values. The room is found in the public room browser, served by the room-listing service on Cloudflare Workers (U-2). No desync, no crash and no soft-lock. | Manual sign-off checklist in `docs/titles/mp4.md` (section kept by runtime-gc-wii, sign-off by netplay and runtime-gc-wii jointly). The host's replay and both peers' hash trails are kept locally as evidence. Both Directors report `phase == finished` with the same final snapshot. |
| O2 | **Four-peer simulation** (user, D-1). Four peers on one machine (four processes, one human seat each, driven by a scripted human-seat input policy (P2-14) that plays the board and minigames, so real input crosses the network every frame) play a full 20-turn party through the network simulator at 100 ms RTT, 20 ms jitter, 2 % loss with reordering and duplication. No desync, and all four final trails equal the host's. | Dump lane, `net_sim_mp4_four_peers`. Public CI runs the same harness with `FakeRuntime` over at least 50 seeds and several network profiles (`net_sim_fake_*`). |
| O3 | **Desync detection and recovery.** A divergence injected on one peer is detected at the next checkpoint (at most 60 frames later) and handled as ADR 0014 specifies: when every connected peer joined privately (invite code or direct address), the host's state recovers the session, which then continues to the end with matching trails; when any peer joined from the room browser, the session ends cleanly with the replay and every trail saved. | `FakeRuntime` in public CI. MP4 on the dump lane with an injected one-byte change on one peer inside a hash-manifest region (`docs/titles/mp4.md` §26): `net_sim_mp4_desync` with private joins, and a separate test of the public clean end. |
| O4 | **Safe joins.** A peer with a different app version, core contract version, dump hash, `build_id`, module hash (#189), ruleset hash or platform is refused with a message naming the mismatch. Every peer runs on the host's save media (or blank media): a peer whose loaded save-media hash differs from the host's never starts stepping, and no peer writes the session's save media back to its own saves. Malformed, truncated, replayed and oversized packets never crash a peer or the server, and never reach game state. | Unit tests of each refusal. A protocol fuzz job in CI (O10). |
| O5 | **Reproducible builds.** Two builds of the MP4 module from the same dump under different install paths, user directories and temporary folders give the same `build_id` and module bytes. The O1 remote PC's `build_id` and module SHA-256 equal the host's. | Dump-lane test `asset_import_mp4_reproducible`. The O1 handshake log. |
| O6 | **Network conditions.** The O1 party, and an O2 run at 150 ms RTT, stay playable. Input delay is chosen from the measured RTT and shown to the players. A lost peer pauses the session for everyone. The peer can rejoin as ADR 0014 allows, or the host ends the session cleanly with the replay saved. No peer hangs or crashes. | O1 checklist. Simulator tests of disconnect, rejoin and host-ends in public CI (`FakeRuntime`) and on the dump lane (MP4). |
| O7 | **Rulesets.** Schema v1 in `rules/schema/` validates every built-in preset. For MP4, board, turn count, starting coins, star cost, bonus stars, starting stars and minigame pool are applied through hooks and confirmed by `readParty` during a party. Minigame time limits are applied or reported as unsupported. Every option a title cannot support fails validation with a message, and nothing is silently ignored. The canonical ruleset hash is identical on every peer. | rules-engine validation tests in public CI. Dump-gated hook tests per option (`mp4_rule_hook_*`). Hook rows in `docs/titles/mp4.md`. |
| O8 | **Determinism under netplay.** The O1 and O2 hosts' replays reproduce their live trails with `--verify-replay` in a separate process. Netplay never calls the runtime except through `Session`. | Dump lane. Code review (qa). |
| O9 | **Performance.** On the reference machine (Phase 1 D7), the O1 host meets E7-WARM's bar (p99 frame time under one frame period, 60000/1001 Hz, as E7; no audio underruns), counting frames spent waiting for remote input separately. Waits are under 1 % of frames at 100 ms RTT in O2. | Shell `--stats` from the O1 host and the O2 run. |
| O10 | **Compliance and security.** CI's scanner passes on every Phase 2 commit. #111 is closed before the first internet session with MP4 (gate G2c). The protocol parser and the server's request handling are fuzzed in CI. The server stores no more than room metadata and the peers' public endpoints, and drops them when a room closes. A peer's address is shown only to peers that join its room. The server holds no secrets in the repository. | CI jobs. qa review of `server/` and `net/`. |
| O11 | **UI.** The room browser, host-a-room, join by code, lobby, preset picker, ruleset editor and netplay overlay all work with a controller and with the keyboard. They are used for O1. | Manual walkthrough checklist (frontend-ui). Headless UI logic tests where the stack allows. |
| O12 | **Contracts and ADRs.** ADRs 0014, 0015 and 0016 are Accepted. ADR 0008 §10's exception is closed. `docs/PLAN.md` matches the phase. | `docs/adr/`. qa exit review (P2-71). |

## 5. Work items

One owner each. "Test" says how the item is accepted. Items marked **(G2b)** wait for ADR 0014. Items marked **(G2c)** wait for #111 and P2-22.

### architect (`docs/adr/`, `docs/phases/`, `docs/PLAN.md`, `core/`)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-01 | **ADR 0014: save states across processes and machines.** Closes ADR 0008 §10. Weighs §10 (a)–(d) and the stack-guard candidates (i)–(iv). Answers the per-process value audit and trust (ADR 0008 amendment, point 5). States what netplay may do: resync, rejoin, same build only. Informed by spike S-P1 and, if it is ready, Phase 3's S-N2; ADR 0014 does not wait for S-N2, and N64 states follow it under ADR 0013 rule 17. | S-P1 | Full-tier review. |
| P2-02 | **ADR 0015: netplay protocol and lockstep.** netplay drafts it and architect approves. It covers the transport library, packet format and versioning, the handshake fields of §3.2, input delay, checkpoint hashes, the pause and disconnect states, the server API, signalling, the free host, and the privacy rule of O10. | — | Full-tier review. |
| P2-03 | **ADR 0016: ruleset contract v1.** rules-engine drafts the option list. Covers changes to `ResolvedRuleset` (per-player starting stars, title-specific options, the canonical hash input), the resolved ruleset in the replay header (ADR 0006 amendment, for O8), the removal of `smp` and `mpss` from `TitleId` (SR-5, batched here), and ruling R-4 (`kMaxPlayers` stays 4). Lands the headers. | P2-40 draft | Full-tier review. Core tests. |
| P2-04 | Record D-1 to D-3 and SR-11 in `docs/PLAN.md` (§7, §9, §10) and the ADR 0008 §10 closure note once P2-01 is Accepted. | — | One qa round. |
| P2-05 | **`ShellTitle` hook for the module hash** (#189, ADR 0015 amendment item 3): loads a title's module without creating a game and returns its SHA-256. MP4's side is part of P2-15. | — | Shell tests with a fake title. |

### runtime-gc-wii (`runtimes/gc_wii/`, `adapters/mp4/`, `docs/titles/mp4.md`)
| # | Item | Depends on | Test |
|---|---|---|---|
| S-P1 | **Spike for ADR 0014.** Measure (1) headless re-simulation speed of a full party from frame 0 with the null renderer, (2) a fresh-process load with a fixed module guard value (candidate (i)) at a frame with a suspended guarded function, (3) the size of an MP4 state compressed, and (4) the per-process values found in suspended frames (ADR 0008 amendment, point 5). Local only. | — | Results in `mp4.md`, cited by ADR 0014. |
| P2-10 | #111: ASan and bounds sweep of every party-eligible MP4 minigame. Real findings are patched under SR-6. | — | Sweep report in `mp4.md`. Closes #111 (gate G2c). |
| P2-11 | **(G2b)** Build the ADR 0014 mechanism for MP4. Loading a state from another process gives a clean `Result` refusal or works, never a fail-fast. | P2-01 | qa's fresh-process round-trip test (P2-72). |
| P2-12 | **MP4 rule hooks.** Game-module hooks and adapter mapping for each O7 option, with `readParty` confirmation, and an "unsupported" answer for anything that cannot be done. Hook rows in `mp4.md`. | P2-03 | `mp4_rule_hook_*` on the dump lane. Synthetic adapter tests in public CI. |
| P2-13 | Path-independent module build: prefix maps, no time stamps, no host paths in the module or `build_id`. | — | O5 test, with asset-import. |
| P2-14 | **Scripted human-seat input policy** for the dump lane: drives a human seat through board turns and minigames with seeded, deterministic input, for O2 and O3. | — | Dump lane: a 4-human-seat local party finishes. |
| P2-15 | **Module hash** (#189, ADR 0015 amendment items 1, 2, 3 and 7): the loader hashes the module file it loads and holds it against changes; MP4 implements the P2-05 hook; the state header carries the hash. | P2-05, P2-13 | Loader tests. A state with another module hash is refused. |

### asset-import (`asset-import/`)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-20 | Expose the handshake identity: dump hash, `build_id`, platform, and the `unpinned` flag. | — | Unit tests. |
| P2-21 | **Exact toolchain pin.** The recipe names one LLVM version and refuses any other with a message saying which to install. Amends ADR 0009. `docs/BUILDING.md` says how. | P2-13 | Unit tests. O5. |
| P2-22 | `asset_import_mp4_reproducible`: build twice under different paths and users and compare. | P2-13, P2-21 | Dump lane. |
| P2-23 | **Rebuild from scratch** (#189, ADR 0015 amendment items 2 and 9): offer `force_rebuild` to the app, and refuse before extracting anything when another process has the module loaded. | — | Unit tests. |

### netplay (`net/`, `server/`)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-30 | Draft ADR 0015 (P2-02). | — | Architect approval. |
| P2-31 | Transport and packet layer: versioned, length-checked messages, and a parser that never trusts its input. | P2-30 | Unit tests. Fuzz target (P2-73). |
| P2-32 | **Network simulator** (latency, jitter, loss, reordering, duplication, disconnects), designed with qa-reviewer. | — | Self-tests. Used by O2, O3, O6. |
| P2-33 | **Lockstep engine** over `Session` (`FakeRuntime` first): input exchange, input delay from RTT, stall and wait accounting, checkpoint hashes every 60 frames, desync detection, pause on disconnect. | P2-31, P2-32 | `net_sim_fake_*` in public CI. Milestone NET-M1. |
| P2-34 | Handshake and lobby protocol: the §3.2 checks, sending the host's save media, seats, ready, the host's ruleset and seed, start. | P2-20, P2-31 | Refusal tests (O4). |
| P2-38 | Host-side session recording: the host writes the ADR 0006 replay (with the ruleset and save-media hash in the header) and each peer keeps its hash trail. | P2-03, P2-33 | O8: `--verify-replay` of an O2 host replay in a separate process. |
| P2-35 | **(G2b)** Recovery and rejoin as ADR 0014 specifies. The host ends the session cleanly when recovery is not possible. | P2-01, P2-33 | O3, O6 tests. |
| P2-36 | **Room-listing service** in `server/`: publish, heartbeat, list (with `module_sha256`, #189), join by code, endpoint exchange, expiry and rate limits. One process self-hosted. A deploy recipe for the free host chosen in ADR 0015. | P2-30 | Server tests in CI. The CI fuzz job comes with P2-73; until then the fuzz target runs as a replay test. |
| P2-37 | **NAT traversal client:** STUN against public servers, hole punching through the service, UPnP-IGD, and a manual port or direct address. A clear message when both NATs are symmetric (no TURN, D-3). | P2-31, P2-36 | Loopback tests. A manual internet test before O1. |
| P2-39 | **Module bytes in the join check** (#189, ADR 0015 amendment items 4 to 6): `Hello`, the refusal reason `module` and `TransferBegin`. Before `enableRecovery` (#168) and O5. | P2-15, P2-34 | Refusal tests (O4). |

### rules-engine (`rules/`)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-40 | **Schema v1 and validator.** JSON Schema in `rules/schema/`, resolve against the installed titles into `ResolvedRuleset`, and a canonical ruleset hash. Drafts ADR 0016's option list. | — | Validation tests in public CI. |
| P2-41 | **Presets:** "Mario Party 4 Only" (the title's defaults) and at least two custom MP4 presets with original names. | P2-40 | Every preset validates. |
| P2-42 | The rule-to-hook table for MP4, and "unsupported" reporting from validation. | P2-12 | Validation tests with an MP4 catalog fixture (synthetic). |

### input-mapping (`input/`)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-50 | Local seats in an online lobby: the host and each peer map their own devices to their own seats only. Remote seats arrive as `PadState` and are never remapped. | P2-34 | Unit tests. O1. |

### frontend-ui (`ui/`)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-60 | Room browser, host-a-room (name, visibility, ruleset), join by code, and the lobby screen. Includes the module-mismatch text and a "rebuild from scratch" action (#189, ADR 0015 amendment item 9), and clear text for `address_not_yours` (a typed address on another connection, for example behind a VPN) and for `EvPublishFailed` when the player's public address changed during play. | P2-23, P2-34, P2-36 | Headless UI logic tests. Walkthrough. |
| P2-61 | Preset picker and ruleset editor, which show validation messages (including "unsupported"). | P2-40 | Headless tests. Walkthrough. |
| P2-62 | Netplay overlay: input delay, ping, waiting for a peer, desync and resync progress, disconnect, and host-ends. | P2-33 | Walkthrough. |

### qa-reviewer (`tests/`, `.github/`, compliance)
| # | Item | Depends on | Test |
|---|---|---|---|
| P2-70 | CI jobs: `net_sim_fake_*` over at least 50 seeds and several network profiles, and the dump-lane runners for O2, O3 and O6. | P2-32, P2-33 | The jobs themselves. |
| P2-71 | Phase 2 exit review against §4. | All | Verdict in this plan. |
| P2-72 | The fresh-process save-state round-trip test (ADR 0008 amendment, point 3), at a frame with a suspended guarded function. Windows here; the Linux leg belongs to the Linux track (D-2). | P2-11 | The test. |
| P2-73 | Fuzz jobs for the protocol parser and the server's request handling. Compliance rules for `server/` (no secrets, no keys). | P2-31, P2-36 | CI. |

## 6. Order, gates and milestones

```
G2a (plan approved) ─┬─ P2-02/P2-30 ADR 0015 ─ P2-31 ─ P2-33 = NET-M1 ─ P2-34 ─ NET-M2 ─ P2-36, P2-37 = NET-M3 ─┐
                     ├─ S-P1 ─ P2-01 ADR 0014 = G2b ─ P2-11, P2-35 ───────────────────────────────────────────┤
                     ├─ P2-40 ─ P2-03 ADR 0016 ─ P2-12, P2-41, P2-42 = NET-M4 ─────────────────────────────────┤
                     ├─ P2-10 (#111), P2-13 ─ P2-21 ─ P2-22 = G2c; P2-14 (O2, O3) ─────────────────────────────────────────┤
                     └─ P2-32, P2-60..62, P2-50, P2-70, P2-73 ────────────────────────────────────────────────── O1, O2 = NET-M5 (exit) ─ P2-71
```

- **G2a (plan approved):** everything that needs neither ADR 0014 nor a real internet session starts at once, in parallel (SR-1).
- **G2b (ADR 0014 Accepted):** recovery, rejoin and any cross-process state load (P2-11, P2-35). ADR 0008 §10 forbids building desync recovery before this.
- **G2c (#111 closed and P2-22 passes):** the first MP4 session between two machines over the internet.
- **NET-M1:** two `FakeRuntime` peers in lockstep through the simulator, in public CI.
- **NET-M2:** two MP4 peers on one PC (two processes) finish a party, on the dump lane.
- **NET-M3:** two PCs find each other in the room browser and connect over the internet (`FakeRuntime` is fine).
- **NET-M4:** a custom ruleset is applied in an MP4 party and confirmed by `readParty`.
- **NET-M5:** O1 and O2 (exit).

## 7. ADRs

| ADR | Subject | Status |
|---|---|---|
| 0014 | Save states across processes and machines. Closes ADR 0008 §10 and settles stack guards. | To write after S-P1 (P2-01). Phase 2 entry blocker for recovery work. |
| 0015 | Netplay protocol, lockstep, room-listing service and NAT traversal | To write (P2-02, netplay drafts) |
| 0016 | Ruleset contract v1, `TitleId` cleanup, `kMaxPlayers` ruling | Accepted 2026-12-21 |
| 0009 amendment | Exact toolchain pin and path-independent builds | With P2-21 |
| 0013 rule 17 | N64 save states against ADR 0014 | Phase 3, after ADR 0014 |

### Architect's leaning on ADR 0014 (not a decision)
The ADR is written after S-P1. My current leaning is to send raw states only between peers on the same build and platform, with candidate (i) (a fixed guard value in the game module), and to accept a state only from the host the player chose to join. The leaning is tested against two things. **Trust:** a raw state carries return addresses and function pointers, so in a public room a malicious host could run code on a joining peer. If S-P1 shows that re-simulation from frame 0 takes a few minutes or less, recovery and rejoin in public rooms use re-simulation from the host's input log (candidate (iii)), and raw states are used only in private rooms, by invite code. **Cost:** a whole-arena state is about 130 MiB before compression (ADR 0008 arena-size amendment), so its transfer time on a home upload link is part of the choice.

## 8. Test strategy
- **Public CI (no dump):** the lockstep engine, handshake refusals, simulator runs and recovery with `FakeRuntime`; the ruleset validator and presets; server tests; fuzz jobs; UI logic tests.
- **Dump lane (manual, local, Windows):** NET-M2, O2, O3 and O6 with MP4, the rule-hook tests, O5, the fresh-process round trip, and S-P1. Results go in `docs/titles/mp4.md`. Dump-derived files never leave the user cache.
- **Manual sign-off:** O1 and the O11 walkthrough, as E1 was in Phase 1.

## 9. Risks

| # | Risk | Likelihood / impact | Mitigation |
|---|---|---|---|
| R2-1 | Two users' builds differ (toolchain, paths, environment), so they cannot join each other. | High / High | §3.3: exact LLVM pin, path-independent builds, O5 tested early (gate G2c). |
| R2-2 | Raw state transfer lets a malicious host run code on a peer. | Med / High | ADR 0014 trust rule. Re-simulation in public rooms if S-P1 shows it is fast enough. A state is accepted only from the chosen host. |
| R2-3 | Without a TURN relay, some pairs of networks cannot connect. | Med / Med | UPnP, a manual port-forward, and a clear message (D-3). O1 is run on networks known to work. A relay can be reconsidered if the user's budget changes. |
| R2-4 | The free host changes its terms or limits. | Med / Low | The service also runs self-hosted as one process. Join by invite code still works without the public list. |
| R2-5 | A desync source that was not visible locally (uninitialised memory, order of host callbacks, audio feeding game state) shows up only between machines. | Med / High | #111 before internet play. The O2 four-peer run. Checkpoint hashes every 60 frames and the deep-hash debug mode for bisecting (ADR 0008 §9). |
| R2-6 | MP4 minigames feel bad at internet latency with input delay. | Med / Med | Measure in O1 and O2. Rollback stays out of scope unless this fails. |
| R2-7 | Some rule hooks are hard to place in the game (minigame time limits, per-player handicaps). | Med / Low | Report as unsupported (O7). Never ignore silently. |
| R2-8 | Four MP4 processes on one machine (O2) run out of memory or are too slow. | Low / Med | About 130 MiB state each (ADR 0008), headless with the null renderer. |
| R2-9 | Abuse of public room names, or exposure of players' addresses. | Med / Med | Free-text room names of up to 32 characters with a basic word filter (user, U-1). Addresses shared only with peers that join. No accounts, no chat. |

## 10. Decisions

### Decided by the user (2026-12-13, at kickoff)
| # | Question | Decision |
|---|---|---|
| D-1 | What is the real-world exit run? | **Host plus one remote PC over the internet, 2 humans and 2 CPUs, 20 turns, custom ruleset, no desync. Plus an automated four-peer run on one machine with simulated latency and loss.** Replaces PLAN §7's "4 players on separate PCs" (O1, O2). |
| D-2 | Linux in Phase 2? | **Windows-only exit.** Netplay refuses Linux peers until E3c is met. E1 on Linux, E3c, the fixture commit and the `check_full_party` wiring become a separate track that starts when WSL2 is installed. Amends SR-2 (recorded as SR-11 in `docs/PLAN.md` §10). |
| D-3 | Server budget? | **Free only.** The room list runs on a free tier or self-hosted. Public STUN, UDP hole punching, UPnP and a manual port-forward fallback. No TURN relay in Phase 2. |

### Rulings (architect, 2026-12-13)
- **R-1:** `Session` is not changed for netplay (§3.1). Netplay is a layer above it.
- **R-2:** lockstep with input delay. Rollback is out of scope unless O1 or O2 show it is needed.
- **R-3:** recovery and rejoin are not built before ADR 0014 (G2b). Everything else starts at G2a.
- **R-4:** `kMaxPlayers` stays 4. The netplay "8-seat goal" from the Phase 1 plan is dropped, and spectators are out of Phase 2. Recorded in ADR 0016.
- **R-5:** the `TitleId` cleanup for SR-5 (removing `smp` and `mpss`) is batched into ADR 0016.
- **R-6:** testers still install the pinned LLVM themselves (ADR 0009, D1). Bundling a toolchain waits for the release decision.

### Decided by the user (2026-12-13, on the plan)
| # | Question | Decision |
|---|---|---|
| U-0 | Approve this plan. | **Approved.** |
| U-1 | Room names in the public browser. | **Free text, up to 32 characters, with a basic word filter.** No chat. |
| U-2 | The free host for the room-listing service. | **Cloudflare Workers with Durable Objects** (user, 2026-12-14; the user created the account). The C++ server stays as the reference and self-hosted option, and one HTTP conformance suite tests both (ADR 0015). Deployment is a GitHub Actions job using a scoped API token and account ID that the user stores as repository secrets; agents never see or handle the token. |

### Open: for the user
None.
