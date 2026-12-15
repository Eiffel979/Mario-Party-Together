#pragma once

// A peer's transport address: IPv4, IPv6, or a network-simulator endpoint (tests).

#include <array>
#include <cstddef>
#include <cstdint>

namespace mpt::net {

struct NetAddress {
  enum class Family : std::uint8_t { sim = 0, ipv4 = 4, ipv6 = 6 };

  Family family = Family::sim;
  std::array<std::uint8_t, 16> ip{};  // IPv4 in the first 4 bytes; a sim endpoint id in the first 4, little-endian
  std::uint16_t port = 0;

  static NetAddress sim(std::uint32_t endpoint) {
    NetAddress a;
    for (int i = 0; i < 4; ++i) a.ip[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(endpoint >> (8 * i));
    return a;
  }

  // A canonical byte form (family, all 16 address bytes, port): keys for cookies and tables.
  std::array<std::uint8_t, 19> bytes() const {
    std::array<std::uint8_t, 19> out{};
    out[0] = static_cast<std::uint8_t>(family);
    for (std::size_t i = 0; i < ip.size(); ++i) out[1 + i] = ip[i];
    out[17] = static_cast<std::uint8_t>(port & 0xFF);
    out[18] = static_cast<std::uint8_t>(port >> 8);
    return out;
  }

  friend bool operator==(const NetAddress&, const NetAddress&) = default;
};

}  // namespace mpt::net
