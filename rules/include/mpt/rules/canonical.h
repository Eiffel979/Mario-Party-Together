// The canonical bytes and digest of a resolved ruleset (P2-40, ADR 0016).
//
// TEMPORARY HOME. ADR 0016 moves this API into core (core/include/mpt/core/ruleset.h), because the
// Session config and the replay header (ADR 0006, format v1) need it. It is declared here in
// namespace mpt with the names and signatures core will have, and depends on core only (no JSON
// library), so the move changes the include path and nothing else.
//
// The host resolves a ruleset once and sends these bytes to every peer, which decode them and
// compare the digest in the handshake. The bytes depend only on the value, never on the machine or
// compiler. Format: one JSON object, keys in byte order, no whitespace, non-negative decimal
// integers, the seed as 16 lowercase hex digits, unset fields omitted, the minigame pool sorted and
// without duplicates, "format":"mpt.resolved_ruleset" and "version":kResolvedRulesetVersion:
//   {"board":"mp4.board.x","bonus_stars":false,"format":"mpt.resolved_ruleset",
//    "minigame_pool":["mp4.minigame.a",...],"minigame_time_limit_frames":3600,
//    "seed":"00000000000000ff","star_cost":30,"starting_coins":30,"starting_stars":0,
//    "title":"mp4","turn_count":25,"version":1}
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

#include "mpt/core/result.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/sha256.h"
#include "mpt/core/title_id.h"

namespace mpt {

// ADR 0016: starts at 1 and names the ResolvedRuleset layout. kCoreContractVersion is unchanged.
inline constexpr std::uint32_t kResolvedRulesetVersion = 1;
// Encoding and decoding refuse anything larger.
inline constexpr std::size_t kMaxCanonicalRulesetBytes = 64 * 1024;
// Counts (turns, coins, stars, star cost) are 0 to this, turn_count and the time limit 1 to this.
inline constexpr std::int64_t kMaxCanonicalCount = 9'999'999;

// A resolved ruleset with the one title it was resolved for.
struct TitledRuleset {
  TitleId title = TitleId::mp1;
  ResolvedRuleset rules{};
};

// The canonical bytes, covering the seed (ADR 0016 ruling A-1). Refuses (ruling D-1) any value that
// is not already canonical, instead of normalising it: a title outside mp1-mp10, a board or minigame
// ID of another title or kind, a minigame pool that is not sorted or has duplicates, a count outside
// its range, or bytes over kMaxCanonicalRulesetBytes. So whenever it succeeds,
// decode_canonical_ruleset(bytes) gives back exactly `ruleset`.
std::variant<std::string, Result> encode_canonical_ruleset(const TitledRuleset& ruleset);
// Refuses anything that is not exactly canonical, so one ruleset never has two accepted encodings.
std::variant<TitledRuleset, Result> decode_canonical_ruleset(std::string_view bytes);
// SHA-256 of canonical bytes (the output of encode_canonical_ruleset).
Sha256Digest canonical_ruleset_digest(std::string_view canonical_bytes);

}  // namespace mpt
