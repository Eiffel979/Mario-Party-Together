# rules/

Ruleset files, their schema, the validator and resolver, the canonical ruleset hash, and the
built-in presets. Owner: `rules-engine`. Phase 2 items P2-40 and P2-41 (`docs/phases/phase-2.md`).

```
rules/
  schema/ruleset.v1.schema.json   JSON Schema (draft-07) for ruleset files, version 1
  titles/<id>.json                what rules/ knows about each title: defaults, ranges, content, capabilities
  presets/<id>.json               built-in presets (data, not code)
  include/mpt/rules/              the library (mpt::rules): parse, validate, resolve, canonical bytes, presets
  tests/                          public-CI tests, synthetic data only
```

Every data file is compiled into the library (`MPT_RULES_DATA` in `CMakeLists.txt`), so every copy of
one app version reads the same bytes. A test fails if a file in `presets/`, `titles/` or `schema/` is not
listed there.

## The flow

1. `parse_ruleset(text)`: JSON syntax, then the schema, then the checks the schema cannot express
   (control characters in names). Gives a typed `Ruleset`. Input from peers or disk is untrusted: files
   over 64 KiB, nesting deeper than 16 levels and strings over 1024 bytes are refused before anything
   reads them, and no input throws. Every string the schema constrains with a `pattern` (IDs, tags,
   award names, title-option keys and strings) is checked again on the full string, because some
   regex engines (MSVC's) let `^` and `$` match at a line break. Those errors are `schema` too.
2. `validate_ruleset(ruleset, builtin_title_rules())`: everything `resolve_ruleset` checks, as if every
   title with rules were installed. The editor and the preset tests use it.
3. On the host, `resolve_ruleset(ruleset, builtin_title_rules(), installed, seed)`: gives a
   `Resolution` (title + core `ResolvedRuleset`) for one session, or errors. It re-checks the limits
   the schema states, because the editor builds `Ruleset` values in code, and it refuses any result
   that does not encode.
4. The host sends `encode_canonical_ruleset(resolution)` to every peer. Peers read it with
   `decode_canonical_ruleset` and compare `canonical_ruleset_digest` in the handshake. The same bytes go
   in the replay header (ADR 0006 format v1, ADR 0016).

`to_json(ruleset)` is the compact form of a ruleset file (sorted keys, no whitespace), for saving and
for showing a ruleset to peers in the lobby before it is resolved.

## Nothing is ignored

- **Not installed:** a title in `titles` that the host has not installed is dropped with a
  `not_installed` warning, and so is every board or minigame ID of that title. If nothing is left
  (for example a board pool made only of that title's boards) it is an error.
- **Cannot honour:** an option whose capability row says `unsupported` is an `unsupported` error that
  is the row's `reason`, word for word. An option outside the title's range is `out_of_range`.
- **No field yet:** an option that `ResolvedRuleset` v1 has no field for is a `contract` error even when
  the title could do it. ADR 0016 ruling E-2 defers those fields (`stars.to_win`, `bonus_stars.awards`,
  `items`, `spaces`, `cpu`) to Phase 3.
- **One meaning, one encoding:** four equal `handicaps` values are the plain option (`starting_stars`,
  `starting_coins`); unequal values go to the per-seat field. The resolver never sets both (ADR 0016
  ruling E-1), and setting both the plain option and the handicap in a file is a `conflict` error.
- **Several titles:** more than one installed title is a `cross_title` error until the Party Director
  can run cross-title parties (Phase 5). That is the capability flag for mixed pools.

Diagnostic codes: `json`, `schema`, `text`, `not_installed` (warning), `no_title`, `no_title_rules`,
`cross_title`, `unsupported`, `contract`, `out_of_range`, `unknown_content`, `wrong_title`,
`not_eligible`, `not_excludable`, `unknown_tag`, `no_such_type` (warning: an excluded type the title
does not have), `pool`, `board`, `conflict`, `option_type` (a title option of the wrong type). Each carries a JSON
pointer into the ruleset file.

## Options and the hooks they need (the hook contract)

The capability key is the row name in `titles/<id>.json` (`kRuleOptions` in `title_rules.h`). Every
title file must have a row for every key. A runtime owner who implements a hook flips the row to
`supported` with a one-line description of the hook, and adds the `readParty` check that confirms it.
An `unsupported` row has a `reason` that players see in the editor and an optional `note` that they
never see:

```json
"minigame_time_limit": {
  "status": "unsupported",
  "reason": "Mario Party 4 can't limit minigame time yet.",
  "note": "no time-limit hook yet; P2-12 decides (phase-2 plan R2-7)"
}
```

## Text players see

The ruleset editor shows players: `title_name()`, each board's, minigame's and title option's
`name`, each unsupported row's `reason`, and every diagnostic message. That text is plain words: no
task IDs, phases, ADRs, rulings, hooks or core type names, and a `reason` never promises what is not
planned ("yet" only where the work is planned or being decided). `tests/test_player_text.cpp` checks
all of it, over every built-in title and a set of rulesets that produces every diagnostic code.
Developer detail goes in `hook`, `note`, comments or this file. Diagnostic codes and JSON pointers are
for programs and stay as they are.

Display names are required for every board, minigame and title option (`"name"`, 1 to 64 bytes, no
control characters). They carry the title's own punctuation ("Toad's Midway Madness"), which an ID
cannot. They come from general public knowledge, never from a dump or the game module, and MP4's are
listed under `unconfirmed` (`name`) until runtime-gc-wii checks them. Names never enter
`ResolvedRuleset`, so they do not change the canonical bytes or the hash.

| Ruleset file | Capability key | `ResolvedRuleset` v1 field | What the adapter must do | MP4 |
|---|---|---|---|---|
| `boards` (`pool`, `selection`) | `board` | `board` | Start the party on that board, skipping or overriding the game's board choice. `readParty().board` reports it. | supported (P2-12) |
| `length.turns` | `turn_count` | `turn_count` | Set the party's turn count before the first turn. `readParty().max_turns` reports it. | supported (P2-12), 10-50 in steps of 5 |
| `length.rounds` | `rounds` | `turn_count` (in the title's unit) | As `turn_count`, for titles that count rounds. | unsupported |
| `minigame_time_limit_seconds` | `minigame_time_limit` | `minigame_time_limit_frames` | End every minigame at the limit (frames at the title's `frame_rate`) with the title's own time-up result. | unsupported (R2-7) |
| `coins.starting`, equal `handicaps.starting_coins` | `starting_coins` | `starting_coins` | Every player's coins at party start. | supported (P2-12) |
| unequal `handicaps.starting_coins` | `per_seat_starting_coins` | `starting_coins_per_seat` | Each seat's coins at party start, seat 0 first. | unsupported |
| `stars.cost` | `star_cost` | `star_cost` | The price of a star on every board. | supported (P2-12) |
| `stars.starting`, equal `handicaps.starting_stars` | `starting_stars` | `starting_stars` | Every player's stars at party start. | supported (P2-12) |
| unequal `handicaps.starting_stars` | `per_seat_starting_stars` | `starting_stars_per_seat` | Each seat's stars at party start, seat 0 first (the game's own handicap). | supported (P2-12) |
| `stars.to_win` | `stars_to_win` | none (Phase 3, ADR 0016 E-2) | End the party when a player reaches the count. | unsupported |
| `bonus_stars.enabled` | `bonus_stars` | `bonus_stars` | Turn the end-of-party bonus stars on or off. | supported (P2-12) |
| `bonus_stars.awards` (a subset) | `bonus_star_awards` | none (Phase 3, ADR 0016 E-2) | Give only the named bonus stars. All of them is the plain switch. | unsupported |
| `minigames` (`include`, `exclude`) | `minigame_pool` | `minigame_pool` | Draw minigames only from the pool, for every draw the board makes. An empty pool means the title's own. | supported (P2-12) |
| `items.exclude` | `items` | none (Phase 3, ADR 0016 E-2) | Never offer or give the listed items. | unsupported |
| `spaces.exclude` | `spaces` | none (Phase 3, ADR 0016 E-2) | Replace the listed space kinds. | unsupported |
| `cpu.difficulty` | `cpu_difficulty` | none (Phase 3, ADR 0016 E-2) | Each CPU seat's level. | unsupported (out of Phase 2) |
| `title_options` | the title's `options` list | `title_options` | Apply each key as its `hook` says; fail `applyRuleset` on a key it does not know. | declares none |

## Title options

`title_options` (ADR 0016 option 2) holds options only one title has, by key: `{"mp4.option.x": true}`.
A key is `<title>.option.<snake_name>`, at most 128 characters, of a title in `titles` (ruling E-3).
A value is `true`/`false`, an integer of at most 18 digits (negatives included), or a string of
`[a-z0-9_.]`, 1 to 64 characters (ruling D-2). The schema checks the shape; `parse_ruleset` checks the
integer bound exactly, because the schema validator reads an unsigned value as int64, so one above
the int64 range wraps (18446744073709551615 becomes -1) and would pass. With duplicate JSON keys the
last one wins.

A title declares its options in `titles/<id>.json`; the declaration is the capability:

```json
"options": [
  {"key": "mp5.option.turbo", "name": "Turbo", "type": "bool", "hook": "what the adapter does"},
  {"key": "mp5.option.dice", "name": "Dice Bonus", "type": "int", "min": -3, "max": 3, "hook": "..."},
  {"key": "mp5.option.camera", "name": "Camera", "type": "string", "values": ["near", "far"], "hook": "..."}
]
```

A key the title does not declare is `unsupported`, a value of another type is `option_type`, and a
value outside `min`/`max` or `values` is `out_of_range`. A key of a title that is not installed is
dropped with a `not_installed` warning. The resolved `title_options` are sorted by key. No title
declares an option yet; MP4's candidates (for example a Bowser's Gnarly Party unlock) wait for P2-12.

MP4's frame rate, turn range, defaults, value limits, required pool types, non-excludable minigames
the board unlock flag and the display names are listed under `unconfirmed` in `titles/mp4.json` until runtime-gc-wii
confirms them with P2-12. They are used as they are, and a wrong value is corrected in that file.

"supported (P2-12)" means the hook is planned for Phase 2 and the row describes it. Until
`Mp4Adapter::applyRuleset` implements it, the adapter refuses the ruleset with an error at session
start, so nothing is ignored in the meantime either.

## Minigame pools

The pool starts from the title's party-eligible minigames (`party_eligible` in `titles/<id>.json`).
`include`, when present, keeps only the minigames it matches; `exclude` then removes the ones it
matches. A filter matches a minigame that matches every field present (`titles` AND `types` AND
`tags`, each field matching any of its values), or that is listed in `ids`.

Errors: an `include` ID that is not party-eligible; an unknown ID or tag; a pool that loses a
minigame the title launches by name from a board event (`"excludable": false`, MP4's Reversal of
Fortune and the two Story rows on Bowser's board); an empty pool; a pool without one of each type in
`pool_required_types` (MP4: 4p, 1v3, 2v2, battle, bowser).

A pool that keeps every eligible minigame resolves to the empty pool (the title default), so two
rulesets that mean the same pool have the same hash. The resolved pool is sorted by ID.

Minigame types: `4p`, `1v3`, `2v2`, `battle`, `duel`, `bowser`, and `special` (launched by a board
event outside the roulette). MP4's tags: `analog_trigger` (needs an analog L or R), `rapid_press`,
`fortune`, `story`, `item_game`, `extra_room` (from `docs/titles/mp4.md` §12 and §18). Types, tags and
party eligibility are marked unconfirmed too: `rapid_press` is on The Great Deflate only, the one
minigame `docs/titles/mp4.md` documents as reading the press rate. Other candidates (Domination,
Balloon of Doom, Bowser Wrestling, Take a Breather) wait for runtime-gc-wii's check.

## Boards

`selection: fixed` needs exactly one board. `selection: random` draws one board with
`DeterministicRng(seed ^ "rulesbrd")` from the usable boards sorted by ID, so the draw depends on the
seed and the set of boards, never on the order the file lists them in. Boards with `"party": false`
(MP4's Extra Room modes) are refused.

## Canonical bytes and hash

`encode_canonical_ruleset` refuses a value that is not already canonical (an unsorted or duplicate
pool, a count out of range, an ID of another title or kind, a title outside mp1-mp10, more than
64 KiB), so decoding what it writes always gives the same value back. It writes one JSON object by hand: keys in byte order, no whitespace, integers in
decimal, the seed as 16 lowercase hex digits, unset fields omitted, the pool sorted and deduplicated,
with `"format":"mpt.resolved_ruleset"` and `"version":1` (`kResolvedRulesetVersion`). The seed is
covered (ADR 0016). The hash is
SHA-256 of those bytes. Floats never appear. A test pins the bytes and hash of a sample, so a change on
any compiler or platform fails CI. `decode_canonical_ruleset` refuses any input that is not
byte-for-byte canonical.

The codec lives in `core/` (`mpt/core/ruleset.h`, ADR 0016), because the session config and the replay
header need it too. `Resolution` is an alias of `mpt::TitledRuleset`.

## Adding a title or a preset

- **Title:** add `titles/<id>.json` (copy the MP4 file's shape; `parse_title_rules` is strict), list it
  in `MPT_RULES_DATA`, and, if the adapter is built in CI, add a cross-check like
  `tests/test_mp4_catalog.cpp`.
- **Preset:** add `presets/<id>.json`, list it in `MPT_RULES_DATA`. `tests/test_presets.cpp` checks that
  every preset parses and validates with no error and no warning. Preset names are original; titles'
  own names appear only in the "<Title> Only" presets, and presets carry no art.
