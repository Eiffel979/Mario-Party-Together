# ADR 0013: Determinism and state model for N64 recompiled runtimes

**Status:** Proposed. The PR that moves it to Accepted gets qa-reviewer's full review tier (determinism, SR-3), not the docs-only tier.
Author: architect, 2026-12-01, from runtime-n64's research (`docs/phases/phase-3-feasibility.md` §3, `docs/titles/mp1.md`–`mp3.md`). Becomes Accepted after spike S-N1 answers the points under "Open until S-N1" (`docs/phases/phase-3.md`, gate G3b).

## Context
Phase 3 runs MP1, MP2 and MP3 through static recompilation: N64Recomp translates the user's ROM into C on the user's machine, and that C is compiled into a per-title game module (ADR 0001, ADR 0009 D1, `docs/phases/phase-3.md`). The module calls our own libultra layer (`runtimes/n64/ultra/`) and the shared Hudson-engine glue (`runtimes/n64/hudson/`).

ADR 0008 sets the determinism and state model for decomp ports. Most of its reasoning carries over, but the N64 case differs in ways that change the rules:
- **All game state lives in RDRAM at console addresses.** Recompiled code reads and writes RDRAM through byte-swapping macros. Game memory holds no host pointers, no host padding and no host `long`. Function pointers in RDRAM are MIPS addresses, resolved by N64Recomp's lookup.
- **The game's own math is recompiled MIPS code.** No host libm is involved except IEEE-exact operations.
- **Native call chains still exist.** A suspended thread or Hudson process is a chain of recompiled C functions on a host stack. That stack holds host return addresses and per-process values (ADR 0008, "Stack guard values in save states").
- **The prior art is not deterministic.** `N64ModernRuntime` runs every `OSThread` on a host thread and drives VI and timers from the host clock. The `n64hub` ports run each Hudson process on its own host thread with a baton. Both are GPL-3.0 and may now be adapted (ADR 0012), but not their scheduling or time model.

`ITitleRuntime` and `ITitleAdapter` do not change. This ADR fixes how an N64 runtime meets their determinism rules (ADR 0002, as amended; ADR 0003; ADR 0011).

## Decision

### Execution
1. **One host thread, coroutines.** Every `OSThread` and every Hudson process (`HuPrc*`) is a coroutine on the thread that calls `stepFrame`. No game code, recompiled RSP code or libultra state change runs on another host thread.
   - **Switch points.** Switches happen only inside libultra calls (`osRecvMesg` with `OS_MESG_BLOCK`, `osSendMesg` that wakes a higher-priority thread, `osStartThread`, `osStopThread`, `osYieldThread`, `osSetThreadPri`, `osDestroyThread`) and inside the Hudson scheduler calls, under libultra's own priority rules: the highest-priority runnable thread runs; equal priorities run in the order they became runnable. Hudson processes switch only at the scheduler's own sleep, wait and end calls.
   - **The game's `setjmp`/`longjmp` process switch is replaced**, not recompiled: the five (MP1/MP2) or renamed (MP3) scheduler entry points are N64Recomp function replacements in `runtimes/n64/hudson/`. A new process's coroutine starts with the register values its jmp_buf holds in RDRAM (`mp1.md` §4).
   - **Two stacks per coroutine.** The game's MIPS stack (`$sp`) stays in RDRAM, where the game put it. The host stack that holds the native call chain comes from a **runtime arena reserved at a fixed virtual address** (ADR 0008 §7, §11), never from the host heap.
   - **One context switch for the project.** The audited switch from `runtimes/gc_wii/sdk` (ADR 0008, amendment after P1-13, point 1: callee-saved registers, MXCSR and the x87 control word preserved, no exception or `longjmp` across a switch) moves to a shared place, `runtimes/common/coro/`, together with the virtual-clock floor arithmetic. Owner: runtime-gc-wii (author), with runtime-n64 as a required reviewer; no title logic there. The move is work item P3-02. Until it lands, runtime-n64 links the GC copy unchanged; it does not fork it.
2. **The frame.** The VI retrace is the frame boundary: **one `stepFrame` = one NTSC VI field** (`frameRate()` = 60000/1001, ADR 0003). At the start of frame `n ≥ 1` the VI interrupt is posted exactly once to the queue the game registered with `osViSetEvent`. It never fires because a busy-wait passed a deadline. The game's 30 Hz or 60 Hz logic runs on top of that.

