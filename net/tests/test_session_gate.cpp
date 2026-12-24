// SessionGate: who owns a connection after Go (P2-34 amendment item 15).

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "fake_runtime.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/lobby/lobby.h"
#include "mpt/net/lobby/session_gate.h"
#include "mpt/net/lockstep/session.h"
#include "mpt/net/sim/network_sim.h"

using namespace mpt;
using namespace mpt::net;
using namespace mpt::net::sim;
namespace lb = mpt::net::lobby;
namespace ls = mpt::net::lockstep;

namespace {

constexpr std::uint64_t kFrameUs = 16'667;

ls::Pads padsAt(std::uint64_t t) {
  ls::Pads p{};
  for (std::size_t s = 0; s < kMaxPlayers; ++s) {
    p[s].connected = 1;
    p[s].buttons = static_cast<std::uint32_t>((t / 3 + s) & 0x0F);
  }
  return p;
}

struct Proc {
  explicit Proc(NetworkSim& net) : ep(net.addEndpoint()), socket(net, ep), endpoint(socket) {}
  void boot(std::uint64_t seed) {
    VerifiedDump dump;
    dump.title = TitleId::mp4;
    RuntimeConfig config;
    config.seed = seed;
    REQUIRE(runtime.boot(dump, config).ok());
  }
  EndpointId ep;
  SimSocket socket;
  Endpoint endpoint;
  test::FakeRuntime runtime;
  ls::RuntimeStepper stepper{runtime};
};

lb::HostIdentity hostIdentity() {
  lb::HostIdentity h;
  h.app_version = "1.0.0";
  h.core_contract_version = kCoreContractVersion;
  h.platform = "windows-x64";
  h.dump_sha256.fill(1);
  h.build_id.fill(2);
  return h;
}

lb::Hello helloFor(std::uint8_t tag) {
  const auto h = hostIdentity();
  lb::Hello x;
  x.app_version = h.app_version;
  x.core_contract_version = h.core_contract_version;
  x.platform = h.platform;
  x.title = h.title;
  x.dump_sha256 = h.dump_sha256;
  x.build_id = h.build_id;
  x.peer_tag.fill(tag);
  return x;
}

std::vector<std::byte> rulesetBytes() {
  mpt::TitledRuleset r;
  r.title = TitleId::mp4;
  r.rules.seed = 7;
  const auto enc = mpt::encode_canonical_ruleset(r);
  REQUIRE(std::holds_alternative<std::string>(enc));
  const auto& text = std::get<std::string>(enc);
  std::vector<std::byte> out(text.size());
  std::memcpy(out.data(), text.data(), text.size());
  return out;
}

// A connection driven by the test: it sends what it is told and records what it gets.
struct Raw {
  Raw(NetworkSim& net, const NetAddress& host, const crypto::Key32& key) : proc(net) {
    conn = proc.endpoint.connect(host, key, net.now());
  }
  void poll(std::uint64_t now) {
    for (auto& e : proc.endpoint.poll(now)) {
      if (std::get_if<EvConnected>(&e)) connected = true;
      if (const auto* c = std::get_if<EvClosed>(&e)) closed = c->reason;
      if (auto* m = std::get_if<EvMessage>(&e)) {
        if (m->message.type == static_cast<std::uint16_t>(lb::MsgType::refuse)) refused = lb::decodeRefuse(m->message.body);
        if (m->message.type == static_cast<std::uint16_t>(ls::RecoveryMsg::rejoin_accepted)) accepted = true;
      }
    }
  }
  void hello(std::uint8_t tag, std::optional<lb::HelloRejoin> rejoin = std::nullopt) {
    auto h = helloFor(tag);
    h.rejoin = rejoin;
    REQUIRE(proc.endpoint.sendReliable(conn, static_cast<std::uint16_t>(lb::MsgType::hello), lb::encodeHello(h), true));
  }
  Proc proc;
  ConnectionId conn = 0;
  bool connected = false;
  bool polled = true;  // false: it reads and acknowledges nothing
  std::optional<CloseReason> closed;
  std::optional<lb::Refuse> refused;
  bool accepted = false;  // a RejoinAccepted arrived
};

// A host and two peers through the lobby to Go, then lockstep with recovery on and the gate.
struct GateRoom {
  explicit GateRoom(std::uint64_t seed = 91) : net(seed), host(net) {
    REQUIRE(crypto::initialize());
    net.setDefaultProfile(*profileByName("lan"));
    keys = crypto::generateKeyPair();
    host.endpoint.listen(keys);
    lb::HostLobby::Config config;
    config.identity = hostIdentity();
    config.seed = 0xFEED;
    config.input_delay = 3;
    config.ruleset = rulesetBytes();
    lobby = std::make_unique<lb::HostLobby>(host.endpoint, config);
    for (int i = 0; i < 2; ++i) {
      peers.push_back(std::make_unique<Proc>(net));
      const ConnectionId c = peers.back()->endpoint.connect(host.socket.address(), keys.public_key, net.now());
      peer_conns.push_back(c);
      lb::PeerLimits limits;
      limits.joined = lb::JoinKind::private_room;
      pls.push_back(std::make_unique<lb::PeerLobby>(peers.back()->endpoint, c, helloFor(static_cast<std::uint8_t>(i + 1)),
                                                    limits));
    }
    lobbyTicks(120);
    for (auto& p : pls) REQUIRE(p->setReady(true));
    lobbyTicks(60);
  }

