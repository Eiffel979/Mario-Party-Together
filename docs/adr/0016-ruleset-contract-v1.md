# ADR 0016: Ruleset contract v1, `TitleId` cleanup, `kMaxPlayers` ruling

**Status:** Proposed (draft option list, for architect)
Author: rules-engine, 2026-12-13 (P2-40 draft of the option list), updated the same day with architect's first rulings (below). To be completed and decided by architect under P2-03, which lands the headers. This draft changes no file in `core/`.

## Rulings so far (architect, 2026-12-13)
| # | Question | Ruling |
|---|---|---|
| A-1 | Seed in the hash (option 5) | **Yes.** The hash covers the resolved ruleset, seed included, as implemented. |
| A-2 | Where the codec lives (option 5) | **Core.** The canonical encoder and decoder move into `core/`, handwritten with no JSON dependency, because the Session config and the replay header both need them. The API is option 5's. architect lands the headers under P2-03. Until then `rules/` keeps the codec behind the same API. |
| A-3 | Read-back of star cost, bonus stars and the pool (option 10) | **Accepted:** the dump lane's debug party read, not `PartySnapshot`. |
| A-4 | CPU difficulty | **Out of P2-12.** Unsupported in Phase 2, with its reason. |
| A-5 | Versioning (option 8, 6, 11) | `kCoreContractVersion` stays 1. `kResolvedRulesetVersion` starts at 1. Replay format v1 is the ADR 0006 amendment. `TitleId` values 10 and 11 stay reserved and are never reused. |
| A-6 | Root build change for `rules/` | Approved (commit `9a8e8b4`); json-schema-validator is in ADR 0012's licence table. |
| A-7 | MP4 time limit, ranges and defaults, Bowser's Gnarly Party unlock, pool rules | Routed to runtime-gc-wii with P2-12. The values stay marked `unconfirmed` in `rules/titles/mp4.json` until then and are corrected there if wrong. |

## Rulings after qa's review (architect, 2026-12-15)
| # | Question | Ruling |
|---|---|---|
| D-1 | What the encoder does with a struct that is not canonical | **Refuse it.** `encode_canonical_ruleset` returns `std::variant<std::string, Result>` and refuses an unsorted or duplicate pool, a value outside the codec's range (a negative count, a zero turn count or time limit), an ID of another title or kind, a title outside `mp1`-`mp10`, and output over 64 KiB. So `decode(encode(x)) == x` whenever encode succeeds (option 5). |
| D-2 | Value forms for title options and per-seat arrays | Title-option values are bool, int64 (negatives included), or a string of `[a-z0-9_.]{1,64}`. Per-seat arrays are exactly 4 integers. The codec has a reader for each (options 1, 2, 5). |
| D-3 | Where the ruleset goes in the replay | Replay format v1 fills ADR 0006's reserved `ruleset` slot and appends the 32-byte digest after it (option 6). |

## Rulings under P2-03 (architect, 2026-12-21)
These close the options that were still open. The status stays Proposed until the coordinator accepts the ADR after qa's review.

| # | Question | Ruling |
|---|---|---|
| E-1 | Options 1 and 2 (per-seat values, title options) | **Land as proposed.** Both per-seat arrays and `title_options` are in `ResolvedRuleset`. The codec enforces option 1's "one meaning, one encoding": it refuses a scalar and its per-seat array set together, and an array of four equal values. |
| E-2 | Option 3 (`stars_to_win`, `bonus_star_awards`, `excluded_items`, `excluded_spaces`, `cpu_difficulty`) | **Deferred to Phase 3.** No Phase 2 title can honour them. They are additive, so bytes written now stay valid when they land. The resolver keeps refusing them. |
| E-3 | Title-option keys | A key must parse as a `ContentId` of the ruleset's title with kind `option`, at most 128 characters. |
| E-4 | Integers in the encoding | `write_int` calls `int_in_range` and writes nothing for a value the reader would refuse. The encoder then fails instead of producing bytes that do not decode. |
| E-5 | When the replay writer uses format v1 | **Only when the session has a ruleset.** Without one it writes v0, so those files keep their exact bytes. The reader accepts a v1 file with an empty slot (option 6), but the committed-fixture rule refuses it, because the recorder never writes one. |
| E-6 | What `ReplayHeader` holds | The canonical bytes (`ReplayHeader::ruleset`), not the struct, so encoding a replay cannot fail and the file carries exactly the bytes the digest covers. The ruleset's title must equal the header's title. |
| E-7 | `SessionConfig::rules` | A `TitledRuleset`. `Session::start` refuses one for another title before it creates the runtime. |
| E-8 | Options 4, 6, 7, 9, 11 and 12 | **Accepted as written.** |

