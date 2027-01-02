# ui/

Owner: `frontend-ui`. The player-facing launcher, built on RmlUi and drawn through the
shell's presenter (ADR 0010). Its screens:

| Screen | What it does |
|---|---|
| Library | Titles the user has added, shown as text. "Add game dump". Exit. |
| Add game dump | The in-UI file list (controllers) or the native file dialog (mouse). Drag-and-drop onto the window also works. |
| File list | Drives, folders and dump files (`.iso`, `.gcm`, N64 images, and the compressed containers so their specific message is shown). |
| Import | Identify, then build progress, then "ready" or a specific rejection (E11). Cancel stops the build. |
| Players | Each seat shows its device: "Keyboard", the controller's own name, or "Computer (CPU)". Select a device to change its seat; a new controller joins with any button. "Keyboard + controller, 2 computer players" sets up E1 in one step (ruling M4-U1). Empty seats are computer players, chosen in the game's own setup. A hint says the game may show a black screen at boot and to press START. |
| Pause | Opened by the host pause action (input/'s reserved binding: Esc, or the gamepad Guide button). "Turn x/y" while a party runs (left out when the title does not report the turn count). Resume, Quit to library, Exit. By controller: South selects; East, Start or Guide resumes. Back does nothing here, so a Back + Start combination never hands its Start to the game. |
| Rulesets | The built-in presets and the player's own rulesets, each with its description and whether it works with the titles in the library. New from a title's defaults. A `.json` dropped on the window is added; "Open folder" opens the rulesets folder, and nothing else, in the file manager. (P2-61) |
| Ruleset | What one ruleset sets and what is wrong with it. Use for my next room, edit (a preset: edit a copy), copy, rename, delete (asks first). |
| Edit ruleset, Minigames | Every option of the ruleset, and its minigame pool. See "Rulesets" below. |
| Text entry, Please confirm | A name or description, typed or picked from on-screen keys; a question before something is lost. |
| Party over | After a session stops (Quit to library, or by itself): "Party finished" when the Director reported `finished`, else the phase it ended in. The replay path relative to the user dir, and no other path (ruling M4-C). Back to library. |
| Online game | Over a running online game: one small line with ping and button delay, and who everybody waits for. Its menu (the pause action), pauses, and why it ended. (P2-62) |
| Online play, Find a room, Host a room, Lobby, ... | See "Online rooms" below. (P2-60) |
| Online play is not available | When encryption could not start. Reached from the library, which then has a button for it. (P2-62) |

## Controller and keyboard navigation

Arrow keys, the D-pad and the left stick move the focus with the launcher's own search
(`model/` `focus_nav.h`, `backend/focus_rml.h`), not RmlUi's `nav` property. RmlUi 6.2
searches only inside the scroll container the focus is in, and skips the children of
every other one, so a button in a scrolling list (the Players devices, the file list)
could never reach the buttons below it. The launcher's search stays in the current list
while a row lies that way (the list scrolls), and otherwise searches the whole screen by
what is on screen. Every focusable element (`tab-index: auto`) is reachable on every
screen; `ui_overlay_replay` checks it on each real document. Do not add `nav` to the
theme: the launcher never sends RmlUi arrow keys.

South confirms and East goes back, by position. Back (Select) also goes back, except on
the pause screen.

In the ruleset editor, left and right change the focused option (by ten with a shoulder
button held, or with Page Up and Page Down), South goes back to the game's default or picks
the next choice, and Start or Ctrl+S saves.

## Rulesets (P2-61)

- **Everything comes from `rules::TitleRules`**: ranges, defaults, boards, minigames, title
  options and which options are supported. `ui/` names no title's options. Content is
  named by `content_name()` (`ruleset_text`) alone: the title data's name, else the content ID.
  Only `Capability::reason` is shown, never `note` or a hook; the screen tests check every screen.
- **An option the title cannot honour** is a disabled row with the reason from
  `rules/titles/<id>.json`, in the last section, "Not available in <title>", which is folded
  until selected. If a file sets it anyway, the row stays in its usual place with the error,
  and selecting it removes the option. Options that `ResolvedRuleset` v1 has no field for (ADR 0016 E-2) are
  disabled for every title.
- **Messages** come only from `validate_ruleset`. `RulesetEditor` puts each at the row its
  JSON pointer names, and `ruleset_text` says it in plain words. Errors start with "Problem:",
  warnings with "Note:".
- **Files**: one ruleset v1 file each in `<user data>/rulesets/`, written with the shell's
  atomic write. A ruleset with errors is saved as a draft and cannot be picked for a room; a
  draft is not marked in the file, it is what `validate_ruleset` says today. Files go through
  `parse_ruleset`, and one it refuses is listed with the reason. Text from a file reaches a
  document only through `{{...}}` text bindings and `plain_text()`, never as markup.
- **Changes from outside.** Each entry keeps a hash of its file's bytes, compared right before a
  save or a delete. A save over a changed file asks (save as a copy, replace, keep editing); a
  delete asks again with the current name; a rename applies to what the file holds now. The
  folder is read again when the window gets the focus on the picker or a ruleset.
- **Limits.** The first 200 files by file name are read, and the picker says how many are left
  out. Files whose names are not valid Unicode are skipped. All of `ui/` converts paths with
  `path_text.h`, which never throws; `std::filesystem`'s `u8string()` and `string()` do.
- **Names and descriptions** from files are shown through `one_line()`, without control and
  direction characters. A name with nothing to see shows the file name.
- **Minigame filters** by type, tag or title are kept exactly as they are until the player
  changes the pool, which writes it as a plain list. The Minigames screen says so first.
- **A copy of a preset** starts without the preset's description. A copy of the player's own
  ruleset keeps it.
- **The choice for the next room** is kept in `<user data>/ruleset_choice.json`. When that
  ruleset is gone, unreadable, a draft or without its game, `chosen()` is empty and
  `problem()` says why.
- **Lists** (class `snap`, `backend/focus_rml.h`) start with a whole row after every step by
  keyboard or controller, below a bar with the heading of the rows at the top.
- **For the room screens (P2-60)**: `RulesetChoice` (`model/` `ruleset_choice.h`), from
  `RulesetScreens::choice()`. `chosen()` is empty unless the picked ruleset resolves with the
  player's titles now; show `problem()` then. `RulesetEditor::summary()` gives the lines for a lobby.
- **"... does not apply custom rules yet"** (P2-12): the titles are the one list
  `kNoRuleHooks` in `model/src/ruleset_text.cpp`. Take the title out when its adapter applies
  rulesets, and the notices go away.

## Online game (P2-62)

- **State in, text out.** `NetOverlay` (`model/`) takes a `NetStatus`, a copy of what the
  lockstep driver says, and gives the texts and buttons (`NetView`). `read_status()`
  (`net_status.h`) makes the copy from a `HostDriver` or `PeerDriver`, and only reads.
- **What it can do to the session** is two commands, each asked first: a player leaves, the host
  ends the game for everyone.
- **To connect it**, pass `LauncherOptions::online`: `status` and `command` (see `launcher.h`).
  Nothing passes it yet. The shell must keep ticking the driver while the overlay has the focus
  (the online game goes on under its menu, with that player's pads at rest), and go on until
  the connections are closed after an end.
- **Recovery** (ADR 0014): a player's return and the matching of games are only spoken of when
  `NetSetup::recovery` is set. Set it only if the app also takes returning players back.
- **What is not known** is not said: a peer sees "Waiting for the other players", because the host
  does not yet tell it who is late, and a transfer has no percentage, only how many PCs are ready.
- **Words**: seats, not names. `tests/net_words.h` lists the developer words no text may use.
- **No answer by accident.** A panel that comes up by itself, and the "Yes" of a question,
  ignore presses for their first 0.7 seconds. A press counts only for the panel that is drawn. A
  key held on a panel does nothing there or on the next screen until it is pressed anew.
- **Encryption** is started once by `make_launcher` (`net::crypto::initialize()`). The room
  screens (P2-60) get no room owner when it failed, and the library leads to `Screen::online_error`.

## Online rooms (P2-60)

- **The boundary** is `model/` `online_room.h`: the screens read `OnlineSnapshot` and call
  `IOnlineRoom`. The room owner behind it, in `core/shell`, has the network, the boot and the
  handover. It is not built yet. Until the shell passes one as `LauncherOptions::room`, the library
  does not offer online rooms. Tick it before every update of the launcher.
- **`OnlinePages`** (`model/`) decides what each screen shows and does, and follows the phase;
  `screens/online_screens.cpp` only binds it to three documents (`online_page`, `online_rooms`,
  `online_panel`). `online_text` has the words for every enum value.
- **For tests**: `tests/fake_online_room.h` is a scripted owner, and `tests/online_room_check.h` holds
  the rules that every snapshot keeps, also those of the real owner. `MPT_UI_ROOM_SHOTS=<folder>`
  writes pictures of the screens, without a window.
- **Kept between runs** in `<user data>/online.json`: the last room's name, kind, region and seats, the
  manual port and address, and the games to rebuild. Never a password.
- **The focus follows its button**, by key, when others come and go. When the button itself is gone,
  presses do nothing for 0.7 seconds, as on a page that came up by itself. Until the player moves the
  focus, it is on the page's first button, also when that one comes up later. "I'm ready" has another
  key for other rules, so a press never agrees to rules that were not shown.
- **The manual port**: the page shows the one in use. A saved one that is not in use is sent again once
  each time the port can change.
- **Rebuild from scratch** ends at `AssetImportBackend::rebuild()`, which says that it is not
  possible yet (P2-23). The wish stays until a rebuild worked.

"Back" is East, Select, Esc or Backspace (in a text field Backspace erases). Everything else
works as on the other screens: arrows, D-pad or stick move, South or Enter selects.

| Screen | Reached from | Back goes to | Controller and keyboard | While something is pending |
|---|---|---|---|---|
| Online play | Library, a title's "Play online" (the file is checked first, as for Play). Without encryption: "Online play is not available". | Library (`close`) | Find a room, Join with an invite, Host a room, My connection | "Checking your connection"; every button works once the game is ready. A game that cannot be played online says why and leaves only Back. |
| Find a room | Online play | Online play | The list; a row that cannot be joined has the focus too and says why. Refresh: West or F5. Filters: region, only rooms I can join. | First list: "Looking for rooms". Later: the old list stays and "Updating" shows. Not reachable: the old list, the reason, and "Join with an invite". |
| Join with an invite | Online play | Online play | One text field for a code or a direct invite, on-screen keys, Paste (also Ctrl+V) | - |
| Joining | Find a room, Join with an invite | Where it came from (`leave`) | Cancel only | The step: asking, connecting (up to about 20 s), entering. `needs_password` opens the password field; Back there gives up the join. |
| Host a room | Online play | Online play | Name, public or invite only, region, rules (opens Rulesets), password, players on this PC, Create | - |
| Lobby | Joining, Host a room | Asks "Leave the room?" (a host: "Close the room?") | Seats with their controllers, ready or Start, rules. A device's own press on a free own seat takes that seat. Host: a player opens Kick and Ban; an open seat becomes a computer player; rename; button delay. | Invite: "Getting a code", "Trying again". "Waiting for the host" after ready. Refused: the reason and what to do (another name, the port). |
| My connection | Online play, Lobby (host) | Where it came from | Port number, "Show my address", copy the direct invite | "Checking your connection" |
| Starting | Lobby | Nothing leaves it. Back moves the focus to Cancel. | See below | Per player: receiving save data, loading, ready. "Loading the game", then "Waiting for ...". |
| The start failed | Starting | Lobby | Back to the room. Host: Kick for the player it names, and Ban from the second time on | - |
| Room over | Joining, Lobby, Starting | Online play, or the list (`dismiss_end`) | Continue; for another build, Rebuild the game | - |
| Rebuild the game | Room over (`other_build`, `other_build_files`) | Room over | Asks first. The game's files are in use, so the choice is kept, the app is closed, and the rebuild runs before the next online play. | Import's progress screen |

- **No start is called off by accident.** While the game loads, the window does not answer, and presses
  wait until it is done. So Cancel never has the focus by itself, and South or Enter without it does
  nothing: a cancel is Back and then South, or a click on Cancel. Once a guest is loaded, a cancel
  leaves the room, and that is asked first.
- **Seats are locked** from the start until it ends, also while this PC waits for the others.
- **A ban** says that it also keeps out everybody else on that player's connection.
- **After the game** the end panel of "Online game" leads to the library, as today. The room is over.

## Layout

| Path | Contents | Depends on |
|---|---|---|
| `model/` | View models and flow state machines: `ImportFlow`, `Library`, `FileBrowser`, `Seating`, `LauncherFlow`, `RulesetStore`, `RulesetEditor`, `TextEntry`, `NavRepeat`, `next_focus`, `NetOverlay`, `OnlinePages`, and the contract `IOnlineRoom`. | `core/`, `asset-import/`, `rules/`, `net/`, `input/` (pure core). **No RmlUi, no SDL.** |
| `backend/` | RmlUi render interface on `SDL_Renderer`, host-time system interface, UTF-8 file interface, SDL key mapping, directional focus on RmlUi documents. | RmlUi, SDL3 |
| `screens/` | `launcher.cpp` (the `IOverlay`), `ruleset_screens.cpp` and `online_screens.cpp` (bindings) and the RML documents. | RmlUi, SDL3 |
| `assets/` | `theme.rcss` (every colour and size) and the one font, `fonts/LatoLatin-Regular.ttf`, with `fonts/OFL.txt`. | - |
| `include/mpt/ui/launcher.h` | `make_launcher(UiHost)`, which `core/shell/main.cpp` hands to `run()`. | |

Screens and assets are copied next to the executable (`<exe dir>/ui/`). Without them the
launcher falls back to this source folder (developer builds).

## Determinism and isolation (ADR 0010 §3)

- `ui/` never includes `runtimes/` or `adapters/` headers (`ui_include_boundary` test).
  It reaches the session only through `shell::IShellCommands` and `shell::SessionStatus`
  (`core/shell/ui_host.h`), and builds dumps only through asset-import. Every
  `VerifiedDump` comes from `asset_import::make_verified`.
- While any screen is up, `hasFocus()` is true and the shell does not step the session (an online
  game is the exception, see "Online game").
  While the game runs, the UI is offered only the host pause action.
- Host time is used for animation and key repeat only. UI state is never
  part of `SaveState`, a replay, `stateHash()` or the seed; the shell picks the seed.
- `--headless`, `--replay` and `--verify-replay` never create the UI.
- **Resume masking.** "Resume" asks the shell to resume at once. The shell's
  `GameInputGate` (`core/shell/event_routing.h`) masks whatever is held when game input
  goes live again (ADR 0010 §3.3), so the confirm press never reaches the game.
- The party phase, turn and replay path come only from `SessionStatus` (M4-06), never
  from a runtime.
- The pause action is input/'s reserved binding (`SdlInput::host_action`: Esc, Guide).
  The launcher asks only `host_action`, so a binding input/ adds (such as a Back + Start
  combination for pads whose Guide button does not reach the game window) opens the pause
  screen with no change here.
- `ui_overlay_replay` (the ADR 0010 bring-up gate) plays a FakeRuntime replay with the real
  launcher, routed with the shell's own `route_event` and `GameInputGate`: paused with Esc
  or Guide, navigated with synthetic D-pad, stick and buttons, resumed with south or east.
  The trail equals the trail with no UI. The M4-09 walkthrough on the same harness checks
  "Turn x/y" on the pause screen and the post-session screen, finished and not.

## RCSS rules

The render interface implements geometry, generated textures and scissor clipping only.
Do not use `transform`, `filter`, `backdrop-filter`, `mask-image`, `box-shadow` or shader
gradients (`linear-gradient` and friends). `decorator: horizontal-gradient(...)` and
`vertical-gradient(...)` are vertex-coloured and fine. No image files in Phase 1.

## Library list

`<user data>/library.json` holds, per added title, the title ID, region, revision, the
dump's SHA-256 and the path to the user's file. It is the user's own local data: paths
and hashes, never game bytes. After a restart, "Play" re-checks the file through
asset-import (identify, then a build-cache hit) to get a fresh `VerifiedDump`.

## Not yet

The room owner behind the online rooms, chat, settings and rebinding, replay
export. When replay export arrives it must warn before exporting a replay that embeds
save media (ADR 0006).

## Licence notices

- **RmlUi** 6.2, MIT License. `backend/render_sdl.*` is adapted from RmlUi's
  `Backends/RmlUi_Renderer_SDL.cpp`:

  > Copyright (c) 2008-2014 CodePoint Ltd, Shift Technology Ltd, and contributors
  > Copyright (c) 2019-2026 The RmlUi Team, and contributors
  >
  > Permission is hereby granted, free of charge, to any person obtaining a copy of this
  > software and associated documentation files (the "Software"), to deal in the Software
  > without restriction, including without limitation the rights to use, copy, modify,
  > merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
  > permit persons to whom the Software is furnished to do so, subject to the following
  > conditions:
  >
  > The above copyright notice and this permission notice shall be included in all copies
  > or substantial portions of the Software.
  >
  > THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
  > INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
  > PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
  > HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
  > CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR
  > THE USE OR OTHER DEALINGS IN THE SOFTWARE.

- **FreeType** (used by RmlUi), under the FreeType License (FTL): portions of this
  software are copyright © The FreeType Project (www.freetype.org). All rights reserved.
- **Lato** font (`assets/fonts/LatoLatin-Regular.ttf`), SIL Open Font License 1.1, see
  `assets/fonts/OFL.txt`.
- RmlUi's dependencies `itlib` and `robin-hood-hashing` are MIT licensed.
