#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "mpt/core/ruleset.h"
#include "mpt/core/sha256.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/lobby/auto_delay.h"
#include "mpt/net/lobby/lobby.h"
#include "mpt/net/lockstep/zstd_compressor.h"
#include "mpt/net/sim/network_sim.h"

using namespace mpt::net;
using namespace mpt::net::lobby;
using namespace mpt::net::sim;

namespace {

constexpr std::uint64_t kTickUs = 16 * kMillisecond;

mpt::net::lockstep::ICompressor& zstd() {
  static mpt::net::lockstep::ZstdCompressor z;
  return z;
}

// Bytes zstd cannot shrink, so a transfer of them takes many chunks.
std::vector<std::byte> noise(std::size_t n, std::uint64_t seed) {
  std::vector<std::byte> out(n);
  std::uint64_t x = seed * 0x9E3779B97F4A7C15ULL + 1;
  for (auto& b : out) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    b = static_cast<std::byte>(x & 0xFF);
  }
  return out;
}

HostIdentity identity() {
  HostIdentity h;
  h.app_version = "1.0.0";
  h.core_contract_version = mpt::kCoreContractVersion;
  h.platform = "windows-x64";
  h.title = mpt::TitleId::mp4;
  h.dump_sha256.fill(0x11);
  h.build_id.fill(0x22);
  h.module_sha256.fill(0x5A);
  return h;
}

std::vector<std::byte> bytesOf(std::string_view text) {
  std::vector<std::byte> out(text.size());
  std::memcpy(out.data(), text.data(), text.size());
  return out;
}

std::vector<std::byte> encode(const mpt::TitledRuleset& r) {
  const auto enc = mpt::encode_canonical_ruleset(r);
  const auto* text = std::get_if<std::string>(&enc);
  REQUIRE(text != nullptr);
  return bytesOf(*text);
}

// Canonical bytes of an mp4 ruleset; `variant` picks the seed, so each variant is another offer.
std::vector<std::byte> ruleset(char variant) {
  mpt::TitledRuleset r;
  r.title = mpt::TitleId::mp4;
  r.rules.seed = static_cast<std::uint64_t>(variant);
  r.rules.turn_count = 20;
  return encode(r);
}

// Bytes no peer decodes (not canonical).
std::vector<std::byte> garbage(char fill, std::size_t n = 64) { return std::vector<std::byte>(n, static_cast<std::byte>(fill)); }

// Canonical bytes of exactly `size`: title options with 64-character values, the last one sized
// to make up the rest.
std::vector<std::byte> rulesetOfSize(std::size_t size) {
  mpt::TitledRuleset r;
  r.title = mpt::TitleId::mp4;
  auto sizeOf = [](const mpt::TitledRuleset& x) -> std::size_t {
    const auto enc = mpt::encode_canonical_ruleset(x);
    const auto* text = std::get_if<std::string>(&enc);
    return text ? text->size() : SIZE_MAX;
  };
  auto option = [](std::size_t i, std::size_t chars) {
    char key[32];
    std::snprintf(key, sizeof key, "mp4.option.o%05zu", i);
    return mpt::TitleOption{key, std::string(chars, 'a')};
  };
  while (true) {  // as many full options as fit
    r.rules.title_options.push_back(option(r.rules.title_options.size(), 64));
    if (sizeOf(r) > size) {
      r.rules.title_options.pop_back();
      break;
    }
  }
  // Shrink the last full option a character at a time until one more option fits exactly.
  for (std::size_t shrink = 0; shrink < 64; ++shrink) {
    auto& last = std::get<std::string>(r.rules.title_options.back().value);
    last.resize(64 - shrink);
    for (std::size_t chars = 1; chars <= 64; ++chars) {
      auto x = r;
      x.rules.title_options.push_back(option(x.rules.title_options.size(), chars));
      if (sizeOf(x) == size) return encode(x);
    }
  }
  FAIL("no ruleset of that size");
  return {};
}

struct Node {
  explicit Node(NetworkSim& net) : ep(net.addEndpoint()), socket(net, ep), endpoint(socket) {}
  EndpointId ep;
  SimSocket socket;
  Endpoint endpoint;
};

// Boots at once: what most tests want. The boot tests turn it off.
template <typename Lobby>
void bootNow(Lobby& lobby) {
  if (const auto p = lobby.pendingStart()) REQUIRE(lobby.booted(p->start_id));
}

struct Joiner {
  Joiner(NetworkSim& net, const NetAddress& host, const mpt::net::crypto::Key32& host_key, Hello hello, PeerLimits limits)
      : node(net) {
    conn = node.endpoint.connect(host, host_key, net.now());
    lobby = std::make_unique<PeerLobby>(node.endpoint, conn, std::move(hello), limits, &zstd());
  }
  Node node;
  ConnectionId conn = 0;
  std::unique_ptr<PeerLobby> lobby;
  void tick(std::uint64_t now) {
    if (frozen) return;
    lobby->tick(now);
    if (auto_boot) bootNow(*lobby);
  }
  bool frozen = false;  // not ticked: it reads nothing and acknowledges nothing
  bool auto_boot = true;
};

Hello helloFor(const HostIdentity& h, std::uint8_t tag) {
  Hello x;
  x.app_version = h.app_version;
  x.core_contract_version = h.core_contract_version;
  x.platform = h.platform;
  x.title = h.title;
  x.dump_sha256 = h.dump_sha256;
  x.build_id = h.build_id;
  x.module_sha256 = h.module_sha256;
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
    if (config.compressor == nullptr) config.compressor = &zstd();
    host = std::make_unique<HostLobby>(host_node.endpoint, std::move(config));
  }

  Joiner& join(Hello hello, PeerLimits limits = {}) {
    joiners.push_back(std::make_unique<Joiner>(net, host_node.socket.address(), keys.public_key, std::move(hello), limits));
    return *joiners.back();
  }
  Joiner& join(std::uint8_t tag = 1, PeerLimits limits = {}) { return join(helloFor(identity(), tag), limits); }

  void run(std::uint64_t duration_us) {
    const std::uint64_t end = net.now() + duration_us;
    while (net.now() < end) {
      net.advanceBy(kTickUs);
      tickHost();
      for (auto& j : joiners) j->tick(net.now());
    }
  }
  void tickHost() {
    host->tick(net.now());
    if (auto_boot) bootNow(*host);
  }

  NetworkSim net;
  Node host_node;
  mpt::net::crypto::KeyPair keys;
  std::unique_ptr<HostLobby> host;
  std::vector<std::unique_ptr<Joiner>> joiners;
  bool auto_boot = true;  // the host's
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
      {"module", [](Hello& h) { h.module_sha256[0] ^= 1; }, RefuseReason::module},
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
  const auto big = rulesetOfSize(mpt::kMaxCanonicalRulesetBytes);
  REQUIRE(big.size() == mpt::kMaxCanonicalRulesetBytes);
  REQUIRE(room.host->setRuleset(big));
  CHECK_FALSE(room.host->setRuleset(garbage('z', mpt::kMaxCanonicalRulesetBytes + 1)));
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
  mpt::TitledRuleset other;
  other.title = mpt::TitleId::mp5;
  const std::vector<std::byte> offers[] = {
      garbage('a'),                                     // not canonical JSON
      bytesOf(R"({"format":"mpt.resolved_ruleset"})"),  // JSON, not a ruleset
      encode(other),                                    // canonical, for another title
  };
  for (const auto& offer : offers) {
    CAPTURE(offer.size());
    HostLobby::Config config;
    config.ruleset = offer;  // the first offer is the caller's: not checked by the host
    Room room(config);
    Joiner& a = room.join(1);
    room.run(2 * kSecond);
    CHECK(a.lobby->refusedHost() == StartField::ruleset);
    CHECK(a.lobby->phase() == LobbyPhase::closed);
    CHECK_FALSE(a.lobby->offer());
    REQUIRE(room.host->peerRefusals().size() == 1);
    CHECK(room.host->peerRefusals()[0] == StartField::ruleset);
    CHECK(room.host->peers().empty());
  }
}

TEST_CASE("the peer decodes the host's ruleset and never resolves it; the host offers only decodable bytes") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->offer());
  CHECK(a.lobby->offer()->title == mpt::TitleId::mp4);
  CHECK(a.lobby->offer()->rules.seed == static_cast<std::uint64_t>('a'));
  CHECK(a.lobby->offer()->rules.turn_count == 20);
  // A non-canonical spelling of the same ruleset (a space) is refused, so one ruleset has one hash.
  auto spaced = ruleset('b');
  spaced.insert(spaced.begin() + 1, std::byte{' '});
  CHECK_FALSE(room.host->setRuleset(spaced));
  CHECK_FALSE(room.host->setRuleset(garbage('x')));
  mpt::TitledRuleset other;
  other.title = mpt::TitleId::mp5;
  CHECK_FALSE(room.host->setRuleset(encode(other)));  // not the room's title
  REQUIRE(room.host->setRuleset(ruleset('b')));
  room.run(1 * kSecond);
  REQUIRE(a.lobby->offer());
  CHECK(a.lobby->offer()->rules.seed == static_cast<std::uint64_t>('b'));
  CHECK(a.lobby->phase() == LobbyPhase::lobby);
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
    room.run(2 * kSecond);  // StartSession, then the image as a transfer, then Ready and Go
    REQUIRE(a.lobby->started());
    CHECK(a.lobby->started()->save_media == image);
    CHECK(room.host->started()->save_media == image);
  }
  SUBCASE("a Ready with another image's hash is refused with save_media_hash") {
    Room room({});
    PeerLimits priv;
    priv.joined = JoinKind::private_room;
    Joiner& a = room.join(1, priv);
    room.run(2 * kSecond);
    REQUIRE(room.host->setSaveMedia(image));
    REQUIRE(a.lobby->setReady(true));
    room.run(1 * kSecond);
    REQUIRE(room.host->start());  // its 4 KiB image goes out in full at once
    // A hostile peer answers before its lobby does, with the hash of other bytes.
    auto other = image;
    other[0] ^= std::byte{1};
    REQUIRE(a.node.endpoint.sendReliable(a.conn, static_cast<std::uint16_t>(MsgType::ready),
                                         encodeReady(Ready{1, *a.lobby->offerHash(), mpt::Sha256::of(other)}), true));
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
  REQUIRE(b.node.endpoint.sendReliable(b.conn, static_cast<std::uint16_t>(MsgType::ready), encodeReady(Ready{1, {}, {}}), true));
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

// ---- start ids (amendment item 14a), in_session and the closing bound ----

namespace {

// An endpoint driven by hand, to put messages in exactly the order a test needs.
struct Raw {
  explicit Raw(NetworkSim& net) : node(net) {}
  Node node;
  ConnectionId conn = 0;
  bool connected = false;
  std::vector<DeliveredMessage> got;
  void poll(std::uint64_t now) {
    for (auto& e : node.endpoint.poll(now)) {
      if (const auto* c = std::get_if<EvConnected>(&e)) {
        connected = true;
        if (conn == 0) conn = c->id;
      }
      if (auto* m = std::get_if<EvMessage>(&e)) got.push_back(std::move(m->message));
    }
  }
  bool send(MsgType t, const std::vector<std::byte>& body) {
    return node.endpoint.sendReliable(conn, static_cast<std::uint16_t>(t), body, true);
  }
  std::vector<DeliveredMessage> of(MsgType t) const {
    std::vector<DeliveredMessage> out;
    for (const auto& m : got) {
      if (m.type == static_cast<std::uint16_t>(t)) out.push_back(m);
    }
    return out;
  }
};

void step(Room& room, std::vector<Raw*> raws, std::uint64_t duration_us) {
  const std::uint64_t end = room.net.now() + duration_us;
  while (room.net.now() < end) {
    room.net.advanceBy(kTickUs);
    room.tickHost();
    for (auto& j : room.joiners) j->tick(room.net.now());
    for (Raw* r : raws) r->poll(room.net.now());
  }
}

Raw& rawJoin(Room& room, std::vector<std::unique_ptr<Raw>>& keep, Hello hello) {
  keep.push_back(std::make_unique<Raw>(room.net));
  Raw& r = *keep.back();
  r.conn = r.node.endpoint.connect(room.host_node.socket.address(), room.keys.public_key, room.net.now());
  for (int t = 0; t < 200 && !r.connected; ++t) step(room, {&r}, kTickUs);
  REQUIRE(r.connected);
  REQUIRE(r.send(MsgType::hello, encodeHello(hello)));
  return r;
}

}  // namespace

TEST_CASE("other module bytes under an equal build_id are refused before any lobby message (#189)") {
  for (const bool zero : {false, true}) {
    CAPTURE(zero);
    Room room({});
    std::vector<std::unique_ptr<Raw>> keep;
    Hello h = helloFor(identity(), 1);
    if (zero) h.module_sha256 = {};
    else h.module_sha256[31] ^= 1;
    Raw& p = rawJoin(room, keep, h);
    step(room, {&p}, 1 * kSecond);
    REQUIRE(p.got.size() == 1);  // the Refuse and nothing else: no Welcome, offer or LobbyState
    REQUIRE(p.got[0].type == static_cast<std::uint16_t>(MsgType::refuse));
    const auto r = decodeRefuse(p.got[0].body);
    REQUIRE(r);
    CHECK(r->reason == (zero ? RefuseReason::malformed : RefuseReason::module));
    CHECK(r->host_value == (zero ? std::string{} : toHex(identity().module_sha256)));
    CHECK(room.host->peers().empty());
  }
}

TEST_CASE("a stale Ready from a cancelled start never counts for the next one (14a)") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawJoin(room, keep, helloFor(identity(), 1));
  step(room, {&p}, 1 * kSecond);
  REQUIRE(p.of(MsgType::welcome).size() == 1);
  const Sha256 offer = room.host->offerHash();
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
  step(room, {&p}, 500 * kMillisecond);
  REQUIRE(room.host->isReady(1));

  // Start 1, cancelled at once. The peer's SetReady that crossed start 1 lands after the cancel
  // and counts, so the host can start again before start 1's Ready arrives.
  REQUIRE(room.host->start());
  REQUIRE(room.host->cancelStart());
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
  step(room, {&p}, 500 * kMillisecond);
  REQUIRE(room.host->isReady(1));
  REQUIRE(room.host->start());  // start 2

  // Start 1's Ready arrives now: ignored. The peer is not loaded, no Go, no fault.
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
  step(room, {&p}, 500 * kMillisecond);
  CHECK(room.host->phase() == LobbyPhase::starting);
  CHECK(room.host->peers().size() == 1);
  CHECK(p.of(MsgType::go).empty());

  // The real Ready for start 2: Go for start 2.
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{2, offer, {}})));
  step(room, {&p}, 500 * kMillisecond);
  CHECK(room.host->phase() == LobbyPhase::started);
  const auto gos = p.of(MsgType::go);
  REQUIRE(gos.size() == 1);
  CHECK(decodeGo(gos[0].body)->start_id == 2);
  const auto starts = p.of(MsgType::start_session);
  REQUIRE(starts.size() == 2);
  CHECK(decodeStartSession(starts[0].body)->start_id == 1);
  CHECK(decodeStartSession(starts[1].body)->start_id == 2);
  const auto cancels = p.of(MsgType::start_cancelled);
  REQUIRE(cancels.size() == 1);
  CHECK(decodeStartCancelled(cancels[0].body) == StartId{1});
}