  void lobbyTicks(int n) {
    for (int t = 0; t < n; ++t) {
      net.advanceBy(kFrameUs);
      lobby->tick(net.now());
      for (auto& p : pls) p->tick(net.now());
      for (auto& r : raws) {
        if (r->polled) r->poll(net.now());
      }
    }
  }

  // Start, then hand over to lockstep and the gate.
  void go() {
    REQUIRE(lobby->start());
    lobbyTicks(120);
    REQUIRE(lobby->started());
    const auto& hs = *lobby->started();
    seats = hs.seats;
    host.boot(hs.seed);
    hd = std::make_unique<ls::HostDriver>(host.endpoint, hs.seats, hs.peers, hs.input_delay, host.stepper, padsAt);
    identity.build_id.fill(3);
    identity.state_format_version = host.runtime.saveState().format_version;
    identity.state_raw_cap = 1 << 16;
    ls::HostRecovery hr{identity, &compressor, {}};
    for (const auto& [peer, conn] : hs.peers) hr.join_kinds[peer] = ls::JoinKind::private_room;
    hd->enableRecovery(hr);
    auto handoff = lobby->handOff();
    lb::SessionGate::Config gc;
    gc.identity = hostIdentity();
    gc.rejoin_kind = ls::JoinKind::private_room;
    gate = std::make_unique<lb::SessionGate>(host.endpoint, *hd, gc, std::move(handoff));
    for (const auto& e : lobby->takeLeftover()) hd->deliver(e);
    for (std::size_t i = 0; i < peers.size(); ++i) {
      const auto& s = *pls[i]->started();
      peers[i]->boot(s.seed);
      pds.push_back(std::make_unique<ls::PeerDriver>(peers[i]->endpoint, s.peers.at(ls::kHostPeer), s.seats,
                                                     static_cast<ls::PeerId>(*pls[i]->self()), s.input_delay,
                                                     peers[i]->stepper, padsAt));
      pds.back()->enableRecovery(ls::PeerRecovery{identity, &compressor, ls::JoinKind::private_room, false, 600});
      for (const auto& e : pls[i]->takeLeftover()) pds.back()->deliver(e);
    }
  }

  void ticks(int n) {
    for (int t = 0; t < n; ++t) {
      net.advanceBy(kFrameUs);
      hd->tick(net.now());
      gate->tick(net.now());
      for (auto& d : pds) {
        if (d) d->tick(net.now());
      }
      for (auto& r : raws) {
        if (r->polled) r->poll(net.now());
      }
      for (auto& p : late) p->tick(net.now());
    }
  }
  template <typename F>
  bool until(int limit, F done) {
    for (int t = 0; t < limit; ++t) {
      if (done()) return true;
      ticks(1);
    }
    return done();
  }

  Raw& raw() {
    raws.push_back(std::make_unique<Raw>(net, host.socket.address(), keys.public_key));
    return *raws.back();
  }

