#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "mpt/net/candidates.h"
#include "mpt/net/lan_addresses.h"

using namespace mpt::net;

namespace {

struct Card {
  bool physical = true;
  bool gateway = true;
  std::uint32_t metric = 25;
};

LocalInterface card(std::vector<const char*> ips, Card c = {}) {
  LocalInterface i;
  i.up = true;
  i.physical = c.physical;
  i.has_gateway = c.gateway;
  i.metric = c.metric;
  for (const char* ip : ips) {
    const auto a = parseIpLiteral(ip);
    REQUIRE(a);
    i.addresses.push_back(*a);
  }
  return i;
}

std::vector<std::string> order(const std::vector<LocalInterface>& in) {
  std::vector<std::string> out;
  for (const NetAddress& a : orderLanAddresses(in)) {
    std::string s = formatAddress(a);
    out.push_back(s.substr(0, s.size() - 2));  // without ":0"
  }
  return out;
}
using List = std::vector<std::string>;

}  // namespace

TEST_CASE("LAN addresses: only of interfaces that are up, no loopback, no link-local") {
  auto down = card({"192.168.1.9"});
  down.up = false;
  auto loop = card({"10.9.9.9"});
  loop.loopback = true;
  CHECK(order({down, loop, card({"127.0.0.1", "::1", "169.254.3.4", "fe80::1", "0.0.0.0", "::", "224.0.0.1", "ff02::1",
                                 "255.255.255.255", "::ffff:192.0.2.1", "192.168.1.20", "fd00::20"})}) ==
        List{"192.168.1.20", "[fd00::20]"});
  CHECK(order({}).empty());
  // Each once, and neither port nor scope comes along.
  auto twice = card({"fd00::20", "fd00::20"});
  twice.addresses[0].scope_id = 7;
  twice.addresses[1].port = 9;
  const auto got = orderLanAddresses(std::vector<LocalInterface>{twice});
  REQUIRE(got.size() == 1);
  CHECK(got[0].scope_id == 0);
  CHECK(got[0].port == 0);
}

TEST_CASE("LAN addresses: VPN and virtual adapters do not hide the real one") {
  const auto home = card({"192.168.1.20", "fd00::20"}, {true, true, 50});
  const auto vpn = card({"10.8.0.2"}, {false, true, 1});              // all traffic goes through it
  const auto virtual_switch = card({"172.28.0.1"}, {false, false, 5});  // a virtual machine's
  const auto cable = card({"192.168.77.1"}, {true, false, 1});         // a real card without a router
  const List want{"192.168.1.20", "[fd00::20]", "10.8.0.2", "192.168.77.1", "172.28.0.1"};
  std::vector<LocalInterface> all{vpn, virtual_switch, cable, home};
  CHECK(order(all) == want);
  std::reverse(all.begin(), all.end());
  CHECK(order(all) == want);
  // A PC whose real card is behind a virtual switch has only virtual ones: the one with a router.
  CHECK(order({virtual_switch, card({"192.168.1.20"}, {false, true, 25})}) == List{"192.168.1.20", "172.28.0.1"});
}

TEST_CASE("LAN addresses: cable and wireless at once, the one the system prefers comes first") {
  const auto wifi = card({"192.168.1.31", "2001:db8::31"}, {true, true, 50});
  const auto cable = card({"2001:db8::30", "192.168.1.30"}, {true, true, 25});
  CHECK(order({wifi, cable}) == List{"192.168.1.30", "192.168.1.31", "[2001:db8::30]", "[2001:db8::31]"});
}

TEST_CASE("LAN addresses: this PC's own list keeps the rules") {
  // What it holds depends on the machine, so no address is printed here.
  const auto mine = listLanAddresses();
  MESSAGE("addresses found: " << mine.size());
  for (std::size_t i = 0; i < mine.size(); ++i) {
    CHECK(isHostAddress(mine[i]));
    CHECK(mine[i].port == 0);
    CHECK(mine[i].scope_id == 0);
    CHECK(std::count(mine.begin(), mine.end(), mine[i]) == 1);
  }
}
