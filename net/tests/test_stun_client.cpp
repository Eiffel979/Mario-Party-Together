// STUN client and NAT check (P2-37) over the network simulator: no real STUN server is ever
// contacted. FakeStunServer answers Binding requests with a mapped address it makes up, as a NAT
// in front of the client would produce it.

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/socket.h"
#include "mpt/net/stun_client.h"
#include "mpt/net/wire/stun.h"

using namespace mpt::net;
using namespace mpt::net::sim;
namespace stun = mpt::net::wire::stun;

namespace {

constexpr std::uint64_t kMs = 1000;

// The public address a NAT gives client endpoint `client` toward server `server_index`.
// Endpoint-independent: one port per client. Endpoint-dependent: one per client and server.
NetAddress natMapping(std::uint32_t client, std::size_t server_index, bool dependent) {
  NetAddress a;
  a.family = NetAddress::Family::ipv4;
  a.ip = {203, 0, 113, 7};
  a.port = static_cast<std::uint16_t>(40000 + client * 16 + (dependent ? server_index : 0));
  return a;
}

// A Binding success with XOR-MAPPED-ADDRESS, built here rather than with the codec under test.
std::vector<std::byte> successFor(const std::vector<std::byte>& request, const NetAddress& mapped) {
  std::vector<std::byte> out(request.begin(), request.begin() + 20);
  out[0] = std::byte{0x01};
  out[1] = std::byte{0x01};
  out[3] = std::byte{12};
  const std::uint16_t xp = static_cast<std::uint16_t>(mapped.port ^ 0x2112);
  const std::uint8_t attr[12] = {0x00, 0x20, 0x00, 0x08, 0x00, 0x01, static_cast<std::uint8_t>(xp >> 8),
                                 static_cast<std::uint8_t>(xp & 0xFF), static_cast<std::uint8_t>(mapped.ip[0] ^ 0x21),
                                 static_cast<std::uint8_t>(mapped.ip[1] ^ 0x12), static_cast<std::uint8_t>(mapped.ip[2] ^ 0xA4),
                                 static_cast<std::uint8_t>(mapped.ip[3] ^ 0x42)};
  for (auto b : attr) out.push_back(std::byte{b});
  return out;
}

struct FakeStunServer {
  enum class Mode { answer, wrong_transaction, from_elsewhere, silent };

  FakeStunServer(NetworkSim& net, std::size_t server_index, bool address_dependent)
      : ep(net.addEndpoint()), socket(net, ep), spoof_ep(net.addEndpoint()), spoof(net, spoof_ep), index(server_index),
        dependent(address_dependent) {}

  NetAddress address() const { return socket.address(); }

  // Moves every client's mapping to a new port, as a NAT that dropped and re-made the binding.
  std::uint16_t remap = 0;

  void serve() {
    while (auto d = socket.receive()) {
      const auto& req = d->payload;
      // A Binding request: type 0x0001, length 0, the magic cookie.
      if (req.size() != 20 || req[0] != std::byte{0} || req[1] != std::byte{1}) continue;
      ++requests;
      NetAddress mapped = natMapping(d->from.simEndpoint(), index, dependent);
      mapped.port = static_cast<std::uint16_t>(mapped.port + remap);
      auto resp = successFor(req, mapped);
      switch (mode) {
        case Mode::answer:
          socket.send(d->from, resp);
          break;
        case Mode::wrong_transaction:
          resp[19] ^= std::byte{0xFF};
          socket.send(d->from, resp);
          break;
        case Mode::from_elsewhere:  // the right answer, but not from the server's address
          spoof.send(d->from, resp);
          break;
        case Mode::silent:
          break;
      }
    }
  }

  EndpointId ep;
  SimSocket socket;
  EndpointId spoof_ep;
  SimSocket spoof;
  std::size_t index;
  bool dependent;
  Mode mode = Mode::answer;
  int requests = 0;
};

// A client process: an Endpoint on a sim socket, with STUN answers forwarded from EvStun.
struct Client {
  explicit Client(NetworkSim& net) : ep(net.addEndpoint()), socket(net, ep), endpoint(socket) {}
  StunClient::Send sender() {
    return [this](const NetAddress& to, std::span<const std::byte> d) { return endpoint.sendRaw(to, d); };
  }
  // Polls the endpoint and offers every STUN datagram to `f`.
  template <class F>
  void pump(std::uint64_t now, F&& f) {
    for (const auto& e : endpoint.poll(now)) {
      if (const auto* s = std::get_if<EvStun>(&e)) f(s->from, s->datagram);
    }
  }
  EndpointId ep;
  SimSocket socket;
  Endpoint endpoint;
};

struct World {
  NetworkSim net{0x57A7};
  std::vector<std::unique_ptr<FakeStunServer>> servers;
  explicit World(std::size_t n, bool dependent = false) {
    REQUIRE(crypto::initialize());
    LinkProfile p;
    p.latency_us = 20 * kMs;
    net.setDefaultProfile(p);
    for (std::size_t i = 0; i < n; ++i) servers.push_back(std::make_unique<FakeStunServer>(net, i, dependent));
  }
  std::vector<NetAddress> addresses() const {
    std::vector<NetAddress> out;
    for (const auto& s : servers) out.push_back(s->address());
    return out;
  }
  void step(std::uint64_t dt = 10 * kMs) {
    net.advanceBy(dt);
    for (auto& s : servers) s->serve();
  }
};

}  // namespace