  NetworkSim net;
  Proc host;
  crypto::KeyPair keys;
  std::unique_ptr<lb::HostLobby> lobby;
  std::vector<std::unique_ptr<Proc>> peers;
  std::vector<ConnectionId> peer_conns;
  std::vector<std::unique_ptr<lb::PeerLobby>> pls;
  std::vector<std::unique_ptr<Raw>> raws;
  std::vector<std::unique_ptr<lb::PeerLobby>> late;
  ls::SeatTable seats{};
  std::unique_ptr<ls::HostDriver> hd;
  std::unique_ptr<lb::SessionGate> gate;
  std::vector<std::unique_ptr<ls::PeerDriver>> pds;
  ls::StateIdentity identity;
  ls::IdentityCompressor compressor;
  // Peer i's claim to its own seat, with the key the host gave it.
  lb::HelloRejoin claim(std::size_t i) const {
    return lb::HelloRejoin{*pls[i]->self(), *pls[i]->started()->rejoin_key};
  }
};

}  // namespace

TEST_CASE("after Go a new joiner is refused with in_session") {
  GateRoom s;
  s.go();
  s.ticks(60);
  auto p = std::make_unique<Proc>(s.net);
  const ConnectionId c = p->endpoint.connect(s.host.socket.address(), s.keys.public_key, s.net.now());
  s.late.push_back(std::make_unique<lb::PeerLobby>(p->endpoint, c, helloFor(9), lb::PeerLimits{}));
  s.ticks(120);
  REQUIRE(s.late.back()->refused());
  CHECK(s.late.back()->refused()->reason == lb::RefuseReason::in_session);
  CHECK(s.late.back()->refused()->host_value.empty());
  CHECK(s.hd->state() == ls::SessionState::running);  // the session never noticed
  s.ticks(200);
  CHECK(s.gate->closingCount() == 0);
  CHECK(s.host.endpoint.connectionCount() == 2);
  s.peers.push_back(std::move(p));
}

TEST_CASE("after Go a connection gets 5 s for Hello, and at most 8 wait") {
  GateRoom s;
  s.go();
  std::vector<Raw*> silent;
  for (int i = 0; i < 10; ++i) silent.push_back(&s.raw());
  REQUIRE(s.until(120, [&] { return std::all_of(silent.begin(), silent.end(), [](Raw* r) { return r->connected; }); }));
  s.ticks(5);
  CHECK(s.gate->awaitingHello() == 8);  // the two oldest were closed
  CHECK(std::count_if(silent.begin(), silent.end(), [](Raw* r) { return r->closed.has_value(); }) == 2);
  s.ticks(static_cast<int>(lb::SessionGate::kHelloTimeoutUs / kFrameUs) + 30);
  CHECK(s.gate->awaitingHello() == 0);
  for (Raw* r : silent) {
    REQUIRE(r->closed);
    CHECK(*r->closed == CloseReason::timeout);
  }
  CHECK(s.hd->state() == ls::SessionState::running);
}

TEST_CASE("a connection the lobby left waiting for Hello is the gate's after Go") {
  GateRoom s;
  Raw& early = s.raw();
  s.lobbyTicks(30);
  REQUIRE(early.connected);
  REQUIRE(s.lobby->awaitingHello() == 1);
  s.go();
  CHECK(s.gate->awaitingHello() == 1);
  early.hello(5);
  s.ticks(60);
  REQUIRE(early.refused);
  CHECK(early.refused->reason == lb::RefuseReason::in_session);
}

TEST_CASE("after Go a joiner's other first message closes it, and a bad Hello is refused as in the lobby") {
  GateRoom s;
  s.go();
  Raw& rude = s.raw();
  Raw& wrong = s.raw();
  REQUIRE(s.until(120, [&] { return rude.connected && wrong.connected; }));
  REQUIRE(rude.proc.endpoint.sendReliable(rude.conn, static_cast<std::uint16_t>(lb::MsgType::set_ready),
                                          lb::encodeSetReady(lb::SetReady{true, {}}), true));
  auto bad = helloFor(6);
  bad.dump_sha256.fill(0xEE);
  REQUIRE(wrong.proc.endpoint.sendReliable(wrong.conn, static_cast<std::uint16_t>(lb::MsgType::hello), lb::encodeHello(bad),
                                           true));
  s.ticks(120);
  CHECK(rude.closed == CloseReason::malformed);
  REQUIRE(wrong.refused);
  CHECK(wrong.refused->reason == lb::RefuseReason::dump);
}

