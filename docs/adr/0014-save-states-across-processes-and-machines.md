# ADR 0014: Save states across processes and machines

**Status:** Accepted (architect, 2026-12-15) after qa-reviewer's full-tier review (SR-3) and re-check. This acceptance is Phase 2 gate G2b (`docs/phases/phase-2.md` §6). Revised the same day after qa's first review (B1–B4, N1–N10).
**Author:** architect, 2026-12-15. **Evidence:** spike S-P1 by runtime-gc-wii (`docs/titles/mp4.md` §27, 2026-12-13 to 12-15).
**Implementation:** rules 1–4 and rule 10's measured cap for MP4 on Windows, P2-11 (branch `p2-states`, `docs/titles/mp4.md` §31): **accepted by architect, 2026-12-23.** Compressed cap: 32 MiB (kept), against 23,083,548 bytes measured.
**Closes:** the ADR 0008 §10 save-state exception, and the open Phase 2 item in ADR 0008's amendment "Stack guard values in save states" (points 1, 3, 4, 5 and 6).

## Context
ADR 0008 §10 allows a decomp port's `SaveState` to be the raw arena, registered globals and virtual hardware state, valid only for the same build on the same platform, until an ADR closes the exception. Phase 1 used states only in-process (ruling M4-D). Netplay needs more. It needs desync recovery (O3), rejoin after a lost peer (O6), and a fresh-process round trip (ADR 0008 amendment, point 3). ADR 0015 already fixes the surrounding protocol: same `build_id` and platform for every peer, host authority, a star topology through the host, and a clean end on desync until this ADR.

S-P1 measured, on Windows (Ryzen 5 3600), with the null renderer and a seed 1, 20-turn MP4 party (233,820 frames):

| Question | Answer |
|---|---|
| Re-simulation from frame 0 | Stepping only: ~665 frames/s (11 × real time). With a hash at every checkpoint: ~637 frames/s of stepping. A whole `--verify-replay` process, including its fixed 21.1 s for start and boot, took 388.4 s (602 frames/s overall). **Catching up from frame 0 takes about 3.4 min at mid-party and about 6.5 min at the end of a 20-turn party, with checkpoint hashes and start-up included.** Longer parties and slower machines take proportionally longer. |
| Fresh-process load with a fixed module guard value (candidate (i)) | **Works.** Two loads (frames 60,000 and 120,000, with 3 and 6 live guard words) gave 50 of 50 identical checkpoints over 5,000 frames. The stock module fails fast (`0xC0000409`) after the load at 120,000. Linux not tested. All runs on one machine. |
| State size | 148,974,577 bytes raw. **zstd -3: 22.7–23.1 MB in 0.27–0.51 s**, about 18 s to send at 10 Mbit/s. Decompression < 0.13 s; `saveState` 0.2–1.1 s, `loadState` 15–30 ms. |
| Per-process values | Live: only the module's guard words (3–8 per frame), plus one host file-mapping address in a 32-byte home (shadow) area; no code was seen to read it after a resume (sampled evidence, not proof). **Dead stack below each saved stack pointer** holds return addresses into system DLLs, host heap pointers and other images' guard words: a raw state discloses the sender's DLL bases and heap addresses. No live word points into code we do not build, at any sampled frame. |

Two facts settle most of the choice. First, a raw state can be made to load in a fresh process on the same build cheaply. Second, re-simulation takes minutes, not seconds, so it cannot be the only recovery path.

## Decision

### Making raw states portable across processes (same build, same platform)
1. **Fixed guard value (candidate (i)).** Every decomp-port game module is built with a stack-guard value that is a build constant, the same in every process.
   - On Windows the module defines `__security_cookie` as a constant and `__security_cookie_complement` as its bitwise complement. The constant is neither 0 nor the CRT default (`0x00002B992DDFA232`), so `__security_init_cookie` keeps it.
   - The constant is a function of `build_id` (for example its first 8 bytes, adjusted away from the two forbidden values). It therefore changes with every build and needs no separate entry in ADR 0009's `build_id` list.
   - `boot()` reads the module's cookie through its load-config directory with a volatile read, compares it with the expected constant held on the host side of the ABI, and fails with a `Result` if they differ.
   - The cookie lives in module data outside the game data range a state carries (`mp4.md` §20). If a layout ever puts it inside, loading it is harmless because the value is equal.
   - The guard keeps catching accidental overruns, which is what found the bugs behind patches 0022 and 0023: an accident is no more likely to reproduce a fixed constant than a random one. It no longer resists a deliberate attack. That also applies to host code linked into the module (aurora, the Dawn front end), which shares the cookie. Rule 9 limits who can deliver such an attack.
