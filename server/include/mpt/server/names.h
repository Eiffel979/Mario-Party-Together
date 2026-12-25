#pragma once

// Room names (ADR 0015 §5.4): cleaning and the basic word filter. The rules and the word list are
// data, shared with the Worker (server/data/name_filter.json, server/tools/gen_unicode.py).

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace mpt::server {

// Unicode normalization of well-formed UTF-8, from the tables of Unicode 15.1.
std::string toNfc(std::string_view utf8);
std::string toNfkd(std::string_view utf8);

// The name after NFC and trimming, or nothing if it is empty, longer than `max` Unicode scalar
// values, or holds a control, bidirectional, zero-width, private-use or unassigned character.
// `utf8` must be well-formed (parseObject checked it).
std::optional<std::string> cleanName(std::string_view utf8, std::size_t max);

// Whether the word filter refuses this (cleaned) name.
bool isBlocked(std::string_view utf8);

}  // namespace mpt::server