TEST_CASE("after Go at most 16 refused connections wait to close, and the record stays bounded") {
  GateRoom s;
  s.go();
  std::size_t most = 0;
  for (int batch = 0; batch < 5; ++batch) {
    std::vector<Raw*> group;
    for (int i = 0; i < 8; ++i) group.push_back(&s.raw());
    REQUIRE(s.until(120, [&] { return std::all_of(group.begin(), group.end(), [](Raw* r) { return r->connected; }); }));
    for (Raw* r : group) {
      r->hello(static_cast<std::uint8_t>(40 + batch * 8 + static_cast<int>(r - group.front())));
      r->poll(s.net.now());  // the Hello goes out; from here it acknowledges nothing
      r->polled = false;
    }
    for (int t = 0; t < 30; ++t) {
      s.ticks(1);
      most = std::max(most, s.gate->closingCount());
    }
  }
  CHECK(most == lb::SessionGate::kMaxClosing);
  CHECK(s.gate->refusals().total() == 40);
  CHECK(s.gate->refusals().size() == lb::SessionGate::kMaxRecords);
  s.ticks(static_cast<int>(lb::SessionGate::kCloseLingerUs / kFrameUs) + 30);
  CHECK(s.gate->closingCount() == 0);
  CHECK(s.hd->state() == ls::SessionState::running);
}

// Peer 1 comes back as a new process that knows only what the lobby gave it at Go: its seat's
// key and the session's first input delay. Everything else comes over the wire.
void comeBack(GateRoom& s, std::uint64_t pause_frame) {
  const lb::StartedSession& known = *s.pls[0]->started();
  const auto id1 = static_cast<ls::PeerId>(*s.pls[0]->self());
  const lb::HelloRejoin claim = s.claim(0);
  Raw& back = s.raw();
  REQUIRE(s.until(120, [&] { return back.connected; }));
  back.hello(1, claim);
  back.polled = false;  // from here its driver reads the connection
  back.proc.boot(0xFEED);
  auto d = std::make_unique<ls::PeerDriver>(back.proc.endpoint, back.conn, known.seats, id1, known.input_delay,
                                            back.proc.stepper, padsAt);
  d->enableRecovery(ls::PeerRecovery{s.identity, &s.compressor, ls::JoinKind::private_room, true, 600});
  s.pds[0] = std::move(d);
  // While the host is still paused: the rejoiner's schedule is the host's from the pause frame on.
  // (A wrong one would not split the hashes, the host's confirmed inputs rule, but it would give
  // the player another input delay than the room's.)
  REQUIRE(s.until(600, [&] { return s.pds[0]->rejoinAccepted(); }));
  REQUIRE(s.hd->state() == ls::SessionState::paused);
  for (std::uint64_t f = pause_frame; f < pause_frame + 200; ++f) {
    CHECK(s.pds[0]->core().schedule().delayFor(f) == s.hd->core().schedule().delayFor(f));
  }
  REQUIRE(s.until(600, [&] { return s.hd->lastResume().has_value(); }));
  CHECK(*s.hd->lastResume() == pause_frame);
  REQUIRE(s.gate->rejoined().size() == 1);
  CHECK(s.gate->rejoined()[0] == id1);
  s.ticks(600);
  CHECK(s.hd->state() == ls::SessionState::running);
  for (const auto& p : s.pds) {
    CHECK(p->state() == ls::SessionState::running);
    CHECK(p->core().schedule().current() == s.hd->core().schedule().current());
    const auto& t = p->trail();
    const std::size_t n = std::min(t.size(), s.hd->trail().size());
    REQUIRE(n > pause_frame + 300);
    CHECK(std::equal(t.begin() + static_cast<std::ptrdiff_t>(pause_frame), t.begin() + static_cast<std::ptrdiff_t>(n),
                     s.hd->trail().begin() + static_cast<std::ptrdiff_t>(pause_frame)));
  }
}

TEST_CASE("a returning player with its seat's RejoinKey is passed to rejoin, and play resumes") {
  GateRoom s;
  s.go();
  s.ticks(300);
  // Peer 1 leaves; its seat is lost and the session pauses.
  s.pds[0]->leave();
  REQUIRE(s.until(120, [&] { return s.hd->state() == ls::SessionState::paused; }));
  const std::uint64_t pause_frame = s.hd->core().nextFrame();
  s.ticks(30);
  comeBack(s, pause_frame);
}

