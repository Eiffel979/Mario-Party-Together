// The header of an MP4 save state (state format 6, ADR 0014 rule 4).
//
// SaveState::data is this 160-byte header followed by the module's state body (game_abi.h
// save_state). Mp4Runtime::loadState checks, in this order and before any byte of the running game
// changes: the build fingerprint (header magic, build ID, platform
// and the SHA-256 of the module file), the state format version, the
// stack-guard constant (stack_guard.h; compared, never written), the raw size of the body, and the
// SHA-256 of the body. Any mismatch is a Result failure and the game runs on as before.
//
// The checks guard integrity, not authenticity: a state that passes loads and runs what its producer
// saved (ADR 0014 rule 10's trust warning applies to every state not made locally).
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/result.h"
#include "mpt/core/sha256.h"

namespace mpt::mp4 {

inline constexpr std::uint32_t kStateHeaderMagic = 0x5354504Du;  // "MPTS", little-endian
inline constexpr std::size_t kStateHeaderBytes = 160;
inline constexpr std::size_t kStateHeaderBuildIdBytes = 48;  // NUL-padded; "mp4-<16 hex>" today
// The platform a state was written on (ADR 0014 rule 5: states never cross platforms).
inline constexpr std::uint32_t kPlatformWindowsX64 = 1;
inline constexpr std::uint32_t kPlatformLinuxX64 = 2;
#if defined(_WIN32)
inline constexpr std::uint32_t kThisPlatform = kPlatformWindowsX64;
#else
inline constexpr std::uint32_t kThisPlatform = kPlatformLinuxX64;
#endif

// Layout, all integers little-endian:
//   0   u32 magic "MPTS"
//   4   u32 header bytes (160)
//   8   char[48] build ID, NUL-padded
//   56  u32 platform
//   60  u32 state format version
//   64  u64 stack-guard constant
//   72  u64 frame
//   80  u64 raw size of the body
//   88  u8[32] SHA-256 of the body
//   120 u8[32] SHA-256 of the module file that wrote the state (ADR 0015, amendment for #189)
//   152 u64 reserved, 0
struct StateHeader {
  std::string build_id;
  std::uint32_t platform = kThisPlatform;
  std::uint32_t format = 0;
  std::uint64_t guard = 0;
  std::uint64_t frame = 0;
  std::uint64_t raw_size = 0;
  Sha256Digest sha256{};
  Sha256Digest module_sha256{};
};

// What this build expects of a state.
struct StateExpectation {
  std::string build_id;
  std::uint32_t platform = kThisPlatform;
  std::uint32_t format = 0;
  std::uint64_t guard = 0;
  Sha256Digest module_sha256{};  // of the module this process loaded (module_loader.h)
};

namespace detail {
inline void put_u32(std::byte* p, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<std::byte>((v >> (8 * i)) & 0xff);
}
inline void put_u64(std::byte* p, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::byte>((v >> (8 * i)) & 0xff);
}
inline std::uint32_t get_u32(const std::byte* p) {
  std::uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= std::uint32_t{std::to_integer<std::uint8_t>(p[i])} << (8 * i);
  return v;
}
inline std::uint64_t get_u64(const std::byte* p) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= std::uint64_t{std::to_integer<std::uint8_t>(p[i])} << (8 * i);
  return v;
}
}  // namespace detail

