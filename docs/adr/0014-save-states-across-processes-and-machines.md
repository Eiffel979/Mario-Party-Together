# ADR 0014: Save states across processes and machines

**Status:** Proposed. Needs qa-reviewer's full-tier review (save states, determinism, netplay; SR-3), then acceptance by architect. Acceptance is Phase 2 gate G2b (`docs/phases/phase-2.md` §6).
**Author:** architect, 2026-12-15. **Evidence:** spike S-P1 by runtime-gc-wii (`docs/titles/mp4.md` §27, 2026-12-13 to 12-15).
**Closes:** the ADR 0008 §10 save-state exception, and the open Phase 2 item in ADR 0008's amendment "Stack guard values in save states" (points 1, 3, 4, 5 and 6).

## Context
ADR 0008 §10 allows a decomp port's `SaveState` to be the raw arena, registered globals and virtual hardware state, valid only for the same build on the same platform, until an ADR closes the exception. Phase 1 used states only in-process (ruling M4-D). Netplay needs more. It needs desync recovery (O3), rejoin after a lost peer (O6), and a fresh-process round trip (ADR 0008 amendment, point 3). ADR 0015 already fixes the surrounding protocol: same `build_id` and platform for every peer, host authority, and a clean end on desync until this ADR.

S-P1 measured, on Windows, with the null renderer and a seed 1, 20-turn MP4 party (233,820 frames):

| Question | Answer |
|---|---|
| Re-simulation from frame 0 | ~665 frames/s stepping (11 × real time); 602 frames/s with a hash at every checkpoint; +21 s per process for start and boot. **About 3.3 min to catch up at mid-party, 6.2 min at the end.** |
| Fresh-process load with a fixed module guard value (candidate (i)) | **Works.** Two loads (frames 60,000 and 120,000, with 3 and 6 live guard words) gave 50 of 50 identical checkpoints over 5,000 frames. The stock module fails fast (`0xC0000409`). Linux not tested. |
| State size | 148,974,577 bytes raw. **zstd -3: 22.7–23.1 MB in 0.27–0.51 s**, about 18 s to send at 10 Mbit/s. Decompression < 0.13 s; `saveState` 0.2–1.1 s, `loadState` 15–30 ms. |
| Per-process values | Live: only the module's guard words (3–8 per frame), plus one host file-mapping address left in a 32-byte shadow area that nothing reads after a resume. **Dead stack below each saved stack pointer** holds return addresses into system DLLs, host heap pointers and other images' guard words: a raw state discloses the sender's DLL bases and heap addresses. No live word points into code we do not build at any sampled frame. |

Two facts settle most of the choice. First, a raw state can be made to load in a fresh process on the same build cheaply. Second, re-simulation takes minutes, not seconds, so it cannot be the only recovery path.

## Decision

### Making raw states portable across processes (same build, same platform)
1. **Fixed guard value (candidate (i)).** Every decomp-port game module is built with a stack-guard value that is a build constant, the same in every process. On Windows the module defines `__security_cookie` and its complement as a non-default constant; `boot()` reads it back and fails with a `Result` if it was replaced. The constant is derived from `build_id` (not a secret), so it changes with every build. The guard keeps catching accidental overruns, which is what found the bugs behind patches 0022 and 0023. It no longer resists a deliberate attack; rule 9 limits who can deliver one.
2. **Scrub dead stack at save time.** `saveState` zeroes, in the copy it writes (never in the live arena), every coroutine and SDK-thread stack below its saved stack pointer, and the 32-byte shadow area of the context-switch call. After that, the only per-process values a state can carry are the guard words of rule 1, which are build constants. The scrub is part of the state format, so it gets a format version bump.
3. **No switch under code we do not build.** `co_switch` and the SDK's call boundary must never run while a CRT or system callback frame is live on the switching stack. Debug builds assert it at every switch (the stack walk the S-P1 audit used). This turns S-P1's sampled evidence into a rule.
4. **A clean refusal, never a fail-fast.** `loadState` checks the build fingerprint (as today), the state format version and the guard constant, and returns a `Result` failure on any mismatch. A state that passes the checks loads. The ADR 0008 amendment's "until then" rule (no state from another process) is lifted for states that pass.
5. **Same platform only.** States never cross platforms (ADR 0008 §10 candidate (d)), which matches ADR 0015's platform rule until E3c. A cross-platform state format is not planned.