TEST_CASE("a Ready for a start id never issued is a protocol fault") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawJoin(room, keep, helloFor(identity(), 1));
  step(room, {&p}, 1 * kSecond);
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, room.host->offerHash()})));
  step(room, {&p}, 500 * kMillisecond);
  REQUIRE(room.host->start());
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{2, room.host->offerHash(), {}})));
  step(room, {&p}, 1 * kSecond);
  CHECK(room.host->peers().empty());
  CHECK(room.host->phase() == LobbyPhase::lobby);
}

TEST_CASE("a peer ignores a Go or StartCancelled for an older start and faults on an unknown one") {
  REQUIRE(mpt::net::crypto::initialize());
  NetworkSim net(9);
  net.setDefaultProfile(*profileByName("o2"));
  const auto keys = mpt::net::crypto::generateKeyPair();
  const auto offer = ruleset('q');
  const Sha256 offer_hash = mpt::Sha256::of(offer);

  auto session = [&](StartId id) {
    StartSession s;
    s.start_id = id;
    s.ruleset_hash = offer_hash;
    s.seed = 1;
    s.seats = {{SeatWire::human, 0, 0}, {SeatWire::human, 1, 0}};
    s.input_delay = 2;
    s.checkpoint_interval = kCheckpointInterval;
    return encodeStartSession(s);
  };
  struct Rig {
    Rig(NetworkSim& n, const mpt::net::crypto::KeyPair& k) : host(n), peer_node(n) {
      host.node.endpoint.listen(k);
      const ConnectionId c = peer_node.endpoint.connect(host.node.socket.address(), k.public_key, n.now());
      lobby = std::make_unique<PeerLobby>(peer_node.endpoint, c, helloFor(identity(), 1), PeerLimits{});
    }
    void run(NetworkSim& n, std::uint64_t us) {
      const std::uint64_t end = n.now() + us;
      while (n.now() < end) {
        n.advanceBy(kTickUs);
        host.poll(n.now());
        lobby->tick(n.now());
        bootNow(*lobby);
      }
    }
    Raw host;
    Node peer_node;
    std::unique_ptr<PeerLobby> lobby;
  };

  SUBCASE("stale ids are ignored") {
    Rig rig(net, keys);
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.of(MsgType::hello).size() == 1);
    REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
    REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
    REQUIRE(rig.host.send(MsgType::start_session, session(1)));
    rig.run(net, 1 * kSecond);  // booted: its Ready is out
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(1)));
    REQUIRE(rig.host.send(MsgType::go, encodeGo(Go{1, 0})));             // for start 1: ignored
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(1)));  // again: ignored
    REQUIRE(rig.host.send(MsgType::start_session, session(2)));
    rig.run(net, 1 * kSecond);
    CHECK(rig.lobby->phase() == LobbyPhase::starting);
    const auto readies = rig.host.of(MsgType::ready);
    REQUIRE(readies.size() == 2);
    CHECK(decodeReady(readies[0].body)->start_id == 1);
    CHECK(decodeReady(readies[1].body)->start_id == 2);
    RejoinKey key{};
    key[3] = 3;
    REQUIRE(rig.host.send(MsgType::rejoin_key, encodeRejoinKey(key)));
    REQUIRE(rig.host.send(MsgType::go, encodeGo(Go{2, 0})));
    rig.run(net, 1 * kSecond);
    CHECK(rig.lobby->phase() == LobbyPhase::started);
    CHECK(rig.lobby->started()->rejoin_key == key);
  }
  SUBCASE("a RejoinKey outside a start, or a second one, is malformed (#168)") {
    for (const bool in_lobby : {true, false}) {
      CAPTURE(in_lobby);
      Rig rig(net, keys);
      rig.run(net, 1 * kSecond);
      REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
      REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
      if (!in_lobby) {
        REQUIRE(rig.host.send(MsgType::start_session, session(1)));
        REQUIRE(rig.host.send(MsgType::rejoin_key, encodeRejoinKey(RejoinKey{})));
      }
      REQUIRE(rig.host.send(MsgType::rejoin_key, encodeRejoinKey(RejoinKey{})));
      rig.run(net, 1 * kSecond);
      CHECK(rig.lobby->closeReason() == CloseReason::malformed);
    }
  }
  SUBCASE("a Go before the peer's RejoinKey is malformed (#168)") {
    Rig rig(net, keys);
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
    REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
    REQUIRE(rig.host.send(MsgType::start_session, session(1)));
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.of(MsgType::ready).size() == 1);
    REQUIRE(rig.host.send(MsgType::go, encodeGo(Go{1, 0})));
    rig.run(net, 1 * kSecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("a cancel drops the start's RejoinKey (#168)") {
    Rig rig(net, keys);
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
    REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
    REQUIRE(rig.host.send(MsgType::start_session, session(1)));
    REQUIRE(rig.host.send(MsgType::rejoin_key, encodeRejoinKey(RejoinKey{})));
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(1)));
    REQUIRE(rig.host.send(MsgType::start_session, session(2)));
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.of(MsgType::ready).size() == 1);
    REQUIRE(rig.host.send(MsgType::go, encodeGo(Go{2, 0})));
    rig.run(net, 1 * kSecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("an id never issued closes the connection") {
    Rig rig(net, keys);
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
    REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
    REQUIRE(rig.host.send(MsgType::start_session, session(1)));
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(4)));
    rig.run(net, 1 * kSecond);
    CHECK(rig.lobby->phase() == LobbyPhase::closed);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("a StartSession that does not raise the id is malformed") {
    Rig rig(net, keys);
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
    REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
    REQUIRE(rig.host.send(MsgType::start_session, session(2)));
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(2)));
    REQUIRE(rig.host.send(MsgType::start_session, session(1)));
    rig.run(net, 1 * kSecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
}

TEST_CASE("a cancel drops the start's media wait, and the peer readies again") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  Joiner& a = room.join(1, priv);
  room.run(2 * kSecond);
  // 1 MiB that does not compress: while the peer acknowledges nothing, the host's pacing holds
  // most of it back, so the cancel stops the transfer part way.
  const std::vector<std::byte> image = noise(1 << 20, 3);
  REQUIRE(room.host->setSaveMedia(image));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  a.frozen = true;
  REQUIRE(room.host->start());
  room.run(500 * kMillisecond);
  REQUIRE(room.host->cancelStart());
  a.frozen = false;
  // The peer reads StartSession, the header and the chunks sent before the cancel, then
  // StartCancelled: it drops the part it holds.
  room.run(1 * kSecond);
  CHECK(a.lobby->phase() == LobbyPhase::lobby);
  CHECK_FALSE(a.lobby->waitingForMedia());
  CHECK_FALSE(room.host->isReady(*a.lobby->self()));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  room.run(5 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::started);
  CHECK(a.lobby->started()->save_media == image);
}

TEST_CASE("a joiner arriving while the room starts is refused with in_session") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  Joiner& a = room.join(1, priv);
  room.run(2 * kSecond);
  REQUIRE(room.host->setSaveMedia(std::vector<std::byte>(64, std::byte{1})));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  a.frozen = true;  // it never answers, so the room stays starting
  REQUIRE(room.host->start());
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(b.lobby->refused());
  CHECK(b.lobby->refused()->reason == RefuseReason::in_session);
  CHECK(b.lobby->refused()->host_value.empty());
}

TEST_CASE("connections waiting to close after a Refuse are bounded, and so is the refusal record") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Hello bad = helloFor(identity(), 1);
  bad.dump_sha256.fill(0xEE);
  std::size_t most = 0;
  for (int batch = 0; batch < 6; ++batch) {
    // Eight at a time (the Hello wait holds 8), all connected before any sends Hello.
    std::vector<Raw*> group;
    for (int i = 0; i < 8; ++i) {
      keep.push_back(std::make_unique<Raw>(room.net));
      Raw& r = *keep.back();
      r.conn = r.node.endpoint.connect(room.host_node.socket.address(), room.keys.public_key, room.net.now());
      group.push_back(&r);
    }
    for (int t = 0; t < 200; ++t) {
      if (std::all_of(group.begin(), group.end(), [](Raw* r) { return r->connected; })) break;
      step(room, group, kTickUs);
    }
    for (Raw* r : group) {
      REQUIRE(r->connected);
      REQUIRE(r->send(MsgType::hello, encodeHello(bad)));
      r->poll(room.net.now());  // the Hello goes out; from here this joiner never reads or acks
    }
    for (int t = 0; t < 10; ++t) {
      room.net.advanceBy(kTickUs);
      room.host->tick(room.net.now());
      most = std::max(most, room.host->closingCount());
    }
  }
  CHECK(most == HostLobby::kMaxClosing);
  // More refusals than the bound (o2 may lose a Hello these joiners never resend).
  CHECK(room.host->refusals().total() > HostLobby::kMaxRefusalRecords);
  // Item 11: the record keeps only the newest.
  CHECK(room.host->refusals().size() == HostLobby::kMaxRefusalRecords);
  CHECK(room.host->refusals().back().reason == RefuseReason::dump);
  // Each closes by its deadline at the latest.
  for (int t = 0; t < 200; ++t) {
    room.net.advanceBy(kTickUs);
    room.host->tick(room.net.now());
  }
  CHECK(room.host->closingCount() == 0);
}

TEST_CASE("a connection waiting for Hello when the start begins is refused in_session, and Go still goes out") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);

  // Connected (waiting for Hello) before the start; its Hello arrives after StartSession is sent.
  std::vector<std::unique_ptr<Raw>> keep;
  keep.push_back(std::make_unique<Raw>(room.net));
  Raw& late = *keep.back();
  late.conn = late.node.endpoint.connect(room.host_node.socket.address(), room.keys.public_key, room.net.now());
  for (int t = 0; t < 200 && !late.connected; ++t) step(room, {&late}, kTickUs);
  REQUIRE(late.connected);
  step(room, {&late}, 100 * kMillisecond);
  REQUIRE(room.host->awaitingHello() == 1);
  REQUIRE(room.host->start());
  REQUIRE(late.send(MsgType::hello, encodeHello(helloFor(identity(), 2))));
  step(room, {&late}, 2 * kSecond);

  const auto refused = late.of(MsgType::refuse);
  REQUIRE(refused.size() == 1);
  CHECK(decodeRefuse(refused[0].body)->reason == RefuseReason::in_session);
  CHECK(late.of(MsgType::welcome).empty());
  CHECK(room.host->peers().size() == 1);
  CHECK(room.host->phase() == LobbyPhase::started);
  CHECK(a.lobby->phase() == LobbyPhase::started);
}

