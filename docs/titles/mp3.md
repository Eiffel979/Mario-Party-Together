# Mario Party 3 (`mp3`)

**Owner:** runtime-n64
**Strategy:** static recompilation (N64Recomp) of the user's ROM, on the shared N64 `ultra` and `hudson` layers, rendered by RT64. Shared design: `docs/phases/phase-3-feasibility.md`.
**Status:** feasibility draft, 2026-11-30; names and per-title list aligned with ADR 0013 on 2026-12-02. No code.
**Recommendation:** third N64 title, and the fallback first title if MP1's symbol pass is weak (feasibility note §5).

Written from public repositories through read-only queries between 2026-11-30 and 2026-12-01 (UTC). Nothing from the decomp and nothing from a ROM is copied here.

---

## 1. Sources

| Repository | Role | Head seen | License |
|---|---|---|---|
| [mariopartyrd/marioparty3](https://github.com/mariopartyrd/marioparty3) | Reference only (not used: U-1, ADR 0013 rule 18); license request SR-9 | `00e1059e2e14403dc5815887250e6deace7fd975` (2026-10-23) | **None** at the root (only its `tools/` has MIT/Apache files) |
| [n64hub/mario-party-3-recomp](https://github.com/n64hub/mario-party-3-recomp) | Working recomp of the US ROM (menus, six boards, minigames) | `b996e057c6a91d3a000882ff1eeae483436cefe7` (2026-12-01), release v0.2.41 | GPL-3.0, read-only for us |
| [Rainchus/MarioParty3-Recomp](https://github.com/Rainchus/MarioParty3-Recomp) | A second MP3 recomp by a decomp contributor (README still its template's). n64hub's docs say another MP3 recomp runs processes as minicoro coroutines, our approach; **whether that is this repo is unverified** (a code search of it for "minicoro" found nothing). | default `main` `538f3fc` (2025-03-17); `dev` `c879790` (2025-10-05); `process` `a8cb928` (2026-02-06) | GPL-3.0, read-only for us |
| [n64hub/mario-party-engine](https://github.com/n64hub/mario-party-engine) | Shared Hudson-engine code | `33bfd041a9fcaecc64b34c69543d9f63c9c52e9e` | GPL-3.0, read-only for us |

Decomp size on 2026-11-30: 582 `.c` files, 240 of them overlay files. Its build is documented for Ubuntu 22.04 under WSL2 or native Debian/Arch, with the user's US ROM.

## 2. Dump

- **Supported:** *Mario Party 3* (USA), 32 MiB cartridge dump, the single retail revision. Verified by asset-import against the public No-Intro record.
- PAL and Japanese versions: out of scope.
- `frameRate()` = 60000/1001.

## 3. Recompilation

Same pipeline as MP1 (`mp1.md` §3). MP3's Hudson scheduler entry points may differ from MP1's; they are to be found by our own analysis in the MP3 spike and go into the `hudson` layer's per-title header, with role labels until then (ADR 0013 rule 18). Overlay layout, compression and stubs: confirm in the MP3 spike.

## 4. Title-specific blockers and risks

| Item | Notes |
|---|---|
| Content size | Battle Royale and Duel modes, items, 8 characters, about 70 minigames. More adapter and catalog work than MP1/MP2, no different runtime risk. |
| Duel mode | A two-player board mode with its own boards and partners. The Party Director's snapshot is four-player-board shaped; Duel mode support is a rules/architect question, not needed for an "MP3 Only" Battle Royale preset. |
| Overscan-dependent drawing | n64hub had to blacken edge rows in some scenes (for example Picking Panic, Awful Tower) where the game relied on TV overscan. Presentation only; matters if we crop differently from the console. |
| Framebuffer reads | Unknown; audit. Screen transitions and the star-grid wipe are drawn as geometry per n64hub, which suggests no CPU read there. |
| Save media | Believed to be 16 Kbit EEPROM; confirm. |
| Rumble Pak | Supported (to confirm). Output only. Probe answer per ADR 0013 rule 7: **not inserted** by default, and only ever a per-session constant every peer shares. |
| Stick-spin minigames | Few or none expected; check in the catalog work. |

## 5. Determinism and save states

ADR 0013's determinism and state rules apply (`mp1.md` §5 for MP1's answers). Before N64-M5, this note records the per-title facts ADR 0013 lists under "Still per title": the scheduler entry points, the RNG seeding path (and whether a seed boot hook is needed, rule 3), FCSR use (including `cfc1` reads other than at boot), busy-waits against the quantum, RDRAM size and probes, pak and EEPROM answers, the host-locals scan, AI/VI use, framebuffer and depth reads, and run-time-decoded code. A misfit is an ADR 0013 amendment.

## 6. Adapter plan (`adapters/mp3/`)

Same shape as MP1 (`mp1.md` §6). MP3 adds items and Game Guy/Bowser events to board state, so `readParty` covers item slots. Its free-play path for `launchMinigame` is the game's minigame mode outside parties. The content ID convention's own example is MP3: `mp3.minigame.hand_line_and_sinker`.

## 7. Catalog (draft)

Characters: `mp3.character.mario`, `mp3.character.luigi`, `mp3.character.peach`, `mp3.character.yoshi`, `mp3.character.wario`, `mp3.character.donkey_kong`, `mp3.character.daisy`, `mp3.character.waluigi`.

Battle Royale boards:

| ID | Board |
|---|---|
| `mp3.board.chilly_waters` | Chilly Waters |
| `mp3.board.deep_bloober_sea` | Deep Bloober Sea |
| `mp3.board.spiny_desert` | Spiny Desert |
| `mp3.board.woody_woods` | Woody Woods |
| `mp3.board.creepy_cavern` | Creepy Cavern |
| `mp3.board.waluigis_island` | Waluigi's Island |

Duel boards (catalogued, not in the first preset): `mp3.board.gate_guy`, `mp3.board.arrowhead`, `mp3.board.pipesqueak`, `mp3.board.blowhard`, `mp3.board.mr_mover`, `mp3.board.backtrack`.

Minigames: about 70. Full table in the adapter work.

## 8. Hooks and addresses found

None yet.

## 9. Open questions

1. Overlay and compression layout, and stubs needed.
2. Framebuffer reads on the CPU.
3. Save type and pak support.
4. How Duel mode maps onto the Party Director (architect).
5. Will mariopartyrd add a license to `marioparty3`?