TEST_CASE("a returning player learns the input delay it missed from RejoinAccepted (#168)") {
  GateRoom s;
  s.go();
  s.ticks(300);
  const std::uint8_t first = s.pls[0]->started()->input_delay;
  const auto next = static_cast<std::uint8_t>(first == 9 ? 12 : 9);
  SUBCASE("the change is in force at the pause, and the app lost it with its process") {
    REQUIRE(s.hd->changeInputDelay(next));
    REQUIRE(s.until(300, [&] { return !s.hd->core().schedule().pending(); }));
    s.ticks(60);
    REQUIRE(s.pds[0]->core().schedule().current() == next);
  }
  SUBCASE("the change is still pending at the pause, and the player never got it") {
    // Peer 1 hears nothing from the host from here: the change reaches only peer 2.
    s.net.addLinkOutage(s.host.ep, s.peers[0]->ep, s.net.now(), s.net.now() + 60'000'000);
    REQUIRE(s.hd->changeInputDelay(next));
    REQUIRE(s.hd->core().schedule().pending());
  }
  s.pds[0]->leave();
  REQUIRE(s.until(120, [&] { return s.hd->state() == ls::SessionState::paused; }));
  const std::uint64_t pause_frame = s.hd->core().nextFrame();
  s.ticks(30);
  CHECK(s.hd->core().schedule().current() == next);
  comeBack(s, pause_frame);
  CHECK(s.pds[0]->core().schedule().delayFor(pause_frame + 200) == next);
}

TEST_CASE("a Hello with the key of a player who is still connected is refused with in_session") {
  GateRoom s;
  s.go();
  s.ticks(120);
  Raw& twin = s.raw();
  REQUIRE(s.until(120, [&] { return twin.connected; }));
  twin.hello(2, s.claim(1));  // peer 2's own key, while peer 2 plays on
  s.ticks(60);
  REQUIRE(twin.refused);
  CHECK(twin.refused->reason == lb::RefuseReason::in_session);
  CHECK_FALSE(twin.accepted);  // rejoin() refused it: nothing was sent
  CHECK(s.gate->rejoined().empty());
  CHECK(s.hd->state() == ls::SessionState::running);
}

TEST_CASE("each peer gets its own RejoinKey at Go (#168)") {
  GateRoom s;
  s.go();
  REQUIRE(s.pls[0]->started()->rejoin_key);
  REQUIRE(s.pls[1]->started()->rejoin_key);
  CHECK(*s.pls[0]->started()->rejoin_key != *s.pls[1]->started()->rejoin_key);
  CHECK(*s.pls[0]->started()->rejoin_key != lb::RejoinKey{});
}

TEST_CASE("a returning Hello without the lost seat's key is refused with in_session (#168)") {
  GateRoom s;
  s.go();
  s.ticks(300);
  const lb::HelloRejoin own = s.claim(0);
  const lb::HelloRejoin other = s.claim(1);
  s.pds[0]->leave();
  REQUIRE(s.until(120, [&] { return s.hd->state() == ls::SessionState::paused; }));
  s.ticks(30);
  SUBCASE("no rejoin field, with the player's peer_tag") {
    Raw& r = s.raw();
    REQUIRE(s.until(120, [&] { return r.connected; }));
    r.hello(1);
    REQUIRE(s.until(120, [&] { return r.refused.has_value(); }));
    CHECK(r.refused->reason == lb::RefuseReason::in_session);
  }
  SUBCASE("the seat's peer with a wrong key") {
    lb::HelloRejoin wrong = own;
    wrong.key[31] ^= 1;
    Raw& r = s.raw();
    REQUIRE(s.until(120, [&] { return r.connected; }));
    r.hello(1, wrong);
    REQUIRE(s.until(120, [&] { return r.refused.has_value(); }));
    CHECK(r.refused->reason == lb::RefuseReason::in_session);
  }
  SUBCASE("the seat's peer with another player's key") {
    Raw& r = s.raw();
    REQUIRE(s.until(120, [&] { return r.connected; }));
    r.hello(1, lb::HelloRejoin{own.peer, other.key});
    REQUIRE(s.until(120, [&] { return r.refused.has_value(); }));
    CHECK(r.refused->reason == lb::RefuseReason::in_session);
  }
  SUBCASE("a peer id the session never had, with a real key") {
    Raw& r = s.raw();
    REQUIRE(s.until(120, [&] { return r.connected; }));
    r.hello(1, lb::HelloRejoin{static_cast<lb::PeerId>(own.peer + 50), own.key});
    REQUIRE(s.until(120, [&] { return r.refused.has_value(); }));
    CHECK(r.refused->reason == lb::RefuseReason::in_session);
    CHECK_FALSE(r.accepted);
  }
  CHECK(s.gate->rejoined().empty());
  CHECK(s.hd->state() == ls::SessionState::paused);
}