namespace {

namespace ls = mpt::net::lockstep;

// A host that is the test: it answers Hello with Welcome and an offer, then sends what each test
// asks for, so a peer's save-media checks can be driven with any header or body.
struct ScriptedHost {
  explicit ScriptedHost(std::uint64_t seed = 11) : net(seed), node(net) {
    REQUIRE(mpt::net::crypto::initialize());
    net.setDefaultProfile(*profileByName("lan"));
    keys = mpt::net::crypto::generateKeyPair();
    node.endpoint.listen(keys);
    PeerLimits priv;
    priv.joined = JoinKind::private_room;
    joiner = std::make_unique<Joiner>(net, node.socket.address(), keys.public_key, helloFor(identity(), 1), priv);
    offer = ruleset('a');
    run(2 * kSecond);
    REQUIRE(joiner->lobby->phase() == LobbyPhase::lobby);
  }
  void run(std::uint64_t duration_us) {
    const std::uint64_t end = net.now() + duration_us;
    while (net.now() < end) {
      net.advanceBy(kTickUs);
      for (auto& e : node.endpoint.poll(net.now())) {
        if (const auto* c = std::get_if<EvConnected>(&e)) conn = c->id;
        if (auto* m = std::get_if<EvMessage>(&e)) {
          if (m->message.type == static_cast<std::uint16_t>(MsgType::hello)) {
            send(static_cast<std::uint16_t>(MsgType::welcome), encodeWelcome(1));
            send(static_cast<std::uint16_t>(MsgType::ruleset_offer), offer);
          } else {
            got.push_back(std::move(m->message));
          }
        }
      }
      joiner->tick(net.now());
    }
  }
  void send(std::uint16_t type, const std::vector<std::byte>& body) { REQUIRE(node.endpoint.sendReliable(conn, type, body, true)); }
  // StartSession for an image of `size` bytes with `sha` (host_image), or blank.
  void start(std::optional<std::pair<std::uint64_t, Sha256>> media, StartId id = 1) {
    StartSession s;
    s.start_id = id;
    s.ruleset_hash = mpt::Sha256::of(offer);
    s.seed = 1;
    s.seats = {{SeatWire::human, 0, 0}, {SeatWire::human, 1, 0}};
    s.input_delay = 3;
    s.checkpoint_interval = kCheckpointInterval;
    if (media) {
      s.save_media_mode = static_cast<std::uint8_t>(SaveMediaMode::host_image);
      s.save_media_size = media->first;
      s.save_media_sha256 = media->second;
    }
    send(static_cast<std::uint16_t>(MsgType::start_session), encodeStartSession(s));
  }
  void sendObject(const ls::OutgoingTransfer& t) {
    send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_begin), ls::encodeTransferBegin(t.header));
    for (std::size_t off = 0; off < t.data->size(); off += ls::kChunkSize) {
      const std::size_t n = std::min(ls::kChunkSize, t.data->size() - off);
      send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_chunk),
           ls::encodeTransferChunk(t.header.transfer_id, off, std::span(*t.data).subspan(off, n)));
    }
  }
  std::vector<DeliveredMessage> of(MsgType t) const {
    std::vector<DeliveredMessage> out;
    for (const auto& m : got) {
      if (m.type == static_cast<std::uint16_t>(t)) out.push_back(m);
    }
    return out;
  }
  bool malformed() const { return joiner->lobby->closeReason() == CloseReason::malformed; }

  NetworkSim net;
  Node node;
  mpt::net::crypto::KeyPair keys;
  ConnectionId conn = 0;
  std::vector<std::byte> offer;
  std::unique_ptr<Joiner> joiner;
  std::vector<DeliveredMessage> got;
};

ls::OutgoingTransfer mediaTransfer(const std::vector<std::byte>& image, std::uint32_t id = 1) {
  return ls::makeTransfer(id, ls::TransferKind::save_media, ls::TransferPurpose::lobby_start, 0, ls::StateIdentity{}, image,
                          zstd());
}

// zstd of other bytes than the header describes (the header keeps the true size and SHA-256).
struct LyingCompressor final : ls::ICompressor {
  explicit LyingCompressor(bool grow) : longer(grow) {}
  std::vector<std::byte> compress(std::span<const std::byte> raw) override {
    std::vector<std::byte> other(raw.begin(), raw.end());
    if (longer) other.push_back(std::byte{0});
    else other[0] ^= std::byte{1};
    return zstd().compress(other);
  }
  std::optional<std::vector<std::byte>> decompress(std::span<const std::byte> c, std::size_t raw_size) override {
    return zstd().decompress(c, raw_size);
  }
  bool longer;
};

}  // namespace

TEST_CASE("a save-media header must be the image StartSession announced (item 7)") {
  const auto image = noise(5000, 1);
  StartSession s;
  s.save_media_mode = static_cast<std::uint8_t>(SaveMediaMode::host_image);
  s.save_media_size = image.size();
  s.save_media_sha256 = mpt::Sha256::of(image);
  PeerLimits limits;
  limits.joined = JoinKind::private_room;
  const ls::TransferBegin good = mediaTransfer(image).header;
  CHECK(saveMediaHeaderOk(good, s, limits));
  auto bad = [&](auto change) {
    ls::TransferBegin h = good;
    change(h);
    return !saveMediaHeaderOk(h, s, limits);
  };
  CHECK(bad([](ls::TransferBegin& h) { h.kind = ls::TransferKind::state; }));
  CHECK(bad([](ls::TransferBegin& h) { h.purpose = ls::TransferPurpose::rejoin; }));
  CHECK(bad([](ls::TransferBegin& h) { h.frame = 1; }));
  CHECK(bad([](ls::TransferBegin& h) { h.build_id[0] = 1; }));
  CHECK(bad([](ls::TransferBegin& h) { h.module_sha256[0] = 1; }));
  CHECK(bad([](ls::TransferBegin& h) { h.platform = 1; }));
  CHECK(bad([](ls::TransferBegin& h) { h.raw_size += 1; }));
  CHECK(bad([](ls::TransferBegin& h) { h.sha256[31] ^= 1; }));
  CHECK(bad([](ls::TransferBegin& h) { h.compressed_size = 0; }));
  CHECK(bad([](ls::TransferBegin& h) { h.compressed_size = kSaveMediaCompressedCap + 1; }));
  ls::TransferBegin at_cap = good;
  at_cap.compressed_size = kSaveMediaCompressedCap;
  CHECK(saveMediaHeaderOk(at_cap, s, limits));
  // The peer's own cap, and a blank start.
  PeerLimits small = limits;
  small.save_media_cap = image.size() - 1;
  CHECK_FALSE(saveMediaHeaderOk(good, s, small));
  StartSession blank;
  CHECK_FALSE(saveMediaHeaderOk(good, blank, limits));
  // A session never takes the lobby's objects.
  ls::StateIdentity id;
  CHECK(ls::checkTransfer(good, id, ls::JoinKind::private_room, 0, ls::kMaxTransferFrame) == ls::TransferCheck::wrong_kind);
  ls::TransferBegin state_for_lobby = good;
  state_for_lobby.kind = ls::TransferKind::state;
  CHECK(ls::checkTransfer(state_for_lobby, id, ls::JoinKind::private_room, 0, ls::kMaxTransferFrame) ==
        ls::TransferCheck::wrong_kind);
  // The new values round-trip on the wire.
  const auto back = ls::decodeTransferBegin(ls::encodeTransferBegin(good));
  REQUIRE(back);
  CHECK(back->kind == ls::TransferKind::save_media);
  CHECK(back->purpose == ls::TransferPurpose::lobby_start);
  CHECK(back->module_sha256 == ls::Sha256{});
  CHECK(saveMediaHeaderOk(*back, s, limits));
  ls::TransferBegin named = good;
  named.module_sha256[31] = 1;
  CHECK_FALSE(ls::decodeTransferBegin(ls::encodeTransferBegin(named)));
}

TEST_CASE("a peer takes the announced image from a transfer and answers Ready with its hash") {
  ScriptedHost h;
  const auto image = noise(100'000, 2);  // seven chunks
  h.start(std::pair{std::uint64_t{image.size()}, mpt::Sha256::of(image)});
  h.run(500 * kMillisecond);
  REQUIRE(h.joiner->lobby->waitingForMedia());
  CHECK(h.of(MsgType::ready).empty());
  h.sendObject(mediaTransfer(image));
  h.run(1 * kSecond);
  const auto ready = h.of(MsgType::ready);
  REQUIRE(ready.size() == 1);
  const auto r = decodeReady(ready[0].body);
  REQUIRE(r);
  CHECK(r->save_media_hash == mpt::Sha256::of(image));
  CHECK_FALSE(h.joiner->lobby->waitingForMedia());
}

TEST_CASE("a hostile host's save media is malformed: wrong header, body, order or time") {
  const auto image = noise(40'000, 4);
  const auto announced = std::pair{std::uint64_t{image.size()}, mpt::Sha256::of(image)};
  SUBCASE("a header for another size") {
    ScriptedHost h;
    h.start(announced);
    auto t = mediaTransfer(noise(40'001, 4));
    t.header.sha256 = announced.second;
    h.sendObject(t);
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("a body whose bytes are not the announced SHA-256") {
    ScriptedHost h;
    h.start(announced);
    LyingCompressor liar(false);
    h.sendObject(ls::makeTransfer(1, ls::TransferKind::save_media, ls::TransferPurpose::lobby_start, 0, ls::StateIdentity{},
                                  image, liar));
    h.run(1 * kSecond);
    CHECK(h.malformed());
    CHECK(h.of(MsgType::ready).empty());
  }
  SUBCASE("a body that decompresses to another size") {
    ScriptedHost h;
    h.start(announced);
    LyingCompressor liar(true);
    h.sendObject(ls::makeTransfer(1, ls::TransferKind::save_media, ls::TransferPurpose::lobby_start, 0, ls::StateIdentity{},
                                  image, liar));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("a chunk for another transfer") {
    ScriptedHost h;
    h.start(announced);
    const auto t = mediaTransfer(image);
    h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_begin), ls::encodeTransferBegin(t.header));
    h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_chunk),
           ls::encodeTransferChunk(2, 0, std::span(*t.data).subspan(0, 100)));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("a chunk out of order") {
    ScriptedHost h;
    h.start(announced);
    const auto t = mediaTransfer(image);
    h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_begin), ls::encodeTransferBegin(t.header));
    h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_chunk),
           ls::encodeTransferChunk(1, 10, std::span(*t.data).subspan(10, 100)));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("a second image after the first") {
    ScriptedHost h;
    h.start(announced);
    h.sendObject(mediaTransfer(image));
    h.sendObject(mediaTransfer(image, 2));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("a second header while the first image is still arriving") {
    ScriptedHost h;
    h.start(announced);
    const auto t = mediaTransfer(image);
    h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_begin), ls::encodeTransferBegin(t.header));
    h.sendObject(mediaTransfer(image, 2));
    h.run(1 * kSecond);
    CHECK(h.malformed());
    CHECK(h.of(MsgType::ready).empty());
  }
  SUBCASE("an image for a blank start") {
    ScriptedHost h;
    h.start(std::nullopt);
    h.sendObject(mediaTransfer(image));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("an image before any StartSession") {
    ScriptedHost h;
    h.sendObject(mediaTransfer(image));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("a state instead of save media") {
    ScriptedHost h;
    h.start(announced);
    auto t = mediaTransfer(image);
    t.header.kind = ls::TransferKind::state;
    h.sendObject(t);
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
}

TEST_CASE("the host drops a peer whose Ready comes before the last chunk of its image") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  Joiner& a = room.join(1, priv);
  room.run(2 * kSecond);
  const auto image = noise(1 << 20, 5);  // paced over several round trips
  REQUIRE(room.host->setSaveMedia(image));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  REQUIRE(a.node.endpoint.sendReliable(a.conn, static_cast<std::uint16_t>(MsgType::ready),
                                       encodeReady(Ready{1, *a.lobby->offerHash(), mpt::Sha256::of(image)}), true));
  room.run(2 * kSecond);
  CHECK(a.lobby->closeReason() == CloseReason::malformed);
  CHECK(room.host->phase() == LobbyPhase::lobby);  // the start is off
  CHECK(room.host->peers().empty());
}

TEST_CASE("a peer without a compressor refuses host_image before any body") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  room.joiners.push_back(std::make_unique<Joiner>(room.net, room.host_node.socket.address(), room.keys.public_key,
                                                  helloFor(identity(), 1), priv));
  Joiner& a = *room.joiners.back();
  a.lobby = std::make_unique<PeerLobby>(a.node.endpoint, a.conn, helloFor(identity(), 1), priv);
  room.run(2 * kSecond);
  REQUIRE(room.host->setSaveMedia(noise(1000, 6)));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  room.run(2 * kSecond);
  CHECK(a.lobby->refusedHost() == StartField::save_media_mode);
}

