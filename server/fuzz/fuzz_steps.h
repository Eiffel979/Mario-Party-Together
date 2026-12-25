#pragma once

// The operations of a fuzz input's steps, shared by the target and the replay's seeds.

#include <cstdint>

namespace mpt::server::fuzz {

enum class Op : std::uint8_t { raw, publish, join, patch, report, events, list, invite, attest, close, count };

}  // namespace mpt::server::fuzz