**MP4's `build_id` moves.** It covers `core/include` by content (ADR 0009, amendment after P1-16), so landing these headers changes it once.

## Context
`ResolvedRuleset` (`core/include/mpt/core/ruleset.h`) is the contract between `rules/` and the adapters. It was written in Phase 0 and holds one value per option for all players: board, turn count, starting coins, star cost, starting stars, bonus stars on or off, a minigame time limit in frames, and a minigame pool. Phase 2 needs more than that (`docs/phases/phase-2.md` P2-03, O7, O8):

- per-player starting stars (the MP4 handicap) and, for later titles, other per-seat values;
- options only one title has;
- a canonical hash that is identical on every peer, for the handshake (§3.2);
- the resolved ruleset in the replay header, so `--verify-replay` re-applies it (O8, an ADR 0006 amendment);
- the `TitleId` cleanup of SR-5 (ruling R-5) and the `kMaxPlayers` ruling R-4.

P2-40 implemented the ruleset schema v1, the resolver and the canonical bytes in `rules/` against the **current** v0 struct. Everything v0 cannot carry is refused today with a `contract` error ("has no field in ResolvedRuleset v0"), so nothing is ignored while this ADR is open. `rules/README.md` lists every option, its capability key and the hook it needs.

## Options

Each item gives the proposal first, then the alternatives considered.

### 1. Per-seat values (starting stars, starting coins)
**Proposal.** Add optional per-seat arrays next to the scalar fields:

```cpp
using PerSeat = std::array<std::int32_t, kMaxPlayers>;  // seat 0 first: the Session seat (pad index)
std::optional<PerSeat> starting_stars_per_seat{};
std::optional<PerSeat> starting_coins_per_seat{};
```

In the canonical bytes a per-seat value is an array of exactly 4 integers, `[a,b,c,d]`, seat 0 first (ruling D-2), under the keys `starting_stars_per_seat` and `starting_coins_per_seat`. The resolver sets at most one of `starting_stars` and `starting_stars_per_seat` (four equal values become the scalar, as `rules/` already does), so one meaning never has two encodings. A seat is the `Session` seat, not a character or a team. The adapter applies the value to whoever sits in that seat, CPU or human.

*Alternatives.* (a) Replace the scalars with arrays. Simpler struct, but every adapter must then handle arrays even where the title only has a global value. (b) A handicap struct per seat. Over-built for two integers.

### 2. Title-specific options
**Proposal.** A sorted list of typed key/value pairs whose keys are namespaced like content IDs:

```cpp
struct TitleOption {
  std::string key;  // "<title>.option.<snake_name>", e.g. "mp4.option.unlock_all_boards"
  std::variant<bool, std::int64_t, std::string> value;
};
std::vector<TitleOption> title_options{};  // sorted by key, unique keys
```

Values (ruling D-2): `bool`; `std::int64_t`, negatives included, written with an optional `-`, no leading zeros, no `-0`, at most 18 digits; or a string of `[a-z0-9_.]{1,64}` with no escapes. In the canonical bytes `title_options` is an object whose keys are the option keys in byte order. `rules/titles/<id>.json` declares each key with its type and range, so the resolver validates it and the editor can show it. An adapter must fail `applyRuleset` on a key it does not know (ADR 0002 rule: fail, never ignore). The ruleset file gains a `title_options` object in schema v1.1 (additive).

*Alternatives.* (a) One struct per title inside `core/`. Couples core to every title and grows the core contract for each one. (b) An opaque JSON blob. Not checkable and not canonical.

### 3. New common fields
**Proposal.** Add, all optional and absent meaning "the title's own behaviour":

| Field | Type | Ruleset file |
|---|---|---|
| `stars_to_win` | `std::optional<std::int32_t>` | `stars.to_win` |
| `bonus_star_awards` | `std::optional<std::vector<std::string>>` (sorted award names from `titles/<id>.json`) | `bonus_stars.awards` |
| `excluded_items` | `std::vector<ContentId>` (sorted, kind `item`) | `items.exclude` |
| `excluded_spaces` | `std::vector<ContentId>` (sorted, kind `space`) | `spaces.exclude` |
| `cpu_difficulty` | `std::optional<std::array<CpuLevel, kMaxPlayers>>`, `CpuLevel` = easy, normal, hard, very_hard | `cpu.difficulty` |

None is needed by MP4 in Phase 2 (its capability rows say `unsupported`; CPU difficulty is out of Phase 2 by ruling A-4). They are listed so that Phase 3 (MP1-3) does not need another core change. architect may defer any of them; the resolver keeps refusing them with a `contract` error until they exist.

