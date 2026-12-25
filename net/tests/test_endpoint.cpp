#include <doctest/doctest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <variant>
#include <vector>

#include "mpt/net/endpoint.h"
#include "mpt/net/sim/network_sim.h"
#include "mpt/net/wire/packet.h"

using namespace mpt::net;
using namespace mpt::net::sim;

namespace {

constexpr std::uint16_t kAppType = 0x0101;
constexpr std::uint64_t kTickUs = 16 * kMillisecond;

std::vector<std::byte> text(std::string_view s) {
  const auto b = std::as_bytes(std::span(s.data(), s.size()));
  return {b.begin(), b.end()};
}

template <typename T>
std::vector<T> eventsOf(const std::vector<EndpointEvent>& events) {
  std::vector<T> out;
  for (const auto& e : events) {
    if (const T* t = std::get_if<T>(&e)) out.push_back(*t);
  }
  return out;
}

struct Peer {
  Peer(NetworkSim& net) : ep_id(net.addEndpoint()), socket(net, ep_id), endpoint(socket) {}
  EndpointId ep_id;
  SimSocket socket;
  Endpoint endpoint;
  std::vector<EndpointEvent> events;

  NetAddress address() const { return socket.address(); }
  void poll(std::uint64_t now) {
    for (auto& e : endpoint.poll(now)) events.push_back(std::move(e));
  }
  template <typename T>
  std::vector<T> take() {
    std::vector<T> out;
    std::vector<EndpointEvent> rest;
    for (auto& e : events) {
      if (T* t = std::get_if<T>(&e)) {
        out.push_back(std::move(*t));
      } else {
        rest.push_back(std::move(e));
      }
    }
    events = std::move(rest);
    return out;
  }
};

void run(NetworkSim& net, std::vector<Peer*> peers, std::uint64_t duration_us) {
  const std::uint64_t end = net.now() + duration_us;
  while (net.now() < end) {
    net.advanceBy(kTickUs);
    for (Peer* p : peers) p->poll(net.now());
  }
}

}  // namespace

TEST_CASE("a joiner connects to a host over o2 and they exchange messages both ways") {
  REQUIRE(crypto::initialize());
  NetworkSim net(11);
  net.setDefaultProfile(*profileByName("o2"));
  Peer host(net), joiner(net);
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);

  const ConnectionId jid = joiner.endpoint.connect(host.address(), keys.public_key, net.now());
  run(net, {&host, &joiner}, 2 * kSecond);
  auto jc = joiner.take<EvConnected>();
  auto hc = host.take<EvConnected>();
  REQUIRE(jc.size() == 1);
  REQUIRE(hc.size() == 1);
  CHECK(jc[0].id == jid);
  CHECK_FALSE(jc[0].incoming);
  CHECK(hc[0].incoming);
  CHECK(hc[0].remote == joiner.address());

  for (int i = 0; i < 50; ++i) {
    REQUIRE(joiner.endpoint.sendReliable(jid, kAppType, text("to host")));
    REQUIRE(host.endpoint.sendReliable(hc[0].id, kAppType, text("to joiner")));
  }
  run(net, {&host, &joiner}, 3 * kSecond);
  auto hm = host.take<EvMessage>();
  auto jm = joiner.take<EvMessage>();
  CHECK(hm.size() == 50);
  CHECK(jm.size() == 50);
  for (const auto& m : hm) CHECK(m.message.body == text("to host"));

  joiner.endpoint.close(jid, CloseReason::normal);
  run(net, {&host, &joiner}, 1 * kSecond);
  auto jclosed = joiner.take<EvClosed>();
  REQUIRE(jclosed.size() == 1);
  CHECK_FALSE(jclosed[0].by_peer);
  auto hclosed = host.take<EvClosed>();
  REQUIRE(hclosed.size() == 1);  // the Close got through, or the host noticed silence later
  CHECK(hclosed[0].by_peer);
  CHECK(hclosed[0].reason == CloseReason::normal);
  CHECK(host.endpoint.connectionCount() == 0);
  CHECK(joiner.endpoint.connectionCount() == 0);
}

