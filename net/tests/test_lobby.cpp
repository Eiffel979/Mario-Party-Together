#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "mpt/core/sha256.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/lobby/lobby.h"
#include "mpt/net/sim/network_sim.h"

using namespace mpt::net;
using namespace mpt::net::lobby;
using namespace mpt::net::sim;

namespace {

constexpr std::uint64_t kTickUs = 16 * kMillisecond;

HostIdentity identity() {
  HostIdentity h;
  h.app_version = "1.0.0";
  h.core_contract_version = mpt::kCoreContractVersion;
  h.platform = "windows-x64";
  h.title = mpt::TitleId::mp4;
  h.dump_sha256.fill(0x11);
  h.build_id.fill(0x22);
  return h;
}

std::vector<std::byte> ruleset(char fill, std::size_t n = 64) { return std::vector<std::byte>(n, static_cast<std::byte>(fill)); }

struct Node {
  explicit Node(NetworkSim& net) : socket(net, net.addEndpoint()), endpoint(socket) {}
  SimSocket socket;
  Endpoint endpoint;
};

struct Joiner {
  Joiner(NetworkSim& net, const NetAddress& host, const mpt::net::crypto::Key32& host_key, Hello hello, PeerLimits limits,
         PeerLobby::RulesetCheck check = {})
      : node(net) {
    conn = node.endpoint.connect(host, host_key, net.now());
    lobby = std::make_unique<PeerLobby>(node.endpoint, conn, std::move(hello), limits, std::move(check));
  }
  Node node;
  ConnectionId conn = 0;
  std::unique_ptr<PeerLobby> lobby;
};

Hello helloFor(const HostIdentity& h, std::uint8_t tag) {
  Hello x;
  x.app_version = h.app_version;
  x.core_contract_version = h.core_contract_version;
  x.platform = h.platform;
  x.title = h.title;
  x.dump_sha256 = h.dump_sha256;
  x.build_id = h.build_id;
  x.peer_tag.fill(tag);
  return x;
}

struct Room {
  explicit Room(HostLobby::Config config, std::uint64_t seed = 5) : net(seed), host_node(net) {
    REQUIRE(mpt::net::crypto::initialize());
    net.setDefaultProfile(*profileByName("o2"));
    keys = mpt::net::crypto::generateKeyPair();
    host_node.endpoint.listen(keys);
    if (config.identity.app_version.empty()) config.identity = identity();
    if (config.ruleset.empty()) config.ruleset = ruleset('a');
    host = std::make_unique<HostLobby>(host_node.endpoint, std::move(config));
  }

  Joiner& join(Hello hello, PeerLimits limits = {}, PeerLobby::RulesetCheck check = {}) {
    joiners.push_back(std::make_unique<Joiner>(net, host_node.socket.address(), keys.public_key, std::move(hello), limits,
                                               std::move(check)));
    return *joiners.back();
  }
  Joiner& join(std::uint8_t tag = 1, PeerLimits limits = {}) { return join(helloFor(identity(), tag), limits); }

  void run(std::uint64_t duration_us) {
    const std::uint64_t end = net.now() + duration_us;
    while (net.now() < end) {
      net.advanceBy(kTickUs);
      host->tick(net.now());
      for (auto& j : joiners) j->lobby->tick(net.now());
    }
  }

  NetworkSim net;
  Node host_node;
  mpt::net::crypto::KeyPair keys;
  std::unique_ptr<HostLobby> host;
  std::vector<std::unique_ptr<Joiner>> joiners;
};

}  // namespace