TEST_CASE("a host without a compressor offers blank media only") {
  NetworkSim net(13);
  Node node(net);
  HostLobby::Config c;
  c.identity = identity();
  c.ruleset = ruleset('a');
  HostLobby bare(node.endpoint, c);
  CHECK_FALSE(bare.setSaveMedia(noise(100, 7)));
  CHECK(bare.setSaveMedia(std::nullopt));
}

namespace {

std::uint16_t ty(MsgType t) { return static_cast<std::uint16_t>(t); }

// Ticks the room and a lobby that is not one of its joiners (a second connection from one node).
void runWith(Room& room, PeerLobby& extra, std::uint64_t duration_us) {
  const std::uint64_t end = room.net.now() + duration_us;
  while (room.net.now() < end) {
    room.net.advanceBy(kTickUs);
    room.host->tick(room.net.now());
    for (auto& j : room.joiners) {
      if (!j->frozen) j->lobby->tick(room.net.now());
    }
    extra.tick(room.net.now());
  }
}

// A Raw member, welcomed and holding the current offer.
Raw& rawMember(Room& room, std::vector<std::unique_ptr<Raw>>& keep, std::uint8_t tag) {
  Raw& r = rawJoin(room, keep, helloFor(identity(), tag));
  std::vector<Raw*> all;
  for (auto& k : keep) all.push_back(k.get());
  for (int t = 0; t < 200 && r.of(MsgType::welcome).empty(); ++t) step(room, all, kTickUs);
  REQUIRE(r.of(MsgType::welcome).size() == 1);
  return r;
}

}  // namespace

TEST_CASE("net_sim_fake_lobby_b2 member: ordinary SetReady and ClaimSeats calls cannot throw a slower member out") {
  for (const bool ready_calls : {false, true}) {
    for (const int per_tick : {8, 32, 128}) {
      CAPTURE(ready_calls);
      CAPTURE(per_tick);
      Room room({});
      room.net.setDefaultProfile(*profileByName("lan"));
      Joiner& a = room.join(1);
      room.run(1 * kSecond);
      room.net.setDefaultProfile(*profileByName("o2"));
      Joiner& b = room.join(2);
      room.run(3 * kSecond);
      REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
      REQUIRE(b.lobby->phase() == LobbyPhase::lobby);
      const std::uint64_t t0 = room.net.now();
      while (room.net.now() - t0 < 60 * kSecond && a.lobby->phase() == LobbyPhase::lobby) {
        for (int i = 0; i < per_tick; ++i) (void)(ready_calls ? a.lobby->setReady((i & 1) != 0) : a.lobby->claimSeats(1));
        room.run(kTickUs);
        REQUIRE(b.lobby->phase() == LobbyPhase::lobby);
      }
      CHECK(b.lobby->phase() == LobbyPhase::lobby);
      CHECK(room.host->peers().size() == 2);
    }
  }
}

TEST_CASE("net_sim_fake_lobby_b2 host: the host's own quick changes cannot throw a slower member out, and an offer comes before its state") {
  const auto big_a = rulesetOfSize(60000);
  auto big_b = big_a;
  {
    // Another canonical ruleset of the same size: change one option value's last character.
    const auto text = std::string(reinterpret_cast<const char*>(big_b.data()), big_b.size());
    const auto at = text.rfind('a');
    REQUIRE(at != std::string::npos);
    big_b[at] = static_cast<std::byte>('b');
  }
  for (const int per_tick : {8, 32, 128}) {
    CAPTURE(per_tick);
    Room room({});
    std::vector<std::unique_ptr<Raw>> keep;
    room.net.setDefaultProfile(*profileByName("o2"));
    Raw& slow = rawMember(room, keep, 7);
    Joiner& b = room.join(2);
    room.run(3 * kSecond);
    REQUIRE(b.lobby->phase() == LobbyPhase::lobby);
    const std::uint64_t t0 = room.net.now();
    int n = 0;
    const auto small_a = ruleset('c');
    const auto small_b = ruleset('d');
    int ticks = 0;
    while (room.net.now() - t0 < 60 * kSecond) {
      // One 60 KB offer a tick (decoding it is the slow part), the rest small ones and other changes.
      (void)room.host->setRuleset(++ticks % 2 ? big_a : big_b);
      for (int i = 0; i < per_tick; ++i, ++n) {
        switch (n % 4) {
          case 0: (void)room.host->setRuleset((n / 4) % 2 ? small_a : small_b); break;
          case 1: (void)room.host->setSeat(3, (n / 4) % 2 ? SeatWire::cpu : SeatWire::empty); break;
          case 2: (void)room.host->setInputDelay(static_cast<std::uint8_t>(2 + n % 13)); break;
          default: (void)room.host->setSaveMedia((n / 4) % 2 ? std::optional(noise(64, 1)) : std::nullopt); break;
        }
      }
      step(room, {&slow}, kTickUs);
      REQUIRE(b.lobby->phase() == LobbyPhase::lobby);
    }
    CHECK(room.host->peers().size() == 2);
    // Every LobbyState the slow member got names an offer it already held.
    std::vector<Sha256> held;
    std::size_t states = 0;
    for (const auto& m : slow.got) {
      if (m.type == ty(MsgType::ruleset_offer)) held.push_back(mpt::Sha256::of(m.body));
      if (m.type == ty(MsgType::lobby_state)) {
        const auto st = decodeLobbyState(m.body);
        REQUIRE(st);
        CHECK(std::find(held.begin(), held.end(), st->offer_hash) != held.end());
        ++states;
      }
    }
    CHECK(states > 0);
  }
}

TEST_CASE("B2: a SetReady that changes nothing sends no LobbyState") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  step(room, {&p}, 1 * kSecond);
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, room.host->offerHash()})));
  step(room, {&p}, 500 * kMillisecond);
  REQUIRE(room.host->isReady(1));
  // Just after a refresh, so none falls in the window.
  const std::size_t before = p.of(MsgType::lobby_state).size();
  for (int i = 0; i < 50; ++i) {
    REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, room.host->offerHash()})));
    step(room, {&p}, kTickUs);
  }
  // At most the 2 s refresh in those 0.8 s.
  CHECK(p.of(MsgType::lobby_state).size() - before <= 1);
}

TEST_CASE("A1: while starting the host can see whose Ready is missing") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  Raw& q = rawMember(room, keep, 2);
  const Sha256 offer = room.host->offerHash();
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
  REQUIRE(q.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
  step(room, {&p, &q}, 500 * kMillisecond);
  CHECK(room.host->notLoaded().empty());  // not starting
  REQUIRE(room.host->start());
  CHECK(room.host->notLoaded() == std::vector<PeerId>{0, 1, 2});  // 0: the host itself
  step(room, {&p, &q}, 300 * kMillisecond);
  CHECK(room.host->notLoaded() == std::vector<PeerId>{1, 2});
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
  step(room, {&p, &q}, 500 * kMillisecond);
  CHECK(room.host->notLoaded() == std::vector<PeerId>{2});
  REQUIRE(room.host->cancelStart());
  CHECK(room.host->notLoaded().empty());
}

TEST_CASE("A6: once listed, the room offers blank media only, for good") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  Joiner& a = room.join(1, priv);
  room.run(2 * kSecond);
  const auto image = noise(4096, 2);
  REQUIRE(room.host->setSaveMedia(image));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->isReady(*a.lobby->self()));
  SUBCASE("in the lobby") {
    room.host->markListed();
    room.run(1 * kSecond);
    CHECK_FALSE(room.host->isReady(*a.lobby->self()));  // the media changed
    REQUIRE(a.lobby->lobbyState());
    CHECK(a.lobby->lobbyState()->save_media_mode == static_cast<std::uint8_t>(SaveMediaMode::blank));
  }
  SUBCASE("while an attempt sends the image: it is cancelled") {
    a.frozen = true;
    REQUIRE(room.host->start());
    room.host->markListed();
    CHECK(room.host->phase() == LobbyPhase::lobby);
    a.frozen = false;
    room.run(1 * kSecond);
    CHECK(a.lobby->phase() == LobbyPhase::lobby);
  }
  CHECK_FALSE(room.host->setSaveMedia(image));
  room.host->markListed();  // again: nothing to undo
  CHECK_FALSE(room.host->setSaveMedia(image));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  room.run(2 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::started);
  CHECK_FALSE(a.lobby->started()->save_media);
}

TEST_CASE("A8: an address ban alone keeps out another tag from the same address") {
  Room room({});
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(room.host->kick(*a.lobby->self(), true));
  room.run(1 * kSecond);
  REQUIRE(a.lobby->kicked() == KickReason::banned);
  a.frozen = true;  // its node's events are the second lobby's from here
  // A new connection from the same node, with a tag nobody banned.
  const auto c = a.node.endpoint.connect(room.host_node.socket.address(), room.keys.public_key, room.net.now());
  PeerLobby again(a.node.endpoint, c, helloFor(identity(), 9), {}, &zstd());
  runWith(room, again, 2 * kSecond);
  REQUIRE(again.refused());
  CHECK(again.refused()->reason == RefuseReason::banned);
  // The same tag from another address is let in: the ban was by address.
  Joiner& b = room.join(9);
  room.run(2 * kSecond);
  CHECK(b.lobby->phase() == LobbyPhase::lobby);
}

TEST_CASE("A8: the ban set holds 256 and drops the oldest first") {
  Room room({});
  room.net.setDefaultProfile(*profileByName("lan"));
  std::vector<std::unique_ptr<Raw>> keep;
  for (int i = 0; i < static_cast<int>(HostLobby::kMaxBans) + 1; ++i) {
    Hello h = helloFor(identity(), 0);
    h.peer_tag[0] = static_cast<std::uint8_t>(i & 0xFF);
    h.peer_tag[1] = static_cast<std::uint8_t>(i >> 8);
    h.peer_tag[2] = 0xB0;
    Raw& r = rawJoin(room, keep, h);
    for (int t = 0; t < 100 && r.of(MsgType::welcome).empty(); ++t) step(room, {&r}, kTickUs);
    REQUIRE(r.of(MsgType::welcome).size() == 1);
    const PeerId id = *decodeWelcome(r.of(MsgType::welcome)[0].body);
    REQUIRE(room.host->kick(id, true));
    step(room, {&r}, 100 * kMillisecond);
    keep.back()->node.endpoint.close(r.conn, CloseReason::normal);
  }
  auto tagged = [](int i) {
    Hello h = helloFor(identity(), 0);
    h.peer_tag[0] = static_cast<std::uint8_t>(i & 0xFF);
    h.peer_tag[1] = static_cast<std::uint8_t>(i >> 8);
    h.peer_tag[2] = 0xB0;
    return h;
  };
  // The first ban was dropped for the 257th; the second still holds.
  Joiner& first = room.join(tagged(0));
  Joiner& second = room.join(tagged(1));
  room.run(2 * kSecond);
  CHECK(first.lobby->phase() == LobbyPhase::lobby);
  REQUIRE(second.lobby->refused());
  CHECK(second.lobby->refused()->reason == RefuseReason::banned);
}

TEST_CASE("A8: a second Ready for the same attempt drops that peer") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  Raw& q = rawMember(room, keep, 2);
  const Sha256 offer = room.host->offerHash();
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
  REQUIRE(q.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
  step(room, {&p, &q}, 500 * kMillisecond);
  REQUIRE(room.host->start());
  step(room, {&p, &q}, 300 * kMillisecond);
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
  step(room, {&p, &q}, 500 * kMillisecond);
  CHECK(room.host->peers() == std::vector<PeerId>{2});
  CHECK(room.host->phase() == LobbyPhase::lobby);  // its drop cancelled the attempt
}

TEST_CASE("A8: a cancel clears every Ready, so the next attempt waits for each again") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  Raw& q = rawMember(room, keep, 2);
  const Sha256 offer = room.host->offerHash();
  auto readyBoth = [&] {
    REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
    REQUIRE(q.send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
    step(room, {&p, &q}, 500 * kMillisecond);
  };
  readyBoth();
  REQUIRE(room.host->start());  // attempt 1
  step(room, {&p, &q}, 300 * kMillisecond);
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
  step(room, {&p, &q}, 300 * kMillisecond);
  REQUIRE(room.host->cancelStart());
  step(room, {&p, &q}, 300 * kMillisecond);
  readyBoth();
  REQUIRE(room.host->start());  // attempt 2
  step(room, {&p, &q}, 300 * kMillisecond);
  REQUIRE(q.send(MsgType::ready, encodeReady(Ready{2, offer, {}})));
  step(room, {&p, &q}, 500 * kMillisecond);
  // p's Ready for attempt 1 does not count: no Go yet.
  CHECK(room.host->phase() == LobbyPhase::starting);
  CHECK(p.of(MsgType::go).empty());
  REQUIRE(p.send(MsgType::ready, encodeReady(Ready{2, offer, {}})));
  step(room, {&p, &q}, 500 * kMillisecond);
  CHECK(room.host->phase() == LobbyPhase::started);
  CHECK(p.of(MsgType::go).size() == 1);
}