TEST_CASE("joiners connect over very long one-way delays (qa A1)") {
  REQUIRE(crypto::initialize());
  for (std::uint32_t one_way_ms : {300u, 400u}) {
    CAPTURE(one_way_ms);
    NetworkSim net(21 + one_way_ms);
    LinkProfile slow;
    slow.latency_us = one_way_ms * 1000;
    net.setDefaultProfile(slow);
    Peer host(net), joiner(net);
    const auto keys = crypto::generateKeyPair();
    host.endpoint.listen(keys);
    const ConnectionId id = joiner.endpoint.connect(host.address(), keys.public_key, net.now());
    run(net, {&host, &joiner}, 6 * kSecond);
    CHECK(joiner.take<EvConnectFailed>().empty());
    auto jc = joiner.take<EvConnected>();
    auto hc = host.take<EvConnected>();
    REQUIRE(jc.size() == 1);
    REQUIRE(hc.size() == 1);
    REQUIRE(joiner.endpoint.sendReliable(id, kAppType, text("far away")));
    run(net, {&host, &joiner}, 2 * kSecond);
    auto got = host.take<EvMessage>();
    REQUIRE(got.size() == 1);
    CHECK(got[0].message.body == text("far away"));
    CHECK(host.take<EvClosed>().empty());
    CHECK(joiner.take<EvClosed>().empty());
  }
}

TEST_CASE("a host accepts four joiners in a star") {
  REQUIRE(crypto::initialize());
  NetworkSim net(12);
  net.setDefaultProfile(*profileByName("o6"));
  Peer host(net);
  std::vector<std::unique_ptr<Peer>> joiners;
  for (int i = 0; i < 4; ++i) joiners.push_back(std::make_unique<Peer>(net));
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);
  std::vector<Peer*> all{&host};
  std::vector<ConnectionId> ids;
  for (auto& j : joiners) {
    ids.push_back(j->endpoint.connect(host.address(), keys.public_key, net.now()));
    all.push_back(j.get());
  }
  run(net, all, 3 * kSecond);
  CHECK(host.take<EvConnected>().size() == 4);
  CHECK(host.endpoint.connectionCount() == 4);
  for (std::size_t i = 0; i < joiners.size(); ++i) {
    REQUIRE(joiners[i]->take<EvConnected>().size() == 1);
    REQUIRE(joiners[i]->endpoint.sendReliable(ids[i], kAppType, text("hello")));
  }
  run(net, all, 2 * kSecond);
  CHECK(host.take<EvMessage>().size() == 4);
}

TEST_CASE("connecting with the wrong host key fails after the handshake timeout") {
  REQUIRE(crypto::initialize());
  NetworkSim net(13);
  Peer host(net), joiner(net);
  host.endpoint.listen(crypto::generateKeyPair());
  const ConnectionId id = joiner.endpoint.connect(host.address(), crypto::generateKeyPair().public_key, net.now());
  run(net, {&host, &joiner}, Endpoint::kHandshakeTimeoutUs - kSecond);
  CHECK(joiner.take<EvConnectFailed>().empty());
  run(net, {&host, &joiner}, 2 * kSecond);
  auto failed = joiner.take<EvConnectFailed>();
  REQUIRE(failed.size() == 1);
  CHECK(failed[0].id == id);
  CHECK(failed[0].reason == ConnectFailure::timeout);
  CHECK(host.endpoint.connectionCount() == 0);
  CHECK(host.take<EvConnected>().empty());
}

TEST_CASE("a host that stops accepting answers no new handshakes") {
  REQUIRE(crypto::initialize());
  NetworkSim net(14);
  Peer host(net), joiner(net);
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);
  host.endpoint.setAccepting(false);
  joiner.endpoint.connect(host.address(), keys.public_key, net.now());
  run(net, {&host, &joiner}, Endpoint::kHandshakeTimeoutUs + kSecond);
  CHECK(joiner.take<EvConnectFailed>().size() == 1);
}

TEST_CASE("a peer that goes silent is closed with timeout after 10 s") {
  REQUIRE(crypto::initialize());
  NetworkSim net(15);
  Peer host(net), joiner(net);
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);
  joiner.endpoint.connect(host.address(), keys.public_key, net.now());
  run(net, {&host, &joiner}, 1 * kSecond);
  REQUIRE(host.take<EvConnected>().size() == 1);
  net.disconnect(joiner.ep_id);
  run(net, {&host, &joiner}, ReliableLink::kPeerLostUs - 2 * kSecond);
  CHECK(host.take<EvClosed>().empty());
  run(net, {&host, &joiner}, 3 * kSecond);
  auto closed = host.take<EvClosed>();
  REQUIRE(closed.size() == 1);
  CHECK(closed[0].reason == CloseReason::timeout);
  CHECK_FALSE(closed[0].by_peer);
}

