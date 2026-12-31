// The frame an MP4 state is at (abi.cpp parseState), apart from it so a test needs no game code
// (tests/test_state_frame.cpp).
#pragma once

#include <cstdint>
#include <limits>

namespace mpt::mp4 {

// Frames before the last soft reset plus the SDK's own count. False when the sum does not fit, which only
// a made-up state can give: it would load and then stop at its first step, because the game's frame
// (wrapped, small) is before its own base (issue #186).
constexpr bool state_frame(std::uint64_t frame_base, std::uint64_t sdk_frame, std::uint64_t& out) {
  if (sdk_frame > std::numeric_limits<std::uint64_t>::max() - frame_base) return false;
  out = frame_base + sdk_frame;
  return true;
}

}  // namespace mpt::mp4
