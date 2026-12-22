#include <doctest/doctest.h>

#include <cstdint>

#include "mpt/net/rate_limit.h"

using namespace mpt::net;

namespace {

NetAddress v4(std::uint8_t last, std::uint16_t port) {
  NetAddress a;
  a.family = NetAddress::Family::ipv4;
  a.ip = {198, 51, 100, last};
  a.port = port;
  return a;
}

NetAddress v6(std::uint8_t net_byte, std::uint8_t host_byte, std::uint16_t port, std::uint32_t scope = 0) {
  NetAddress a;
  a.family = NetAddress::Family::ipv6;
  a.ip = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, net_byte, 0, 0, 0, 0, 0, 0, 0, host_byte};
  a.port = port;
  a.scope_id = scope;
  return a;
}

}  // namespace

TEST_CASE("a source spends its burst, then one token per interval") {
  RateLimiter limit(3, 1000);
  for (int i = 0; i < 3; ++i) CHECK(limit.take(v4(1, 1000), 0));
  CHECK_FALSE(limit.allows(v4(1, 1000), 0));
  CHECK_FALSE(limit.take(v4(1, 1000), 999));
  CHECK(limit.take(v4(1, 1000), 1000));
  CHECK_FALSE(limit.take(v4(1, 1000), 1500));
  // Refill stops at the burst.
  for (int i = 0; i < 3; ++i) CHECK(limit.take(v4(1, 1000), 1'000'000));
  CHECK_FALSE(limit.take(v4(1, 1000), 1'000'000));
  // A clock that goes backwards refills nothing.
  CHECK_FALSE(limit.take(v4(1, 1000), 0));
}

TEST_CASE("sources are IPv4 addresses and IPv6 /64s, whatever the port (qa A2)") {
  RateLimiter limit(1, 1'000'000);
  CHECK(limit.take(v4(1, 1000), 0));
  CHECK_FALSE(limit.take(v4(1, 2000), 0));  // another port of the same address
  CHECK(limit.take(v4(2, 1000), 0));
  CHECK(limit.take(v6(1, 1, 1000), 0));
  CHECK_FALSE(limit.take(v6(1, 2, 3000), 0));     // same /64, another host
  CHECK_FALSE(limit.take(v6(1, 3, 1000, 7), 0));  // and another interface
  CHECK(limit.take(v6(2, 1, 1000), 0));           // another /64
  CHECK(v6(1, 2, 3000).source() == v6(1, 9, 1, 4).source());
}

TEST_CASE("the table of sources stays bounded") {
  RateLimiter limit(1, 1'000'000, 4);
  for (std::uint8_t i = 0; i < 4; ++i) CHECK(limit.take(v4(i, 1), i));
  CHECK(limit.tracked() == 4);
  // Full: the least recently used is forgotten (its bucket starts full again).
  CHECK(limit.take(v4(10, 1), 10));
  CHECK(limit.tracked() == 4);
  CHECK(limit.take(v4(0, 1), 11));
  CHECK_FALSE(limit.take(v4(3, 1), 12));  // still tracked, still empty
  // Using a source makes it the most recently used: 2 goes next, not 3.
  CHECK(limit.take(v4(20, 1), 13));
  CHECK(limit.tracked() == 4);
  CHECK_FALSE(limit.take(v4(3, 1), 14));
  CHECK(limit.take(v4(2, 1), 15));  // forgotten, so full again
}

TEST_CASE("a full table forgets a source in constant time (#159 A1)") {
  RateLimiter limit(1, 1'000'000);
  std::uint64_t t = 0;
  for (std::uint32_t i = 0; i < 3 * RateLimiter::kDefaultMaxSources; ++i) {
    NetAddress a = v4(static_cast<std::uint8_t>(i), 1);
    a.ip[1] = static_cast<std::uint8_t>(i >> 8);
    a.ip[2] = static_cast<std::uint8_t>(i >> 16);
    CHECK(limit.take(a, ++t));
  }
  CHECK(limit.tracked() == RateLimiter::kDefaultMaxSources);
}

TEST_CASE("the canonical address bytes include the IPv6 scope id (qa A9)") {
  CHECK_FALSE(v6(1, 1, 1000, 1) == v6(1, 1, 1000, 2));
  CHECK(v6(1, 1, 1000, 1).bytes() != v6(1, 1, 1000, 2).bytes());
}