TEST_CASE("hole punching finds the candidate that answers and ignores wrong tokens") {
  NetworkSim net(16);
  net.setDefaultProfile(*profileByName("o2"));
  Peer a(net), b(net), stranger(net);
  const PunchToken token{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
  const PunchToken other{9};
  const NetAddress dead = NetAddress::sim(999);  // an unreachable candidate

  std::vector<NetAddress> a_candidates{dead, b.address()};
  std::vector<NetAddress> b_candidates{a.address()};
  REQUIRE(a.endpoint.startPunch(token, a_candidates, net.now()));
  REQUIRE(b.endpoint.startPunch(token, b_candidates, net.now()));
  REQUIRE(stranger.endpoint.startPunch(other, b_candidates, net.now()));  // the wrong token at a
  run(net, {&a, &b, &stranger}, 2 * kSecond);
  auto pa = a.take<EvPunched>();
  auto pb = b.take<EvPunched>();
  REQUIRE(pa.size() == 1);
  REQUIRE(pb.size() == 1);
  CHECK(pa[0].remote == b.address());
  CHECK(pb[0].remote == a.address());
  CHECK(pa[0].token == token);
  run(net, {&a, &b, &stranger}, Endpoint::kPunchTimeoutUs);
  CHECK(stranger.take<EvPunched>().empty());
  CHECK(stranger.take<EvPunchFailed>().size() == 1);
}

PunchToken numbered(std::uint8_t n) { return PunchToken{n, 0xAA}; }

// Starts punches 1..count towards a different dead address each; all must be taken.
void fill(Endpoint& e, std::size_t count, std::uint64_t now) {
  for (std::uint8_t i = 1; i <= count; ++i) {
    const std::vector<NetAddress> dead{NetAddress::sim(1000u + i)};
    REQUIRE(e.startPunch(numbered(i), dead, now));
  }
}

TEST_CASE("punch limit: 16 run at once, a new one is refused and the others go on (#205)") {
  NetworkSim net(20);
  Peer host(net), joiner(net);
  const std::vector<NetAddress> to_joiner{joiner.address()}, to_host{host.address()};
  const PunchToken late = numbered(100);
  REQUIRE(Endpoint::kMaxPunches == 16);
  REQUIRE(host.endpoint.startPunch(numbered(50), to_joiner, net.now()));
  fill(host.endpoint, 15, net.now());
  const std::vector<NetAddress> elsewhere{NetAddress::sim(2000)};
  CHECK_FALSE(host.endpoint.startPunch(late, elsewhere, net.now()));
  CHECK(host.endpoint.startPunch(numbered(3), elsewhere, net.now()));  // one of the 16 starting over

  SUBCASE("free after success") {
    REQUIRE(joiner.endpoint.startPunch(numbered(50), to_host, net.now()));
    run(net, {&host, &joiner}, kSecond);
    REQUIRE(host.take<EvPunched>().size() == 1);  // the refusal did not disturb it
    CHECK(host.endpoint.startPunch(late, elsewhere, net.now()));
    CHECK_FALSE(host.endpoint.startPunch(numbered(101), to_joiner, net.now()));
  }
  SUBCASE("free after the timeout") {
    run(net, {&host}, Endpoint::kPunchTimeoutUs - kSecond);
    CHECK_FALSE(host.endpoint.startPunch(late, elsewhere, net.now()));
    run(net, {&host}, 2 * kSecond);
    const auto failed = host.take<EvPunchFailed>();
    CHECK(failed.size() == 16);
    for (const auto& e : failed) CHECK(e.token != late);  // a refused punch has no event
    fill(host.endpoint, 16, net.now());
    CHECK_FALSE(host.endpoint.startPunch(late, elsewhere, net.now()));
  }
  SUBCASE("free after a cancel") {
    host.endpoint.stopPunch(late);  // never started: frees nothing
    CHECK_FALSE(host.endpoint.startPunch(late, elsewhere, net.now()));
    host.endpoint.stopPunch(numbered(7));
    CHECK(host.endpoint.startPunch(late, elsewhere, net.now()));
    CHECK_FALSE(host.endpoint.startPunch(numbered(101), to_joiner, net.now()));
  }
}

TEST_CASE("punch limit: 2 for one joiner, known by a shared candidate (#205)") {
  NetworkSim net(21);
  Peer host(net), joiner(net);
  const auto at = [](std::uint8_t last, std::uint16_t port) {
    NetAddress a;
    a.family = NetAddress::Family::ipv4;
    a.ip = {192, 0, 2, last};
    a.port = port;
    return a;
  };
  using List = std::vector<NetAddress>;
  const auto start = [&](std::uint8_t token, const List& candidates) {
    return host.endpoint.startPunch(numbered(token), candidates, net.now());
  };
  // The same player joins again and again: a new token each time, one candidate stays the same.
  REQUIRE(start(1, {at(1, 4000), at(9, 1)}));
  REQUIRE(start(2, {at(9, 2), at(1, 4000)}));
  CHECK_FALSE(start(3, {at(9, 3), at(1, 4000)}));
  CHECK(start(2, {at(1, 4000)}));  // starting over does not count twice
  // Others behind the same router have other ports.
  for (std::uint8_t i = 0; i < 4; ++i) CHECK(start(static_cast<std::uint8_t>(10 + i), {at(1, static_cast<std::uint16_t>(5000 + i))}));

  SUBCASE("free after a cancel") {
    host.endpoint.stopPunch(numbered(1));
    CHECK(start(3, {at(1, 4000)}));
    CHECK_FALSE(start(4, {at(1, 4000)}));
  }
  SUBCASE("a refused restart leaves the running punch alone") {
    REQUIRE(start(5, {joiner.address()}));
    CHECK_FALSE(start(5, {at(1, 4000)}));
    const List to_host{host.address()};
    REQUIRE(joiner.endpoint.startPunch(numbered(5), to_host, net.now()));
    run(net, {&host, &joiner}, kSecond);
    CHECK(host.take<EvPunched>().size() == 1);
  }
  SUBCASE("free after success and after the timeout") {
    const List both{joiner.address()}, to_host{host.address()};
    REQUIRE(start(5, both));
    REQUIRE(start(6, both));
    CHECK_FALSE(start(7, both));
    REQUIRE(joiner.endpoint.startPunch(numbered(5), to_host, net.now()));
    run(net, {&host, &joiner}, kSecond);
    CHECK(host.take<EvPunched>().size() == 1);
    CHECK(start(7, both));
    CHECK_FALSE(start(8, both));
    run(net, {&host}, Endpoint::kPunchTimeoutUs);
    CHECK(start(8, both));
    CHECK(start(9, both));
  }
}

TEST_CASE("punch limit: joins without candidates count as one joiner's (#205)") {
  NetworkSim net(23);
  Peer host(net), joiner(net);
  const std::vector<NetAddress> nobody, to_joiner{joiner.address()}, to_host{host.address()};
  std::size_t taken = 0;
  for (std::uint8_t i = 1; i <= 20; ++i) taken += host.endpoint.startPunch(numbered(i), nobody, net.now());
  CHECK(taken == 2);
  // A joiner who can be reached still gets in.
  REQUIRE(host.endpoint.startPunch(numbered(50), to_joiner, net.now()));
  REQUIRE(joiner.endpoint.startPunch(numbered(50), to_host, net.now()));
  run(net, {&host, &joiner}, kSecond);
  CHECK(host.take<EvPunched>().size() == 1);
  CHECK_FALSE(host.endpoint.startPunch(numbered(30), nobody, net.now()));
  host.endpoint.stopPunch(numbered(1));
  CHECK(host.endpoint.startPunch(numbered(30), nobody, net.now()));
}

TEST_CASE("punch limit: at most 4 candidates are sent to (#205)") {
  NetworkSim net(22);
  Peer host(net), fourth(net), fifth(net);
  const std::vector<NetAddress> many{NetAddress::sim(901), NetAddress::sim(902), NetAddress::sim(903), fourth.address(),
                                     fifth.address()};
  const std::vector<NetAddress> nobody;
  REQUIRE(host.endpoint.startPunch(numbered(1), many, net.now()));
  REQUIRE(fourth.endpoint.startPunch(numbered(1), nobody, net.now()));  // only listening
  REQUIRE(fifth.endpoint.startPunch(numbered(1), nobody, net.now()));
  run(net, {&host, &fourth, &fifth}, kSecond);
  CHECK(fourth.take<EvPunched>().size() == 1);
  CHECK(fifth.take<EvPunched>().empty());
}

// A data datagram that will not authenticate.
std::vector<std::byte> forgedData(std::uint32_t conn_id, std::uint64_t seq) {
  std::vector<std::byte> d;
  wire::OuterHeader h;
  h.type = wire::PacketType::data;
  h.conn_id = conn_id;
  h.seq = seq;
  wire::writeOuterHeader(h, d);
  d.resize(d.size() + wire::kMinDataBody, std::byte{0x33});
  return d;
}

TEST_CASE("drops are counted, nothing is rate-limited, and the peer keeps talking (qa A3, #159 B1)") {
  REQUIRE(crypto::initialize());
  NetworkSim net(18);
  Peer host(net), joiner(net), attacker(net);
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);
  const ConnectionId jid = joiner.endpoint.connect(host.address(), keys.public_key, net.now());
  run(net, {&host, &joiner}, 500 * kMillisecond);
  auto hc = host.take<EvConnected>();
  REQUIRE(hc.size() == 1);
  const ConnectionId hid = hc[0].id;

  for (int i = 0; i < 100; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), text("not a datagram of ours")));
  for (std::uint32_t i = 0; i < 40; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), forgedData(0xABC00000 + i, 1)));
  // Forged packets for the joiner's connection, from another address: each is tried once.
  for (std::uint64_t i = 0; i < 10; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), forgedData(hid, 100 + i)));
  run(net, {&host, &attacker}, kTickUs);
  CHECK(host.endpoint.drops().malformed == 100);
  CHECK(host.endpoint.drops().unknown_conn == 40);
  CHECK(host.endpoint.drops().auth_failed == 10);
  CHECK(host.endpoint.drops().rate_limited == 0);
  REQUIRE(host.endpoint.connection(hid));
  CHECK(host.endpoint.connection(hid)->drops().auth_failed == 10);
  CHECK(host.endpoint.connection(hid)->remote() == joiner.address());  // forgeries never move it

  REQUIRE(joiner.endpoint.sendReliable(jid, kAppType, text("still here")));
  run(net, {&host, &joiner, &attacker}, 300 * kMillisecond);
  auto got = host.take<EvMessage>();
  REQUIRE(got.size() == 1);
  CHECK(got[0].message.body == text("still here"));
}