### 4. Where capability flags live
**Proposal.** Keep them as data in `rules/titles/<id>.json` (one row per option, `supported` with the hook or `unsupported` with the reason), with a test per adapter that cross-checks the title data against the adapter (`rules/tests/test_mp4_catalog.cpp` does this for MP4's content). The editor and the room browser need capabilities without booting a game, and `ITitleAdapter` lives only on a running runtime.

*Alternative.* `ITitleAdapter::ruleCapabilities()`. Authoritative, but only available after `boot()`, and the data would still need a static copy for the UI.

`applyRuleset` keeps failing for anything it cannot do. A capability row that says `supported` while the adapter refuses is a bug the dump-lane hook tests (`mp4_rule_hook_*`) catch.

### 5. Canonical hash input
**Proposal.** The hash covers the **resolved** ruleset, not the ruleset file: the title, every `ResolvedRuleset` field and its `seed`. Resolution depends on the host's installed titles, so two peers resolving the same file could differ. The host resolves once and sends the canonical bytes; peers parse them and never resolve themselves.

The bytes are the format `rules/` implements today: one JSON object, keys in byte order, no whitespace, non-negative decimal integers, the seed as 16 lowercase hex digits, unset fields omitted, lists sorted and unique, `"format":"mpt.resolved_ruleset"` and `"version":kResolvedRulesetVersion` (1, ruling A-5). The hash is SHA-256 of the bytes (core's `Sha256`). No floats appear in the struct, and none may be added. The decoder refuses any input that is not byte-for-byte canonical, and anything over 64 KiB.

**Where the codec lives (ruling A-2: core).** `--verify-replay` rebuilds a `SessionConfig` from the header (`session_config_for`), so core must decode the bytes. The API for `core/include/mpt/core/ruleset.h`:

```cpp
inline constexpr std::uint32_t kResolvedRulesetVersion = 1;
inline constexpr std::size_t kMaxCanonicalRulesetBytes = 64 * 1024;
// Counts are 0 to this; turn_count and the time limit 1 to this.
inline constexpr std::int64_t kMaxCanonicalCount = 9'999'999;

// A resolved ruleset with the one title it was resolved for.
struct TitledRuleset {
  TitleId title = TitleId::mp1;
  ResolvedRuleset rules{};
};

// Covers the seed. Refuses (D-1) a value that is not already canonical instead of normalising it,
// so decode_canonical_ruleset(bytes) gives back exactly `ruleset` whenever this succeeds.
std::variant<std::string, Result> encode_canonical_ruleset(const TitledRuleset& ruleset);
// Refuses anything that is not exactly canonical, so one ruleset never has two accepted encodings.
std::variant<TitledRuleset, Result> decode_canonical_ruleset(std::string_view bytes);
Sha256Digest canonical_ruleset_digest(std::string_view canonical_bytes);  // SHA-256 of the bytes
```

The implementation is handwritten (a reader for exactly the subset the encoder writes, then a re-encode that must match the input byte for byte) and depends on core only. Its value forms (`core/src/canonical_io.h`, ruling D-2): `true`/`false`; integers with an optional `-`, no leading zeros, no `-0`, at most 18 digits; strings of `[a-z0-9_.]` with no escapes (content IDs up to 128 characters, option strings up to 64); per-seat arrays of exactly 4 integers; arrays of strings. Error messages echo at most 64 characters of a peer's input. Every resolver output in the `rules/` tests and presets is checked to encode and decode back to an equal value. P2-03 moved it from `rules/` to `core/src/canonical_ruleset.cpp`. `rules::Resolution` is an alias of `TitledRuleset`. `tests/unit/test_canonical_ruleset.cpp` pins the bytes and digests of samples. `SessionConfig` carries the `TitledRuleset` (its title must equal the session's title).

*Alternatives.* (a) Hash the ruleset file's compact JSON. Then two peers with different installed titles agree on a hash but play different sessions. (b) Leave the seed out, so one ruleset has one hash across sessions (nicer for display). The seed is a separate handshake field anyway, but a hash that does not cover it does not cover a random board draw either. (c) A binary encoding. Smaller, but not readable in a replay dump and no simpler to keep canonical.

### 6. Resolved ruleset in the replay header (ADR 0006 amendment)
**Ruling D-3.** ADR 0006's header already reserves a `ruleset` slot (u32 length + bytes) right after `save_media_embedded`, with length 0 in format v0. Replay format v1 fills that slot with the canonical bytes (at most `kMaxCanonicalRulesetBytes`; length 0 still means "no ruleset") and appends the 32-byte SHA-256 of the slot's bytes right after it (all zero when the slot is empty). The reader accepts format v0 (the slot must be empty, no digest field) and v1 (the digest must match, the bytes must decode), and refuses any other format version. `make_replay_header` stops refusing a ruleset, and `session_config_for` decodes the slot into the `SessionConfig`. This changes `core/src/replay.cpp` (the format-version check at line 264 and the slot reader); architect makes that change under P2-03. A header carries the resolved ruleset only, never the source file.

### 7. Meaning of existing fields, made explicit
- `turn_count` counts the title's own length unit (turns for MP4; rounds where a title counts rounds). The title data says which.
- `minigame_pool` is a set: sorted, unique, only party-eligible minigames of the one title, and empty means the title's own pool. A pool equal to the full eligible set is resolved to empty, so equal meanings hash equally. The adapter fails on an ID it does not know, and must apply the pool to every draw the board makes (roulette and space events), or report the option as unsupported.
- `minigame_time_limit_frames` is in the title's frames (`frame_rate` in the title data; 60 for MP4). Open question 3 below.
- `seed` stays as documented (derived by the host from the session seed). The board draw in `rules/` uses `DeterministicRng(seed ^ "rulesbrd")`.

### 8. A version number for the struct
**Ruling A-5.** `kResolvedRulesetVersion = 1` in `ruleset.h`, written into the canonical bytes; `rules/` already writes 1. The v1 fields are additive, absent meaning unset, so bytes written before they land stay valid v1 bytes. `kCoreContractVersion` stays 1 (as ADR 0011 did).

### 9. Single title per resolved ruleset
**Proposal.** v1 stays single-title. Mixed pools (Phase 5) get their own resolved type for the Party Director, not more fields here. Until then `rules/` refuses a ruleset with more than one installed title (`cross_title`), which is the capability flag Phase 5 will lift.

### 10. Confirming hooks through `readParty` (O7)
`PartySnapshot` reports turns, coins, stars and the board, so those hooks can be confirmed by `readParty`. Star cost, bonus stars and the pool are not in the snapshot. **Ruling A-3:** the dump-lane hook tests (`mp4_rule_hook_*`) read them through the module's debug party read, outside the core contract. `PartySnapshot` does not change. (Rejected: optional read-back fields in `PartySnapshot`.)

### 11. `TitleId` cleanup (SR-5, ruling R-5)
**Proposal.** Remove `smp` and `mpss` from `TitleId`, `kAllTitles` (size 10) and `parse_title_id`. Values 10 and 11 stay reserved and are never reused (ruling A-5), because `TitleId` values appear in save states and handshakes. The ruleset schema v1 already accepts only `mp1`-`mp10`.

### 12. `kMaxPlayers` (ruling R-4)
**Proposal.** Record R-4: `kMaxPlayers` stays 4. Every per-seat array in the ruleset file and in `ResolvedRuleset` has exactly `kMaxPlayers` entries. Spectators are not seats and never appear in a ruleset.

## Open questions
Questions 1, 2, 7 and 8 of the first draft are decided (A-1 to A-4). Still open:
1. **MP4 values** (routed to runtime-gc-wii with P2-12, ruling A-7), all marked `unconfirmed` in `rules/titles/mp4.json`:
   - the time-limit hook (R2-7; `minigame_time_limit` is `unsupported` until then), and whether every minigame runs at 60 frames per second (ADR 0003);
   - the ranges and defaults: turns 10-50 in steps of 5, starting coins 0-999, star cost 0-999, starting stars 0-99, defaults of 20 turns, 10 coins, star cost 20 and bonus stars on; and whether the hook allows turn counts outside the menu's steps;
   - Bowser's Gnarly Party (`unlock_required`): does the board hook start a party on it on a fresh save, or does the ruleset also need an unlock (a title option, option 2)? The presets leave it out until then;
   - the pool rules: one each of 4p, 1v3, 2v2, battle and bowser, and the three minigames board events launch by name (`"excludable": false`).

Options 1-4, 6, 7, 9, 11 and 12 are decided under P2-03 (rulings E-1 to E-8).

## Consequences (if accepted as proposed)
- `core/include/mpt/core/ruleset.h` gains the v1 fields, `kResolvedRulesetVersion`, `TitledRuleset` and the canonical codec (moved from `rules/` with its tests); `rules/` drops its `contract` errors for the fields that land.
- ADR 0006 gets the replay-header amendment (format version 1).
- `Mp4Adapter::applyRuleset` refuses every v1 field it cannot do, with a reason.
- `TitleId` loses `smp` and `mpss`.