TEST_CASE("the STUN client learns the mapped address through the shared endpoint socket") {
  World w(1);
  Client c(w.net);
  StunClient client(c.sender());
  const auto id = client.query(w.servers[0]->address(), w.net.now());
  REQUIRE(id);
  std::vector<StunClient::Result> results;
  for (int i = 0; i < 20 && results.empty(); ++i) {
    w.step();
    c.pump(w.net.now(), [&](const NetAddress& from, const std::vector<std::byte>& d) {
      CHECK(client.onDatagram(from, d, w.net.now()));
    });
    client.poll(w.net.now());
    results = client.takeResults();
  }
  REQUIRE(results.size() == 1);
  CHECK(results[0].id == *id);
  CHECK(results[0].failure == StunClient::Failure::none);
  REQUIRE(results[0].mapped);
  CHECK(*results[0].mapped == natMapping(c.ep, 0, false));
  CHECK(results[0].rtt_us >= 40 * kMs);
  CHECK(client.waiting() == 0);
  CHECK(client.sent() == 1);
}

TEST_CASE("answers that are not ours are ignored (qa A9)") {
  World w(1);
  Client c(w.net);
  StunClient::Config cfg;
  StunClient client(c.sender(), cfg);
  REQUIRE(client.query(w.servers[0]->address(), w.net.now()));
  int offered = 0;
  int accepted = 0;
  std::vector<std::byte> last_accepted;
  auto run = [&](std::uint64_t until) {
    while (w.net.now() < until) {
      w.step();
      c.pump(w.net.now(), [&](const NetAddress& from, const std::vector<std::byte>& d) {
        ++offered;
        if (client.onDatagram(from, d, w.net.now())) {
          ++accepted;
          last_accepted = d;
        }
      });
      client.poll(w.net.now());
    }
  };

  SUBCASE("a wrong transaction ID, then a right one") {
    w.servers[0]->mode = FakeStunServer::Mode::wrong_transaction;
    run(1200 * kMs);  // the first send and the retransmission at 500 ms are both answered wrongly
    CHECK(offered >= 2);
    CHECK(accepted == 0);
    CHECK(client.waiting() == 1);
    w.servers[0]->mode = FakeStunServer::Mode::answer;  // the retransmission at 1.5 s
    run(2000 * kMs);
    CHECK(accepted == 1);
    const auto r = client.takeResults();
    REQUIRE(r.size() == 1);
    CHECK(r[0].mapped);
  }
  SUBCASE("the right transaction ID from another address") {
    w.servers[0]->mode = FakeStunServer::Mode::from_elsewhere;
    run(6000 * kMs);
    CHECK(offered == 4);  // one per send
    CHECK(accepted == 0);
    const auto r = client.takeResults();
    REQUIRE(r.size() == 1);
    CHECK(r[0].failure == StunClient::Failure::timeout);
  }
  SUBCASE("a duplicate after the answer") {
    run(200 * kMs);
    REQUIRE(accepted == 1);
    // The same answer again (a duplicated datagram) is no longer ours.
    CHECK_FALSE(client.onDatagram(w.servers[0]->address(), last_accepted, w.net.now()));
    CHECK(client.takeResults().size() == 1);
  }
}

TEST_CASE("the STUN client retransmits at 0, 0.5, 1.5 and 3.5 s and gives up at 5 s") {
  World w(1);
  Client c(w.net);
  StunClient client(c.sender());
  w.servers[0]->mode = FakeStunServer::Mode::silent;
  REQUIRE(client.query(w.servers[0]->address(), w.net.now()));
  std::vector<std::uint64_t> send_times;
  std::uint64_t last_sent = client.sent();
  send_times.push_back(w.net.now());
  std::vector<StunClient::Result> results;
  const std::uint64_t start = w.net.now();
  while (results.empty() && w.net.now() < start + 10'000 * kMs) {
    w.step(kMs);
    c.pump(w.net.now(), [&](const NetAddress& from, const std::vector<std::byte>& d) { client.onDatagram(from, d, w.net.now()); });
    client.poll(w.net.now());
    if (client.sent() != last_sent) {
      send_times.push_back(w.net.now());
      last_sent = client.sent();
    }
    results = client.takeResults();
  }
  REQUIRE(results.size() == 1);
  CHECK(results[0].failure == StunClient::Failure::timeout);
  CHECK(w.net.now() - start == 5000 * kMs);
  REQUIRE(send_times.size() == 4);
  CHECK(send_times[1] - start == 500 * kMs);
  CHECK(send_times[2] - start == 1500 * kMs);
  CHECK(send_times[3] - start == 3500 * kMs);
  CHECK(w.servers[0]->requests == 4);
}