### Virtual time
3. **The clock.** CP0 `Count`, `osGetCount` and `osGetTime` come from one 64-bit virtual clock counting at **46,875,000 Hz** (half the 93.75 MHz CPU clock). `Count` is its low 32 bits; `osGetTime` is the 64-bit value. The host clock is never read.
   - **Epoch from the seed.** At `boot()` the clock starts at `epoch`, drawn from `RuntimeConfig::seed` through `DeterministicRng`, in the range `[0, 2^32)`. The epoch applies to **`Count` only**: `Count` = low 32 bits of `now`. `osGetTime` is our `ultra` layer's and returns `now - epoch`, so it starts near 0 at boot as it does on the console. The games are expected to seed their RNGs from `Count` (to confirm per title in S-N1), so the epoch is how the session seed reaches them. If a title seeds from `osGetTime` instead, the seed does not reach it this way, and the title note must say how it does (an adapter hook is title-specific and needs architect's agreement). The epoch is in the state hash.
4. **The field floor, exact.** One NTSC field is 46,875,000 × 1001 / 60000 = 782,031.25 ticks, which is not an integer. The floor at the start of frame `n` is
   ```
   R_n = epoch + floor(n * 3128125 / 4)
   ```
   computed in unsigned 64-bit integers (3,128,125 / 4 = 782,031.25; `n * 3128125` does not overflow for any reachable `n`). At the start of frame `n`: `now = max(now, R_n)`. Time spent in queries within a frame is never taken back, and time never runs backwards. This is the N64 form of ADR 0008's amendment after P1-13, point 2.
5. **Fixed quantum per query.** Each **game-code** read of the clock (through `osGetCount`, `osGetTime` or an inlined `mfc0 Count` that N64Recomp emits as a helper call) adds a fixed quantum before it returns. Proposed: **469 ticks** (10 µs at 46.875 MHz, rounded up). S-N1 confirms the value against the games' busy-waits. The quantum feeds every golden trail; changing it is an amendment to this ADR.
   - **Only game code queries time.** Our `ultra` layer's internals, the Hudson glue, the renderer, audio output and every null/real backend path never call the public time API, so they cannot change the number of queries.
   - A frame that spends more than 60 virtual seconds in queries faults (ADR 0011) instead of hanging.
   - When every thread is blocked and a timer or event deadline lies before `R_{n+1}`, the scheduler **does** set `now` to that deadline and delivers it. When no deadline lies before `R_{n+1}`, it does not advance `now`; the frame ends and the next one starts at `R_{n+1}`.
6. **Timers and events.** `osSetTimer` timers fire only at libultra call boundaries (including time queries) once `now >= deadline`, in deadline order, ties broken by a fixed source order (VI, then timers in creation order, then SP, DP, SI, PI, AI events). Never asynchronously, never on a host thread.

