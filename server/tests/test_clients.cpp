#include <doctest/doctest.h>

#include <optional>
#include <string>
#include <vector>

#include "mpt/net/candidates.h"
#include "mpt/server/clients.h"

using namespace mpt::server;

TEST_CASE("clients: the proxy's header is believed from loopback only") {
  const auto ip = [](const char* text) { return mpt::net::parseIpLiteral(text); };
  const std::vector<std::string> named = {"192.0.2.1"};
  for (const char* proxy : {"127.0.0.1", "127.9.9.9", "::1", "::ffff:127.0.0.1"}) CHECK(clientAddress(proxy, named) == ip("192.0.2.1"));
  for (const char* peer : {"198.51.100.7", "2001:db8::7", "10.0.0.7", "192.168.0.7", "fd00::7"}) {
    CHECK(clientAddress(peer, named) == ip(peer));
    CHECK(clientAddress(peer, std::vector<std::string>{"192.0.2.1", "192.0.2.2"}) == ip(peer));
    CHECK(clientAddress(peer, {}) == ip(peer));
  }
  CHECK(clientAddress("::ffff:198.51.100.7", named) == ip("198.51.100.7"));
  CHECK(clientAddress("127.0.0.1", {}) == ip("127.0.0.1"));
  CHECK(clientAddress("127.0.0.1", std::vector<std::string>{"192.0.2.1", "192.0.2.1"}) == std::nullopt);
  CHECK(clientAddress("", named) == std::nullopt);
}

TEST_CASE("clients: connections count per IPv4 address and IPv6 /64") {
  ConnectionLimit limit(2, true);
  CHECK(limit.enter("2001:db8:1:2::1"));
  CHECK(limit.enter("2001:db8:1:2:ffff::2"));
  CHECK_FALSE(limit.enter("2001:db8:1:2::3"));
  CHECK(limit.enter("2001:db8:1:3::1"));
  limit.leave("2001:db8:1:2::3");
  CHECK_FALSE(limit.enter("2001:db8:1:2::3"));  // a refused one frees no place
  limit.leave("2001:db8:1:2::3");
  limit.leave("2001:db8:1:2::1");
  CHECK(limit.enter("2001:db8:1:2::4"));

  CHECK(limit.enter("192.0.2.1"));
  CHECK(limit.enter("::ffff:192.0.2.1"));
  CHECK_FALSE(limit.enter("192.0.2.1"));
  CHECK(limit.enter("192.0.2.2"));

  for (int i = 0; i < 10; ++i) CHECK(limit.enter("127.0.0.1"));  // the proxy
  ConnectionLimit direct(1, false);
  CHECK(direct.enter("127.0.0.1"));
  CHECK_FALSE(direct.enter("127.0.0.1"));
}
