#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "mpt/net/candidates.h"
#include "mpt/net/stun_client.h"

using namespace mpt::net;

namespace {

std::string fmt(const char* literal, std::uint16_t port = 1) {
  auto a = parseIpLiteral(literal);
  REQUIRE(a);
  a->port = port;
  return formatAddress(*a);
}

}  // namespace

TEST_CASE("IPv4 literals parse strictly") {
  const auto a = parseIpLiteral("203.0.113.5");
  REQUIRE(a);
  CHECK(a->family == NetAddress::Family::ipv4);
  CHECK(a->ip[0] == 203);
  CHECK(a->ip[3] == 5);
  for (const char* bad : {"203.0.113", "203.0.113.5.1", "256.0.0.1", "01.2.3.4", "1.2.3.4 ", "1..2.3", "a.b.c.d", ""}) {
    CHECK_MESSAGE(!parseIpLiteral(bad), bad);
  }
}

TEST_CASE("candidates: addresses no peer can have are refused, and local ones are known") {
  for (const char* bad : {"0.0.0.0", "0.1.2.3", "224.0.0.1", "239.255.255.250", "255.255.255.255", "::", "ff02::1",
                          "::ffff:c000:201", "::ffff:192.0.2.1", "2001:db8::192.0.2.1", "", "rooms.example"}) {
    CHECK_MESSAGE(!parseCandidateIp(bad), bad);
  }
  for (const char* local : {"10.0.0.1", "127.0.0.1", "172.16.0.1", "172.31.255.255", "192.168.1.1", "169.254.1.1", "::1",
                            "fc00::1", "fdff::1", "fe80::1", "febf::1"}) {
    CAPTURE(local);
    REQUIRE(parseCandidateIp(local));
    CHECK(isLocalAddress(*parseCandidateIp(local)));
  }
  for (const char* wide : {"192.0.2.1", "172.15.0.1", "172.32.0.1", "192.169.0.1", "169.253.0.1", "2001:db8::1", "::2",
                           "fec0::1", "fb00::1", "::fffe:c000:201"}) {
    CAPTURE(wide);
    REQUIRE(parseCandidateIp(wide));
    CHECK_FALSE(isLocalAddress(*parseCandidateIp(wide)));
  }
}

TEST_CASE("isHostAddress: what another PC may reach") {
  for (const char* good : {"1.0.0.1", "10.0.0.1", "100.64.0.1", "126.1.1.1", "128.0.0.1", "169.253.0.1", "169.255.0.1",
                           "192.168.1.1", "203.0.113.5", "223.255.255.1", "::2", "1::1", "2001:db8::1", "fd00::1",
                           "fe00::1", "fec0::1", "::fffe:c000:201"}) {
    CAPTURE(good);
    CHECK(isHostAddress(*parseIpLiteral(good)));
  }
  for (const char* bad : {"0.0.0.0", "0.1.2.3", "127.0.0.1", "127.9.9.9", "169.254.0.1", "224.0.0.1", "240.0.0.1",
                          "255.255.255.255", "::", "::1", "fe80::1", "febf::1", "ff02::1", "::ffff:192.0.2.1"}) {
    CAPTURE(bad);
    CHECK_FALSE(isHostAddress(*parseIpLiteral(bad)));
  }
  CHECK_FALSE(isHostAddress(NetAddress::sim(0x01020304)));
}

TEST_CASE("IPv6 literals parse with :: and a dotted tail, and format in RFC 5952 short form") {
  CHECK(fmt("2001:db8::1") == "[2001:db8::1]:1");
  CHECK(fmt("2001:0db8:0000:0000:0000:0000:0000:0001") == "[2001:db8::1]:1");
  CHECK(fmt("::") == "[::]:1");
  CHECK(fmt("::1") == "[::1]:1");
  CHECK(fmt("fe80::") == "[fe80::]:1");
  CHECK(fmt("2001:db8:0:0:1:0:0:1") == "[2001:db8::1:0:0:1]:1");  // the first of two equal runs
  CHECK(fmt("2001:db8:0:1:1:1:1:1") == "[2001:db8:0:1:1:1:1:1]:1");  // one zero group stays
  CHECK(fmt("::ffff:192.0.2.1") == "[::ffff:c000:201]:1");
  CHECK(fmt("1:2:3:4:5:6:7:8") == "[1:2:3:4:5:6:7:8]:1");
  for (const char* bad : {"1:2:3:4:5:6:7", "1:2:3:4:5:6:7:8:9", "1::2::3", ":1:2:3:4:5:6:7", "1:2:3:4:5:6:7:",
                          "12345::", "g::1", "1:2:3:4:5:6:7::8", "::1.2.3", "1:2:3:4:5:6:7:1.2.3.4"}) {
    CHECK_MESSAGE(!parseIpLiteral(bad), bad);
  }
}

TEST_CASE("manual candidates: host and port as the user types them") {
  auto hp = parseHostPort("203.0.113.5:40000");
  REQUIRE(hp);
  REQUIRE(hp->literal);
  CHECK(hp->literal->port == 40000);
  CHECK(formatAddress(*hp->literal) == "203.0.113.5:40000");

  hp = parseHostPort("[2001:db8::1]:3478");
  REQUIRE(hp);
  REQUIRE(hp->literal);
  CHECK(hp->literal->family == NetAddress::Family::ipv6);
  CHECK(hp->host == "2001:db8::1");

  hp = parseHostPort("stun.example.org:3478");  // a name: the resolver looks it up
  REQUIRE(hp);
  CHECK_FALSE(hp->literal);
  CHECK(hp->host == "stun.example.org");
  CHECK(hp->port == 3478);

  for (const char* bad : {"203.0.113.5", "203.0.113.5:0", "203.0.113.5:65536", "203.0.113.5:080", "2001:db8::1:3478",
                          "[2001:db8::1]", "[203.0.113.5]:1", "[::1]3478", "-bad.example:1", "a..b:1", "bad_name:1",
                          "host.example.:1", ":1", "x:"}) {
    CHECK_MESSAGE(!parseHostPort(bad), bad);
  }
  for (auto server : kDefaultStunServers) {
    const auto d = parseHostPort(server);
    REQUIRE(d);
    CHECK_FALSE(d->literal);
  }
}

TEST_CASE("at most 4 candidates per side, without repeats, earliest first") {
  std::vector<Candidate> list;
  auto c = [](CandidateKind k, std::uint8_t last, std::uint16_t port) {
    auto a = parseIpLiteral("198.51.100.1");
    a->ip[3] = last;
    a->port = port;
    return Candidate{k, *a};
  };
  CHECK(addCandidate(list, c(CandidateKind::upnp, 1, 1000)));
  CHECK_FALSE(addCandidate(list, c(CandidateKind::server_reflexive, 1, 1000)));  // same address
  CHECK(addCandidate(list, c(CandidateKind::server_reflexive, 1, 1001)));
  CHECK(addCandidate(list, c(CandidateKind::manual, 2, 1000)));
  CHECK(addCandidate(list, c(CandidateKind::lan, 3, 1000)));
  CHECK_FALSE(addCandidate(list, c(CandidateKind::manual, 4, 1000)));
  REQUIRE(list.size() == kMaxCandidates);
  CHECK(list[0].kind == CandidateKind::upnp);
}
