// The canonical bytes and hash of a resolved ruleset (P2-40). The host sends the canonical bytes to
// every peer and writes them into the replay header (ADR 0016 draft); peers compare the hash in the
// handshake. The bytes depend only on the resolution, never on the machine, the compiler or the
// JSON library's formatting: rules/ writes them itself.
//
// Format (version 0, matching ResolvedRuleset v0): one JSON object, keys in byte order, no
// whitespace, integers in decimal, the seed as 16 lowercase hex digits, unset options omitted, the
// minigame pool sorted and without duplicates:
//   {"board":"mp4.board.x","bonus_stars":false,"format":"mpt.resolved_ruleset",
//    "minigame_pool":["mp4.minigame.a",...],"minigame_time_limit_frames":3600,
//    "seed":"00000000000000ff","star_cost":30,"starting_coins":30,"starting_stars":0,
//    "title":"mp4","turn_count":25,"version":0}
#pragma once

#include <string>
#include <string_view>
#include <variant>

#include "mpt/core/result.h"
#include "mpt/core/sha256.h"
#include "mpt/rules/resolve.h"

namespace mpt::rules {

inline constexpr int kCanonicalResolvedVersion = 0;

std::string canonical_bytes(const Resolution& resolution);
// SHA-256 of canonical_bytes.
Sha256Digest ruleset_hash(const Resolution& resolution);

// Parses canonical bytes a host sent. Refuses anything that is not exactly canonical (so two
// encodings of one ruleset can never both be accepted).
std::variant<Resolution, Result> parse_canonical(std::string_view bytes);

}  // namespace mpt::rules