2. **Scrub dead stack at save time.** `saveState` runs only while every arena stack is suspended. In the copy it writes (never in the live arena), it fills every libco stack in the arena below its saved stack pointer with libco's paint pattern (as `co_delete` does), so high-water sampling stays correct in the loading process. "Every libco stack" means every stack enumerated from libco's records: HuPrc coroutines, SDK threads, the SDK's interrupt coroutine, and any boot or main context in the arena. The 32-byte home area of each suspended context-switch call is scrubbed too. The scrub is part of the state format, so it gets a format version bump.
   - **What this establishes:** the dead stack no longer travels. Home areas of other call sites in live frames can still hold values a CRT or host callee spilled there; callees write those slots before reading them, so this is a disclosure question, not a determinism one. P2-72's classification test (below) measures it over many frames. ADR 0008 §11's "nothing in the arena points into host memory" applies to the written, scrubbed state, with any home-area findings that test reports listed in `mp4.md`.
3. **No switch under code we do not build.** `co_switch` and the SDK's call boundary must never run while any frame outside the game module is live on the switching stack. "Outside" includes the CRT, system DLLs and the host executable. The check is an unwind-based walk (`RtlVirtualUnwind`, return addresses only), not a word scan, which §27 showed gives false alarms. It runs in Debug builds and behind a build option that the dump lane turns on for at least one full party, or for the #111 sweep.
   - **Host calls (by runtime-gc-wii after issue #188; accepted by architect, 2026-12-24).** Code outside the module with unknown stack use (Dawn, the GPU driver, SQLite, file I/O, the host's report sink) does not run on an arena stack at all: the SDK parks the game stack, makes the call on the host thread's own stack and comes back (`mpt/gc/host_call.h`). That switch is exempt from this rule, because nothing else runs until it comes back: an SDK call or thread switch inside the call faults the runtime, and `saveState` refuses inside a frame step.
4. **Clean refusals, all before anything changes.** `loadState` checks, in this order and before any byte of the live runtime changes: the build fingerprint (`build_id` and the module file's SHA-256, ADR 0015, amendment for #189), the state format version, the guard constant recorded in the state header, the raw size, and the SHA-256 of the state body, which the bumped state format carries in its own header (so a state loaded from a local file is checked too). Any mismatch is a `Result` failure, and the runtime keeps running as before. Carrying the guard constant in the header for this check is not the rejected "save the cookie and set it on load": the value is compared, never written. A state that passes the checks loads. The ADR 0008 amendment's "until then" rule (no state from another process) is lifted for states that pass.
5. **Same platform only.** States never cross platforms (ADR 0008 §10 candidate (d)), which matches ADR 0015's platform rule until E3c. A cross-platform state format is not planned.

### When netplay may send a raw state
6. **Per peer, by how that peer joined.** A peer is *private* if it joined this session by invite code or direct address, and *public* if it joined from the room browser (ADR 0015 R15-21, §3.2). Only the host ever sends a state, and only to a private peer. A public peer never receives or loads a state.
7. **When states are saved.** The host never saves a state while the session runs. It saves once, at the frame where it pauses: `paused(desync)` or `paused(peer_lost)` in ADR 0015 §3.6. Lockstep puts every peer at or behind that frame. `Session::loadState` resyncs the Director to the state's frame (ADR 0005 rule 5), so a peer that is behind simply jumps forward.
8. **Desync recovery (O3).**
   - **Every connected peer is private:** the host pauses, saves (rule 7), sends the state, and every peer loads it and compares `stateHash()` with the host's. The session resumes from that frame with the host's confirmed inputs. A peer whose hash still differs after the load is dropped, with the replay and its trail saved.
   - **Any connected peer is public:** the session ends cleanly, with the host's replay and every peer's trail saved for diagnosis. ADR 0015's pre-0014 rule stays for this case.
   - **Repeated desyncs:** after the second recovery in one session, the next desync ends the session cleanly. A cause on the peer's side would otherwise loop.
9. **Rejoin (O6), decided by how the returning peer joins this time.**
   - **Private:** the host saves at its pause frame (rule 7), sends that state, and the peer loads it and continues.
   - **Public: re-simulation.** The returning peer boots with the session's seed, ruleset bytes and save media. It replays the host's confirmed inputs from frame 0, headless and unpaced, checking every checkpoint against the host's trail, while the session stays paused. This is its own mode, outside ADR 0015 §3.3's catch-up rule of 2 frames per pacer tick, which would take about 32 minutes here. The pause typically lasts about 3–7 minutes for a 20-turn MP4 party on a machine like S-P1's. Longer parties take proportionally longer: about 16 minutes at 50 turns. A returning peer that fails a checkpoint during re-simulation is dropped, with its trail saved.
   - **What re-simulation receives:** two bulk objects on ADR 0015's chunked channel, both zstd-compressed and both capped. (a) The confirmed input log from frame 0, capped at 128 MiB raw, which covers a 50-turn party with four seats changing every frame. (b) The host's checkpoint trail: 24 bytes per checkpoint (ADR 0006), about 93 KiB for 20 turns, capped at 1 MiB raw. The input log is also capped at 32 MiB compressed. Both are decompressed under rule 10's bounded rule: into a buffer of the declared raw size, refused on a size mismatch or overflow. Re-simulation also uses the ruleset bytes and save media already sent at session start. The caps also bound how long a malicious host can keep a peer re-simulating. The host keeps the whole confirmed input log and its trail in memory for the session anyway: ADR 0006 records them for the replay.
   - Only inputs, the trail, the ruleset and the session's save media cross the network, so a malicious host can make a public peer desync but not run code.
10. **Trust and transfer.**
    - A raw state contains return addresses and function pointers, so loading one runs what its producer chose. Rule 6 limits network states to hosts the player chose to trust by invite.
    - The transfer header lists `build_id`, the module file's SHA-256 (ADR 0015, amendment for #189), platform, state format version, frame, raw size, compressed size and the SHA-256 of the uncompressed bytes. A peer refuses before receiving the body if any field is wrong.
    - The receiver decompresses into a buffer of the build's documented raw size, and refuses if the zstd frame's content size differs or the output would overflow it. The compressed cap is set by P2-11 from a measurement at the frame of peak arena use (`memory_use`), with headroom; until then it is 32 MiB.
    - The SHA-256 comes from the host, so it guards integrity, not authenticity. That is acceptable under rule 6.
    - **Any state not made locally** carries this trust warning: a state from a host, and also a state file a user loads through any shell or UI path. Rule 4's checks are not a security boundary.
    - The lobby tells the joiner of a private session that the host's save and states run on their machine.
    - States are compressed with zstd level 3. `zstd` (BSD-3-Clause) is added to `vcpkg.json` with its ADR 0012 row in the PR that first uses it.
    - The recovery and rejoin messages use ADR 0015's reserved 0x0300 range and are defined by netplay in P2-35, as an amendment to ADR 0015.

### Platforms and titles
11. **Linux** gets the same rules on the Linux track. The module defines its own hidden `__stack_chk_guard` as a constant and reads it as a global (`-mstack-protector-guard=global`, once confirmed with the pinned clang on x86-64), never from the thread pointer. The scrub covers every arena stack below its saved stack pointer (Linux has no home area). Until that is shown, Linux keeps the in-process-only rule, and P2-72's Linux leg is part of the Linux track (D-2). Netplay refuses Linux peers until E3c anyway.
12. **Every title that saves raw stacks** follows rules 1–10: the decomp ports of ADR 0008, and the N64 runtimes under ADR 0013 rule 17, which runtime-n64 resolves against this ADR.

## What this closes
- **ADR 0008 §10.** The exception becomes a rule: a state is portable across processes and machines of the **same build and platform** (§10 (a) plus (d)). Recovery and rejoin between machines follow rules 6–9, with re-simulation (§10 (c)) for public peers. A semantic serializer (§10 (b)) is not needed. ADR 0002 rule 5's cross-platform intent is narrowed to this.
- **ADR 0008's amendment "Stack guard values in save states":**
  - point 1 (a clean refusal): rule 4;
  - point 3 (the fresh-process test): P2-72, Windows here and Linux on the Linux track;
  - point 4: candidate (i) chosen, (ii) rejected (the guard found real bugs), (iii) used for public peers, (iv) rejected as the amendment proposed;
  - point 5 (the audit and trust): S-P1 item 4 and rules 3, 6 and 10;
  - point 6 (Linux): rule 11.

## Consequences
- **runtime-gc-wii (P2-11):**
  - the fixed guard value with the `boot()` readback;
  - the scrub of rule 2, with the state format version bump;
  - the switch check of rule 3, plus its dump-lane option;
  - rule 4's ordered refusals;
  - the measured compressed cap of rule 10;
  - `mp4.md` §11 and §27 updated.

  No state hash moves (stacks are hashed by record, and the cookie is not in the manifest), and the replay format does not change. But `build_id` is the identity of golden trails (ADR 0009), so the P2-11 PR re-labels the trail identity and re-records the E5 evidence, and cached builds rebuild.
- **qa-reviewer (P2-72):**
  - **Scrubbed round trip:** a fresh-process round trip on Windows from a **scrubbed** state, at a frame with suspended guarded functions. 50 of 50 checkpoints, with checkpoint lines counted on both sides before comparing (the S-P1 empty-diff trap).
  - **Stock control:** a matching stock-module run that must fail fast at the same frame.
  - **Across a reboot:** one load across a reboot.
  - **Refusals:** a test that a state from another `build_id` or format version is refused with a `Result`, with the runtime unchanged afterwards.
  - **Classification:** over many frames, a test that a scrubbed state holds no word pointing outside the arena, the module and plain data, with any home-area exceptions listed.

  The O1 run between two PCs is the first load across machines.
- **netplay (P2-35):**
  - recovery by state when every peer is private, a clean end otherwise, and at most two recoveries;
  - private rejoin by state and public rejoin by re-simulation (its own unpaced mode);
  - the two bulk objects of rule 9 with their caps, and the transfer header and checks of rule 10;
  - the lobby notice;
  - the 0x0300 messages as an ADR 0015 amendment;
  - stack contents excluded from ADR 0015 §3.5's deep-hash comparison after a scrub-based recovery.
- **frontend-ui (P2-62):** the overlay shows recovery and catch-up progress, and the private-session lobby shows rule 10's notice.
- **The plan:** `docs/phases/phase-2.md` O3 says how recovery depends on how peers joined: recovery when all peers are private, a clean end otherwise. The dump-lane desync test runs with private joins, plus a separate test of the public clean end (P2-70).
- **Phase 3:** ADR 0013 rule 17 is resolved against this ADR (runtime-n64).
- **ADR 0008** gets notes at §10 and at the amendment, and **ADR 0002** a note at rule 5, pointing here once this is Accepted.
- **Costs accepted:**
  - The guard value is public, so it catches accidents only, for game and linked host code alike.
  - A public peer's rejoin can pause a session for minutes.
  - A private peer trusts the host.

## Alternatives
- **Re-simulation only, everywhere.** Rejected as the only path: minutes per rejoin, and it cannot repair a desync whose cause is in the peer. Kept for public peers, where trust matters more than time.
- **Raw states for public peers too.** Rejected: a stranger could run code on a joiner (R2-2). Before the scrub, the state also leaked host addresses.
- **A ring of states saved during the session.** Rejected: `saveState` costs 0.2–1.1 s, far beyond a 16.7 ms frame, so it would stall lockstep. Saving at the pause frame needs no history.
- **A semantic serializer (ADR 0008 §10 (b)).** Rejected: a sleeping game process has no state other than its stack.
- **No stack guard in the module (candidate (ii)).** Rejected: shipped builds would lose the fail-fast that found two real overruns.
- **Re-keying guard words on load (candidate (iv)).** Rejected: it means guessing guard slots from unwind data.
- **Saving the cookie in the state and setting it on load.** Rejected: module frames live during the load were made with the old value (ADR 0008 amendment, point 4 (i)).
- **State transfer between peers (from any peer, not only the host).** Rejected: the host is authoritative (CLAUDE.md rule 5), and ADR 0015's star topology already routes everything through it.

## Amendment for P2-15: MP4's state format 6 (drafted by runtime-gc-wii; accepted by architect, 2026-12-31)
Follows ADR 0015's amendment for #189, item 7. The rules above stay as they are; this records what the new format is.

1. **The header is 160 bytes** instead of 128: the SHA-256 of the module file the saving process had loaded, at offset 120, then 8 reserved bytes, 0. Everything before offset 120 is where it was. The raw size of a build's states grows by 32 bytes. The module's own layout inside the body does not change.
2. **The format version is 6.** It is an input of `build_id`, so every MP4 module is rebuilt once. A state of format 5 or older is refused by the header's length, as part of the fingerprint.
3. **The module hash belongs to the build fingerprint.** `loadState` compares it after `build_id` and the platform and before the format version. The value comes from the loader's own reading of the file (ADR 0015, amendment for #189, items 1 and 2), never from the header under test or a manifest.
4. **A state whose frame number does not fit in 64 bits is refused** by `check_state` (#186): the frames before the last soft reset plus the SDK's own count. It used to load and stop with an error at its first step.
5. **No state is saved after a load that broke halfway** (#186). If `load_state` fails after every check has passed, or the game ends on another frame than the header's, the module is wrong and the runtime is faulted. Only the host knows that: the module would write the state as running. `saveState` then returns no data until a load succeeds or the runtime boots again. The error names the frame the game is at and the state's.
