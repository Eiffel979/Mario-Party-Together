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
  // IPv6 only: the interface a link-local (fe80::/10) address is on, so a LAN peer can be
  // answered on the interface it came from (qa A9, #153). 0 otherwise.
  std::uint32_t scope_id = 0;

  static NetAddress sim(std::uint32_t endpoint) {
    NetAddress a;
    for (int i = 0; i < 4; ++i) a.ip[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(endpoint >> (8 * i));
    return a;
  }

  std::uint32_t simEndpoint() const {
    std::uint32_t e = 0;
    for (int i = 0; i < 4; ++i) e |= static_cast<std::uint32_t>(ip[static_cast<std::size_t>(i)]) << (8 * i);
    return e;
  }

  // A canonical byte form (family, all 16 address bytes, port, scope id): keys for cookies and
  // tables.
  static constexpr std::size_t kBytesSize = 23;
  std::array<std::uint8_t, kBytesSize> bytes() const {
    std::array<std::uint8_t, kBytesSize> out{};
    out[0] = static_cast<std::uint8_t>(family);
    for (std::size_t i = 0; i < ip.size(); ++i) out[1 + i] = ip[i];
    out[17] = static_cast<std::uint8_t>(port & 0xFF);
    out[18] = static_cast<std::uint8_t>(port >> 8);
    for (std::size_t i = 0; i < 4; ++i) out[19 + i] = static_cast<std::uint8_t>(scope_id >> (8 * i));
    return out;
  }

  // The source a rate limit or a half-open cap counts against: the IPv4 address, the IPv6 /64,
  // or the sim endpoint; port and scope ignored (qa A2, #153).
  NetAddress source() const {
    NetAddress s;
    s.family = family;
    s.ip = ip;
    if (family == Family::ipv6) {
      for (std::size_t i = 8; i < ip.size(); ++i) s.ip[i] = 0;
    }
    return s;
  }

  friend bool operator==(const NetAddress&, const NetAddress&) = default;
};

}  // namespace mpt::net