TEST_CASE("forged packets from a connection's own address are counted but never block it (qa A3)") {
  REQUIRE(crypto::initialize());
  NetworkSim net(19);
  Peer host(net), joiner(net);
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);
  const ConnectionId jid = joiner.endpoint.connect(host.address(), keys.public_key, net.now());
  run(net, {&host, &joiner}, 500 * kMillisecond);
  auto hc = host.take<EvConnected>();
  REQUIRE(hc.size() == 1);
  // A spoofer using the joiner's address (here: the joiner's own socket) fails 100 times.
  for (std::uint64_t i = 0; i < 100; ++i) REQUIRE(joiner.endpoint.sendRaw(host.address(), forgedData(hc[0].id, 1000 + i)));
  run(net, {&host, &joiner}, kTickUs);
  CHECK(host.endpoint.drops().auth_failed == 100);
  CHECK(host.endpoint.drops().rate_limited == 0);
  REQUIRE(joiner.endpoint.sendReliable(jid, kAppType, text("fine")));
  run(net, {&host, &joiner}, 300 * kMillisecond);
  CHECK(host.take<EvMessage>().size() == 1);
}

// ---- real addresses: spoofing, rebinding and NAT (#159) ----

namespace {

// A switch for IPv4 and IPv6 addresses with instant, lossless delivery. Tests can put any source
// address on a datagram (a spoofer), and move a socket to a new address (a NAT rebinding). A
// datagram to an IPv6 address with scope 0 reaches the socket with that address on any scope.
struct Switch {
  std::map<std::array<std::uint8_t, NetAddress::kBytesSize>, std::deque<ReceivedDatagram>> inbox;
  std::uint64_t sent = 0;
  static std::array<std::uint8_t, NetAddress::kBytesSize> key(NetAddress a) {
    a.scope_id = 0;
    return a.bytes();
  }
  void inject(const NetAddress& from, const NetAddress& to, std::span<const std::byte> payload) {
    inbox[key(to)].push_back(ReceivedDatagram{from, {payload.begin(), payload.end()}});
  }
};

struct SwitchSocket final : IDatagramSocket {
  SwitchSocket(Switch& s, NetAddress a) : sw(s), self(a) {}
  bool send(const NetAddress& to, std::span<const std::byte> payload) override {
    ++sw.sent;
    sw.inject(self, to, payload);
    return true;
  }
  std::optional<ReceivedDatagram> receive() override {
    auto& q = sw.inbox[Switch::key(self)];
    if (q.empty()) return std::nullopt;
    ReceivedDatagram d = std::move(q.front());
    q.pop_front();
    return d;
  }
  Switch& sw;
  NetAddress self;
};

NetAddress ipv4(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d, std::uint16_t port) {
  NetAddress n;
  n.family = NetAddress::Family::ipv4;
  n.ip = {a, b, c, d};
  n.port = port;
  return n;
}

struct Node {
  Node(Switch& s, NetAddress a) : socket(s, a), endpoint(socket) {}
  SwitchSocket socket;
  Endpoint endpoint;
  std::vector<EndpointEvent> events;
  void poll(std::uint64_t now) {
    for (auto& e : endpoint.poll(now)) events.push_back(std::move(e));
  }
  template <typename T>
  std::size_t count() const {
    std::size_t n = 0;
    for (const auto& e : events) n += std::holds_alternative<T>(e) ? 1 : 0;
    return n;
  }
};

// An hs_init the host cannot have a cookie for, and the cookie it carries.
std::vector<std::byte> forgedInit(std::uint64_t i, bool with_cookie) {
  std::vector<std::byte> d;
  wire::OuterHeader h;
  h.type = wire::PacketType::hs_init;
  wire::writeOuterHeader(h, d);
  const std::size_t body = d.size();
  d.resize(body + wire::kHsInitBody, static_cast<std::byte>(i));
  d[body] = with_cookie ? std::byte{1} : std::byte{0};
  return d;
}

// Runs `nodes` for `duration_us` in 1 ms steps, polling every 16 ms; `each_ms` runs every step.
void runNodes(std::uint64_t& now, std::vector<Node*> nodes, std::uint64_t duration_us,
              const std::function<void(std::uint64_t)>& each_ms = {}) {
  const std::uint64_t end = now + duration_us;
  while (now < end) {
    now += kMillisecond;
    if (each_ms) each_ms(now);
    if (now % (16 * kMillisecond) == 0) {
      for (Node* n : nodes) n->poll(now);
    }
  }
}

}  // namespace

