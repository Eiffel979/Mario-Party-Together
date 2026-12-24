// The MP4 module's fixed stack-guard value (ADR 0014 rule 1).
//
// The module defines __security_cookie as this constant (src/security_cookie.cpp), so a /GS frame
// that a save state carries checks against the same value in every process. The host computes the
// same value from the build ID it expects and compares it with the loaded module's cookie at boot()
// (mp4_runtime.cpp), and every save state records it in its header (state_header.h). Header-only and
// constexpr: the module and the host compile the same function.
#pragma once

#include <cstdint>
#include <string_view>

namespace mpt::mp4 {

// The value the MSVC CRT and the Windows loader treat as "not set yet" (x64). A cookie equal to it, or
// to 0, would be replaced by a random one at load.
inline constexpr std::uint64_t kCrtDefaultCookie = 0x00002B992DDFA232ull;
// The CRT clears the top 16 bits of a random x64 cookie; the fixed one keeps that shape.
inline constexpr std::uint64_t kCookieMask = 0x0000FFFFFFFFFFFFull;
// XORed in when the build ID's bytes give one of the two forbidden values ("MPTGSD").
inline constexpr std::uint64_t kCookieAdjust = 0x00004D5054475344ull;

// The guard value for a build ID: the first 8 bytes of its digest (the 16 hex digits after the last
// '-', "mp4-<16 hex>" from build_id.cmake) with the top 16 bits cleared, moved away from 0 and the
// CRT default. An ID without 16 hex digits there (never written by build_id.cmake) falls back to the
// 64-bit FNV-1a of the whole ID, so the result is still a function of the ID alone.
constexpr std::uint64_t stack_guard_constant(std::string_view build_id) {
  const std::size_t dash = build_id.rfind('-');
  const std::string_view digest = dash == std::string_view::npos ? build_id : build_id.substr(dash + 1);
  std::uint64_t v = 0;
  bool hex = digest.size() >= 16;
  for (std::size_t i = 0; hex && i < 16; ++i) {
    const char c = digest[i];
    std::uint64_t d = 0;
    if (c >= '0' && c <= '9') {
      d = static_cast<std::uint64_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      d = static_cast<std::uint64_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      d = static_cast<std::uint64_t>(c - 'A' + 10);
    } else {
      hex = false;
    }
    v = (v << 4) | d;
  }
  if (!hex) {
    v = 0xcbf29ce484222325ull;
    for (const char c : build_id) {
      v ^= static_cast<unsigned char>(c);
      v *= 0x100000001b3ull;
    }
  }
  v &= kCookieMask;
  if (v == 0 || v == kCrtDefaultCookie) v ^= kCookieAdjust;
  return v;
}

static_assert(stack_guard_constant("mp4-0000000000000000") == kCookieAdjust);
static_assert(stack_guard_constant("mp4-00002b992ddfa232") == (kCrtDefaultCookie ^ kCookieAdjust));
static_assert(stack_guard_constant("mp4-ffff0123456789ab") == 0x00000123456789abull);

}  // namespace mpt::mp4
