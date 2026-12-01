# Mario Party (`mp1`)

**Owner:** runtime-n64
**Strategy:** static recompilation (N64Recomp) of the user's ROM, on our deterministic libultra layer and the shared Hudson-engine glue, rendered by RT64. See `docs/phases/phase-3-feasibility.md` for what the three N64 titles share.
**Status:** feasibility draft, 2026-11-30. Not reviewed by architect. No code.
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

- **Code layout:** per n64hub's config, the code is stored raw in the ROM: the main segment after the boot code and **131 overlays** (boards, minigames, menus), placed as the decomp's split config says. Nothing has to be decompressed before recompiling. Overlays are relocatable sections; N64Recomp emits relocation macros and a function lookup for `jalr`, and our `ultra` layer tracks which overlay is loaded at which address (hooked on the game's overlay DMA).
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

None yet. Each hook gets a row here: name (decomp's), address, what we do there, and the build and decomp pin it was found at.

## 9. Open questions

1. Can symbols be generated without compiling the decomp (splat only)? Decides whether users need a Linux toolchain.
2. Does any MP1 code read the framebuffer on the CPU?
3. Save type and pak support, confirmed from the game's probes.
4. Exact list of stick-spin minigames and the rate cap (with input-mapping).
5. Will mariopartyrd add a license to `marioparty`?