TEST_CASE("A8: a cancelled attempt's image stops, and a blank next attempt starts cleanly") {
  Room room({});
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  Joiner& a = room.join(1, priv);
  room.run(2 * kSecond);
  REQUIRE(room.host->setSaveMedia(noise(1 << 20, 5)));
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  a.frozen = true;  // the pacing holds most of the image back
  REQUIRE(room.host->start());
  room.run(300 * kMillisecond);
  REQUIRE(room.host->cancelStart());
  REQUIRE(room.host->setSaveMedia(std::nullopt));
  a.frozen = false;
  room.run(1 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());  // blank: no chunk of the old image may follow
  room.run(3 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::started);
  CHECK_FALSE(a.lobby->started()->save_media);
}

TEST_CASE("B1: a starting peer keeps the host's early ConfirmedInputs for its driver, and nothing else") {
  REQUIRE(mpt::net::crypto::initialize());
  NetworkSim net(11);
  net.setDefaultProfile(*profileByName("lan"));
  const auto keys = mpt::net::crypto::generateKeyPair();
  const auto offer = ruleset('q');
  const Sha256 offer_hash = mpt::Sha256::of(offer);
  const auto media = noise(5000, 4);
  auto session = [&](StartId id, bool image) {
    StartSession s;
    s.start_id = id;
    s.ruleset_hash = offer_hash;
    s.seed = 1;
    s.seats = {{SeatWire::human, 0, 0}, {SeatWire::human, 1, 0}};
    s.input_delay = 2;
    s.checkpoint_interval = kCheckpointInterval;
    if (image) {
      s.save_media_mode = static_cast<std::uint8_t>(SaveMediaMode::host_image);
      s.save_media_size = media.size();
      s.save_media_sha256 = mpt::Sha256::of(media);
    }
    return encodeStartSession(s);
  };
  const auto confirmed = static_cast<std::uint16_t>(mpt::net::lockstep::MsgType::confirmed_inputs);
  const std::vector<std::byte> block(40, std::byte{7});  // the lobby only keeps it
  struct Rig {
    Rig(NetworkSim& n, const mpt::net::crypto::KeyPair& k) : host(n), peer_node(n) {
      host.node.endpoint.listen(k);
      const ConnectionId c = peer_node.endpoint.connect(host.node.socket.address(), k.public_key, n.now());
      PeerLimits priv;
      priv.joined = JoinKind::private_room;
      lobby = std::make_unique<PeerLobby>(peer_node.endpoint, c, helloFor(identity(), 1), priv, &zstd());
    }
    void run(NetworkSim& n, std::uint64_t us) {
      const std::uint64_t end = n.now() + us;
      while (n.now() < end) {
        n.advanceBy(kTickUs);
        host.poll(n.now());
        lobby->tick(n.now());
        bootNow(*lobby);
      }
    }
    void early(int count, const std::vector<std::byte>& body, std::uint16_t t) {
      for (int i = 0; i < count; ++i) REQUIRE(host.node.endpoint.sendUnreliable(host.conn, t, body, true));
    }
    Raw host;
    Node peer_node;
    std::unique_ptr<PeerLobby> lobby;
  };
  auto keptConfirmed = [&](PeerLobby& l) {
    std::size_t n = 0;
    for (const auto& e : l.takeLeftover()) {
      if (const auto* m = std::get_if<EvMessage>(&e); m && m->message.type == confirmed) ++n;
    }
    return n;
  };
  auto toLobby = [&](Rig& rig) {
    rig.run(net, 1 * kSecond);
    REQUIRE(rig.host.send(MsgType::welcome, encodeWelcome(1)));
    REQUIRE(rig.host.send(MsgType::ruleset_offer, offer));
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.lobby->phase() == LobbyPhase::lobby);
  };
  auto startAndReady = [&](Rig& rig, StartId id) {
    REQUIRE(rig.host.send(MsgType::start_session, session(id, false)));
    for (int t = 0; t < 100 && rig.host.of(MsgType::ready).size() < id; ++t) rig.run(net, kTickUs);
    REQUIRE(rig.host.of(MsgType::ready).size() == id);
  };

  SUBCASE("after its Ready: kept, in order, and handed over after Go") {
    Rig rig(net, keys);
    toLobby(rig);
    startAndReady(rig, 1);
    rig.early(3, block, confirmed);
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.lobby->phase() == LobbyPhase::starting);
    REQUIRE(rig.host.send(MsgType::rejoin_key, encodeRejoinKey(RejoinKey{})));
    REQUIRE(rig.host.send(MsgType::go, encodeGo(Go{1, 0})));
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.lobby->phase() == LobbyPhase::started);
    CHECK(keptConfirmed(*rig.lobby) == 3);
  }
  SUBCASE("a cancel drops them") {
    Rig rig(net, keys);
    toLobby(rig);
    startAndReady(rig, 1);
    rig.early(2, block, confirmed);
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(1)));
    rig.run(net, 300 * kMillisecond);
    startAndReady(rig, 2);
    REQUIRE(rig.host.send(MsgType::rejoin_key, encodeRejoinKey(RejoinKey{})));
    REQUIRE(rig.host.send(MsgType::go, encodeGo(Go{2, 0})));
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.lobby->phase() == LobbyPhase::started);
    CHECK(keptConfirmed(*rig.lobby) == 0);
  }
  SUBCASE("after a cancel, until its next Ready: malformed again") {
    Rig rig(net, keys);
    toLobby(rig);
    startAndReady(rig, 1);
    REQUIRE(rig.host.send(MsgType::start_cancelled, encodeStartCancelled(1)));
    // The next attempt sends an image, so the peer holds its Ready until it has it.
    REQUIRE(rig.host.send(MsgType::start_session, session(2, true)));
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.lobby->phase() == LobbyPhase::starting);
    REQUIRE(rig.lobby->waitingForMedia());
    rig.early(1, block, confirmed);
    rig.run(net, 300 * kMillisecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("before its Ready (still waiting for the image): malformed") {
    Rig rig(net, keys);
    toLobby(rig);
    REQUIRE(rig.host.send(MsgType::start_session, session(1, true)));
    rig.run(net, 300 * kMillisecond);
    REQUIRE(rig.lobby->waitingForMedia());
    rig.early(1, block, confirmed);
    rig.run(net, 300 * kMillisecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("sent reliably: malformed, it cannot overtake Go") {
    Rig rig(net, keys);
    toLobby(rig);
    startAndReady(rig, 1);
    REQUIRE(rig.host.node.endpoint.sendReliable(rig.host.conn, confirmed, block, true));
    rig.run(net, 300 * kMillisecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("another unreliable lockstep message: malformed") {
    Rig rig(net, keys);
    toLobby(rig);
    startAndReady(rig, 1);
    rig.early(1, block, static_cast<std::uint16_t>(mpt::net::lockstep::MsgType::inputs));
    rig.run(net, 300 * kMillisecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
  SUBCASE("past the bound: malformed, not dropped") {
    Rig rig(net, keys);
    toLobby(rig);
    startAndReady(rig, 1);
    for (std::size_t sent = 0; sent <= HostLobby::kMaxLeftover; sent += 64) {
      rig.early(64, block, confirmed);
      rig.run(net, kTickUs);
      if (rig.lobby->phase() == LobbyPhase::closed) break;
    }
    rig.run(net, 300 * kMillisecond);
    CHECK(rig.lobby->closeReason() == CloseReason::malformed);
  }
}

TEST_CASE("A8: a message the host cannot queue closes that member, never drops it silently") {
  Room room({});
  room.net.setDefaultProfile(*profileByName("lan"));
  Joiner& a = room.join(1);
  Joiner& b = room.join(2);
  room.run(2 * kSecond);
  REQUIRE(room.host->peers().size() == 2);
  // b hears only a few of the host's packets from here: enough to keep the link up, too few to
  // drain what the host queues for it, one state a tick, so its queue fills.
  LinkProfile thin = *profileByName("lan");
  thin.loss_ppm = 985'000;
  room.net.setLink(room.host_node.ep, b.node.ep, thin);
  const auto big = rulesetOfSize(60000);
  int t = 0;
  for (; t < 20000 && room.host->peers().size() == 2; ++t) {
    if (t < 8) (void)room.host->setRuleset(t % 2 ? big : ruleset('q'));  // up to the offer budget
    (void)room.host->setInputDelay(static_cast<std::uint8_t>(2 + t % 13));
    if (t % 10 == 0) (void)b.lobby->claimSeats(static_cast<std::uint8_t>(1 + (t / 10) % 2));  // keeps b's side of the link alive
    room.run(kTickUs);
  }
  MESSAGE("dropped after " << t << " ticks");
  CHECK(room.host->peers() == std::vector<PeerId>{*a.lobby->self()});
  CHECK(t > 1000);  // by the full queue, not by the 10 s without a packet from b
}

TEST_CASE("B2: start() waits while a member still waits for the offer it would name") {
  Room room({});
  room.net.setDefaultProfile(*profileByName("lan"));
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  step(room, {&p}, 1 * kSecond);
  // p hears nothing from here (its packets still reach the host), so the offers pile up in its
  // queue until the budget holds the next one back.
  room.net.addLinkOutage(room.host_node.ep, p.node.ep, room.net.now(), room.net.now() + 100 * kSecond);
  std::vector<std::vector<std::byte>> offers;
  for (char c = 'b'; c <= 'g'; ++c) {
    auto r = rulesetOfSize(60000);
    const auto text = std::string(reinterpret_cast<const char*>(r.data()), r.size());
    r[text.rfind('a')] = static_cast<std::byte>(c);  // the last option value's last character
    offers.push_back(r);
  }
  for (const auto& r : offers) {
    REQUIRE(room.host->setRuleset(r));
    step(room, {&p}, kTickUs);
  }
  // p knows the latest bytes from elsewhere, and claims ready for them.
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, mpt::Sha256::of(offers.back())})));
  step(room, {&p}, 300 * kMillisecond);
  REQUIRE(room.host->isReady(1));
  CHECK_FALSE(room.host->start());
  CHECK(room.host->phase() == LobbyPhase::lobby);
}

// Test-only: the host's connection for a member, read from HostLobby's private map through the
// explicit-instantiation access rule, so no public call is added for it.
namespace {
template <typename Tag, typename Tag::type M>
struct RobMember {
  friend typename Tag::type get(Tag) { return M; }
};
struct ByConnTag {
  using type = std::map<ConnectionId, PeerId> HostLobby::*;
  friend type get(ByConnTag);
};
template struct RobMember<ByConnTag, &HostLobby::by_conn_>;

ConnectionId hostConnOf(Room& room, PeerId peer) {
  for (const auto& [c, p] : (*room.host).*get(ByConnTag{})) {
    if (p == peer) return c;
  }
  return 0;
}

// Fills the host's reliable queue towards one member, so the next message cannot be queued.
void fillQueue(Room& room, ConnectionId c) {
  std::vector<std::byte> junk(60000);
  for (const std::size_t n : {std::size_t{60000}, std::size_t{1000}, std::size_t{1}}) {
    junk.resize(n);
    while (room.host_node.endpoint.sendReliable(c, 0x7001, junk, false)) {
    }
  }
}
}  // namespace

TEST_CASE("B3: a member whose StartSession cannot be queued is dropped; the others stay and start next time") {
  for (int full = 0; full < 3; ++full) {
    CAPTURE(full);
    Room room({});
    room.net.setDefaultProfile(*profileByName("lan"));
    Joiner* j[3];
    for (int i = 0; i < 3; ++i) {
      j[i] = &room.join(static_cast<std::uint8_t>(i + 1));
      room.run(1 * kSecond);
    }
    for (Joiner* x : j) REQUIRE(x->lobby->setReady(true));
    room.run(1 * kSecond);
    const PeerId gone = *j[full]->lobby->self();
    const ConnectionId hc = hostConnOf(room, gone);
    REQUIRE(hc != 0);
    j[full]->frozen = true;
    fillQueue(room, hc);
    CHECK_FALSE(room.host->start());
    CHECK(room.host->phase() == LobbyPhase::lobby);
    CHECK(room.host->peers().size() == 2);
    room.run(2 * kSecond);
    for (int i = 0; i < 3; ++i) {
      if (i == full) continue;
      CHECK(j[i]->lobby->phase() == LobbyPhase::lobby);
      REQUIRE(j[i]->lobby->setReady(true));
    }
    room.run(1 * kSecond);
    REQUIRE(room.host->start());
    room.run(3 * kSecond);
    for (int i = 0; i < 3; ++i) {
      if (i != full) CHECK(j[i]->lobby->phase() == LobbyPhase::started);
    }
  }
}

TEST_CASE("B2: a change made just before start() reaches every member ahead of StartSession") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  REQUIRE(p.send(MsgType::set_ready, encodeSetReady(SetReady{true, room.host->offerHash()})));
  step(room, {&p}, 500 * kMillisecond);
  REQUIRE(room.host->isReady(1));
  REQUIRE(room.host->setInputDelay(9));
  REQUIRE(room.host->start());  // in the same tick
  step(room, {&p}, 500 * kMillisecond);
  bool state_with_change = false;
  bool order_ok = false;
  for (const auto& m : p.got) {
    if (m.type == ty(MsgType::lobby_state)) {
      const auto st = decodeLobbyState(m.body);
      REQUIRE(st);
      if (st->input_delay == 9) state_with_change = true;
    }
    if (m.type == ty(MsgType::start_session)) {
      order_ok = state_with_change;
      break;
    }
  }
  CHECK(order_ok);
}

TEST_CASE("B2: no LobbyState names an offer the budget still holds back") {
  Room room({});
  room.net.setDefaultProfile(*profileByName("lan"));
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  step(room, {&p}, 1 * kSecond);
  // p hears nothing for 3 s, so its queue holds the offers until the budget holds the next back.
  room.net.addLinkOutage(room.host_node.ep, p.node.ep, room.net.now(), room.net.now() + 3 * kSecond);
  for (char c = 'b'; c <= 'g'; ++c) {
    auto r = rulesetOfSize(60000);
    const auto text = std::string(reinterpret_cast<const char*>(r.data()), r.size());
    r[text.rfind('a')] = static_cast<std::byte>(c);
    REQUIRE(room.host->setRuleset(r));
    (void)room.host->setInputDelay(static_cast<std::uint8_t>(3 + (c - 'b')));
    step(room, {&p}, kTickUs);
  }
  for (int t = 0; t < 60; ++t) {  // states keep coming due while the offer waits
    (void)room.host->setInputDelay(static_cast<std::uint8_t>(2 + t % 13));
    step(room, {&p}, kTickUs);
  }
  step(room, {&p}, 10 * kSecond);
  std::vector<Sha256> held;
  std::size_t states = 0;
  for (const auto& m : p.got) {
    if (m.type == ty(MsgType::ruleset_offer)) held.push_back(mpt::Sha256::of(m.body));
    if (m.type == ty(MsgType::lobby_state)) {
      const auto st = decodeLobbyState(m.body);
      REQUIRE(st);
      CHECK(std::find(held.begin(), held.end(), st->offer_hash) != held.end());
      ++states;
    }
  }
  CHECK(states > 0);
  REQUIRE_FALSE(held.empty());
  CHECK(held.back() == room.host->offerHash());  // the held one went out once there was room
}

// ---- a PC boots before its Ready (amendment for #183) ----

namespace {

PeerLimits privately() {
  PeerLimits p;
  p.joined = JoinKind::private_room;
  return p;
}

// Two joiners, both lobby-ready; nobody boots by itself.
struct BootRoom : Room {
  explicit BootRoom(std::optional<std::vector<std::byte>> image = std::nullopt, HostLobby::Config config = {})
      : Room(std::move(config)) {
    auto_boot = false;
    a = &join(1, privately());
    b = &join(2, privately());
    a->auto_boot = b->auto_boot = false;
    run(2 * kSecond);
    REQUIRE(a->lobby->self());
    REQUIRE(b->lobby->self());
    if (image) REQUIRE(host->setSaveMedia(std::move(image)));
    readyUp();
  }
  void readyUp() {
    run(1 * kSecond);
    for (Joiner* j : {a, b}) REQUIRE(j->lobby->setReady(true));
    run(1 * kSecond);
  }
  StartId begin() {
    REQUIRE(host->start());
    run(1 * kSecond);
    return *host->attempt();
  }
  // Boots everyone; the start must go through.
  void startWell() {
    const StartId id = begin();
    CHECK(host->booted(id));
    CHECK(a->lobby->booted(id));
    CHECK(b->lobby->booted(id));
    run(1 * kSecond);
    CHECK(host->phase() == LobbyPhase::started);
    CHECK(a->lobby->phase() == LobbyPhase::started);
    CHECK(b->lobby->phase() == LobbyPhase::started);
  }
  PeerId idOf(const Joiner* j) const { return *j->lobby->self(); }
  Joiner* a = nullptr;
  Joiner* b = nullptr;
};

}  // namespace

TEST_CASE("boot: Go waits for the host's own boot and for every peer's, in either order") {
  for (const bool host_first : {false, true}) {
    CAPTURE(host_first);
    BootRoom room;
    const StartId id = room.begin();
    CHECK(room.host->notLoaded() == std::vector<PeerId>{0, room.idOf(room.a), room.idOf(room.b)});
    CHECK_FALSE(room.host->booted(static_cast<StartId>(id + 1)));
    CHECK_FALSE(room.a->lobby->booted(static_cast<StartId>(id + 1)));
    if (host_first) {
      REQUIRE(room.host->booted(id));
      CHECK_FALSE(room.host->booted(id));  // once
      CHECK_FALSE(room.host->pendingStart());
    }
    REQUIRE(room.a->lobby->booted(id));
    CHECK_FALSE(room.a->lobby->booted(id));
    CHECK_FALSE(room.a->lobby->pendingStart());
    // 15 s, longer than a silent link would live: the room is ticked, so nobody is lost.
    room.run(15 * kSecond);
    CHECK(room.host->phase() == LobbyPhase::starting);
    CHECK(room.host->notLoaded() == (host_first ? std::vector<PeerId>{room.idOf(room.b)}
                                                : std::vector<PeerId>{0, room.idOf(room.b)}));
    REQUIRE(room.b->lobby->booted(id));
    room.run(1 * kSecond);
    if (!host_first) {
      CHECK(room.host->phase() == LobbyPhase::starting);
      CHECK(room.a->lobby->phase() == LobbyPhase::starting);
      CHECK(room.host->notLoaded() == std::vector<PeerId>{0});
      REQUIRE(room.host->booted(id));
      CHECK(room.host->phase() == LobbyPhase::started);  // the last one booted: Go at once
    }
    room.run(1 * kSecond);
    CHECK(room.host->phase() == LobbyPhase::started);
    CHECK(room.a->lobby->phase() == LobbyPhase::started);
    CHECK(room.b->lobby->phase() == LobbyPhase::started);
    CHECK_FALSE(room.host->attempt());
    CHECK_FALSE(room.host->booted(id));
  }
}

TEST_CASE("boot: a peer has a pending start only once its media is here, with the host's values") {
  const auto image = noise(1 << 20, 8);
  HostLobby::Config c;
  c.seed = 0xABCDEF;
  BootRoom room(image, c);
  CHECK_FALSE(room.host->pendingStart());
  room.a->frozen = true;
  REQUIRE(room.host->start());
  // The host can boot at once; its values are final.
  const auto mine = room.host->pendingStart();
  REQUIRE(mine);
  CHECK(mine->start_id == 1);
  CHECK(mine->seed == 0xABCDEF);
  CHECK(mine->ruleset == ruleset('a'));
  CHECK(mine->save_media == image);
  room.run(500 * kMillisecond);
  room.a->frozen = false;
  bool waited = false;
  for (int t = 0; t < 600 && !room.a->lobby->pendingStart(); ++t) {
    if (room.a->lobby->waitingForMedia()) {
      waited = true;
      CHECK(room.a->lobby->attempt() == StartId{1});
      CHECK_FALSE(room.a->lobby->booted(1));
    }
    room.run(kTickUs);
  }
  CHECK(waited);
  const auto theirs = room.a->lobby->pendingStart();
  REQUIRE(theirs);
  CHECK(theirs->start_id == 1);
  CHECK(theirs->seed == mine->seed);
  CHECK(theirs->ruleset == mine->ruleset);
  CHECK(theirs->save_media == mine->save_media);
  // Holding the media is not being ready.
  room.run(1 * kSecond);
  const auto missing = room.host->notLoaded();
  CHECK(std::count(missing.begin(), missing.end(), room.idOf(room.a)) == 1);
}

TEST_CASE("boot: a failed boot cancels the attempt, the peer stays, and the next start works") {
  BootRoom room;
  const StartId id = room.begin();
  REQUIRE(room.host->booted(id));
  REQUIRE(room.b->lobby->booted(id));
  REQUIRE(room.a->lobby->bootFailed(id));
  CHECK_FALSE(room.a->lobby->bootFailed(id));  // one answer an attempt
  CHECK_FALSE(room.a->lobby->booted(id));
  CHECK_FALSE(room.a->lobby->pendingStart());
  room.run(1 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::lobby);
  CHECK(room.a->lobby->phase() == LobbyPhase::lobby);
  CHECK(room.b->lobby->phase() == LobbyPhase::lobby);
  CHECK(room.host->peers().size() == 2);
  CHECK_FALSE(room.host->isReady(room.idOf(room.a)));
  CHECK_FALSE(room.host->isReady(room.idOf(room.b)));
  REQUIRE(room.host->startProblem());
  CHECK(room.host->startProblem()->start_id == id);
  CHECK(room.host->startProblem()->kind == HostLobby::StartProblem::Kind::boot_failed);
  CHECK(room.host->startProblem()->peers == std::vector<PeerId>{room.idOf(room.a)});
  room.readyUp();
  room.startWell();
  CHECK_FALSE(room.host->startProblem());
}

TEST_CASE("boot: StartFailed before any start is malformed") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  REQUIRE(p.send(MsgType::start_failed, encodeStartFailed(StartFailed{1, StartFailReason::boot_failed})));
  step(room, {&p}, 500 * kMillisecond);
  CHECK(room.host->peers().empty());
}