TEST_CASE("two peers join, ready and start: everyone ends with the host's values") {
  HostLobby::Config c;
  c.seed = 0xC0FFEE;
  c.input_delay = 4;
  Room room(c);
  Joiner& a = room.join(1);
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
  REQUIRE(b.lobby->phase() == LobbyPhase::lobby);
  const PeerId ida = *a.lobby->self();
  const PeerId idb = *b.lobby->self();
  CHECK(ida != idb);
  CHECK(room.host->peers().size() == 2);
  // Each joiner got one seat at Welcome, and the offer.
  REQUIRE(a.lobby->lobbyState());
  CHECK(std::count_if(room.host->seats().begin(), room.host->seats().end(),
                      [](const SeatEntry& s) { return s.kind == SeatWire::human; }) == 3);
  CHECK(a.lobby->offerHash() == room.host->offerHash());
  CHECK_FALSE(room.host->start());  // nobody is ready

  REQUIRE(a.lobby->setReady(true));
  REQUIRE(b.lobby->setReady(true));
  room.run(1 * kSecond);
  CHECK(room.host->isReady(ida));
  CHECK(a.lobby->lobbyState()->peers.size() == 2);
  REQUIRE(room.host->start());
  room.run(2 * kSecond);

  REQUIRE(room.host->phase() == LobbyPhase::started);
  for (Joiner* j : {&a, &b}) {
    REQUIRE(j->lobby->phase() == LobbyPhase::started);
    const auto& s = *j->lobby->started();
    CHECK(s.seed == 0xC0FFEE);
    CHECK(s.input_delay == 4);
    for (std::size_t i = 0; i < s.seats.size(); ++i) {
      CHECK(s.seats[i].kind == room.host->started()->seats[i].kind);
      CHECK(s.seats[i].peer == room.host->started()->seats[i].peer);
    }
    CHECK(s.ruleset == ruleset('a'));
    CHECK_FALSE(s.save_media);
  }
  const auto& hs = *room.host->started();
  CHECK(hs.peers.size() == 2);
  CHECK(hs.seats[0].kind == mpt::net::lockstep::SeatKind::human);
  CHECK(hs.seats[0].peer == mpt::net::lockstep::kHostPeer);
  // Ticking a started lobby does nothing: lockstep owns the endpoint.
  room.run(500 * kMillisecond);
  CHECK(room.host->phase() == LobbyPhase::started);
}

TEST_CASE("a joiner the host refuses learns the reason and the host's value (O4)") {
  struct Case {
    const char* name;
    void (*change)(Hello&);
    RefuseReason reason;
  };
  const Case cases[] = {
      {"protocol", [](Hello& h) { h.protocol_major = 2; }, RefuseReason::protocol},
      {"app_version", [](Hello& h) { h.app_version = "0.9.0"; }, RefuseReason::app_version},
      {"core_contract", [](Hello& h) { h.core_contract_version = 99; }, RefuseReason::core_contract},
      {"platform", [](Hello& h) { h.platform = "linux-x64"; }, RefuseReason::platform},
      {"title", [](Hello& h) { h.title = mpt::TitleId::mp6; }, RefuseReason::title},
      {"dump", [](Hello& h) { h.dump_sha256.fill(0xEE); }, RefuseReason::dump},
      {"build_id", [](Hello& h) { h.build_id.fill(0xEE); }, RefuseReason::build_id},
      {"unpinned", [](Hello& h) { h.unpinned = true; }, RefuseReason::unpinned},
      {"role", [](Hello& h) { h.role = Role::spectator; }, RefuseReason::role},
  };
  for (const Case& c : cases) {
    CAPTURE(c.name);
    Room room({});
    Hello h = helloFor(identity(), 1);
    c.change(h);
    Joiner& j = room.join(h);
    room.run(2 * kSecond);
    REQUIRE(j.lobby->refused());
    CHECK(j.lobby->refused()->reason == c.reason);
    CHECK(j.lobby->phase() == LobbyPhase::closed);
    CHECK(room.host->peers().empty());
    CHECK(room.host_node.endpoint.connectionCount() == 0);
  }
  // The dump refusal shows the host's dump, in hex.
  Room room({});
  Hello h = helloFor(identity(), 1);
  h.dump_sha256.fill(0);
  Joiner& j = room.join(h);
  room.run(2 * kSecond);
  REQUIRE(j.lobby->refused());
  CHECK(j.lobby->refused()->host_value == toHex(identity().dump_sha256));
}

