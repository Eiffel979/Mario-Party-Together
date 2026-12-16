#pragma once

// STUN Binding (RFC 8489) for the server-reflexive candidate and the NAT-type check (ADR 0015
// §4.1, §4.3, P2-37). Only what a client needs: it encodes a Binding request and parses Binding
// responses. It never trusts the bytes (§2.4) and is in the wire fuzz target.
//
// A request carries no attributes: no SOFTWARE (it would tell every STUN server our version), no
// credentials (public STUN servers answer Binding without them) and no FINGERPRINT (the server
// does not multiplex). A response is accepted only if:
//   - the header is STUN's: top two bits 0, the magic cookie, a length that is a multiple of 4
//     and matches the datagram;
//   - it is a Binding success (0x0101) or error (0x0111) response;
//   - its attributes fit exactly, each padded to 4 bytes;
//   - it has no unknown comprehension-required attribute (type below 0x8000, RFC 8489 §6.3.4);
//   - a FINGERPRINT, if present, is the last attribute and its CRC-32 matches (§14.7);
//   - an address attribute is IPv4 (8 bytes) or IPv6 (20 bytes).
// Attributes after MESSAGE-INTEGRITY other than FINGERPRINT are ignored (§14.5); integrity itself
// is not checked, as no credentials were sent. Only the first of a repeated attribute counts.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mpt/net/address.h"

namespace mpt::net::wire::stun {

inline constexpr std::uint32_t kMagicCookie = 0x2112A442;
inline constexpr std::size_t kHeaderSize = 20;
inline constexpr std::uint16_t kBindingRequest = 0x0001;
inline constexpr std::uint16_t kBindingSuccess = 0x0101;
inline constexpr std::uint16_t kBindingError = 0x0111;

namespace attr {
inline constexpr std::uint16_t kMappedAddress = 0x0001;
inline constexpr std::uint16_t kUsername = 0x0006;
inline constexpr std::uint16_t kMessageIntegrity = 0x0008;
inline constexpr std::uint16_t kErrorCode = 0x0009;
inline constexpr std::uint16_t kUnknownAttributes = 0x000A;
inline constexpr std::uint16_t kRealm = 0x0014;
inline constexpr std::uint16_t kNonce = 0x0015;
inline constexpr std::uint16_t kMessageIntegritySha256 = 0x001C;
inline constexpr std::uint16_t kPasswordAlgorithm = 0x001D;
inline constexpr std::uint16_t kUserhash = 0x001E;
inline constexpr std::uint16_t kXorMappedAddress = 0x0020;
inline constexpr std::uint16_t kFingerprint = 0x8028;
}  // namespace attr

using TransactionId = std::array<std::uint8_t, 12>;

// The 20-byte Binding request.
std::vector<std::byte> encodeBindingRequest(const TransactionId& id);

struct BindingResponse {
  TransactionId id{};
  bool success = false;               // false: an error response
  std::optional<NetAddress> mapped;   // XOR-MAPPED-ADDRESS, else MAPPED-ADDRESS (success only)
  std::uint16_t error_code = 0;       // 300-699 (error only; 0 if it carried none)
};

// nullopt unless the datagram is exactly one acceptable Binding response (see the top).
std::optional<BindingResponse> parseBindingResponse(std::span<const std::byte> datagram);

// The transaction ID of anything that looks like a STUN message (20 bytes or more), for
// matching before the full parse.
std::optional<TransactionId> transactionIdOf(std::span<const std::byte> datagram);

// CRC-32 (ISO-HDLC, as in zlib) for FINGERPRINT.
std::uint32_t crc32(std::span<const std::byte> data);

}  // namespace mpt::net::wire::stun