TEST_CASE("boot: StartFailed in the wrong state") {
  Room room({});
  std::vector<std::unique_ptr<Raw>> keep;
  Raw& p = rawMember(room, keep, 1);
  Raw& q = rawMember(room, keep, 2);
  const Sha256 offer = room.host->offerHash();
  const std::vector<Raw*> both{&p, &q};
  auto readyBoth = [&] {
    for (Raw* r : both) REQUIRE(r->send(MsgType::set_ready, encodeSetReady(SetReady{true, offer})));
    step(room, both, 500 * kMillisecond);
  };
  auto fail = [&](StartId id) {
    REQUIRE(p.send(MsgType::start_failed, encodeStartFailed(StartFailed{id, StartFailReason::boot_failed})));
    step(room, both, 500 * kMillisecond);
  };
  const std::vector<PeerId> all{1, 2};
  const std::vector<PeerId> only_q{2};
  readyBoth();
  REQUIRE(room.host->start());
  SUBCASE("for an attempt newer than the last") {
    fail(2);
    CHECK(room.host->peers() == only_q);
    CHECK_FALSE(room.host->startProblem());
  }
  SUBCASE("twice") {
    fail(1);
    CHECK(room.host->peers() == all);
    CHECK(room.host->phase() == LobbyPhase::lobby);
    fail(1);
    CHECK(room.host->peers() == only_q);
  }
  SUBCASE("after its Ready") {
    REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
    fail(1);
    CHECK(room.host->peers() == only_q);
    CHECK_FALSE(room.host->startProblem());
  }
  SUBCASE("after a Ready that crossed a cancel") {
    REQUIRE(room.host->cancelStart());
    REQUIRE(p.send(MsgType::ready, encodeReady(Ready{1, offer, {}})));
    fail(1);
    CHECK(room.host->peers() == only_q);
  }
  SUBCASE("crossing a cancel: ignored, also when the next attempt runs, but only once") {
    REQUIRE(room.host->cancelStart());
    readyBoth();
    REQUIRE(room.host->start());  // attempt 2
    fail(1);
    CHECK(room.host->peers() == all);
    CHECK(room.host->phase() == LobbyPhase::starting);
    CHECK_FALSE(room.host->startProblem());
    fail(1);
    CHECK(room.host->peers() == only_q);
  }
  SUBCASE("cut short, or with an unknown reason") {
    auto body = encodeStartFailed(StartFailed{1, StartFailReason::boot_failed});
    SUBCASE("cut short") { body.pop_back(); }
    SUBCASE("unknown reason") { body[2] = std::byte{9}; }
    REQUIRE(p.send(MsgType::start_failed, body));
    step(room, both, 500 * kMillisecond);
    CHECK(room.host->peers() == only_q);
  }
}

TEST_CASE("boot: a PC over the limit cancels the attempt and nobody is removed") {
  BootRoom room;
  const PeerId ida = room.idOf(room.a);
  const PeerId idb = room.idOf(room.b);
  const std::uint64_t limit = HostLobby::kBootLimitUs;
  std::vector<PeerId> slow;
  const StartId id = room.begin();  // 1 s of the limit is gone
  SUBCASE("a peer") {
    REQUIRE(room.host->booted(id));
    REQUIRE(room.b->lobby->booted(id));
    slow = {ida};
  }
  SUBCASE("the host") {
    REQUIRE(room.a->lobby->booted(id));
    REQUIRE(room.b->lobby->booted(id));
    slow = {0};
  }
  SUBCASE("everyone") { slow = {0, ida, idb}; }
  room.run(limit - 2 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::starting);
  CHECK_FALSE(room.host->startProblem());
  room.run(2 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::lobby);
  CHECK(room.host->peers() == std::vector<PeerId>{ida, idb});
  REQUIRE(room.host->startProblem());
  CHECK(room.host->startProblem()->kind == HostLobby::StartProblem::Kind::too_slow);
  CHECK(room.host->startProblem()->peers == slow);
  room.run(1 * kSecond);
  // The slow boot returns now: too late for that attempt, in time for the next.
  CHECK_FALSE(room.host->booted(id));
  CHECK_FALSE(room.a->lobby->booted(id));
  CHECK_FALSE(room.a->lobby->bootFailed(id));
  CHECK(room.a->lobby->phase() == LobbyPhase::lobby);
  room.readyUp();
  room.startWell();
}