### I/O and hardware
7. **I/O completes at fixed points.**
   - **PI DMA** copies inside the call and posts its completion message before the call returns.
   - **SI controller reads** return this frame's `InputFrame`, converted to N64 pad values by a **fixed, per-build mapping** (part of the build fingerprint). User rebinding and the stick-spin generator (input-mapping) run on the host **before** the `InputFrame` is recorded, so replays and peers only ever see their output. Pak probes (Controller Pak, Rumble Pak) return a fixed, per-title answer recorded in `docs/titles/<id>.md`.
   - **EEPROM** reads and writes complete synchronously against the host-owned image (ADR 0004). The EEPROM size the game probes is a per-title constant.
   - **SP graphics tasks** post their "done" message at a fixed point (when the task is submitted), whatever the renderer does or whether one exists. The **DP** event (`OS_EVENT_DP`, RDP full sync) for that task is posted at the same point, after the SP event (rule 6 order).
   - **SP audio tasks** run the RSPRecomp'd audio microcode to completion on the game thread when submitted, writing their output into RDRAM as the console would.
   - **AI (audio interface) model.** `osAiSetNextBuffer` queues `(address, length)` in a two-entry FIFO and takes a **copy** of the bytes for host output; host audio only consumes those copies and never feeds anything back. A buffer starts when the previous one ends (or at the call, if the FIFO was empty) and lasts `ceil(length * 46,875,000 / (4 * f))` ticks, where `f` is the sample rate `osAiSetFrequency` returned. `osAiGetLength` (bytes left in the current buffer), `osAiGetStatus` (FIFO full/busy bits) and the AI interrupt (`OS_EVENT_AI`, delivered under rule 6 when a buffer's end time is reached) are pure functions of `now` and the queued lengths. Host audio underruns or latency change nothing the game sees.
   - **VI register reads** (`osViGetCurrentLine`, `osViGetCurrentFramebuffer`, `osViGetNextFramebuffer`, and direct reads of the VI current-line register) are fixed functions of virtual state: the current line is `min(262, floor((now - R_n) * 4 * 263 / 3128125))` within frame `n`; the current framebuffer is the one whose `osViSwapBuffer` took effect at the last retrace; the next framebuffer is the pending one, or the current one if none is pending.
   - **Fixed hardware answers.** `osTvType` is NTSC, `osMemSize` is the per-title RDRAM size (4 MiB unless S-N1 shows a title probes and uses the Expansion Pak), the reset type is cold. Never read from the host.
8. **The renderer never writes game RDRAM** in a deterministic session. RT64 consumes each display list either synchronously inside `stepFrame` when the task is submitted, or from a snapshot of the RDRAM it needs taken at that point, so later game writes and RT64's own timing cannot change what is drawn or what the game sees. It presents through the shell's presenter (`FrameOutput::gpu_texture` or `cpu_rgba8`). Its RDRAM framebuffer write-back is off. Where a title reads framebuffer or depth memory on the CPU (an S-N1 audit item per title), the runtime provides a deterministic CPU-side result for that read, defined by the title note and covered by a test, not RT64's output.

### Numerics
9. **Compiler and flags.** The game module (N64Recomp output plus our patches and the `ultra`/`hudson` layers linked into it) is built with Clang on every platform, `-ffp-contract=off`, no fast-math, SSE2 baseline (ADR 0008 §4). No host libm in game code; `sqrt` is IEEE-exact and allowed.
10. **FCSR rounding.** The game's FCSR (rounding mode, flush, cause/enable bits) is MIPS-visible state of the current thread and is part of `SaveState` and the hash. How it reaches the host is settled by S-N1, and the ADR records which case holds:
    - **(a) The generated code applies the mode per operation in software.** No host state is involved. Nothing more to do.
    - **(b) The generated code sets the host rounding mode** (`fesetround` or MXCSR) when the game writes FCSR. Then the host mode is per-coroutine state: the shared context switch already saves and restores MXCSR per coroutine (rule 1), `loadState` re-applies each coroutine's mode from its saved FCSR, and `stepFrame` restores the host default before returning, so presenter, audio and shell code never run under a game rounding mode.
    - Float-to-int conversions go through N64Recomp's helpers under the FCSR mode. Out-of-range conversions get the UBSan `float-cast-overflow` run (ADR 0008 §5) in the dump lane.

### State hash
11. **`stateHash()` = RDRAM by value + small runtime state.** It covers, with `StateHasher` and by value:
    - **RDRAM**, all of it, except the excluded regions of rule 12;
    - the virtual clock (`now`, `epoch`, the frame number), pending timers and events in queue order;
    - the scheduler: every coroutine's thread ID, priority, state and the queue it waits on, the run queue order, and the Hudson process table as the runtime holds it;
    - every suspended coroutine's **MIPS register context** (GPRs, HI/LO, FPRs, FCSR) by value. These are console values, not host ones. The host stack and host registers are never hashed;
    - which overlay is loaded at which address (the runtime's overlay map);
    - controller and SI state, pak probe answers, and the EEPROM image;
    - the ADR 0011 runtime status.

    There is no hash manifest of typed game structures and no pointer translation, because RDRAM holds only console values. Function pointers in RDRAM are MIPS addresses and are hashed as the bytes they are. Further rules:
    - **No host pointers in RDRAM** (ADR 0008 rule 7). Our `ultra` and `hudson` layers never write a host address, handle or host-varying value into RDRAM; anything they keep about a game object lives in runtime state, keyed by its MIPS address.
    - **The Hudson process table is hashed by value** as the runtime holds it: process IDs, MIPS addresses of their entry points and stacks, priority, state and wait target, in table order. Never host pointers or coroutine handles.
    - **MIPS-visible values in host locals.** Recompiled code keeps the MIPS registers in its context structure, but the C compiler may hold values in host locals across calls. S-N1 checks that no MIPS-visible value lives only in a host local across a call that can switch coroutines; this decides whether option α (rule 17) is possible.
    - **NaN patterns.** FPRs and RDRAM can hold NaNs made by host float operations, whose bit patterns follow the host (x86-64 SSE's default NaN differs from the R4300's and from ARM64's). They are hashed as they are, so the hash is recorded as **x86-64-only** until NaN results are canonicalised to the console's patterns or shown not to occur.
12. **Excluded regions** are allowed only to keep hashing cheap. Each must meet all of these:
    - It is derived from **game-visible state** (for example the framebuffer address the game passes to `osViSwapBuffer`, or the color and depth image addresses in its display lists) or is a **per-build constant**. It is never derived from anything the renderer reports, so a null-renderer run and an RT64 run exclude the same bytes.
    - The game CPU never writes it, and no game-visible read depends on it. A framebuffer the CPU clears or draws into is never excluded.
    - The exclusion list and the rule that derives it are part of the **build fingerprint** and are recorded in `docs/titles/<id>.md`.

    Rule 8 means RDRAM is renderer-independent with or without exclusions. Exclusions exist to keep hashing cheap and to keep a future CPU-side framebuffer path (rule 8) from making the hash depend on it; they are never a way to hide a divergence.
13. **Deep hash.** A per-region debug hash (RDRAM in fixed blocks, plus each runtime-state item) exists for bisecting desyncs on one machine and build, as ADR 0008 §9.
14. **Presentation patches are game state.** Widescreen, frame interpolation and display-list resizing change RDRAM. Phase 3 runs at native 4:3 with none of them. A later presentation patch is part of the build fingerprint, and every peer in a session uses the same set.

### Save states
15. **What a `SaveState` holds:** RDRAM, the EEPROM image, the virtual hardware and runtime state of rule 11, the MIPS register contexts, and the **host coroutine stacks and host register contexts** of suspended coroutines. The first four are portable values. The last is not: it holds native return addresses and stack-guard values.
16. **Same build, same platform, for now.** N64 save states follow ADR 0008 §10/§11 exactly: `SaveState::format_version` embeds the build fingerprint, the game module is loaded at a fixed base, the arena is reserved at a fixed address, and `loadState` rejects anything else with a `Result` failure. In-process round trips are required by N64-M2 (`docs/phases/phase-3.md`).
17. **Subject to the Phase 2 save-state ADR.** The ADR that closes the ADR 0008 §10 exception (Phase 2 entry blocker, not yet written) decides how states are used for netplay desync recovery, join in progress and fresh processes, including stack guards (ADR 0008, "Stack guard values in save states", points 4–6). The N64 runtime meets whatever it decides before Phase 3 exit. Two N64-specific options are recorded for that ADR, because the N64 state is almost entirely portable values:
    - **(α) Checkpoint at waits.** Save and restore only at frames where every coroutine is parked in a known libultra or Hudson wait. On load, rebuild each coroutine by re-entering its wait from the saved MIPS context, so no host stack is transferred. Spike in Phase 3 (S-N2).
    - **(β) Resumable wait-callers.** Recompile the functions that call blocking waits as resumable state machines. Larger; listed for completeness.
    If (α) works, N64 save states can be portable across platforms and processes before the GC/Wii ones are.

## Alternatives
- **Adopt `N64ModernRuntime` as it is** (now license-compatible, ADR 0012). Rejected: host threads per `OSThread` and a host-clock VI thread break CLAUDE.md rule 4. Code that does not schedule or keep time may be adapted (ADR 0012 §3).
- **Host thread per Hudson process with a baton** (`n64hub`). Rejected: correct for one machine at best, and its state lives in host threads that cannot be saved or hashed.
- **A typed hash manifest, as ADR 0008.** Rejected: unnecessary when all game state is console values in RDRAM. RDRAM by value is simpler and has no coverage gaps of its own.
- **Let RT64 write framebuffers back to RDRAM and hash them.** Rejected: the bytes would depend on the renderer, the backend and the GPU.
- **A clock at the CPU rate (93.75 MHz).** Rejected: `Count` runs at half the CPU clock on the console, and the games' timing constants assume that.

## Consequences
- runtime-n64 builds `ultra` and `hudson` to these rules; the conformance suite and two-run replay checks apply as for MP4.
- The shared context switch moves to `runtimes/common/coro/` (P3-02); PLAN §6 gets that row when this ADR is accepted.
- RT64 runs without RDRAM write-back; any title that reads its framebuffer on the CPU needs per-title work.
- The quantum, the epoch range, the excluded-region rule and the FCSR handling feed every N64 golden trail. Changing any of them is an amendment.
- N64 netplay cannot ship before the Phase 2 save-state ADR exists; Phase 3 exit depends on it.

## Open until S-N1 (gate for Accepted)
1. FCSR case (a) or (b) in rule 10.
2. The quantum (rule 5) against each title's busy-waits.
3. Whether any title reads framebuffer or depth memory on the CPU (rule 8), and RDRAM size (rule 7).
4. Where each title seeds its RNG (rule 3).
5. Whether N64Recomp output assumes instructions above our SSE2 baseline.
6. Whether recompiled code holds MIPS-visible values only in host locals across switching calls (rule 11; decides option α).
7. The AI buffer-duration formula and the VI current-line formula (rule 7) against each title's audio and VI polling; whether any title polls them in a way the formulas do not cover.
8. Whether any title seeds its RNG from `osGetTime` rather than `Count` (rule 3).
9. NaN results in FPRs or RDRAM in practice (rule 11), before any non-x86-64 target.

## Proposed amendment from S-N1 (runtime-n64, 2026-12-01): for architect, not yet accepted

This note does not change the status above. It answers "Open until S-N1" for MP1. MP2 and MP3 are still to do. Evidence is in `docs/titles/mp1.md` §10.

1. **FCSR (rule 10):** N64Recomp's mechanism is case (b): `ctc1` calls `fesetround` with the rounding bits only. MP1 never uses it beyond one boot-time write of round-to-nearest (0x01000800), and its output has no rounding-mode-dependent conversions. Proposed text: "(b) by mechanism. The runtime's `set_cop1_cs` records FCSR in the coroutine's MIPS context and faults (ADR 0011) on any rounding mode other than nearest. The host mode stays at its default." "Not modelled" refers only to host FP behaviour: the host does not flush denormals (FS) or trap (enable bits). The stored FCSR value, with all bits, still goes into the coroutine's MIPS context, `SaveState` and the hash, as rule 10 requires.
2. **Quantum (rule 5):** MP1 has no game-code busy-wait on Count or `osGetTime`. Keep **469**. Rule 5 wording: N64Recomp refuses `mfc0 Count`, so the only Count reads are in the replaced `osGetCount`. Drop "or an inlined `mfc0 Count` that N64Recomp emits as a helper call", or keep it as a guard for other titles. Add: replaced libultra functions keep their game-visible waits (MP1's `osContInit` waits until 500 ms after boot).
3. **Framebuffer reads and RDRAM size (rules 7, 8):** RDRAM is **4 MiB**. The only RDRAM size probe is on the 64DD path. One CPU framebuffer read is confirmed (an overlay copies framebuffer 0 into an image); the audit is not complete. MP1's framebuffers are CPU-cleared, so rule 12 keeps them in the hash.
   - **Add to rule 7's fixed answers:** "64DD: absent". MP1 probes for the drive on its normal boot path.
   - **Add:** EEPROM 4 Kbit; Controller Pak and Rumble Pak "not inserted" unless a per-session constant says otherwise.
4. **RNG seeding (rules 3 and 8):**
   - MP1's main RNG has a ROM initial value and is never seeded from Count or `osGetTime`. The epoch reaches five overlays only.
   - Rule 3's assumption ("the games are expected to seed from Count") does not hold for MP1.
   - Proposed: allow an mp1 boot hook that writes a seed-derived value into the main RNG state before first use, recorded in `mp1.md` (needs architect agreement, as rule 3 says).
   - Without it, N64-M1 criterion 4's seed check moves to the first overlay seed.
   - No `osGetTime` seeding was found (open item 8).
5. **Instruction set:** N64Recomp output and RT64 need nothing above SSE2 (RT64 has only compiler-emitted `tzcnt`).
6. **Host locals (rule 11, option α):**
   - HI, LO and the FP condition bit are host locals in generated code, but MP1 never keeps them live across a call. No MIPS-visible value lives only in a host local across a switching call.
   - α still needs resume entries per call site in generated code, because the resume points exist only on the host stack. Rule 17's α description should say so. S-N2 should treat it as a generator change.
7. **AI/VI (rule 7):** no MP1 game code reads the VI current line. The audio manager reads `osAiGetLength` once per audio frame to size the next frame, which the formula covers. Add: `f` is computed exactly as libultra's `osAiSetFrequency` computes it (VI clock and integer DAC rate).
8. **NaN (rule 11):** MP1 enables the invalid-operation trap, so correct runs should produce no invalid-op NaNs. Confirm empirically with a Debug dump-lane build (N64Recomp's `NAN_CHECK` asserts). Keep "x86-64-only" until then.
9. **New:** code that the game decodes at run time (self-modifying code) is not recompiled. MP1 has one such island, reachable only with a 64DD. Proposed rule: such code is stubbed to an ADR 0011 fault, never decoded by our tools.