TEST_CASE("a joiner whose IP is spoofed at 1000 packets per second still joins (#159 B1)") {
  REQUIRE(crypto::initialize());
  Switch sw;
  const auto keys = crypto::generateKeyPair();
  Node host(sw, ipv4(192, 0, 2, 1, 7777));
  host.endpoint.listen(keys);
  std::uint64_t now = 0;
  std::uint64_t forged = 0;
  for (std::uint16_t round = 0; round < 10; ++round) {
    const NetAddress victim = ipv4(198, 51, 100, 7, static_cast<std::uint16_t>(50000 + round));
    Node joiner(sw, victim);
    // Forgeries in the victim's name, on its port and others: unknown conn_ids, data for the
    // ids the host hands out, and hs_inits with and without (bad) cookies.
    auto spoof = [&](std::uint64_t t) {
      NetAddress from = victim;
      if (t % 2 == 0) from.port = static_cast<std::uint16_t>(1000 + t % 30000);
      const std::uint64_t k = forged++;
      switch (k % 3) {
        case 0: sw.inject(from, host.socket.self, forgedData(static_cast<std::uint32_t>(k * 2654435761u), 1)); break;
        case 1: sw.inject(from, host.socket.self, forgedInit(k, false)); break;
        default: sw.inject(from, host.socket.self, forgedInit(k, true)); break;
      }
    };
    const ConnectionId jid = joiner.endpoint.connect(host.socket.self, keys.public_key, now);
    runNodes(now, {&host, &joiner}, 2 * kSecond, spoof);
    CAPTURE(round);
    REQUIRE(joiner.count<EvConnected>() == 1);
    REQUIRE(joiner.endpoint.sendReliable(jid, kAppType, text("in")));
    host.events.clear();
    runNodes(now, {&host, &joiner}, 200 * kMillisecond, spoof);
    CHECK(host.count<EvMessage>() == 1);
    joiner.endpoint.close(jid, CloseReason::normal);
    runNodes(now, {&host, &joiner}, 100 * kMillisecond);
  }
  CHECK(host.endpoint.drops().rate_limited == 0);
}

