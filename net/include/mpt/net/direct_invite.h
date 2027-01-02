#pragma once

// The direct invite (ADR 0015, amendment for P2-60, item 2): one text that lets a player join without
// the room service. It holds the host's addresses, so it is shown only when the host asks and never
// goes into a log.
//
// Text: "MPT", then Crockford's base 32 (the alphabet of the room codes) of these bytes:
//   version u8 (1), shape u8, one or two addresses {4 or 16 bytes, port u16 little-endian},
//   the host's static key (32), and the first 4 bytes of the SHA-256 of everything before them.
// shape: bit 0 the first address is IPv6, bit 1 there is a second one, bit 2 that one is IPv6.
// Each address has its own port: a router may have opened another one (UPnP) than this PC's.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/net/address.h"
#include "mpt/net/crypto/noise.h"

namespace mpt::net {

struct DirectInvite {
  std::vector<NetAddress> addresses;  // 1 or 2, scope_id 0; they may differ in the port only
  crypto::Key32 host_key{};
  friend bool operator==(const DirectInvite&, const DirectInvite&) = default;
};

// Two IPv6 addresses. The screens allow 200. Addresses are numbers only: whoever makes an invite looks
// a typed name up first.
inline constexpr std::size_t kMaxDirectInviteText = 122;
// A pasted text longer than this is not looked at.
inline constexpr std::size_t kMaxDirectInviteInput = 1024;

// Empty if it cannot be one: no address or more than two, the same one twice, a port of 0,
// an address that isHostAddress() refuses, or an all-zero key.
std::string encodeDirectInvite(const DirectInvite& invite);

// What encodeDirectInvite() wrote, or nullopt; safe for any bytes. Case does not matter. Spaces, line
// breaks, hyphens and the invisible characters that come with pasting are skipped, and O, I and L
// are read as 0, 1 and 1.
std::optional<DirectInvite> decodeDirectInvite(std::string_view text);

}  // namespace mpt::net