TEST_CASE("the room password: missing and wrong both give password, the right one joins") {
  HostLobby::Config c;
  c.password = std::string("open sesame");
  Room room(c);
  Joiner& none = room.join(1);
  Hello wrong = helloFor(identity(), 2);
  wrong.room_password = std::string("open sesam");
  Joiner& bad = room.join(wrong);
  Hello right = helloFor(identity(), 3);
  right.room_password = std::string("open sesame");
  Joiner& good = room.join(right);
  room.run(2 * kSecond);
  REQUIRE(none.lobby->refused());
  CHECK(none.lobby->refused()->reason == RefuseReason::password);
  REQUIRE(bad.lobby->refused());
  CHECK(bad.lobby->refused()->reason == RefuseReason::password);
  CHECK(bad.lobby->refused()->host_value.empty());
  CHECK(good.lobby->phase() == LobbyPhase::lobby);
}

TEST_CASE("room_full when no seat is empty; the host opens a cpu seat to let one more in") {
  HostLobby::Config c;
  c.host_seats = 2;
  Room room(c);
  REQUIRE(room.host->setSeat(3, SeatWire::cpu));
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(b.lobby->refused());
  CHECK(b.lobby->refused()->reason == RefuseReason::room_full);
  CHECK_FALSE(room.host->setSeat(2, SeatWire::empty));  // a's seat is a's
  REQUIRE(room.host->setSeat(3, SeatWire::empty));
  Joiner& c2 = room.join(3);
  room.run(2 * kSecond);
  CHECK(c2.lobby->phase() == LobbyPhase::lobby);
}

TEST_CASE("ClaimSeats takes more seats only in full, and pads count from 0") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  const PeerId id = *a.lobby->self();
  REQUIRE(a.lobby->claimSeats(3));
  room.run(1 * kSecond);
  std::vector<std::uint8_t> pads;
  for (const SeatEntry& s : room.host->seats()) {
    if (s.kind == SeatWire::human && s.peer == id) pads.push_back(s.local_pad);
  }
  std::sort(pads.begin(), pads.end());
  CHECK(pads == std::vector<std::uint8_t>{0, 1, 2});
  CHECK(a.lobby->lobbyState()->seats == room.host->seats());

  // Four would need a seat the host holds: nothing changes.
  REQUIRE(a.lobby->claimSeats(4));
  room.run(1 * kSecond);
  CHECK(std::count_if(room.host->seats().begin(), room.host->seats().end(),
                      [&](const SeatEntry& s) { return s.kind == SeatWire::human && s.peer == id; }) == 3);
  // Fewer gives back the highest pads, and the seat change clears that peer's ready.
  REQUIRE(a.lobby->setReady(true));
  room.run(500 * kMillisecond);
  CHECK(room.host->isReady(id));
  REQUIRE(a.lobby->claimSeats(1));
  room.run(1 * kSecond);
  CHECK_FALSE(room.host->isReady(id));
  pads.clear();
  for (const SeatEntry& s : room.host->seats()) {
    if (s.kind == SeatWire::human && s.peer == id) pads.push_back(s.local_pad);
  }
  CHECK(pads == std::vector<std::uint8_t>{0});
}

TEST_CASE("a ready sent for an older offer does not count for the new one") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  const PeerId id = *a.lobby->self();
  // The host changes the rules and the peer readies before the new offer reaches it.
  REQUIRE(room.host->setRuleset(ruleset('b')));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  CHECK_FALSE(room.host->isReady(id));
  CHECK(a.lobby->offerHash() == room.host->offerHash());
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  CHECK(room.host->isReady(id));
  // A new offer clears every ready.
  REQUIRE(room.host->setRuleset(ruleset('c')));
  CHECK_FALSE(room.host->isReady(id));
  CHECK_FALSE(room.host->start());
}

