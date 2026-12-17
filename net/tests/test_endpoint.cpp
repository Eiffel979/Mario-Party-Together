#include <doctest/doctest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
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
  a.endpoint.startPunch(token, a_candidates, net.now());
  b.endpoint.startPunch(token, b_candidates, net.now());
  stranger.endpoint.startPunch(other, b_candidates, net.now());  // the wrong token at a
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

TEST_CASE("drops are counted, and a failing source is rate-limited without cutting off a peer (qa A3)") {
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

  // Junk: counted, but free to tell apart, so not a failure.
  for (int i = 0; i < 100; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), text("not a datagram of ours")));
  run(net, {&host, &attacker}, kTickUs);
  CHECK(host.endpoint.drops().malformed == 100);
  CHECK(host.endpoint.drops().rate_limited == 0);

  // Unknown conn_ids: the first 32 failures are read, the rest dropped unread.
  for (std::uint32_t i = 0; i < 40; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), forgedData(0xABC00000 + i, 1)));
  run(net, {&host, &attacker}, kTickUs);
  CHECK(host.endpoint.drops().unknown_conn == Endpoint::kFailureBurst);
  CHECK(host.endpoint.drops().rate_limited == 40 - Endpoint::kFailureBurst);
  // Forged packets for the joiner's connection from the attacker's address: not even tried now.
  for (std::uint64_t i = 0; i < 10; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), forgedData(hid, 100 + i)));
  run(net, {&host, &attacker}, kTickUs);
  CHECK(host.endpoint.drops().auth_failed == 0);
  CHECK(host.endpoint.drops().rate_limited == 40 - Endpoint::kFailureBurst + 10);

  // The joiner is unaffected and messages still flow.
  REQUIRE(joiner.endpoint.sendReliable(jid, kAppType, text("still here")));
  run(net, {&host, &joiner, &attacker}, 300 * kMillisecond);
  auto got = host.take<EvMessage>();
  REQUIRE(got.size() == 1);
  CHECK(got[0].message.body == text("still here"));

  // After the budget refills, the attacker's forgeries are tried again and count as auth_failed,
  // on the endpoint and on the connection.
  run(net, {&host, &joiner, &attacker}, 4 * kSecond);
  for (std::uint64_t i = 0; i < 3; ++i) REQUIRE(attacker.endpoint.sendRaw(host.address(), forgedData(hid, 200 + i)));
  run(net, {&host, &joiner, &attacker}, kTickUs);
  CHECK(host.endpoint.drops().auth_failed == 3);
  REQUIRE(host.endpoint.connection(hid));
  CHECK(host.endpoint.connection(hid)->drops().auth_failed == 3);
  CHECK(host.endpoint.connectionCount() == 1);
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
