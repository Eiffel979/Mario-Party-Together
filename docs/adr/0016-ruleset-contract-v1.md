# ADR 0016: Ruleset contract v1, `TitleId` cleanup, `kMaxPlayers` ruling

**Status:** Proposed (draft option list, for architect)
Author: rules-engine, 2026-12-13 (P2-40 draft of the option list). To be completed and decided by architect under P2-03, which lands the headers. This draft changes no file in `core/`.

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

The resolver sets at most one of `starting_stars` and `starting_stars_per_seat` (four equal values become the scalar, as `rules/` already does), so one meaning never has two encodings. A seat is the `Session` seat, not a character or a team. The adapter applies the value to whoever sits in that seat, CPU or human.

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

`rules/titles/<id>.json` declares each key with its type and range, so the resolver validates it and the editor can show it. An adapter must fail `applyRuleset` on a key it does not know (ADR 0002 rule: fail, never ignore). The ruleset file gains a `title_options` object in schema v1.1 (additive).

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

None is needed by MP4 in Phase 2 (its capability rows say `unsupported`). They are listed so that Phase 3 (MP1-3) does not need another core change. architect may defer any of them; the resolver keeps refusing them with a `contract` error until they exist.

### 4. Where capability flags live
**Proposal.** Keep them as data in `rules/titles/<id>.json` (one row per option, `supported` with the hook or `unsupported` with the reason), with a test per adapter that cross-checks the title data against the adapter (`rules/tests/test_mp4_catalog.cpp` does this for MP4's content). The editor and the room browser need capabilities without booting a game, and `ITitleAdapter` lives only on a running runtime.

*Alternative.* `ITitleAdapter::ruleCapabilities()`. Authoritative, but only available after `boot()`, and the data would still need a static copy for the UI.

`applyRuleset` keeps failing for anything it cannot do. A capability row that says `supported` while the adapter refuses is a bug the dump-lane hook tests (`mp4_rule_hook_*`) catch.

### 5. Canonical hash input
**Proposal.** The hash covers the **resolved** ruleset, not the ruleset file: the title, every `ResolvedRuleset` field and its `seed`. Resolution depends on the host's installed titles, so two peers resolving the same file could differ. The host resolves once and sends the canonical bytes; peers parse them and never resolve themselves.

The bytes are the format `rules/` implements today (`rules/include/mpt/rules/canonical.h`): one JSON object, keys in byte order, no whitespace, decimal integers, the seed as 16 lowercase hex digits, unset fields omitted, lists sorted and unique, `"format":"mpt.resolved_ruleset"` and a `"version"` that names the struct version (0 now, 1 after this ADR). The hash is SHA-256 of the bytes (core's `Sha256`). No floats appear in the struct, and none may be added. The parser refuses any input that is not byte-for-byte canonical.

**Where the codec lives.** `--verify-replay` rebuilds a `SessionConfig` from the header (`session_config_for`), so core must decode the bytes. Proposal: move the encoder and decoder into core next to `ResolvedRuleset` (`encode_canonical`, `decode_canonical`), and `rules/` uses them. The JSON is simple enough to write without nlohmann in core. Until then `rules/` owns it.

*Alternatives.* (a) Hash the ruleset file's compact JSON. Then two peers with different installed titles agree on a hash but play different sessions. (b) Leave the seed out, so one ruleset has one hash across sessions (nicer for display). The seed is a separate handshake field anyway, but a hash that does not cover it does not cover a random board draw either. (c) A binary encoding. Smaller, but not readable in a replay dump and no simpler to keep canonical.

### 6. Resolved ruleset in the replay header (ADR 0006 amendment)
**Proposal.** Replay format version 1 adds two header fields after the save-media fields: the canonical ruleset bytes (u32 length, at most 64 KiB, 0 = no ruleset) and their SHA-256. `make_replay_header` stops refusing a ruleset. `session_config_for` decodes and checks the hash, and refuses a mismatch. Version 0 files still load as "no ruleset". A header carries the resolved ruleset only, never the source file.

### 7. Meaning of existing fields, made explicit
- `turn_count` counts the title's own length unit (turns for MP4; rounds where a title counts rounds). The title data says which.
- `minigame_pool` is a set: sorted, unique, only party-eligible minigames of the one title, and empty means the title's own pool. A pool equal to the full eligible set is resolved to empty, so equal meanings hash equally. The adapter fails on an ID it does not know, and must apply the pool to every draw the board makes (roulette and space events), or report the option as unsupported.
- `minigame_time_limit_frames` is in the title's frames (`frame_rate` in the title data; 60 for MP4). Open question 3 below.
- `seed` stays as documented (derived by the host from the session seed). The board draw in `rules/` uses `DeterministicRng(seed ^ "rulesbrd")`.

### 8. A version number for the struct
**Proposal.** `inline constexpr std::uint32_t kResolvedRulesetVersion = 1;` in `ruleset.h`, written into the canonical bytes. The v1 fields are additive: `kCoreContractVersion` stays 1 (as ADR 0011 did), unless architect prefers a bump because adapters must now refuse the new fields they cannot do.

### 9. Single title per resolved ruleset
**Proposal.** v1 stays single-title. Mixed pools (Phase 5) get their own resolved type for the Party Director, not more fields here. Until then `rules/` refuses a ruleset with more than one installed title (`cross_title`), which is the capability flag Phase 5 will lift.

### 10. Confirming hooks through `readParty` (O7)
`PartySnapshot` reports turns, coins, stars and the board, so those hooks can be confirmed by `readParty`. Star cost, bonus stars and the pool are not in the snapshot. **Options:** (a) the dump-lane hook tests read them through the module's debug party read, outside the core contract; (b) add optional read-back fields to `PartySnapshot`. Proposal: (a) for Phase 2; it needs no core change. To decide with runtime-gc-wii (P2-12).

### 11. `TitleId` cleanup (SR-5, ruling R-5)
**Proposal.** Remove `smp` and `mpss` from `TitleId`, `kAllTitles` (size 10) and `parse_title_id`. Values 10 and 11 stay reserved and are never reused, because `TitleId` values appear in save states and handshakes. The ruleset schema v1 already accepts only `mp1`-`mp10`.

### 12. `kMaxPlayers` (ruling R-4)
**Proposal.** Record R-4: `kMaxPlayers` stays 4. Every per-seat array in the ruleset file and in `ResolvedRuleset` has exactly `kMaxPlayers` entries. Spectators are not seats and never appear in a ruleset.

## Open questions
1. **Seed in the hash** (option 5): include it (proposed) or not.
2. **Codec in core** (option 5): move the canonical encoder and decoder into core under this ADR (proposed), or let the replay tools link `rules/`.
3. **MP4 time limits** (R2-7): `minigame_time_limit` is `unsupported` in `rules/titles/mp4.json` until P2-12 says whether a hook exists. Is MP4's minigame frame rate 60 in every minigame (ADR 0003)?
4. **MP4 ranges** in `rules/titles/mp4.json` need runtime-gc-wii's confirmation from the decomp: turns 10-50 in steps of 5 (the game's own menu), starting coins 0-999, star cost 0-999, starting stars 0-99, and the defaults (20 turns, 10 coins, star cost 20, bonus stars on). Can the hook allow turn counts outside the menu's steps?
5. **Bowser's Gnarly Party** is locked on a fresh save (boot flag, `docs/titles/mp4.md`). `rules/titles/mp4.json` marks it `unlock_required`. Does the board hook start a party on it regardless, or must the ruleset also unlock it (a title option, option 2)? The built-in presets leave it out until this is answered.
6. **Pool rules for MP4**: `rules/` requires one minigame each of 4p, 1v3, 2v2, battle and bowser, and refuses to drop Reversal of Fortune and the two Story rows, which board events launch by name. runtime-gc-wii to confirm against the board code.
7. **Read-back** of star cost, bonus stars and the pool (option 10).
8. **Per-seat CPU difficulty** for MP4: the game sets a level per CPU; is it in scope for P2-12 (it needs field 3)?

## Consequences (if accepted as proposed)
- `core/include/mpt/core/ruleset.h` gains the v1 fields, `kResolvedRulesetVersion` and the canonical codec; `rules/` drops its `contract` errors for the fields that land.
- ADR 0006 gets the replay-header amendment (format version 1).
- `Mp4Adapter::applyRuleset` refuses every v1 field it cannot do, with a reason.
- `TitleId` loses `smp` and `mpss`.
