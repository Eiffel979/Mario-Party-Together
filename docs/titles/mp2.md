# Mario Party 2 (`mp2`)

**Owner:** runtime-n64
**Strategy:** static recompilation (N64Recomp) of the user's ROM, on the shared N64 `ultra` and `hudson` layers, rendered by RT64. Shared design: `docs/phases/phase-3-feasibility.md`.
**Status:** feasibility draft, 2026-11-30; names and per-title list aligned with ADR 0013 on 2026-12-02. No code.
**Recommendation:** second N64 title, after MP1 (feasibility note §5).

Written from public repositories through read-only queries between 2026-11-30 and 2026-12-01 (UTC). Nothing from the decomp and nothing from a ROM is copied here.

---

## 1. Sources

| Repository | Role | Head seen | License |
|---|---|---|---|
| [mariopartyrd/marioparty2](https://github.com/mariopartyrd/marioparty2) | US decomp: symbols, structs, overlays | `020a95ae0021a5d6d4e39cf98628cb86faba129a` (2026-04-26) | **None** |
| [n64hub/mario-party-2-recomp](https://github.com/n64hub/mario-party-2-recomp) | Working recomp of the US ROM (menus, six boards, minigames) | `d13889ee676a36a7f81fbe9ee1e236512e7971b7` (2026-11-30), release v0.2.29 | GPL-3.0, read-only for us |
| [n64hub/mario-party-engine](https://github.com/n64hub/mario-party-engine) | Shared Hudson-engine code | `33bfd041a9fcaecc64b34c69543d9f63c9c52e9e` | GPL-3.0, read-only for us |

The MP2 decomp is the least active of the three (last commit April 2026, 422 `.c` files of which 118 are overlay files). Enough for symbols, since the n64hub port works from it.

## 2. Dump

- **Supported:** *Mario Party 2* (USA), 32 MiB cartridge dump, the single retail revision. Verified by asset-import against the public No-Intro record.
- PAL and Japanese versions: out of scope.
- `frameRate()` = 60000/1001.

## 3. Recompilation

Same pipeline as MP1 (`mp1.md` §3): our own symbol map derived at import time from facts in the user's ROM (ADR 0013 rule 20; option b is ruled out by U-1), our committed N64Recomp and RSPRecomp configs, hooks in our own C. Overlay count, compression of code segments and required stubs: confirm in the MP2 spike (MP1's code is uncompressed; MP2 is expected to be the same engine generation).

Prior-art notes suggest MP2's Hudson scheduler entry points (process creation, run loop, sleep, wait for child processes, process end) have the same shape as MP1's, so the `hudson` layer should apply with a per-title header of addresses only. To confirm per title by our own analysis; until then they carry role labels (ADR 0013 rule 18).

## 4. Title-specific blockers and risks

| Item | Notes |
|---|---|
| Decomp activity | Slowest of the three. Gaps in naming would only cost us adapter work (finding party structures), not recompilation. |
| Items | MP2 adds items and the item shop to board state. More fields in `readParty` and the hash audit, no new runtime risk. |
| Stick-spin minigames | Fewer than MP1, if any; to list in the catalog work. Same input-profile approach. |
| Save media | Believed to be 4 Kbit EEPROM; confirm. |
| Rumble Pak | Supported by the game (to confirm). Output only; pak probe must be a fixed answer. |
| Framebuffer reads | Unknown; audit. |

## 5. Determinism and save states

ADR 0013's determinism and state rules apply (`mp1.md` §5 for MP1's answers). Before N64-M4, this note records the per-title facts ADR 0013 lists under "Still per title": the scheduler entry points, the RNG seeding path (and whether a seed boot hook is needed, rule 3), FCSR use (including `cfc1` reads other than at boot), busy-waits against the quantum, RDRAM size and probes, pak and EEPROM answers, the host-locals scan, AI/VI use, framebuffer and depth reads, and run-time-decoded code. A misfit is an ADR 0013 amendment.

## 6. Adapter plan (`adapters/mp2/`)

Same shape as MP1 (`mp1.md` §6): read the player and system structures from RDRAM by value; hooks for starting coins, star cost, turn count, minigame pool and timers; `launchMinigame` through the overlay call stack and the game's Mini-Game Park free-play path. MP2 adds item state to the player snapshot (the Party Director's `PartySnapshot` may need an item field: an architect question when we get there, not now).

## 7. Catalog (draft)

Characters: `mp2.character.mario`, `mp2.character.luigi`, `mp2.character.peach`, `mp2.character.yoshi`, `mp2.character.wario`, `mp2.character.donkey_kong`.

| ID | Board |
|---|---|
| `mp2.board.western_land` | Western Land |
| `mp2.board.pirate_land` | Pirate Land |
| `mp2.board.horror_land` | Horror Land |
| `mp2.board.space_land` | Space Land |
| `mp2.board.mystery_land` | Mystery Land |
| `mp2.board.bowser_land` | Bowser Land (unlockable) |

Minigames: about 65 (stable IDs such as `mp2.minigame.bumper_balls`). The full table is an adapter work item.

## 8. Hooks and addresses found

None yet.

## 9. Open questions

1. Overlay and compression layout, and stubs needed.
2. Framebuffer reads on the CPU.
3. Save type and pak support.
4. Will mariopartyrd add a license to `marioparty2`?
