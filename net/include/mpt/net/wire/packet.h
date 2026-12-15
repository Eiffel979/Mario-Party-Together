#pragma once

// Outer datagram framing (ADR 0015 §2.1). Every datagram on the game socket is either ours
// (this framing), a STUN message (RFC 8489) or junk, and junk is dropped before any parsing.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace mpt::net::wire {

inline constexpr std::size_t kMaxDatagram = 1200;
inline constexpr std::size_t kOuterHeaderSize = 16;  // magic 2, wire_version 1, type 1, conn_id 4, seq 8
inline constexpr std::size_t kTagSize = 16;          // Poly1305
// ADR 0015 §2.1 (R15-8): header 16 + body at most 1168 + tag 16 = 1200. For a data packet the
// "body" is the encrypted inner payload, so its plaintext is at most kMaxBody bytes.
inline constexpr std::size_t kMaxBody = kMaxDatagram - kOuterHeaderSize - kTagSize;  // 1168
inline constexpr std::size_t kMaxSealedBody = kMaxBody + kTagSize;                    // 1184
inline constexpr std::uint8_t kMagic0 = 0x4D;  // 'M'
inline constexpr std::uint8_t kMagic1 = 0x54;  // 'T'
inline constexpr std::uint8_t kWireVersion = 1;

enum class PacketType : std::uint8_t {
  hs_init = 1,
  hs_cookie = 2,
  hs_resp = 3,
  data = 4,
  punch = 5,
  version_refused = 6,
};

// Fixed body sizes of the handshake-family packets (ADR 0015 §1.2). hs_init is the largest, so
// no reply is larger than the request it answers.
inline constexpr std::size_t kHsInitBody = 128;
inline constexpr std::size_t kHsCookieBody = 16 + 32;  // cookie, initiator's ephemeral key echoed
inline constexpr std::size_t kHsRespBody = 32 + 4 + kTagSize;  // e, encrypted responder conn_id
inline constexpr std::size_t kPunchBody = 16;                  // punch_token
inline constexpr std::size_t kVersionRefusedBody = 1;          // the host's wire_version
inline constexpr std::size_t kMinDataBody = 12 + kTagSize;     // ack u64, ack_bits u32, tag

struct OuterHeader {
  std::uint8_t wire_version = kWireVersion;
  PacketType type = PacketType::data;
  std::uint32_t conn_id = 0;
  std::uint64_t seq = 0;
};

enum class DatagramKind { ours, stun, junk };

// Tells the three apart from the first bytes only.
DatagramKind classifyDatagram(std::span<const std::byte> datagram);

struct ParsedDatagram {
  OuterHeader header;
  std::span<const std::byte> header_bytes;  // the 16 cleartext bytes: AEAD associated data
  std::span<const std::byte> body;          // everything after the header (a data packet's tag included)
};

// Parses the outer framing. Returns nullopt for anything that is not exactly well-formed: wrong
// magic, unknown type, a datagram over kMaxDatagram, or a body whose size is wrong for its type
// (fixed sizes for the handshake family, at least kMinDataBody for data). The wire_version is
// returned as found; deciding on a mismatch is the caller's (version_refused).
std::optional<ParsedDatagram> parseDatagram(std::span<const std::byte> datagram);

// Appends the 16-byte header.
void writeOuterHeader(const OuterHeader& header, std::vector<std::byte>& out);

}  // namespace mpt::net::wire