TEST_CASE("a ruleset of exactly kMaxCanonicalRulesetBytes crosses as one offer") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  const auto big = ruleset('z', kMaxCanonicalRulesetBytes);
  REQUIRE(room.host->setRuleset(big));
  CHECK_FALSE(room.host->setRuleset(ruleset('z', kMaxCanonicalRulesetBytes + 1)));
  room.run(5 * kSecond);
  CHECK(a.lobby->phase() == LobbyPhase::lobby);
  CHECK(a.lobby->offerHash() == mpt::Sha256::of(big));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  room.run(2 * kSecond);
  REQUIRE(a.lobby->started());
  CHECK(a.lobby->started()->ruleset == big);
}

TEST_CASE("a ruleset the peer cannot decode is refused as a host value") {
  Room room({});
  PeerLobby::RulesetCheck reject = [](std::span<const std::byte>) { return false; };
  Joiner& a = room.join(helloFor(identity(), 1), {}, reject);
  room.run(2 * kSecond);
  CHECK(a.lobby->refusedHost() == StartField::ruleset);
  CHECK(a.lobby->phase() == LobbyPhase::closed);
  REQUIRE(room.host->peerRefusals().size() == 1);
  CHECK(room.host->peerRefusals()[0] == StartField::ruleset);
  CHECK(room.host->peers().empty());
}

TEST_CASE("host_image: a public joiner refuses it before any body, a private one loads it") {
  std::vector<std::byte> image(4096);
  for (std::size_t i = 0; i < image.size(); ++i) image[i] = static_cast<std::byte>(i * 7);

  SUBCASE("a listed room cannot offer its image") {
    HostLobby::Config c;
    c.ever_listed = true;
    Room room(c);
    CHECK_FALSE(room.host->setSaveMedia(image));
  }
  SUBCASE("a public joiner refuses host_image") {
    Room room({});
    Joiner& a = room.join(1);  // joined publicly
    room.run(2 * kSecond);
    REQUIRE(room.host->setSaveMedia(image));
    REQUIRE(a.lobby->setReady(true));
    room.run(1 * kSecond);
    REQUIRE(room.host->start());
    room.run(2 * kSecond);
    CHECK(a.lobby->refusedHost() == StartField::save_media_mode);
    CHECK_FALSE(a.lobby->waitingForMedia());
    REQUIRE(room.host->peerRefusals().size() == 1);
    CHECK(room.host->peerRefusals()[0] == StartField::save_media_mode);
    CHECK(room.host->phase() == LobbyPhase::lobby);  // the start is off
  }
  SUBCASE("a private joiner loads the image and starts") {
    Room room({});
    PeerLimits priv;
    priv.joined = JoinKind::private_room;
    Joiner& a = room.join(1, priv);
    room.run(2 * kSecond);
    REQUIRE(room.host->setSaveMedia(image));
    REQUIRE(a.lobby->setReady(true));
    room.run(1 * kSecond);
    REQUIRE(room.host->start());
    room.run(1 * kSecond);
    REQUIRE(a.lobby->waitingForMedia());
    CHECK_FALSE(a.lobby->provideSaveMedia(std::vector<std::byte>(100)));  // not the declared size
    REQUIRE(a.lobby->provideSaveMedia(image));
    room.run(2 * kSecond);
    REQUIRE(a.lobby->started());
    CHECK(a.lobby->started()->save_media == image);
    CHECK(room.host->started()->save_media == image);
  }
  SUBCASE("an image that does not match is refused with save_media_hash") {
    Room room({});
    PeerLimits priv;
    priv.joined = JoinKind::private_room;
    Joiner& a = room.join(1, priv);
    room.run(2 * kSecond);
    REQUIRE(room.host->setSaveMedia(image));
    REQUIRE(a.lobby->setReady(true));
    room.run(1 * kSecond);
    REQUIRE(room.host->start());
    room.run(1 * kSecond);
    auto other = image;
    other[0] ^= std::byte{1};
    REQUIRE(a.lobby->provideSaveMedia(other));
    room.run(2 * kSecond);
    REQUIRE(a.lobby->refused());
    CHECK(a.lobby->refused()->reason == RefuseReason::save_media_hash);
    CHECK(a.lobby->refused()->host_value == toHex(mpt::Sha256::of(image)));
  }
}