TEST_CASE("a peer that rebinds to an address a spoofer is flooding stays connected (#159 B1)") {
  REQUIRE(crypto::initialize());
  Switch sw;
  const auto keys = crypto::generateKeyPair();
  Node host(sw, ipv4(192, 0, 2, 1, 7777));
  Node joiner(sw, ipv4(198, 51, 100, 7, 50000));
  host.endpoint.listen(keys);
  std::uint64_t now = 0;
  const ConnectionId jid = joiner.endpoint.connect(host.socket.self, keys.public_key, now);
  runNodes(now, {&host, &joiner}, 500 * kMillisecond);
  REQUIRE(host.count<EvConnected>() == 1);
  ConnectionId hid = 0;
  for (const auto& e : host.events) {
    if (const auto* c = std::get_if<EvConnected>(&e)) hid = c->id;
  }
  const NetAddress rebound = ipv4(198, 51, 100, 7, 61000);
  std::uint64_t k = 0;
  auto spoof = [&](std::uint64_t) {
    ++k;
    sw.inject(rebound, host.socket.self, forgedData(k % 2 ? hid : static_cast<std::uint32_t>(k * 40503u), k));
  };
  runNodes(now, {&host, &joiner}, 1 * kSecond, spoof);  // the flood starts before the rebind
  joiner.socket.self = rebound;
  for (int i = 0; i < 5; ++i) REQUIRE(joiner.endpoint.sendReliable(jid, kAppType, text("moved")));
  runNodes(now, {&host, &joiner}, 1 * kSecond, spoof);
  CHECK(host.count<EvMessage>() == 5);
  REQUIRE(host.endpoint.connection(hid));
  CHECK(host.endpoint.connection(hid)->remote() == rebound);
  REQUIRE(host.endpoint.sendReliable(hid, kAppType, text("back")));
  runNodes(now, {&host, &joiner}, 500 * kMillisecond, spoof);
  CHECK(joiner.count<EvMessage>() == 1);
  CHECK(host.endpoint.connectionCount() == 1);
  CHECK(host.endpoint.drops().rate_limited == 0);
}

