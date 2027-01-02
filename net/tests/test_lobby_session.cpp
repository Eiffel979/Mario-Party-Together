// The lobby hands over to lockstep: what it agreed (seats, seed, delay) runs a session in step.

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "fake_runtime.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/lobby/lobby.h"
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
  explicit Proc(NetworkSim& net) : socket(net, net.addEndpoint()), endpoint(socket) {}
  void boot(std::uint64_t seed) {
    VerifiedDump dump;
    dump.title = TitleId::mp4;
    RuntimeConfig config;
    config.seed = seed;
    REQUIRE(runtime.boot(dump, config).ok());
  }
  SimSocket socket;
  Endpoint endpoint;
  test::FakeRuntime runtime;
  ls::RuntimeStepper stepper{runtime};
};

// Boots `proc` for the lobby's attempt before it answers, `ticks` ticks after it can (#183).
template <typename Lobby>
void bootWhenAsked(Lobby& lobby, Proc& proc, int& ticks) {
  const auto p = lobby.pendingStart();
  if (!p || ticks-- > 0) return;
  proc.boot(p->seed);
  REQUIRE(lobby.booted(p->start_id));
}

lb::Hello helloFor(const lb::HostIdentity& h, std::uint8_t tag) {
  lb::Hello x;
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

}  // namespace

TEST_CASE("net_sim_fake_lobby: a lobby's start runs lockstep in step on every peer") {
  REQUIRE(crypto::initialize());
  NetworkSim net(77);
  net.setDefaultProfile(*profileByName("o2"));
  Proc host(net);
  std::vector<std::unique_ptr<Proc>> peers;
  for (int i = 0; i < 2; ++i) peers.push_back(std::make_unique<Proc>(net));
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);

  lb::HostLobby::Config config;
  config.identity.app_version = "1.0.0";
  config.identity.core_contract_version = kCoreContractVersion;
  config.identity.platform = "windows-x64";
  config.identity.dump_sha256.fill(1);
  config.identity.build_id.fill(2);
  config.identity.module_sha256.fill(4);
  config.seed = 0xFEED;
  config.input_delay = 3;
  {
    mpt::TitledRuleset r;
    r.title = config.identity.title;
    r.rules.seed = 7;
    const auto enc = mpt::encode_canonical_ruleset(r);
    REQUIRE(std::holds_alternative<std::string>(enc));
    const auto& text = std::get<std::string>(enc);
    config.ruleset.resize(text.size());
    std::memcpy(config.ruleset.data(), text.data(), text.size());
  }
  lb::HostLobby hl(host.endpoint, config);
  std::vector<std::unique_ptr<lb::PeerLobby>> pls;
  for (std::size_t i = 0; i < peers.size(); ++i) {
    const ConnectionId c = peers[i]->endpoint.connect(host.socket.address(), keys.public_key, net.now());
    pls.push_back(std::make_unique<lb::PeerLobby>(peers[i]->endpoint, c, helloFor(config.identity, static_cast<std::uint8_t>(i + 1)),
                                                  lb::PeerLimits{}));
  }
  int boot_ticks[3] = {20, 0, 45};
  auto tickLobbies = [&](int n) {
    for (int t = 0; t < n; ++t) {
      net.advanceBy(kFrameUs);
      hl.tick(net.now());
      bootWhenAsked(hl, host, boot_ticks[0]);
      for (std::size_t i = 0; i < pls.size(); ++i) {
        pls[i]->tick(net.now());
        bootWhenAsked(*pls[i], *peers[i], boot_ticks[i + 1]);
      }
    }
  };
  tickLobbies(120);
  // The second peer takes two seats; the host fills the last with a CPU.
  REQUIRE(pls[1]->claimSeats(2));
  tickLobbies(60);
  for (auto& p : pls) REQUIRE(p->setReady(true));
  tickLobbies(60);
  REQUIRE(hl.start());
  tickLobbies(120);
  REQUIRE(hl.started());
  for (auto& p : pls) REQUIRE(p->started());

  // Hand over: every runtime is booted with the host's seed, every driver gets the lobby's values.
  const auto& hs = *hl.started();
  ls::HostDriver hd(host.endpoint, hs.seats, hs.peers, hs.input_delay, host.stepper, padsAt);
  for (const auto& e : hl.takeLeftover()) hd.deliver(e);
  std::vector<std::unique_ptr<ls::PeerDriver>> pds;
  for (std::size_t i = 0; i < peers.size(); ++i) {
    const auto& s = *pls[i]->started();
    CHECK(s.seed == 0xFEED);
    pds.push_back(std::make_unique<ls::PeerDriver>(peers[i]->endpoint, s.peers.at(ls::kHostPeer), s.seats,
                                                   static_cast<ls::PeerId>(*pls[i]->self()), s.input_delay,
                                                   peers[i]->stepper, padsAt));
    for (const auto& e : pls[i]->takeLeftover()) pds.back()->deliver(e);
  }
  for (int t = 0; t < 1200; ++t) {
    net.advanceBy(kFrameUs);
    hd.tick(net.now());
    for (auto& d : pds) d->tick(net.now());
  }
  CHECK(hd.state() == ls::SessionState::running);
  REQUIRE(hd.trail().size() > 300);
  for (auto& d : pds) {
    CHECK(d->state() == ls::SessionState::running);
    const std::size_t n = std::min(d->trail().size(), hd.trail().size());
    REQUIRE(n > 300);
    CHECK(std::equal(d->trail().begin(), d->trail().begin() + static_cast<std::ptrdiff_t>(n), hd.trail().begin()));
  }
  // Seat 0 the host's, then the first peer's one seat and the second peer's two.
  CHECK(hs.seats[0].peer == ls::kHostPeer);
  std::size_t second = 0;
  for (const auto& s : hs.seats) second += (s.kind == ls::SeatKind::human && s.peer == *pls[1]->self()) ? 1 : 0;
  CHECK(second == 2);
}

