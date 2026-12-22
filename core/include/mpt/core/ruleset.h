#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "mpt/core/content_id.h"
#include "mpt/core/input.h"
#include "mpt/core/result.h"
#include "mpt/core/sha256.h"
#include "mpt/core/title_id.h"

namespace mpt {

// Names the ResolvedRuleset layout and its canonical bytes (ADR 0016 ruling A-5). Fields added
// later are optional and absent when unset, so older bytes stay valid.
inline constexpr std::uint32_t kResolvedRulesetVersion = 1;
// Encoding and decoding refuse anything larger.
inline constexpr std::size_t kMaxCanonicalRulesetBytes = 64 * 1024;
// Counts (turns, coins, stars, star cost) are 0 to this, turn_count and the time limit 1 to this.
inline constexpr std::int64_t kMaxCanonicalCount = 9'999'999;

// One value per Session seat, seat 0 first. A seat is a pad index, not a character or a team.
using PerSeat = std::array<std::int32_t, kMaxPlayers>;

// An option only one title has. The adapter must refuse a key it does not know.
struct TitleOption {
  std::string key{};  // "<title>.option.<snake_name>"
  // An integer has at most 18 digits; a string is [a-z0-9_.]{1,64}.
  std::variant<bool, std::int64_t, std::string> value{};

  friend bool operator==(const TitleOption&, const TitleOption&) = default;
};

// A ruleset after rules/ has validated it and resolved it against one title (ADR 0016).
// Unset fields mean "keep the title's own behavior". rules/ owns the JSON format;
// this struct is only the contract adapters consume. An adapter must fail applyRuleset on any
// set field it cannot apply, never ignore it. No floating-point field may be added.
struct ResolvedRuleset {
  // Host-chosen; every peer gets the same value. Derived by the host from the session
  // seed through DeterministicRng, as is RuntimeConfig::seed (ADR 0005 Session).
  std::uint64_t seed = 0;
  std::optional<BoardId> board{};
  std::optional<std::int32_t> turn_count{};  // in the title's own unit (turns or rounds)
  std::optional<std::int32_t> starting_coins{};
  std::optional<std::int32_t> star_cost{};
  std::optional<std::int32_t> starting_stars{};
  std::optional<bool> bonus_stars{};
  std::optional<std::uint32_t> minigame_time_limit_frames{};  // the title's frames
  std::vector<MinigameId> minigame_pool{};  // sorted, unique; empty = title default pool
  // Set only when the seats differ: four equal values are the scalar field above, and the scalar
  // and the per-seat field are never both set. The encoder refuses anything else.
  std::optional<PerSeat> starting_coins_per_seat{};
  std::optional<PerSeat> starting_stars_per_seat{};
  std::vector<TitleOption> title_options{};  // sorted by key, unique keys

  friend bool operator==(const ResolvedRuleset&, const ResolvedRuleset&) = default;
};

// A resolved ruleset with the one title it was resolved for.
struct TitledRuleset {
  TitleId title = TitleId::mp1;
  ResolvedRuleset rules{};

  friend bool operator==(const TitledRuleset&, const TitledRuleset&) = default;
};

// ---- Canonical bytes (ADR 0016 option 5) ------------------------------------------------
//
// The host resolves a ruleset once and sends these bytes to every peer, which decode them and
// compare the digest in the handshake. Replay headers carry them too (ADR 0006, format v1). The
// bytes depend only on the value, never on the machine or compiler. Format: one JSON object, keys
// in byte order, no whitespace, decimal integers, the seed as 16 lowercase hex digits, unset
// fields omitted, lists sorted and without duplicates:
//   {"board":"mp4.board.x","bonus_stars":false,"format":"mpt.resolved_ruleset",
//    "minigame_pool":["mp4.minigame.a",...],"minigame_time_limit_frames":3600,
//    "seed":"00000000000000ff","star_cost":30,"starting_coins":30,
//    "starting_stars_per_seat":[0,1,0,2],"title":"mp4",
//    "title_options":{"mp4.option.x":true},"turn_count":25,"version":1}

// The canonical bytes, covering the seed (ruling A-1). Refuses (ruling D-1) any value that is not
// already canonical, instead of normalising it: a title outside mp1-mp10, an ID of another title or
// kind, a list that is not sorted or has duplicates, a value outside its range, a per-seat field
// that should be the scalar, or bytes over kMaxCanonicalRulesetBytes. So whenever it succeeds,
// decode_canonical_ruleset(bytes) gives back exactly `ruleset`.
std::variant<std::string, Result> encode_canonical_ruleset(const TitledRuleset& ruleset);
// Safe on untrusted bytes: work and memory are bounded by kMaxCanonicalRulesetBytes. Refuses
// anything that is not exactly canonical, so one ruleset never has two accepted encodings.
std::variant<TitledRuleset, Result> decode_canonical_ruleset(std::string_view bytes);
// SHA-256 of canonical bytes (the output of encode_canonical_ruleset).
Sha256Digest canonical_ruleset_digest(std::string_view canonical_bytes);

}  // namespace mpt
