# Mario Party 3 (`mp3`)

**Owner:** runtime-n64
**Strategy:** static recompilation (N64Recomp) of the user's ROM, on the shared N64 `ultra` and `hudson` layers, rendered by RT64. Shared design: `docs/phases/phase-3-feasibility.md`.
**Status:** feasibility draft, 2026-11-30. Not reviewed by architect. No code.
**Recommendation:** third N64 title, and the fallback first title if MP1's symbol pass is weak (feasibility note §5).

Written from public repositories through read-only queries. Nothing from the decomp and nothing from a ROM is copied here.

---

## 1. Sources

| Repository | Role | Head seen | License |
|---|---|---|---|
| [mariopartyrd/marioparty3](https://github.com/mariopartyrd/marioparty3) | US decomp: symbols, structs, overlays. Most active of the three. | `00e1059e2e14403dc5815887250e6deace7fd975` (2026-10-23) | **None** at the root (only its `tools/` has MIT/Apache files) |
| [n64hub/mario-party-3-recomp](https://github.com/n64hub/mario-party-3-recomp) | Working recomp of the US ROM (menus, six boards, minigames) | `b996e057c6a91d3a000882ff1eeae483436cefe7` (2026-12-01), release v0.2.41 | GPL-3.0, read-only for us |
| [Rainchus/MarioParty3-Recomp](https://github.com/Rainchus/MarioParty3-Recomp) | A second MP3 recomp by a decomp contributor (README still its template's). Probably the one that runs processes as minicoro coroutines, which is our approach. | 2026-10-22 | GPL-3.0, read-only for us |
| [n64hub/mario-party-engine](https://github.com/n64hub/mario-party-engine) | Shared Hudson-engine code | `33bfd041a9fcaecc64b34c69543d9f63c9c52e9e` | GPL-3.0, read-only for us |

Decomp size on 2026-11-30: 582 `.c` files, 240 of them overlay files. Its build is documented for Ubuntu 22.04 under WSL2 or native Debian/Arch, with the user's US ROM.

## 2. Dump

- **Supported:** *Mario Party 3* (USA), 32 MiB cartridge dump, the single retail revision. Verified by asset-import against the public No-Intro record.
- PAL and Japanese versions: out of scope.
- `frameRate()` = 60000/1001.

## 3. Recompilation

Same pipeline as MP1 (`mp1.md` §3). MP3's engine renamed the scheduler entry points (`HuPrcSysInit`, `HuPrcChildWait`, `HuPrcExit`), which the `hudson` layer's names header covers. Overlay layout, compression and stubs: confirm in the MP3 spike.

## 4. Title-specific blockers and risks

| Item | Notes |
|---|---|
| Content size | Battle Royale and Duel modes, items, 8 characters, about 70 minigames. More adapter and catalog work than MP1/MP2, no different runtime risk. |
| Duel mode | A two-player board mode with its own boards and partners. The Party Director's snapshot is four-player-board shaped; Duel mode support is a rules/architect question, not needed for an "MP3 Only" Battle Royale preset. |
| Overscan-dependent drawing | n64hub had to blacken edge rows in some scenes (for example Picking Panic, Awful Tower) where the game relied on TV overscan. Presentation only; matters if we crop differently from the console. |
| Framebuffer reads | Unknown; audit. Screen transitions and the star-grid wipe are drawn as geometry per n64hub, which suggests no CPU read there. |
| Save media | Believed to be 16 Kbit EEPROM; confirm. |
| Rumble Pak | Supported (to confirm). Output only. |
| Stick-spin minigames | Few or none expected; check in the catalog work. |

## 5. Determinism and save states

As the feasibility note §3. Confirm RNG seeding and time queries in the spike.

## 6. Adapter plan (`adapters/mp3/`)

Same shape as MP1 (`mp1.md` §6). MP3 adds items and Game Guy/Bowser events to board state, so `readParty` covers item slots. Its free-play path for `launchMinigame` is the game's minigame mode outside parties. The content ID convention's own example is MP3: `mp3.minigame.hand_line_and_sinker`.

## 7. Catalog (draft)

Characters: `mp3.character.mario`, `luigi`, `peach`, `yoshi`, `wario`, `donkey_kong`, `daisy`, `waluigi`.

Battle Royale boards:

| ID | Board |
|---|---|
| `mp3.board.chilly_waters` | Chilly Waters |
| `mp3.board.deep_bloober_sea` | Deep Bloober Sea |
| `mp3.board.spiny_desert` | Spiny Desert |
| `mp3.board.woody_woods` | Woody Woods |
| `mp3.board.creepy_cavern` | Creepy Cavern |
| `mp3.board.waluigis_island` | Waluigi's Island |

Duel boards (catalogued, not in the first preset): `mp3.board.gate_guy`, `arrowhead`, `pipesqueak`, `blowhard`, `mr_mover`, `backtrack`.

Minigames: about 70. Full table in the adapter work.

## 8. Hooks and addresses found

None yet.

## 9. Open questions

1. Overlay and compression layout, and stubs needed.
2. Framebuffer reads on the CPU.
3. Save type and pak support.
4. How Duel mode maps onto the Party Director (architect).
5. Will mariopartyrd add a license to `marioparty3`?