TEST_CASE("three and four joiners behind one router all connect and stay connected (#159 B2)") {
  REQUIRE(crypto::initialize());
  for (std::size_t n : {std::size_t{3}, std::size_t{4}}) {
    CAPTURE(n);
    Switch sw;
    const auto keys = crypto::generateKeyPair();
    Node host(sw, ipv4(192, 0, 2, 1, 7777));
    host.endpoint.listen(keys);
    std::vector<std::unique_ptr<Node>> joiners;
    std::vector<ConnectionId> ids;
    std::vector<Node*> all{&host};
    std::uint64_t now = 0;
    for (std::size_t i = 0; i < n; ++i) {
      joiners.push_back(std::make_unique<Node>(sw, ipv4(203, 0, 113, 5, static_cast<std::uint16_t>(40001 + i))));
      all.push_back(joiners.back().get());
    }
    for (auto& j : joiners) ids.push_back(j->endpoint.connect(host.socket.self, keys.public_key, now));
    runNodes(now, all, 12 * kSecond);  // past the 10 s link timeout an evicted joiner would hit
    CHECK(host.count<EvConnected>() == n);
    CHECK(host.endpoint.connectionCount() == n);
    for (std::size_t i = 0; i < n; ++i) {
      CHECK(joiners[i]->count<EvConnected>() == 1);
      CHECK(joiners[i]->count<EvClosed>() == 0);
      REQUIRE(joiners[i]->endpoint.sendReliable(ids[i], kAppType, text("hi")));
    }
    runNodes(now, all, 500 * kMillisecond);
    CHECK(host.count<EvMessage>() == n);
  }
}

