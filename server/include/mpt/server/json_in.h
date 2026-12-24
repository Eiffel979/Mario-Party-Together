#pragma once

// Strict JSON for requests (ADR 0015 §5.2): exactly one object, integers only (within ±(2^53-1)),
// no duplicate keys, well-formed UTF-8 without a byte order mark, at most 8 nested containers.
// server/worker/src/json.ts accepts exactly the same bodies.

#include <optional>
#include <string_view>

#include <nlohmann/json.hpp>

namespace mpt::server {

// The request's object, or nothing if the body is not exactly one. Never throws on bad input.
std::optional<nlohmann::json> parseObject(std::string_view body);

}  // namespace mpt::server