### When netplay may send a raw state
6. **Private rooms only.** A raw state from the host is accepted only by a peer that joined by invite code or direct address (ADR 0015's visibility rule R4: by how the peer joined, never by what the host claims). In a public room no raw state is ever sent or loaded.
7. **What a state is used for, in a private room:**
   - **Desync recovery (O3).** At a failed checkpoint the host pauses the session, sends its state for that checkpoint frame (zstd -3), every peer loads it, compares `stateHash()` with the host's, and the session resumes from that frame with the host's confirmed inputs. A peer whose hash still differs after a load is dropped with the replay saved.
   - **Rejoin (O6).** A lost peer that comes back gets the host's latest checkpoint state and the confirmed inputs since then.
8. **In a public room:**
   - **Desync** ends the session cleanly, with the host's replay and every peer's trail saved for diagnosis (ADR 0015's pre-0014 rule stays for public rooms).
   - **Rejoin** is by **re-simulation**: the returning peer boots with the session's seed, ruleset and save media, and replays the host's confirmed inputs from frame 0 at full speed, checking every checkpoint against the host's trail. The session stays paused while it catches up (at most about 6.5 minutes for a 20-turn MP4 party). Only inputs cross the network, so a malicious host can make a peer desync but not run code.
9. **Trust.** A raw state contains return addresses and function pointers, so loading one runs what its producer chose. Rule 6 limits that to hosts the player chose to trust by invite. The state carries a SHA-256 of its uncompressed bytes in the transfer header; the receiver checks the size cap (raw size equal to the build's documented size, and at most 32 MiB compressed), the digest, and rule 4's checks before loading. The lobby tells the joiner of a private room that the host's save and states run on their machine.
10. **Transfer.** States travel on ADR 0015's chunked bulk channel, compressed with zstd level 3. `zstd` (BSD-3-Clause) is added to `vcpkg.json` with its ADR 0012 row in the PR that first uses it.

### Platforms and titles
11. **Linux** gets the same rules on the Linux track: the module reads its guard from its own global (for example `-mstack-protector-guard=global`), never from the thread pointer, and the scrub covers the same areas. Until that is shown, Linux keeps the in-process-only rule. Netplay refuses Linux peers until E3c anyway.
12. **Every title that saves raw stacks** follows rules 1–10: the decomp ports of ADR 0008, and the N64 runtimes under ADR 0013 rule 17, which runtime-n64 resolves against this ADR.

## What this closes
- **ADR 0008 §10.** The exception becomes a rule: a state is portable across processes and machines of the **same build and platform** (§10 (a) plus (d)), and recovery between machines follows rules 6–8 (§10 (c) in public rooms). A semantic serializer (§10 (b)) is not needed. ADR 0002 rule 5's cross-platform intent is narrowed to this by ADR 0014.
- **ADR 0008's amendment "Stack guard values in save states":** candidate (i) chosen; (ii) rejected (the guard found real bugs); (iii) used for public rooms; (iv) rejected as the amendment proposed. Point 5's audit is S-P1 item 4 and rule 3; its trust question is rules 6 and 9.

## Consequences
- **runtime-gc-wii (P2-11):** the fixed guard value in every module build (part of `build_id`), the scrub, the debug switch assertion, the clean refusals, a state format version bump, and `mp4.md` §11 and §27 updated. Golden trails do not move (the guard value and the scrub are not hashed state), but the module's `build_id` changes, so cached builds rebuild.
- **qa-reviewer (P2-72):** the fresh-process round trip on Windows at a frame with suspended guarded functions, with checkpoint lines counted on both sides before comparing (the S-P1 empty-diff trap); a test that a state from another `build_id` or format version is refused with a `Result`; a test that a scrubbed state holds no word outside the arena, the module and plain data.
- **netplay (P2-35):** private-room recovery and rejoin by state, public-room rejoin by re-simulation, the transfer header and checks of rule 9, and the lobby notice.
- **frontend-ui (P2-62):** the overlay shows recovery and catch-up progress; the private-room lobby shows rule 9's notice.
- **Phase 3:** ADR 0013 rule 17 is resolved against this ADR (runtime-n64).
- **ADR 0008** gets a note at §10 and at the amendment pointing here, once this is Accepted.
- **Cost accepted:** the guard value is public, so it catches accidents only; public-room rejoin can pause a session for minutes; private rooms trust the host.

## Alternatives
- **Re-simulation only, everywhere.** Rejected as the only path: minutes per rejoin, and it cannot repair a desync whose cause is in the peer. Kept for public rooms, where trust matters more than time.
- **Raw states in public rooms too.** Rejected: a stranger could run code on a joiner (R2-2), and before scrubbing the state leaked host addresses.
- **A semantic serializer (ADR 0008 §10 (b)).** Rejected: a sleeping game process has no state other than its stack.
- **No stack guard in the module (candidate (ii)).** Rejected: shipped builds would lose the fail-fast that found two real overruns.
- **Re-keying guard words on load (candidate (iv)).** Rejected: it means guessing guard slots from unwind data.
- **Save the cookie in the state and set it on load.** Rejected: module frames live during the load were made with the old value (ADR 0008 amendment, point 4 (i)).
- **Peer-to-peer state transfer (from any peer, not only the host).** Rejected: the host is authoritative (CLAUDE.md rule 5), and the star topology of ADR 0015 already routes everything through it.
