// The lobby hands over to lockstep: what it agreed (seats, seed, delay) runs a session in step.

#include <doctest/doctest.h>

#include <cstdint>
#include <cstring>
#include <memory>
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

lb::Hello helloFor(const lb::HostIdentity& h, std::uint8_t tag) {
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
  auto tickLobbies = [&](int n) {
    for (int t = 0; t < n; ++t) {
      net.advanceBy(kFrameUs);
      hl.tick(net.now());
      for (auto& p : pls) p->tick(net.now());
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

  // Hand over: every runtime boots with the host's seed, every driver gets the lobby's values.
  const auto& hs = *hl.started();
  host.boot(hs.seed);
  ls::HostDriver hd(host.endpoint, hs.seats, hs.peers, hs.input_delay, host.stepper, padsAt);
  for (const auto& e : hl.takeLeftover()) hd.deliver(e);
  std::vector<std::unique_ptr<ls::PeerDriver>> pds;
  for (std::size_t i = 0; i < peers.size(); ++i) {
    const auto& s = *pls[i]->started();
    CHECK(s.seed == 0xFEED);
    peers[i]->boot(s.seed);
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