// Writes the header for `body` into the first kStateHeaderBytes of `out` (which must have them). The
// header's raw size and SHA-256 are computed from `body`; build_id longer than the field is cut.
inline void write_state_header(std::span<std::byte> out, const StateHeader& h, std::span<const std::byte> body) {
  std::byte* p = out.data();
  std::fill(p, p + kStateHeaderBytes, std::byte{0});
  detail::put_u32(p + 0, kStateHeaderMagic);
  detail::put_u32(p + 4, static_cast<std::uint32_t>(kStateHeaderBytes));
  for (std::size_t i = 0; i < h.build_id.size() && i < kStateHeaderBuildIdBytes - 1; ++i)
    p[8 + i] = static_cast<std::byte>(h.build_id[i]);
  detail::put_u32(p + 56, h.platform);
  detail::put_u32(p + 60, h.format);
  detail::put_u64(p + 64, h.guard);
  detail::put_u64(p + 72, h.frame);
  detail::put_u64(p + 80, body.size());
  const Sha256Digest digest = Sha256::of(body);
  for (std::size_t i = 0; i < digest.size(); ++i) p[88 + i] = static_cast<std::byte>(digest[i]);
  for (std::size_t i = 0; i < h.module_sha256.size(); ++i) p[120 + i] = static_cast<std::byte>(h.module_sha256[i]);
}

// Reads the header of `data` without checking it against a build. Fails only if `data` cannot hold one.
inline Result read_state_header(std::span<const std::byte> data, StateHeader& out) {
  if (data.size() < kStateHeaderBytes || detail::get_u32(data.data()) != kStateHeaderMagic ||
      detail::get_u32(data.data() + 4) != kStateHeaderBytes)
    return Result::failure("not an MP4 save state with a format 6 header (made by an older build?)");
  const std::byte* p = data.data();
  out.build_id.clear();
  for (std::size_t i = 0; i < kStateHeaderBuildIdBytes && p[8 + i] != std::byte{0}; ++i)
    out.build_id.push_back(static_cast<char>(p[8 + i]));
  out.platform = detail::get_u32(p + 56);
  out.format = detail::get_u32(p + 60);
  out.guard = detail::get_u64(p + 64);
  out.frame = detail::get_u64(p + 72);
  out.raw_size = detail::get_u64(p + 80);
  for (std::size_t i = 0; i < out.sha256.size(); ++i) out.sha256[i] = std::to_integer<std::uint8_t>(p[88 + i]);
  for (std::size_t i = 0; i < out.module_sha256.size(); ++i)
    out.module_sha256[i] = std::to_integer<std::uint8_t>(p[120 + i]);
  return Result::success();
}

// ADR 0014 rule 4's checks, in order. Reads `data` only. On success `body` is the state body.
inline Result check_state_header(std::span<const std::byte> data, const StateExpectation& want,
                                 std::span<const std::byte>& body, StateHeader* header_out = nullptr) {
  StateHeader h;
  if (Result r = read_state_header(data, h); !r) return Result::failure("build fingerprint: " + r.error());
  if (h.build_id != want.build_id || h.platform != want.platform)
    return Result::failure("build fingerprint: the state is from build " + h.build_id + " on platform " +
                           std::to_string(h.platform) + ", this is build " + want.build_id + " on platform " +
                           std::to_string(want.platform));
  // The same build ID with other module bytes: a build input that build_id does not cover, or a module
  // rebuilt on this PC since the state was saved.
  if (h.module_sha256 != want.module_sha256)
    return Result::failure("build fingerprint: the state is from a game module with other bytes (SHA-256 " +
                           to_hex(h.module_sha256).substr(0, 12) + ", this process loaded " +
                           to_hex(want.module_sha256).substr(0, 12) + ")");
  if (h.format != want.format)
    return Result::failure("state format " + std::to_string(h.format) + ", this build reads " +
                           std::to_string(want.format));
  if (h.guard != want.guard) return Result::failure("the state's stack guard constant is not this build's");
  if (h.raw_size != data.size() - kStateHeaderBytes)
    return Result::failure("raw size: the header says " + std::to_string(h.raw_size) + " bytes, the state carries " +
                           std::to_string(data.size() - kStateHeaderBytes));
  const std::span<const std::byte> b = data.subspan(kStateHeaderBytes);
  if (Sha256::of(b) != h.sha256) return Result::failure("SHA-256: the state's body does not match its header");
  body = b;
  if (header_out != nullptr) *header_out = h;
  return Result::success();
}

}  // namespace mpt::mp4