TEST_CASE("a lost request is retransmitted and the answer still arrives") {
  World w(1);
  Client c(w.net);
  StunClient client(c.sender());
  // The path to the server is down for the first second: the sends at 0 and 0.5 s are lost.
  w.net.addLinkOutage(c.ep, w.servers[0]->ep, w.net.now(), w.net.now() + 1000 * kMs);
  REQUIRE(client.query(w.servers[0]->address(), w.net.now()));
  std::vector<StunClient::Result> results;
  for (int i = 0; i < 300 && results.empty(); ++i) {
    w.step();
    c.pump(w.net.now(), [&](const NetAddress& from, const std::vector<std::byte>& d) { client.onDatagram(from, d, w.net.now()); });
    client.poll(w.net.now());
    results = client.takeResults();
  }
  REQUIRE(results.size() == 1);
  CHECK(results[0].mapped);
  CHECK(client.sent() == 3);
  CHECK(w.servers[0]->requests == 1);
}

TEST_CASE("at most kMaxQueries wait at once") {
  World w(1);
  Client c(w.net);
  StunClient client(c.sender());
  for (std::size_t i = 0; i < StunClient::kMaxQueries; ++i) REQUIRE(client.query(w.servers[0]->address(), w.net.now()));
  CHECK_FALSE(client.query(w.servers[0]->address(), w.net.now()));
}

namespace {

NatReport probe(World& w, Client& c) {
  NatProbe p(c.sender(), w.addresses(), w.net.now());
  for (int i = 0; i < 1000 && !p.done(); ++i) {
    w.step();
    c.pump(w.net.now(), [&](const NetAddress& from, const std::vector<std::byte>& d) { p.onDatagram(from, d, w.net.now()); });
    p.poll(w.net.now());
  }
  REQUIRE(p.done());
  return p.report();
}

}  // namespace

TEST_CASE("the NAT check tells endpoint-independent from endpoint-dependent mapping") {
  SUBCASE("independent: the same mapped address from two servers") {
    World w(2, false);
    Client c(w.net);
    const auto r = probe(w, c);
    CHECK(r.mapping == NatMapping::endpoint_independent);
    CHECK(r.answered == 2);
    REQUIRE(r.reflexive);
    CHECK(*r.reflexive == natMapping(c.ep, 0, false));
  }
  SUBCASE("dependent: a different port per server") {
    World w(2, true);
    Client c(w.net);
    const auto r = probe(w, c);
    CHECK(r.mapping == NatMapping::endpoint_dependent);
    CHECK(r.reflexive);
  }
  SUBCASE("one server silent: a candidate, but no verdict") {
    World w(2, false);
    w.servers[1]->mode = FakeStunServer::Mode::silent;
    Client c(w.net);
    const auto r = probe(w, c);
    CHECK(r.mapping == NatMapping::unknown);
    CHECK(r.answered == 1);
    CHECK(r.reflexive);
  }
  SUBCASE("it finishes as soon as two answer, without waiting for a silent third") {
    World w(3, false);
    w.servers[2]->mode = FakeStunServer::Mode::silent;
    Client c(w.net);
    const std::uint64_t start = w.net.now();
    const auto r = probe(w, c);
    CHECK(r.mapping == NatMapping::endpoint_independent);
    CHECK(w.net.now() - start < 200 * kMs);
  }
}

namespace {

NetAddress v4(std::uint8_t last, std::uint16_t port) {
  NetAddress a;
  a.family = NetAddress::Family::ipv4;
  a.ip = {198, 51, 100, last};
  a.port = port;
  return a;
}

}  // namespace