TEST_CASE("boot: a peer's limit starts when the last chunk of its media is queued") {
  BootRoom room(noise(1 << 20, 9));
  room.a->frozen = true;  // it takes nothing for 8 s, so the pacing holds the image back
  REQUIRE(room.host->start());
  const std::uint64_t t0 = room.net.now();
  REQUIRE(room.host->booted(1));
  room.run(8 * kSecond);
  room.a->frozen = false;
  for (int t = 0; t < 600 && !room.a->lobby->pendingStart(); ++t) room.run(kTickUs);
  REQUIRE(room.a->lobby->pendingStart());
  const std::uint64_t here = room.net.now();  // the last chunk was queued before this, and after t0 + 8 s
  REQUIRE(room.b->lobby->booted(1));
  room.run(t0 + HostLobby::kBootLimitUs + 5 * kSecond - room.net.now());
  CHECK(room.host->phase() == LobbyPhase::starting);  // counted from StartSession it would be over
  room.run(here + HostLobby::kBootLimitUs + 1 * kSecond - room.net.now());
  CHECK(room.host->phase() == LobbyPhase::lobby);
  REQUIRE(room.host->startProblem());
  CHECK(room.host->startProblem()->peers == std::vector<PeerId>{room.idOf(room.a)});
}

TEST_CASE("boot: a slow media transfer is not a slow boot") {
  BootRoom room(noise(8 << 20, 10));
  REQUIRE(room.host->start());
  const std::uint64_t t0 = room.net.now();
  REQUIRE(room.host->booted(1));
  // a reads the network for 100 ms every 7 s, so its image needs far longer than the limit.
  while (room.net.now() < t0 + HostLobby::kBootLimitUs + 5 * kSecond) {
    room.a->frozen = true;
    room.run(7 * kSecond);
    room.a->frozen = false;
    room.run(100 * kMillisecond);
    if (room.b->lobby->pendingStart()) REQUIRE(room.b->lobby->booted(1));
  }
  REQUIRE(room.a->lobby->waitingForMedia());
  CHECK(room.host->phase() == LobbyPhase::starting);
  CHECK(room.host->notLoaded() == std::vector<PeerId>{room.idOf(room.a)});
  CHECK(room.host->receivingMedia() == std::vector<PeerId>{room.idOf(room.a)});  // not "loading"
  while (room.a->lobby->waitingForMedia()) room.run(kTickUs);
  CHECK(room.host->receivingMedia().empty());
  CHECK(room.host->notLoaded() == std::vector<PeerId>{room.idOf(room.a)});  // it loads now
  REQUIRE(room.host->cancelStart());
  CHECK(room.host->receivingMedia().empty());
}

TEST_CASE("boot: an attempt that ends during a boot takes no answer from it") {
  BootRoom room;
  const StartId id = room.begin();
  SUBCASE("the host cancels") {
    REQUIRE(room.host->booted(id));
    REQUIRE(room.host->cancelStart());
    CHECK_FALSE(room.host->startProblem());  // nobody's PC was at fault
    room.run(1 * kSecond);
    CHECK(room.a->lobby->phase() == LobbyPhase::lobby);
    CHECK_FALSE(room.a->lobby->attempt());
    CHECK_FALSE(room.a->lobby->booted(id));
    CHECK_FALSE(room.a->lobby->bootFailed(id));
    room.readyUp();
    // The next attempt does not inherit the host's boot of the first.
    const StartId next = room.begin();
    CHECK(next == id + 1);
    CHECK_FALSE(room.host->booted(id));
    REQUIRE(room.a->lobby->booted(next));
    REQUIRE(room.b->lobby->booted(next));
    room.run(1 * kSecond);
    CHECK(room.host->phase() == LobbyPhase::starting);
    REQUIRE(room.host->booted(next));
    room.run(1 * kSecond);
    CHECK(room.a->lobby->phase() == LobbyPhase::started);
  }
  SUBCASE("a peer's link is lost") {
    room.a->frozen = true;
    room.run(11 * kSecond);
    CHECK(room.host->phase() == LobbyPhase::lobby);
    CHECK_FALSE(room.host->booted(id));
    CHECK(room.host->peers() == std::vector<PeerId>{room.idOf(room.b)});
    CHECK(room.b->lobby->phase() == LobbyPhase::lobby);
    room.a->frozen = false;
    room.run(1 * kSecond);
    CHECK(room.a->lobby->phase() == LobbyPhase::closed);
    CHECK_FALSE(room.a->lobby->booted(id));
    CHECK_FALSE(room.a->lobby->pendingStart());
  }
}

TEST_CASE("boot: a second attempt can begin while a peer still boots for the first") {
  ScriptedHost h;
  h.joiner->auto_boot = false;
  PeerLobby& peer = *h.joiner->lobby;
  h.start(std::nullopt);
  h.run(200 * kMillisecond);
  REQUIRE(peer.pendingStart());
  h.send(ty(MsgType::start_cancelled), encodeStartCancelled(1));
  SUBCASE("a new attempt: the boot for the first one is not its answer") {
    h.start(std::nullopt, 2);
    h.run(200 * kMillisecond);
    CHECK(peer.attempt() == StartId{2});
    CHECK_FALSE(peer.booted(1));
    CHECK_FALSE(peer.bootFailed(1));
    CHECK(h.of(MsgType::ready).empty());
    REQUIRE(peer.pendingStart());
    CHECK(peer.pendingStart()->start_id == 2);
    REQUIRE(peer.booted(2));
    h.run(200 * kMillisecond);
    REQUIRE(h.of(MsgType::ready).size() == 1);
    CHECK(decodeReady(h.of(MsgType::ready)[0].body)->start_id == 2);
  }
  SUBCASE("a failed boot does not carry over") {
    h.start(std::nullopt, 2);
    h.run(200 * kMillisecond);
    REQUIRE(peer.bootFailed(2));
    h.run(200 * kMillisecond);
    REQUIRE(h.of(MsgType::start_failed).size() == 1);
    CHECK(decodeStartFailed(h.of(MsgType::start_failed)[0].body)->start_id == 2);
    h.send(ty(MsgType::start_cancelled), encodeStartCancelled(2));
    h.start(std::nullopt, 3);
    h.run(200 * kMillisecond);
    CHECK(peer.booted(3));
  }
}

TEST_CASE("boot: a Go or ConfirmedInputs before the peer's Ready is malformed") {
  ScriptedHost h;
  h.joiner->auto_boot = false;
  h.start(std::nullopt);
  SUBCASE("Go") {
    h.send(ty(MsgType::rejoin_key), encodeRejoinKey(RejoinKey{}));
    h.send(ty(MsgType::go), encodeGo(Go{1, 0}));
  }
  SUBCASE("Go after StartFailed") {
    h.run(200 * kMillisecond);
    REQUIRE(h.joiner->lobby->bootFailed(1));
    h.send(ty(MsgType::rejoin_key), encodeRejoinKey(RejoinKey{}));
    h.send(ty(MsgType::go), encodeGo(Go{1, 0}));
  }
  SUBCASE("ConfirmedInputs") {
    h.run(200 * kMillisecond);
    REQUIRE(h.node.endpoint.sendUnreliable(h.conn, static_cast<std::uint16_t>(ls::MsgType::confirmed_inputs),
                                           std::vector<std::byte>(40, std::byte{7}), true));
  }
  h.run(200 * kMillisecond);
  CHECK(h.malformed());
}

TEST_CASE("the start keeps each seat's local pad, also when it does not follow the seat order (#183)") {
  Room room({});
  Joiner& b = room.join(2);
  room.run(1 * kSecond);
  Joiner& a = room.join(1);
  room.run(1 * kSecond);
  // Seat 1 is b's and seat 2 a's; b leaves, and a's second seat is seat 1.
  REQUIRE(room.host->seats()[1].peer == *b.lobby->self());
  REQUIRE(room.host->seats()[2].peer == *a.lobby->self());
  b.lobby->leave();
  room.run(1 * kSecond);
  REQUIRE(a.lobby->claimSeats(2));
  room.run(1 * kSecond);
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  room.run(1 * kSecond);
  REQUIRE(room.host->started());
  REQUIRE(a.lobby->started());
  const std::array<std::uint8_t, mpt::kMaxPlayers> pads{0, 1, 0, 0};
  CHECK(room.host->started()->local_pads == pads);
  CHECK(a.lobby->started()->local_pads == pads);
  CHECK(a.lobby->started()->seats[1].peer == *a.lobby->self());
  CHECK(a.lobby->started()->seats[2].peer == *a.lobby->self());
}