TEST_CASE("a joiner that names a link-local host without a scope takes its replies on any (#153 A4)") {
  REQUIRE(crypto::initialize());
  Switch sw;
  const auto keys = crypto::generateKeyPair();
  NetAddress host_addr;
  host_addr.family = NetAddress::Family::ipv6;
  host_addr.ip = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  host_addr.port = 7777;
  host_addr.scope_id = 3;  // where its datagrams appear to come from
  NetAddress joiner_addr = host_addr;
  joiner_addr.ip[15] = 2;
  Node host(sw, host_addr), joiner(sw, joiner_addr);
  host.endpoint.listen(keys);
  NetAddress named = host_addr;
  named.scope_id = 0;  // "fe80::1", no interface given
  std::uint64_t now = 0;
  const ConnectionId jid = joiner.endpoint.connect(named, keys.public_key, now);
  runNodes(now, {&host, &joiner}, 1 * kSecond);
  REQUIRE(joiner.count<EvConnected>() == 1);
  REQUIRE(joiner.endpoint.connection(jid));
  CHECK(joiner.endpoint.connection(jid)->remote() == host_addr);
  // A host named with a scope still takes replies only from that scope.
  Node other(sw, ipv4(198, 51, 100, 9, 1));
  NetAddress wrong = host_addr;
  wrong.scope_id = 4;
  other.socket.self = joiner_addr;
  other.socket.self.ip[15] = 3;
  const ConnectionId oid = other.endpoint.connect(wrong, keys.public_key, now);
  runNodes(now, {&host, &other}, 1 * kSecond);
  CHECK(other.count<EvConnected>() == 0);
  CHECK_FALSE(other.endpoint.connection(oid));
}

TEST_CASE("STUN datagrams on the shared socket are handed to the caller") {
  NetworkSim net(17);
  Peer a(net), b(net);
  // A minimal STUN binding request: type 0x0001, length 0, magic cookie, transaction id.
  std::vector<std::byte> stun(20, std::byte{0});
  stun[1] = std::byte{0x01};
  stun[4] = std::byte{0x21};
  stun[5] = std::byte{0x12};
  stun[6] = std::byte{0xA4};
  stun[7] = std::byte{0x42};
  REQUIRE(b.endpoint.sendRaw(a.address(), stun));
  run(net, {&a, &b}, 100 * kMillisecond);
  auto got = a.take<EvStun>();
  REQUIRE(got.size() == 1);
  CHECK(got[0].from == b.address());
  CHECK(got[0].datagram == stun);
}

TEST_CASE("two endpoints connect over real UDP on the loopback interface") {
  REQUIRE(crypto::initialize());
  std::string error;
  auto host_socket = UdpSocket::open(0, &error);
  auto joiner_socket = UdpSocket::open(0, &error);
  REQUIRE_MESSAGE(host_socket, error);
  REQUIRE_MESSAGE(joiner_socket, error);
  CHECK(host_socket->localPort() != 0);

  Endpoint host(*host_socket), joiner(*joiner_socket);
  const auto keys = crypto::generateKeyPair();
  host.listen(keys);
  NetAddress host_addr;
  host_addr.family = NetAddress::Family::ipv4;
  host_addr.ip[0] = 127;
  host_addr.ip[3] = 1;
  host_addr.port = host_socket->localPort();

  std::uint64_t now = 0;
  const ConnectionId id = joiner.connect(host_addr, keys.public_key, now);
  std::vector<EndpointEvent> host_events, joiner_events;
  bool sent = false;
  int messages = 0;
  for (int i = 0; i < 400 && messages == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    now += 5 * kMillisecond;
    for (auto& e : joiner.poll(now)) {
      if (std::holds_alternative<EvConnected>(e) && !sent) {
        REQUIRE(joiner.sendReliable(id, kAppType, text("over udp")));
        sent = true;
      }
    }
    for (auto& e : host.poll(now)) {
      if (const auto* m = std::get_if<EvMessage>(&e)) {
        CHECK(m->message.body == text("over udp"));
        messages++;
      }
    }
  }
  CHECK(sent);
  CHECK(messages == 1);
}