TEST_CASE("the NAT check over real address families, answered by hand") {
  REQUIRE(crypto::initialize());
  struct Sent {
    NetAddress to;
    std::vector<std::byte> d;
  };
  std::vector<Sent> sent;
  auto send = [&](const NetAddress& to, std::span<const std::byte> d) {
    sent.push_back({to, {d.begin(), d.end()}});
    return true;
  };
  NetAddress v6server;
  v6server.family = NetAddress::Family::ipv6;
  v6server.ip[0] = 0x20;
  v6server.port = 3478;

  SUBCASE("other families and duplicates are not asked") {
    const std::vector<NetAddress> servers{v4(1, 3478), v6server, v4(1, 3478), v4(2, 3478)};
    NatProbe p(send, servers, 0);
    REQUIRE(sent.size() == 2);
    CHECK(sent[0].to == v4(1, 3478));
    CHECK(sent[1].to == v4(2, 3478));
  }
  SUBCASE("two ports of one server: equal mappings prove nothing, different ones prove dependence") {
    const std::vector<NetAddress> servers{v4(1, 3478), v4(1, 3479)};
    {
      NatProbe p(send, servers, 0);
      for (const auto& s : sent) p.onDatagram(s.to, successFor(s.d, v4(9, 5000)), 10);
      CHECK(p.done());
      CHECK(p.report().mapping == NatMapping::unknown);
    }
    sent.clear();
    {
      NatProbe p(send, servers, 0);
      std::uint16_t port = 5000;
      for (const auto& s : sent) p.onDatagram(s.to, successFor(s.d, v4(9, port++)), 10);
      CHECK(p.done());
      CHECK(p.report().mapping == NatMapping::endpoint_dependent);
    }
  }
  SUBCASE("a mapped address of the other family than the server's is not a candidate") {
    StunClient client(send);
    REQUIRE(client.query(v6server, 0));
    REQUIRE(sent.size() == 1);
    CHECK(client.onDatagram(v6server, successFor(sent[0].d, v4(9, 5000)), 1));
    const auto r = client.takeResults();
    REQUIRE(r.size() == 1);
    CHECK(r[0].failure == StunClient::Failure::no_address);
    CHECK_FALSE(r[0].mapped);
  }
  SUBCASE("an error response ends the query with its code") {
    StunClient client(send);
    REQUIRE(client.query(v4(1, 3478), 0));
    std::vector<std::byte> err(sent[0].d.begin(), sent[0].d.end());
    err[0] = std::byte{0x01};
    err[1] = std::byte{0x11};
    err[3] = std::byte{8};
    for (unsigned b : {0x00u, 0x09u, 0x00u, 0x04u, 0x00u, 0x00u, 0x05u, 0x00u}) err.push_back(std::byte(b));  // 500
    CHECK(client.onDatagram(v4(1, 3478), err, 1));
    const auto r = client.takeResults();
    REQUIRE(r.size() == 1);
    CHECK(r[0].failure == StunClient::Failure::error_response);
    CHECK(r[0].error_code == 500);
  }
}

TEST_CASE("a join is refused before punching only when both sides are symmetric with no way in") {
  const NatSide sym{NatMapping::endpoint_dependent, false, false};
  const NatSide open{NatMapping::endpoint_independent, false, false};
  const NatSide unknown{NatMapping::unknown, false, false};
  CHECK_FALSE(directPathPossible(sym, sym));
  CHECK(directPathPossible(sym, open));
  CHECK(directPathPossible(open, sym));
  CHECK(directPathPossible(sym, unknown));
  CHECK(directPathPossible(sym, NatSide{NatMapping::endpoint_dependent, true, false}));   // UPnP on one side
  CHECK(directPathPossible(NatSide{NatMapping::endpoint_dependent, false, true}, sym));   // a forwarded port
  CHECK(std::string(kBothSymmetricMessage) == "Both networks block direct connections; forward a port on one side");
}

TEST_CASE("the lobby keepalive refreshes every 15 s, reports a new mapping and a lost server") {
  World w(1);
  Client c(w.net);
  const NetAddress first = natMapping(c.ep, 0, false);
  StunKeepalive ka(c.sender(), w.servers[0]->address(), first, w.net.now());
  auto run = [&](std::uint64_t ms) {
    const std::uint64_t until = w.net.now() + ms * kMs;
    while (w.net.now() < until) {
      w.step(100 * kMs);
      c.pump(w.net.now(), [&](const NetAddress& from, const std::vector<std::byte>& d) { ka.onDatagram(from, d, w.net.now()); });
      ka.poll(w.net.now());
    }
  };
  run(14'900);
  CHECK(w.servers[0]->requests == 0);
  run(46'000);  // refreshes at 15, 30, 45 and 60 s
  CHECK(w.servers[0]->requests == 4);
  CHECK_FALSE(ka.takeChanged());
  CHECK(ka.mapped() == first);
  CHECK_FALSE(ka.lost());

  w.servers[0]->remap = 7;  // the NAT moved us
  run(15'000);
  CHECK(ka.takeChanged());
  CHECK_FALSE(ka.takeChanged());  // reported once
  CHECK(ka.mapped().port == first.port + 7);

  w.servers[0]->mode = FakeStunServer::Mode::silent;
  run(15'000 + 5'000);
  CHECK_FALSE(ka.lost());  // one miss
  run(15'000);
  CHECK(ka.lost());
  w.servers[0]->mode = FakeStunServer::Mode::answer;
  run(15'000);
  CHECK_FALSE(ka.lost());  // back
}