TEST_CASE("kick, and a ban that holds by peer_tag") {
  Room room({});
  Joiner& a = room.join(1);
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(room.host->kick(*a.lobby->self(), false));
  REQUIRE(room.host->kick(*b.lobby->self(), true));
  room.run(1 * kSecond);
  CHECK(a.lobby->kicked() == KickReason::kicked);
  CHECK(b.lobby->kicked() == KickReason::banned);
  CHECK(room.host->peers().empty());

  // A kicked peer may come back; a banned tag may not.
  Joiner& a2 = room.join(1);
  Joiner& b2 = room.join(2);
  room.run(2 * kSecond);
  CHECK(a2.lobby->phase() == LobbyPhase::lobby);
  REQUIRE(b2.lobby->refused());
  CHECK(b2.lobby->refused()->reason == RefuseReason::banned);
  CHECK(*a2.lobby->self() > *b.lobby->self());  // ids are never reused
}

TEST_CASE("a connection that never sends Hello is closed after 5 s; at most 8 wait") {
  Room room({});
  std::vector<std::unique_ptr<Node>> silent;
  for (int i = 0; i < 10; ++i) {
    silent.push_back(std::make_unique<Node>(room.net));
    (void)silent.back()->endpoint.connect(room.host_node.socket.address(), room.keys.public_key, room.net.now());
  }
  for (int t = 0; t < 120; ++t) {  // ~2 s
    room.net.advanceBy(kTickUs);
    room.host->tick(room.net.now());
    for (auto& n : silent) (void)n->endpoint.poll(room.net.now());
  }
  CHECK(room.host->awaitingHello() <= HostLobby::kMaxAwaitingHello);
  CHECK(room.host->awaitingHello() == 8);
  for (int t = 0; t < 300; ++t) {  // ~5 s more
    room.net.advanceBy(kTickUs);
    room.host->tick(room.net.now());
    for (auto& n : silent) (void)n->endpoint.poll(room.net.now());
  }
  CHECK(room.host->awaitingHello() == 0);
  CHECK(room.host_node.endpoint.connectionCount() == 0);
}

TEST_CASE("a second Hello or a lobby message out of turn is that peer's fault") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
  REQUIRE(a.node.endpoint.sendReliable(a.conn, static_cast<std::uint16_t>(MsgType::hello), encodeHello(helloFor(identity(), 1)),
                                       true));
  room.run(2 * kSecond);
  CHECK(room.host->peers().empty());
  CHECK(a.lobby->phase() == LobbyPhase::closed);
  CHECK(a.lobby->closeReason() == CloseReason::malformed);

  // A Ready before any StartSession.
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(b.lobby->phase() == LobbyPhase::lobby);
  REQUIRE(b.node.endpoint.sendReliable(b.conn, static_cast<std::uint16_t>(MsgType::ready), encodeReady(Ready{}), true));
  room.run(2 * kSecond);
  CHECK(room.host->peers().empty());
}

TEST_CASE("a peer that leaves between StartSession and Go puts the room back in the lobby") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  Joiner& a = room.join(1, priv);
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->setReady(true));
  REQUIRE(b.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  b.lobby->leave();  // before StartSession reaches it, so it never sends Ready: no Go
  room.run(2 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::lobby);
  CHECK(a.lobby->phase() == LobbyPhase::lobby);
  CHECK_FALSE(room.host->isReady(*a.lobby->self()));
}

TEST_CASE("a ready or seat claim that crosses StartSession is ignored, not a fault") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  // The peer has not seen StartSession yet: its lobby messages cross it.
  REQUIRE(a.lobby->claimSeats(2));
  REQUIRE(a.lobby->setReady(false));
  room.run(2 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::started);
  CHECK(a.lobby->phase() == LobbyPhase::started);
}