namespace {

// One room, every process handing over the moment its own lobby reports started (B1): the host's
// driver runs while a peer may still wait for a Go that was lost.
struct HandoverResult {
  bool started = false;            // every lobby got to started
  std::optional<std::string> error;
};

HandoverResult handoverRoom(std::uint64_t seed, const char* profile) {
  HandoverResult out;
  NetworkSim net(seed);
  net.setDefaultProfile(*profileByName(profile));
  Proc host(net);
  std::vector<std::unique_ptr<Proc>> peers;
  for (int i = 0; i < 2; ++i) peers.push_back(std::make_unique<Proc>(net));
  const auto keys = crypto::generateKeyPair();
  host.endpoint.listen(keys);
  lb::HostLobby::Config config;
  config.identity.app_version = "1.0.0";
  config.identity.core_contract_version = kCoreContractVersion;
  config.identity.platform = "windows-x64";
  config.identity.dump_sha256.fill(1);
  config.identity.build_id.fill(2);
  config.identity.module_sha256.fill(4);
  config.seed = seed;
  config.input_delay = static_cast<std::uint8_t>(2 + seed % 6);
  {
    mpt::TitledRuleset r;
    r.title = config.identity.title;
    const auto enc = mpt::encode_canonical_ruleset(r);
    const auto& text = std::get<std::string>(enc);
    config.ruleset.resize(text.size());
    std::memcpy(config.ruleset.data(), text.data(), text.size());
  }
  lb::HostLobby hl(host.endpoint, config);
  std::vector<std::unique_ptr<lb::PeerLobby>> pls;
  for (std::size_t i = 0; i < peers.size(); ++i) {
    const ConnectionId c = peers[i]->endpoint.connect(host.socket.address(), keys.public_key, net.now());
    pls.push_back(std::make_unique<lb::PeerLobby>(peers[i]->endpoint, c, helloFor(config.identity, static_cast<std::uint8_t>(i + 1)),
                                                  lb::PeerLimits{}));
  }
  std::unique_ptr<ls::HostDriver> hd;
  std::vector<std::unique_ptr<ls::PeerDriver>> pds(peers.size());
  auto fail = [&](const std::string& what) {
    out.error = "seed " + std::to_string(seed) + " (" + profile + "): " + what;
    return out;
  };
  bool asked_start = false;
  // Boots of up to 1.6 s, so any PC can be the last one.
  int boot_ticks[3] = {static_cast<int>(seed * 7 % 97), static_cast<int>(seed * 31 % 97), static_cast<int>(seed * 53 % 97)};
  for (int t = 0; t < 3000; ++t) {
    net.advanceBy(kFrameUs);
    if (hd) {
      hd->tick(net.now());
    } else {
      hl.tick(net.now());
      bootWhenAsked(hl, host, boot_ticks[0]);
      if (hl.started()) {
        const auto& hs = *hl.started();
        hd = std::make_unique<ls::HostDriver>(host.endpoint, hs.seats, hs.peers, hs.input_delay, host.stepper, padsAt);
        for (const auto& e : hl.takeLeftover()) hd->deliver(e);
      }
    }
    for (std::size_t i = 0; i < peers.size(); ++i) {
      if (pds[i]) {
        pds[i]->tick(net.now());
        continue;
      }
      lb::PeerLobby& p = *pls[i];
      p.tick(net.now());
      bootWhenAsked(p, *peers[i], boot_ticks[i + 1]);
      if (p.phase() == lb::LobbyPhase::closed) {
        // A peer lobby that never got in (the link failed on a bad profile) is not this check's.
        if (p.closeReason() == CloseReason::malformed || p.refusedHost() || p.kicked()) {
          return fail("peer " + std::to_string(i) + " closed as " +
                      std::to_string(p.closeReason() ? static_cast<int>(*p.closeReason()) : -1));
        }
        return out;
      }
      if (p.phase() == lb::LobbyPhase::lobby && p.offerHash() && p.lobbyState()) {
        const auto& ps = p.lobbyState()->peers;
        const bool ready = std::any_of(ps.begin(), ps.end(), [&](const lb::LobbyPeer& lp) { return lp.peer == *p.self() && lp.ready; });
        if (!ready && t % 30 == 0) (void)p.setReady(true);
      }
      if (p.started()) {
        const auto& s = *p.started();
        pds[i] = std::make_unique<ls::PeerDriver>(peers[i]->endpoint, s.peers.at(ls::kHostPeer), s.seats,
                                                  static_cast<ls::PeerId>(*p.self()), s.input_delay, peers[i]->stepper, padsAt);
        for (const auto& e : p.takeLeftover()) pds[i]->deliver(e);
      }
    }
    if (!asked_start && hl.phase() == lb::LobbyPhase::lobby && hl.peers().size() == peers.size()) {
      if (hl.start()) asked_start = true;
    }
    if (hd && std::all_of(pds.begin(), pds.end(), [](const auto& d) { return d != nullptr; }) &&
        hd->trail().size() > 200) {
      break;
    }
  }
  if (!hd || !std::all_of(pds.begin(), pds.end(), [](const auto& d) { return d != nullptr; })) return out;
  out.started = true;
  for (int t = 0; t < 200; ++t) {
    net.advanceBy(kFrameUs);
    hd->tick(net.now());
    for (auto& d : pds) d->tick(net.now());
  }
  for (std::size_t i = 0; i < pds.size(); ++i) {
    const auto& d = *pds[i];
    if (d.state() != ls::SessionState::running) {
      return fail("peer " + std::to_string(i) + " state " + std::to_string(static_cast<int>(d.state())) + " end " +
                  std::to_string(static_cast<int>(d.endReason())));
    }
    const std::size_t n = std::min(d.trail().size(), hd->trail().size());
    if (n < 150 || !std::equal(d.trail().begin(), d.trail().begin() + static_cast<std::ptrdiff_t>(n), hd->trail().begin())) {
      return fail("peer " + std::to_string(i) + " out of step");
    }
  }
  return out;
}

}  // namespace

// Rooms per profile: qa saw 4.7 % (o2), 5.3 % (o6) and 23 % (bad) of rooms close an honest peer.
void handoverRooms(const char* profile, int rooms) {
  REQUIRE(crypto::initialize());
  int started = 0;
  for (int r = 0; r < rooms; ++r) {
    const auto res = handoverRoom(1000 + static_cast<std::uint64_t>(r), profile);
    if (res.error) FAIL_CHECK(*res.error);
    started += res.started ? 1 : 0;
  }
  MESSAGE(std::string(profile) << ": " << started << " of " << rooms << " rooms started");
  CHECK(started >= rooms / 2);  // most rooms get through the lobby at all
}

TEST_CASE("net_sim_fake_lobby_b1 o2: every process hands over when its own lobby starts") { handoverRooms("o2", 60); }
TEST_CASE("net_sim_fake_lobby_b1 o6: every process hands over when its own lobby starts") { handoverRooms("o6", 60); }
TEST_CASE("net_sim_fake_lobby_b1 bad: every process hands over when its own lobby starts") { handoverRooms("bad", 40); }
