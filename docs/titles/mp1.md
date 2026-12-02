# Mario Party (`mp1`)

**Owner:** runtime-n64
**Strategy:** static recompilation (N64Recomp) of the user's ROM, on our deterministic libultra layer and the shared Hudson-engine glue, rendered by RT64. See `docs/phases/phase-3-feasibility.md` for what the three N64 titles share.
**Status:** feasibility draft, 2026-11-30; spike S-N1 results added 2026-12-01 (§10). Not reviewed by architect. No code committed.
**Recommendation:** **first N64 title** (feasibility note §5).

This note was written from public repositories through read-only queries between 2026-11-30 and 2026-12-01 (UTC). Nothing from the decomp and nothing from a ROM is copied here. Identifiers appear only where a decision depends on them.

---

## 1. Sources

| Repository | Role | Head seen | License |
|---|---|---|---|
| [mariopartyrd/marioparty](https://github.com/mariopartyrd/marioparty) | US decomp: symbols, struct layouts, overlay table | `26dca4f3cf2dab1839bc1de3579b7227b65b9ee6` (2026-06-28) | **None** |
| [n64hub/mario-party-recomp](https://github.com/n64hub/mario-party-recomp) | Working recomp of the US ROM (proof of feasibility, behaviour reference) | `75dbd86951ae648fda5000cb7369e54092ae5e10` (2026-11-30), release v0.2.40 | GPL-3.0, read-only for us |
| [n64hub/mario-party-engine](https://github.com/n64hub/mario-party-engine) | Hudson-engine code shared by the three n64hub ports | `33bfd041a9fcaecc64b34c69543d9f63c9c52e9e` (2026-11-30) | GPL-3.0, read-only for us |

The decomp replaced an older one (`gamemasterplc/mpsource`, no longer on GitHub). Its build needs a Linux toolchain (WSL2 or macOS per its README) and the user's US ROM. It has no published completion figure; for recompilation that does not matter (feasibility note §1).

## 2. Dump

- **Supported:** *Mario Party* (USA), 32 MiB cartridge dump. The decomp and the n64hub port both target only this version, and n64hub's README publishes the SHA-1 its build expects. asset-import will check it against the public No-Intro record and record it in `known_dumps.json`; it is not copied here.
- PAL and Japanese versions: out of scope.
- Frame rate: NTSC, `frameRate()` = 60000/1001 (ADR 0003). One `stepFrame` = one VI field.

## 3. Recompilation

- **Code layout:** per n64hub's config, the code is stored raw in the ROM: the main segment after the boot code and **131 overlays** (boards, minigames, menus), placed as the decomp's split config says. Nothing has to be decompressed before recompiling. **Correction from S-N1 (§10.1):** the overlays are *not* relocatable. All 131 are linked at one address, 0x800F65E0, so N64Recomp needs no relocations. It emits a function lookup for `jalr` and for main's call into the loaded overlay, and our `ultra` layer tracks which overlay is loaded (hooked on the game's overlay loader, §8).
- **What we commit:** `runtimes/n64/mp1/recomp.toml` (N64Recomp config: entry point, stubs, renames, hooks), the RSPRecomp config for the audio microcode, a short list of hook names and addresses, and our patches in our own C. Not committed: `RecompiledFuncs/`, the symbols TOML generated from the decomp, anything read from the ROM.
- **Symbols:** our own symbol map, with the decomp as a read-only reference (feasibility note §4, option c, which matches the MP4 precedent in ADR 0009). Generating symbols from a pinned decomp checkout at import time (option b) would make an unlicensed decomp a build input, which needs its own decision first. If (b) is allowed, it needs the decomp's Linux toolchain or a splat-only pass; spike S-N1 checks both.
- **Known config needs from prior art:** a 64DD boot routine linked into the game (`__LeoBootGame2`) that N64Recomp cannot analyse and is unreachable without a 64DD, so it is stubbed; one game function shares a Windows API name and must be renamed.
- **Microcode:** graphics through RT64's F3D-family HLE. Audio through the RSPRecomp'd `aspMain`, run synchronously on the game thread.

## 4. Title-specific blockers and risks

| Item | Notes |
|---|---|
| Hudson process scheduler | `HuPrcInit`, `HuPrcCall`, `HuPrcSleep`, `HuPrcChildWatch`, `HuPrcEnd` switch with the game's own `setjmp`/`longjmp`. We replace those five with coroutine switches (shared `hudson` layer). A new process's saved registers come from its jmp_buf as the heap left it, and the game reads some before setting them (n64hub found a hang in the warp-pipe room when they were zeroed), so a new coroutine must start with the jmp_buf's register values. |
| Stick-spin minigames | MP1 has minigames that ask for fast analog-stick rotation (for example Pedal Power, which n64hub measured at about 70 turns in 30 seconds). These are the Phase 3 keyboard item. Plan: an **input profile** from input-mapping, not a game patch: a held key or button emits a stick angle that advances at a fixed, capped rate, so the `InputFrame` carries ordinary stick values and replays stay deterministic. The rate cap should match a strong human on a pad, so it is not an advantage online. Full list of affected minigames: to be built from the catalog in N64-M3. |
| Save media | Believed to be 4 Kbit EEPROM; confirm in S-N1 from the game's EEPROM probe. Host-owned image, synchronous completion (ADR 0004). |
| Framebuffer reads | Unknown. S-N1 audits whether any CPU code reads framebuffer or Z memory. |
| Controller setup lock | n64hub had to patch the controller setup because a read between two init steps waited for good. With synchronous SI and a single thread this should not arise for us, but S-N1 checks it. |
| Rumble Pak / Controller Pak | To confirm. Rumble is output only; it never feeds game state beyond the pak-probe result, which must be a fixed answer. |

## 5. Determinism and save states

Per the feasibility note §3: RDRAM-based state hash (excluding renderer-only regions), virtual time with a seed-derived epoch, one host thread, fixed-base module and arena, save states same build and same platform first.

MP1-specific points to confirm in S-N1:
- Where the game seeds its RNG (expected: from the CPU count register, so the seed reaches it through the virtual clock epoch).
- Whether the game reads `osGetTime`/`Count` in busy-waits (sizes the per-query quantum).

## 6. Adapter plan (`adapters/mp1/`)

- **readParty:** the decomp names the per-player board structures (character, coins, stars, CPU flag and difficulty, controller port) and the system globals (current and total turns, board). `readParty` reads them by value from RDRAM at addresses from the generated symbol map. Our committed docs list the field offsets we use (§8), written by us.
- **Ruleset hooks:**
  - starting coins: hook the board-start initialisation and write each player's coins;
  - star cost: hook the star purchase check and amount;
  - turn count: override the stored total-turns value after party setup;
  - minigame pool: hook the minigame selection after a turn, constrained to the pool;
  - timers: per-minigame constants, patched per overlay (the hardest; a later item).
- **launchMinigame (Phase 5):** the engine switches scenes with an overlay call/goto/return stack (`omOvlCallEx`, `omOvlGotoEx`, `omOvlReturnEx` in the decomp's names). MP1 has a free-play path (the Mini-Game House) that starts a minigame with chosen players and returns to a menu. Plan: write the player setup into the board structures, push a return overlay that ends the session, and call the minigame's overlay with the event the free-play path uses. Results come back in the players' coin changes when the overlay returns. Needs the overlay ID for each minigame from the decomp's tables.

## 7. Catalog (draft)

Characters: `mp1.character.mario`, `mp1.character.luigi`, `mp1.character.peach`, `mp1.character.yoshi`, `mp1.character.wario`, `mp1.character.donkey_kong`.

Boards:

| ID | Board |
|---|---|
| `mp1.board.dks_jungle_adventure` | DK's Jungle Adventure |
| `mp1.board.peachs_birthday_cake` | Peach's Birthday Cake |
| `mp1.board.yoshis_tropical_island` | Yoshi's Tropical Island |
| `mp1.board.warios_battle_canyon` | Wario's Battle Canyon |
| `mp1.board.luigis_engine_room` | Luigi's Engine Room |
| `mp1.board.marios_rainbow_castle` | Mario's Rainbow Castle |
| `mp1.board.bowsers_magma_mountain` | Bowser's Magma Mountain (unlockable) |
| `mp1.board.eternal_star` | Eternal Star (unlockable) |

Minigames: about 50 to 56 depending on how single-player and mode-only games are counted. The full table with overlay IDs and party eligibility is an N64-M3 item.

## 8. Hooks and addresses found

Each hook gets a row: our name, address, what we do there, and how and where it was found. Names are ours: `f_<vram>` for main, `o<NNN>_<vram>` for overlay NNN, plus a descriptive label. Rows found in S-N1 were identified **by behaviour (shape)** from our own analysis of the user's USA ROM (`CLBE`), with N64Recomp `598ce20`. No decomp was read. They are candidates until N64-M1 runs them.

| Address | Our label | Role / what we do | Found by |
|---|---|---|---|
| 0x80000400 | entry | Entry point: clears BSS 0x800CCE50–0x800F65E0, sets the boot stack, jumps to 0x80000460 | ROM header + entry code |
| 0x800B1760 | main text end | End of CPU code in main; RSP boot code follows | First undecodable word |
| 0x800C1C74 | overlay table | 132 entries of 9 words (ROM start/end, VRAM, text start/end, data start/end, BSS start/end); 131 non-empty | Data scan for 0x800F65E0 |
| 0x800175C0 | overlay loader | `(id)`: DMA one overlay to 0x800F65E0, clear its BSS. **Hook:** update the runtime's overlay map | Only reader of the table |
| 0x8005E3FC | overlay manager | Calls the loaded overlay's entry at 0x800F65E0 through the lookup | N64Recomp "ambiguous jal" |
| 0x8001A0F0 | boot scene select | Picks overlay 103 or 104 for the first scene | Overlay-id argument scan |
| 0x8001758C | main RNG | ANSI-C LCG, state word 0x800C2FF4 (initialised data), returns one byte. Candidate seed hook (§10.6) | LCG constant scan |
| 0x8007C080 / 0x8007C0E4 | setjmp / longjmp shape | Hudson process switch primitives. **Replace** (ADR 0013 rule 1) | Saves/loads s0–s8, sp, ra via a0 |
| 0x80063358, 0x800634AC, 0x80063550, 0x80063610 | process scheduler | The four callers of the two functions above; the fifth entry point (creation) is not located yet. **Locating it is a precondition for N64-M1.** **Replace** with coroutine switches | Call graph |
| 0x80093780 | osGetCount shape | The only `mfc0 Count` in the ROM. **Replace** (virtual clock + quantum) | cop0 scan |
| 0x80088810 | osGetTime shape | Count minus base plus accumulated time. **Replace** | Shape + call graph |
| 0x80088F84, 0x800890C0 | timer interrupt / set shapes | **Replace** (rule 6) | Shape |
| 0x8008B700 | osContInit shape | Waits on a timer until 500 ms after boot. **Replace, keeping the wait** | The 500 ms threshold constant (0x0165A0BB) |
| 0x80093240 | OS init shape | Writes FCSR once (0x01000800), probes PIF | cop1/cop0 scan |
| 0x80093860 | FCSR setter shape | The only `ctc1` outside the exception handler | cop1 scan |
| 0x80092840, 0x80092EAC, 0x8009300C | exception handler | **Replace** (not recompilable: `eret`, cop0) | cop0 scan |
| 0x8008FAD0 | EEPROM probe shape | Returns none/4K/16K. **Answer: 4K** | 0x8000/0xC000 compare |
| 0x80019270 | save load | Probes EEPROM, then reads 512 bytes from block 0 | Caller of the probe |
| 0x800931A0 | RDRAM size probe | Tests 1 MiB steps above 4 MiB; reached only from overlay 103's 64DD path | KSEG1 0xA0400000 test |
| 0x800827C0 | 64DD presence probe | Programs PI domain registers, reads the 64DD IPL area. **Replace: "no drive"** | PI register writes |
| 0x80081EF0 | 64DD register access | Ignored (also triggers an N64Recomp bug, §10.2) | KSEG1 0xA5000xxx |
| 0x80082890 | in-place decoder | Decodes 0x800829CC–0x80082D60 at run time, then jumps there. Reached only after the 64DD probe says yes. **Stub (abort)** | Undecodable island |
| 0x80013234 | audio frame | `osAiSetNextBuffer`, then `osAiGetLength` to size the next audio frame | AI register callers |
| 0x8008B1C0 / 0x8008B1D0 / 0x8008F830 / 0x800950A0 | AI get length / set next buffer / set frequency / get status shapes | **Replace** (rule 7 AI model) | AI register access |
| 0x8003B5EC | framebuffer clear | memset of each 320×240×2 framebuffer | 0x25800 constant |
| o002_0x800F99E0 | screen capture | CPU copy of framebuffer 0 into a heap image (§10.7). Needs a rule 8 decision | Framebuffer address scan |


## 9. Open questions

1. ~~Can symbols be generated without compiling the decomp?~~ Yes, without the decomp and without splat (§10.1).
2. ~~Does any MP1 code read the framebuffer on the CPU?~~ Yes, once statically confirmed (overlay 2); the audit is not complete (§10.7).
3. ~~Save type and pak support~~ EEPROM 4 Kbit; Rumble Pak and Controller Pak code present (§10.6).
4. Exact list of stick-spin minigames and the rate cap (with input-mapping).
5. Will mariopartyrd add a license to `marioparty`?

## 10. Spike S-N1 results (2026-12-01)

Run by runtime-n64 on the user's MP1 USA dump (read-only), on Windows, with no Linux toolchain. Tools: N64Recomp `598ce2080004a5672d604dceadbda436045307b7` (MIT, Release, clang-cl) and RT64 `d9817c68ffd7328cd0af383af124971489366e18` (MIT, Release, clang-cl), both under the gitignored `external/`. Compiler: clang-cl 22.1.3 (Visual Studio 18). **Not used:** the `mariopartyrd` decomps, `mariopartylib` and the n64hub ports (U-1 = no). Everything generated (symbol file, N64Recomp output, objects, the spike module, disassembly) stayed under `external/` and was deleted at the end. Questions are numbered as in `docs/phases/phase-3.md` §6.1.

### 10.1 Symbols under option (c): yes, no Linux toolchain, no splat

- **Method.** A short Python pass of our own (our MIPS decoder; no IDO, no splat, no rabbitizer) works from facts in the ROM:
  - the header entry point and the entry code give the main segment (ROM 0x1000 → 0x80000400, code and data to 0x800CCE50) and BSS;
  - the game's own overlay table (§8) gives each overlay's ROM range and its exact text range. All 131 overlays are linked at 0x800F65E0. They are **statically linked, not relocatable**, so no relocations are needed;
  - function boundaries come from a linear sweep: jal targets (also from overlays into main), `lui`/`addiu` pointers, code pointers in data words, branch extents, and jump tables bounded by their `sltiu`. Main's code ends at the first undecodable word, 0x800B1760.
- **Result.** 132 sections, 7,418 functions (2,420 main, 4,998 overlay). N64Recomp's symbols-file mode (`symbols_file_path` + `rom_file_path`) took them as they were. The run took 5 s for derivation and 1.3 s for recompilation, and produced C functions in 119 files (74 MB). The count is 7,418 minus the ignored functions plus 2 functions N64Recomp splits off by itself (`static_*`, in library code). The 7,405 counted in the spike came from the run with 15 ignored functions (7,418 − 15 + 2). Ignoring the 64DD register function (§10.2) brings the final run to 16 ignored, so it emits 7,404 (7,418 − 16 + 2). N64Recomp had **0** jump-table failures.
- **Validation.** 3,762 data words point into code. All but 13 land on a derived function start or a jump-table case; 9 of the 13 are the exception handler's own table (replaced anyway), and 4 look like coincidental data.
- **One undecodable island:** 0x800829CC–0x80082D60 (916 bytes) in main. A main function decodes it in place at run time and jumps into it. Its only caller is overlay 103, on a path taken only after the 64DD probe answers "present" and a disk-style read passes a magic check, and that path loads code to 0x80400000. This matches the "64DD boot routine" that the pre-spike feasibility notes (§3) recorded from prior art. No prior-art material was consulted during the spike. **We did not decode it** (CLAUDE.md rule 2 caution, and it is unreachable once the probe answers "no drive"). The island is one ignored function and its decoder is stubbed to abort.
- **What would be committed (proposal for P3-21):** the derivation script (our code), its constants (entry, main text end, overlay table address and count, the island range), the ignore/replace list, and hook names and addresses (§8). The symbol file is generated at import time on the user's machine and never committed.
- **Answers.** U-1: option (c) is practical, so (b) is not needed. U-2: **WSL2/Docker is not needed** for MP1. R3-4 does not occur for MP1.
- **Naming question for architect:** we use `f_<vram>` names. Should replaced libultra functions take the SDK's public API names (`osGetCount` and so on)? These are interface names from Nintendo's SDK documentation, not decomp names.

### 10.2 Clang compiles the output into one module

- clang-cl with `/O2 -ffp-contract=off -fno-fast-math -msse2 -mno-sse3 -mno-avx` compiles all 119 files with 0 errors and links one module (12.3 MB). It took about 55 s with 12 parallel jobs.
- **16 functions are not recompilable and are ignored.** All of them are system or library code, and the runtime replaces them:
  - the island;
  - the 64DD register function;
  - 4 cache-operation functions;
  - 3 cop0 setters (Cause, Compare, Count);
  - the exception handler (2 functions) and a Cause getter;
  - `osGetCount`;
  - 3 TLB functions.
- **What the build needs from us:**
  - (1) a forced-include header declaring the ignored functions, because N64Recomp does not declare them in `funcs.h`, and Clang rejects implicit declarations;
  - (2) the runtime symbols the output calls: `get_function`, `cop0_status_read`/`write` (10 sites), `switch_error` (240), `do_break` (335, GCC divide checks), `recomp_syscall_handler` (0 sites), `pause_self`, `section_addresses`;
  - (3) our own definition of the section-table types (`librecomp/sections.h` belongs to the GPL N64ModernRuntime);
  - (4) a linker setting or reference that keeps the per-overlay tables.
- **No renames are needed.** The Windows-API name clash recorded in the pre-spike feasibility notes (§3, from prior art) came from decomp names. No prior-art material was consulted during the spike.
- **N64Recomp bug:** `lw $zero, …` (a load kept for its hardware side effect, in the 64DD code) is emitted as `0 = MEM_W(…)`, which does not compile. We work around it by ignoring the function. It is worth reporting upstream.
- **N64Recomp refuses `mfc0 Count`** (all cop0 reads other than Status). So, contrary to ADR 0013 rule 5's wording, no inlined Count read can reach generated code. MP1 has exactly one, inside the replaced `osGetCount`.

### 10.3 FCSR: case (b) by mechanism, never exercised by MP1

- Generated `ctc1 $31` calls `set_cop1_cs`, which calls `fesetround` with the rounding bits only. The flush, enable and cause bits are dropped. `cfc1` reads the host rounding mode back.
- MP1 has one `ctc1` outside the exception handler, in the FCSR setter (§8). OS init calls it once at boot with 0x01000800: round to nearest, flush denormals (FS=1), trap on invalid (EV=1).
- The output contains **0** rounding-mode-dependent conversions (`cvt.w`, `round`, `ceil`, `floor`). Conversions are only `trunc` (2,175 sites, which are C casts), plus IEEE arithmetic, `sqrt` (170) and `abs` (222). The host mode therefore never leaves round-to-nearest. **Effectively case (a)** for MP1.
- **Proposed:** our `recomp.h` (N64Recomp's `recomp_include`) replaces `set_cop1_cs` with one that stores FCSR in the current coroutine's MIPS context and raises an ADR 0011 fault if the rounding mode is not nearest. No MXCSR juggling.
- **Two side notes:**
  - FS=1 is not modelled in host FP behaviour: the host keeps denormals and does not trap. That is a fidelity difference, not a determinism one. The stored FCSR value (all bits) still goes into the coroutine's MIPS context, `SaveState` and the hash (ADR 0013 rule 10).
  - `trunc` out of range is undefined behaviour in C, so ADR 0013 rule 10's UBSan run is needed.

### 10.4 Instruction set: SSE2 is enough

- **Game module.** The disassembly of the spike module shows no instruction above SSE2 in generated code. The only matches (`roundss`/`roundsd`, `vpxor`) are in statically linked CRT routines that dispatch on CPUID.
- **CRT calls from generated code:** `sqrt`, `sqrtf` and `fabs`, all IEEE-exact.
- **RT64.** Its 134 objects (default Release flags) contain only `tzcnt` above the baseline. Compilers emit it at the x86-64 baseline, and it runs as `bsf` on older CPUs. hlsl++ gates SSE4.1 and AVX on compiler macros, which are off.
- **RT64's runtime dependencies:** the prebuilt DXC DLLs from its submodule (`dxcompiler.dll`, `dxil.dll`). P3-03 should pin and license-check them.
- R3-9 does not occur.

### 10.5 Busy-waits and the quantum: no game busy-waits; 469 is fine

- **Where `osGetCount` is called.** There is one Count reader, with 11 call sites:
  - libultra-shaped time and timer code: `osGetTime`, timer interrupt, timer set, and a manager loop that calls it twice;
  - the Controller Pak ID code;
  - five overlay RNG seeds (§10.6).
- **Where `osGetTime` is called:**
  - the `osContInit` shape, which **blocks on a timer** until 500 ms after boot (about 30 fields), so it is not a busy-wait;
  - a performance-meter style set of main functions (0x80061094–0x80061304) that store timestamps in RDRAM;
  - overlay 112, which measures one call's duration and stores it (no reader found).
- **Loops.** No game-code loop polls Count or `osGetTime`. The only polling loops are on PI/SI status registers inside replaced hardware functions.
- **Consequences:**
  - (1) 469 ticks needs no change.
  - (2) Timestamps written to RDRAM depend on the quantum and the query count, so they are part of golden trails, as the ADR already says.
  - (3) Our `osContInit` must keep the 500 ms wait, or the title-screen frame moves.

### 10.6 RNG seeding, EEPROM, RDRAM, pak and drive probes

- **RNG.** The main RNG (§8) is never seeded from Count or `osGetTime`. Its state word sits in initialised data with a ROM value, and only the RNG function touches it (716 call sites in all). Overlays 002, 006 and 049 have their own copies, reseeded from the main RNG.
  - Overlays 008, 018, 023, 038 and 099 have an initialiser that, when passed 0, mixes `osGetCount` into the seed. **The session seed (epoch) reaches only those five overlays and the pak ID code.**
  - **`osGetTime` seeding: none** (ADR 0013 open item 8: no).
  - **Consequence for N64-M1 criterion 4:** nothing we found consumes the epoch before the title screen, so a different seed will probably not change RDRAM there. Two options:
    - (a) move the check to the first frame one of those five overlays seeds (plan §6.2 allows this);
    - (b) **recommended:** an mp1 boot hook writes a seed-derived value into the main RNG state before its first use, so the session seed matters everywhere. This is title-specific and needs architect's agreement (ADR 0013 rule 3).
- **EEPROM: 4 Kbit.** The probe is called once, by save load, which then reads 512 bytes (64 blocks × 8) from block 0. Fixed probe answer: 4K.
- **RDRAM: 4 MiB.** No code reads `osMemSize`. The RDRAM size probe and the only references to 0x8040xxxx are in overlay 103's 64DD path. Game code does read the TV type, reset type and ROM base words (fixed answers).
- **New fixed answer: 64DD absent.** Overlay 103 is on the normal boot path (§8, boot scene select) and calls the 64DD presence probe, which touches PI registers directly. Our replacement returns "no drive". This should be added to ADR 0013 rule 7's list.
- **Paks.** MP1 contains Rumble Pak (motor) code and Controller Pak (pfs) code, reached from game code at 0x80061714–0x80061E10. Proposed fixed answer: **no pak inserted**. Rumble support later changes a probe answer, so it must be a per-session constant in the build fingerprint or ruleset.
- **Controller setup lock** (§4): not checked statically. It will show up in N64-M1.

### 10.7 First audit of framebuffer and depth reads

- **Layout:**
  - three 320×240 RGBA16 framebuffers at 0x80360000, 0x80385800 and 0x803AB000, from a table at 0x800C4250;
  - a fourth 320×240×16-bit region at 0x803D0800;
  - other buffers from 0x803F6000 to the 4 MiB end.
- **Findings:**
  - (1) **The CPU clears each framebuffer** with memset, so these are CPU-written. Under ADR 0013 rule 12 they are not excludable while the CPU writes them. They stay deterministic because RT64 never writes back.
  - (2) **One confirmed CPU read.** Overlay 002 copies all of framebuffer 0 (76,800 halfwords) into a heap image of the same size and draws it as a 320×240 sprite, a screen-capture effect. Without write-back the copy holds whatever the CPU left there. It stays deterministic but looks wrong. Rule 8 needs a per-title decision by N64-M3. Options: a presentation-only substitution (the renderer swaps in its own frame for that image; RDRAM is unchanged), or a CPU-side software render.
  - (3) A main display-list builder textures from 0x803D0800 in 320×240 tiles. That is a GPU-side read, which RT64 handles; no CPU read is involved.
- **Limit:** this audit follows absolute addresses only. The framebuffer table is passed by pointer to two graphics-setup functions whose reads were not traced. Proposed: a dump-lane debug mode that traps CPU loads from the framebuffer and Z ranges during N64-M2/M3 runs.

### 10.8 Other ADR 0013 open items

- **MIPS-visible values in host locals (open item 6).** GPRs and FPRs live in the context struct, which is passed to every call, so they are in memory at every call. HI, LO and the FP condition bit are **function-local host variables** (`hi`, `lo`, `result`, `c1cs`), not `ctx->hi`/`lo`. A MIPS-level scan of all 7,418 functions finds no `mfhi`/`mflo` and no `bc1t`/`bc1f` after a call before a new multiply, divide or compare. So **no MIPS-visible value lives only in a host local across a call** (linear scan; branches could hide a case, but the ABI makes one unlikely).
  - **But option α still cannot rebuild a chain from values alone.** Where each suspended C frame resumes lives only on the host stack. α needs per-call-site resume entries in generated code, which is a generator change close to β. The MIPS return addresses are recoverable from the GCC frames in RDRAM. This is input for S-N2.
- **AI/VI formulas (open item 7):**
  - No game code reads the VI current line, directly or through a getter; only the replaced VI manager and init do.
  - The audio frame function calls `osAiGetLength` once per audio frame, just after `osAiSetNextBuffer`, and sizes the next frame from it (minimum, minus remaining samples, plus a margin, rounded to 16). It is driven by retrace messages, with no polling loop. The rule 7 formula covers this.
  - Refinement: the frequency `f` must be the value `osAiSetFrequency` computes from the VI clock and the integer DAC rate, exactly as libultra does. The AI length the game sees changes synthesis sizes and so RDRAM, so the formula is part of golden trails.
- **NaN (open item 9).** EV=1 means the console traps on invalid operations, so a correct run produces no NaN from them. N64Recomp emits `NAN_CHECK` (an assert) on 59,603 FP operand uses. A Debug dump-lane build turns any NaN operand into an abort, which gives the empirical answer during N64-M1/M2. Keep the hash x86-64-only until then.

### 10.9 Is N64-M1 reachable, and what is next

**Yes.** The symbols, recompilation and Clang build all work on Windows with no Linux toolchain. Everything hardware-specific sits in 29 hardware-touching functions plus the 16 ignored ones, all in main's library region (0x80081A80–0x800B1760). Overlays touch no hardware registers.

Next, in order:
1. Architect rules on the ADR 0013 notes (FCSR, Count, 64DD answer, seed hook, α).
2. P3-03 pins: N64Recomp and RT64 at the commits above, plus RT64's submodules and DXC DLLs.
3. P3-21 toolchain ADR: symbol derivation in Python at import time, nothing ROM-derived committed.
4. Build the full libultra replacement list by shape. That means about 60 to 80 entry points (threads, message queues, VI, PI/EPI, SI/controller, EEPROM, AI, SP/DP tasks, timers, interrupt masks, cache ops), and is the main new effort.
5. Locate the fifth Hudson scheduler entry point (process creation). **This is a precondition for N64-M1**, not just a follow-up: the coroutine scheduler cannot start processes without it.
6. P3-14 recipe.

Blocked: nothing.