TEST_CASE("both lobbies pass STUN answers on, in every phase and bounded (P2-37)") {
  Room room({});
  Node server(room.net);
  Node stranger(room.net);
  std::vector<std::byte> answer(20);  // a Binding success header, no attributes
  answer[0] = std::byte{0x01};
  answer[1] = std::byte{0x01};
  answer[4] = std::byte{0x21};
  answer[5] = std::byte{0x12};
  answer[6] = std::byte{0xA4};
  answer[7] = std::byte{0x42};
  answer[19] = std::byte{0x77};
  Joiner& a = room.join(1);
  room.net.setLink(server.ep, room.host_node.ep, *profileByName("perfect"));
  room.net.setLink(server.ep, a.node.ep, *profileByName("perfect"));
  room.net.setLink(stranger.ep, room.host_node.ep, *profileByName("perfect"));
  room.net.setLink(stranger.ep, a.node.ep, *profileByName("perfect"));
  auto sendFrom = [&](Node& from, int n) {
    for (int i = 0; i < n; ++i) {
      REQUIRE(from.socket.send(room.host_node.socket.address(), answer));
      REQUIRE(from.socket.send(a.node.socket.address(), answer));
    }
  };
  auto sendBoth = [&](int n) {
    sendFrom(server, n);
    room.run(200 * kMillisecond);
  };
  auto check = [&](std::size_t n) {
    for (const auto& got : {room.host->takeStun(), a.lobby->takeStun()}) {
      REQUIRE(got.size() == n);
      for (const EvStun& e : got) {
        CHECK(e.from == server.socket.address());
        CHECK(e.datagram == answer);
      }
    }
    CHECK(room.host->takeStun().empty());  // once
  };
  sendBoth(1);  // no server is named yet
  check(0);
  room.host->setStunServers({server.socket.address()});
  a.lobby->setStunServers({server.socket.address()});
  sendBoth(1);  // the peer is still connecting
  check(1);
  // A stranger's datagrams neither come through nor crowd out the server's (qa on #208).
  sendFrom(stranger, static_cast<int>(kMaxStunEvents) + 10);
  sendBoth(1);
  check(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
  sendBoth(2);
  check(2);
  sendBoth(static_cast<int>(kMaxStunEvents) + 10);
  check(kMaxStunEvents);
  REQUIRE(a.lobby->setReady(true));
  room.run(1 * kSecond);
  REQUIRE(room.host->start());
  room.run(1 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::started);
  sendBoth(1);
  check(1);  // after Go too, and not among the driver's events
  for (const auto& left : {room.host->takeLeftover(), a.lobby->takeLeftover()}) {
    for (const auto& e : left) CHECK_FALSE(std::holds_alternative<EvStun>(e));
  }
  // A peer that is turning its host down still lingers on the socket.
  ScriptedHost h;
  Node server2(h.net);
  h.net.setLink(server2.ep, h.joiner->node.ep, *profileByName("perfect"));
  h.joiner->lobby->setStunServers({server2.socket.address()});
  h.start(std::pair{std::uint64_t{0}, Sha256{}});  // no image has size 0: refused
  auto joinerOnly = [&] {  // the host reads nothing, so nothing is acknowledged
    for (std::uint64_t t = 0; t < 200 * kMillisecond; t += kTickUs) {
      h.net.advanceBy(kTickUs);
      h.joiner->tick(h.net.now());
    }
  };
  h.run(kTickUs);  // the start goes out
  joinerOnly();
  REQUIRE(h.joiner->lobby->phase() == LobbyPhase::closed);
  REQUIRE(h.joiner->node.endpoint.connectionCount() == 1);
  REQUIRE(server2.socket.send(h.joiner->node.socket.address(), answer));
  joinerOnly();
  CHECK(h.joiner->lobby->takeStun().size() == 1);
}

// --- the room owner's part 1 (amendment for P2-60) ---

TEST_CASE("P2-60: the host's own seats change in the lobby, and nobody's ready is cleared") {
  BootRoom room;
  const PeerId ida = room.idOf(room.a);
  const PeerId idb = room.idOf(room.b);
  // Who holds each seat, and the host's pads in seat order.
  auto holders = [&] {
    std::vector<int> out;
    for (const SeatEntry& s : room.host->seats()) out.push_back(s.kind == SeatWire::human ? static_cast<int>(s.peer) : -1);
    return out;
  };
  const int pa = ida;
  const int pb = idb;
  REQUIRE(holders() == std::vector<int>{0, pa, pb, -1});
  CHECK_FALSE(room.host->setHostSeats(0));  // at least one
  CHECK_FALSE(room.host->setHostSeats(3));  // in full or not at all
  CHECK(holders() == std::vector<int>{0, pa, pb, -1});
  CHECK(room.host->setHostSeats(1));  // as it is
  REQUIRE(room.host->setHostSeats(2));
  CHECK(holders() == std::vector<int>{0, pa, pb, 0});  // the first open one
  CHECK(room.host->seats()[3].local_pad == 1);
  CHECK(room.host->isReady(ida));
  CHECK(room.host->isReady(idb));
  room.run(300 * kMillisecond);
  REQUIRE(room.a->lobby->lobbyState());
  CHECK(room.a->lobby->lobbyState()->seats[3].kind == SeatWire::human);
  CHECK(room.a->lobby->lobbyState()->seats[3].peer == 0);
  CHECK(room.host->isReady(ida));  // also once the peers have seen it
  CHECK(room.host->isReady(idb));
  REQUIRE(room.host->setHostSeats(1));
  CHECK(holders() == std::vector<int>{0, pa, pb, -1});  // the one claimed last goes
  CHECK(room.host->isReady(ida));
  REQUIRE(room.host->setHostSeats(2));
  room.run(1 * kSecond);
  // Not once the start has begun; and the game gets the seats as they are.
  const StartId id = room.begin();
  CHECK_FALSE(room.host->setHostSeats(1));
  CHECK(room.host->booted(id));
  CHECK(room.a->lobby->booted(id));
  CHECK(room.b->lobby->booted(id));
  room.run(1 * kSecond);
  REQUIRE(room.a->lobby->started());
  CHECK(room.a->lobby->started()->seats[3].peer == 0);
}

TEST_CASE("P2-60: one seat stays open for somebody else") {
  HostLobby::Config all;
  all.host_seats = 4;
  Room room(all);
  auto mine = [&] {
    return std::count_if(room.host->seats().begin(), room.host->seats().end(),
                         [](const SeatEntry& s) { return s.kind == SeatWire::human && s.peer == 0; });
  };
  CHECK(mine() == 3);  // the configuration cannot take them all either
  CHECK_FALSE(room.host->setHostSeats(4));
  CHECK(mine() == 3);
  REQUIRE(room.host->setHostSeats(2));
  REQUIRE(room.host->setSeat(3, SeatWire::cpu));
  CHECK_FALSE(room.host->setHostSeats(3));  // a CPU's seat is nobody's
  CHECK(mine() == 2);
  REQUIRE(room.host->setSeat(3, SeatWire::empty));
  Joiner& a = room.join(1);
  room.run(2 * kSecond);
  REQUIRE(a.lobby->phase() == LobbyPhase::lobby);
  CHECK(room.host->setHostSeats(3));  // the last open seat: a has one
  CHECK(mine() == 3);
}

TEST_CASE("P2-60: StartFailed while the save data is still arriving") {
  const auto image = noise(2 << 20, 21);
  BootRoom room(image);
  room.a->frozen = true;  // the pacing holds most of the image back
  REQUIRE(room.host->start());
  room.run(300 * kMillisecond);
  REQUIRE(room.host->receivingMedia().size() >= 1);
  room.a->frozen = false;
  for (int t = 0; t < 600 && !room.a->lobby->waitingForMedia(); ++t) room.run(kTickUs);
  for (int t = 0; t < 4; ++t) room.run(kTickUs);  // in the middle of it
  REQUIRE(room.a->lobby->waitingForMedia());
  const PeerId ida = room.idOf(room.a);
  CHECK_FALSE(room.a->lobby->booted(1));
  REQUIRE(room.a->lobby->bootFailed(1));
  CHECK_FALSE(room.a->lobby->waitingForMedia());
  CHECK_FALSE(room.a->lobby->bootFailed(1));  // one answer an attempt
  for (int t = 0; t < 600 && room.host->phase() == LobbyPhase::starting; ++t) room.run(kTickUs);
  CHECK(room.host->phase() == LobbyPhase::lobby);
  CHECK(room.host->receivingMedia().empty());
  room.run(2 * kSecond);
  CHECK(room.host->peers().size() == 2);
  CHECK(room.a->lobby->phase() == LobbyPhase::lobby);
  CHECK_FALSE(room.a->lobby->closeReason());
  CHECK_FALSE(room.host->isReady(ida));
  REQUIRE(room.host->startProblem());
  CHECK(room.host->startProblem()->kind == HostLobby::StartProblem::Kind::boot_failed);
  CHECK(room.host->startProblem()->peers == std::vector<PeerId>{ida});
  // The next start sends it again, whole.
  room.readyUp();
  REQUIRE(room.host->start());
  CHECK(room.host->booted(2));
  for (int t = 0; t < 3000 && room.host->phase() != LobbyPhase::started; ++t) {
    for (Joiner* j : {room.a, room.b}) {
      if (j->lobby->pendingStart()) REQUIRE(j->lobby->booted(2));
    }
    room.run(kTickUs);
  }
  room.run(1 * kSecond);
  REQUIRE(room.a->lobby->started());
  CHECK(room.a->lobby->started()->save_media == image);
}

TEST_CASE("P2-60: save data that was on its way is read past, and the next attempt takes its own") {
  ScriptedHost h;
  const auto old_image = noise(100'000, 31);
  const auto next_image = noise(60'000, 32);
  const auto old_media = mediaTransfer(old_image, 1);
  h.joiner->auto_boot = false;
  auto& lobby = *h.joiner->lobby;
  const auto chunk_type = static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_chunk);
  auto chunk = [&](std::size_t i) {
    const std::size_t off = i * ls::kChunkSize;
    return ls::encodeTransferChunk(1, off, std::span(*old_media.data).subspan(off, std::min(ls::kChunkSize, old_media.data->size() - off)));
  };
  const std::size_t chunks = (old_media.data->size() + ls::kChunkSize - 1) / ls::kChunkSize;
  h.start(std::pair{std::uint64_t{old_image.size()}, mpt::Sha256::of(old_image)}, 1);
  bool begun = false;
  SUBCASE("before its header") {}
  SUBCASE("in the middle") {
    begun = true;
    h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_begin), ls::encodeTransferBegin(old_media.header));
    h.send(chunk_type, chunk(0));
  }
  h.run(1 * kSecond);
  REQUIRE(lobby.waitingForMedia());
  REQUIRE(lobby.bootFailed(1));
  // All of the rest arrives before the cancel, the last chunk too.
  if (!begun) h.send(static_cast<std::uint16_t>(ls::RecoveryMsg::transfer_begin), ls::encodeTransferBegin(old_media.header));
  for (std::size_t i = begun ? 1 : 0; i < chunks; ++i) h.send(chunk_type, chunk(i));
  h.run(1 * kSecond);
  CHECK(h.of(MsgType::start_failed).size() == 1);
  CHECK(h.of(MsgType::ready).empty());
  REQUIRE_FALSE(lobby.closeReason());
  CHECK_FALSE(lobby.pendingStart());
  CHECK_FALSE(lobby.booted(1));
  SUBCASE("the next start") {
    h.send(static_cast<std::uint16_t>(MsgType::start_cancelled), encodeStartCancelled(1));
    // At once: in the same flight as the cancel.
    h.start(std::pair{std::uint64_t{next_image.size()}, mpt::Sha256::of(next_image)}, 2);
    h.sendObject(mediaTransfer(next_image, 2));
    h.run(1 * kSecond);
    REQUIRE_FALSE(lobby.closeReason());
    const auto p = lobby.pendingStart();
    REQUIRE(p);
    CHECK(p->start_id == 2);
    CHECK(p->save_media == next_image);
    CHECK(lobby.booted(2));
  }
  SUBCASE("after the cancel it is a fault again") {
    h.send(static_cast<std::uint16_t>(MsgType::start_cancelled), encodeStartCancelled(1));
    h.send(chunk_type, chunk(0));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
  SUBCASE("bytes that are no chunk are a fault all the same") {
    h.send(chunk_type, std::vector<std::byte>(3));
    h.run(1 * kSecond);
    CHECK(h.malformed());
  }
}

TEST_CASE("P2-60: starts a player blocked are counted for the player, not the host or the others") {
  BootRoom room;
  const PeerId ida = room.idOf(room.a);
  const PeerId idb = room.idOf(room.b);
  CHECK(room.host->blockedStarts(ida) == 0);
  CHECK(room.host->blockedStarts(99) == 0);
  const StartId id = room.begin();
  int want_a = 0;
  SUBCASE("it failed") {
    REQUIRE(room.a->lobby->bootFailed(id));
    want_a = 1;
  }
  SUBCASE("it was too slow, the others were not") {
    REQUIRE(room.host->booted(id));
    REQUIRE(room.b->lobby->booted(id));
    room.run(HostLobby::kBootLimitUs);
    want_a = 1;
  }
  SUBCASE("only the host was too slow") {
    REQUIRE(room.a->lobby->booted(id));
    REQUIRE(room.b->lobby->booted(id));
    room.run(HostLobby::kBootLimitUs);
  }
  SUBCASE("the host called it off while it waited for a") {
    REQUIRE(room.host->booted(id));
    REQUIRE(room.b->lobby->booted(id));
    room.run(1 * kSecond);
    REQUIRE(room.host->cancelStart());
    want_a = 1;
  }
  SUBCASE("the host called it off before it had booted itself") {
    REQUIRE(room.b->lobby->booted(id));
    room.run(1 * kSecond);
    REQUIRE(room.host->cancelStart());
  }
  SUBCASE("the host kicked b: that is not a's doing") {
    REQUIRE(room.host->booted(id));
    REQUIRE(room.a->lobby->booted(id));
    room.run(1 * kSecond);
    REQUIRE(room.host->kick(idb, false));
  }
  room.run(1 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::lobby);
  CHECK(static_cast<int>(room.host->blockedStarts(ida)) == want_a);
  CHECK(static_cast<int>(room.host->blockedStarts(idb)) == 0);
}

TEST_CASE("P2-60: leaving and coming back does not reset the count of blocked starts") {
  Room room({});
  room.auto_boot = false;
  auto enter = [&](std::uint8_t tag) -> Joiner& {
    Joiner& j = room.join(tag);
    j.auto_boot = false;
    room.run(2 * kSecond);
    REQUIRE(j.lobby->self());
    return j;
  };
  auto begin = [&](Joiner& j) {
    REQUIRE(j.lobby->setReady(true));
    room.run(1 * kSecond);
    REQUIRE(room.host->start());
    room.run(1 * kSecond);
  };
  Joiner& first = enter(1);
  const PeerId old_id = *first.lobby->self();
  begin(first);
  REQUIRE(first.lobby->bootFailed(1));
  room.run(1 * kSecond);
  CHECK(room.host->blockedStarts(old_id) == 1);
  first.lobby->leave();  // from the lobby: no start ends by this
  room.run(1 * kSecond);
  CHECK(room.host->blockedStarts(old_id) == 0);  // nobody has that id now

  Joiner& second = enter(1);
  CHECK(*second.lobby->self() != old_id);
  CHECK(room.host->blockedStarts(*second.lobby->self()) == 1);
  begin(second);
  second.lobby->leave();  // out of a start
  room.run(1 * kSecond);
  CHECK(room.host->phase() == LobbyPhase::lobby);

  Joiner& third = enter(1);
  const PeerId id3 = *third.lobby->self();
  CHECK(room.host->blockedStarts(id3) == 2);
  begin(third);
  REQUIRE(room.host->booted(3));
  REQUIRE(room.host->kick(id3, false));  // it had not booted: counted once, not twice
  room.run(1 * kSecond);
  Joiner& fourth = enter(1);
  CHECK(room.host->blockedStarts(*fourth.lobby->self()) == 3);
  Joiner& other = enter(2);
  CHECK(room.host->blockedStarts(*other.lobby->self()) == 0);
}

TEST_CASE("P2-60: the host's round-trip samples give the automatic button delay") {
  Room room({});  // o2: 100 ms and up to 80 ms of spread
  CHECK(room.host->rttSamples().empty());
  (void)room.join(1);
  (void)room.join(2);
  room.run(60 * kSecond);
  const auto samples = room.host->rttSamples();
  REQUIRE(samples.size() == 2);
  for (const auto& s : samples) {
    CHECK(s.size() == 50);
    for (const std::uint64_t us : s) {
      CHECK(us >= 50 * kMillisecond);
      CHECK(us <= 250 * kMillisecond);
    }
  }
  const std::uint8_t d = mpt::net::lobby::autoInputDelay(samples, 16'667);
  CHECK(d >= 7);  // never below the round trip itself
  CHECK(d <= 15);
  CHECK(room.host->setInputDelay(d));
}
