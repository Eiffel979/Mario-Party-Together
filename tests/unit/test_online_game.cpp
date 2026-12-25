// The shell's online game (core/shell/online_game.h, #183): it ticks while a menu is open and after
// its Session has stopped. One side is an OnlineGame over a real Session, the other a bare lockstep
// driver, because a process can hold one Session per title (ADR 0002 rule 10).

#include <doctest/doctest.h>

#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "../shell/fake_title.h"
#include "../support/fake_runtime.h"
#include "mpt/core/session.h"
#include "mpt/core/title_registry.h"
#include "mpt/net/sim/network_sim.h"
#include "online_game.h"

using namespace mpt;
using namespace mpt::shell;
namespace ls = mpt::net::lockstep;
using mpt::net::sim::NetworkSim;
using mpt::net::SimSocket;

namespace {

constexpr std::uint64_t kFrameUs = 16'667;
constexpr std::uint64_t kSeed = 0x1234;
constexpr std::uint32_t kButtons = 0x5;
// Covers the o2 profile's 100 ms round trip with its jitter; less, and the host waits for inputs.
constexpr std::uint8_t kDelay = 9;

TitleRegistry fake_registry() {
  TitleRegistry registry;
  const ShellTitle title = test::fake_shell_title();
  REQUIRE(registry.add(title.id, title.runtime, title.adapter).ok());
  return registry;
}

std::unique_ptr<Session> start_session() {
  SessionConfig config;
  config.dump = test::fake_shell_dump();
  config.runtime.seed = kSeed;
  auto started = Session::start(fake_registry(), config);
  REQUIRE(std::holds_alternative<std::unique_ptr<Session>>(started));
  return std::move(std::get<std::unique_ptr<Session>>(started));
}

ls::Pads held(std::uint64_t) {
  ls::Pads pads{};
  for (PadState& p : pads) {
    p.connected = 1;
    p.buttons = kButtons;
  }
  return pads;
}

ls::Pads at_rest(std::uint64_t) {
  ls::Pads pads{};
  for (PadState& p : pads) p.connected = 1;
  return pads;
}

// Records the pads that lockstep confirmed.
struct RecordingStepper final : ls::IStepper {
  bool step(const InputFrame& inputs) override {
    frames.push_back(inputs);
    return inner.step(inputs);
  }
  std::uint64_t stateHash() override { return inner.stateHash(); }
  test::FakeRuntime runtime;
  ls::RuntimeStepper inner{runtime};
  std::vector<InputFrame> frames;
};

// Two connected PCs. Seat 0 is the host's, seat 1 the peer's, seats 2 and 3 are CPUs.
struct Room {
  explicit Room(const char* profile = "lan") : sim(5) {
    REQUIRE(net::crypto::initialize());
    sim.setDefaultProfile(*net::sim::profileByName(profile));
    host_socket = std::make_shared<SimSocket>(sim, sim.addEndpoint());
    peer_socket = std::make_shared<SimSocket>(sim, sim.addEndpoint());
    host = std::make_unique<net::Endpoint>(*host_socket);
    peer = std::make_unique<net::Endpoint>(*peer_socket);
    const auto keys = net::crypto::generateKeyPair();
    host->listen(keys);
    at_peer = peer->connect(host_socket->address(), keys.public_key, sim.now());
    std::optional<net::ConnectionId> at;
    for (int i = 0; i < 300 && !at; ++i) {
      sim.advanceBy(kFrameUs);
      for (const auto& e : host->poll(sim.now())) {
        if (const auto* c = std::get_if<net::EvConnected>(&e)) at = c->id;
      }
      (void)peer->poll(sim.now());
    }
    REQUIRE(at);
    at_host = *at;
    for (int i = 0; i < 60; ++i) {
      sim.advanceBy(kFrameUs);
      (void)host->poll(sim.now());
      (void)peer->poll(sim.now());
    }
    seats[0] = {ls::SeatKind::human, ls::kHostPeer};
    seats[1] = {ls::SeatKind::human, 1};
    seats[2] = {ls::SeatKind::cpu, ls::kHostPeer};
    seats[3] = {ls::SeatKind::cpu, ls::kHostPeer};
    RuntimeConfig config;
    config.seed = kSeed;
    REQUIRE(other.runtime.boot(test::fake_shell_dump(), config).ok());
  }

  OnlineParts host_parts() {
    OnlineParts p;
    p.resources = host_socket;
    p.endpoint = std::move(host);
    p.seats = seats;
    p.peers = {{1, at_host}};
    p.input_delay = kDelay;
    return p;
  }
  OnlineParts peer_parts() {
    OnlineParts p;
    p.resources = peer_socket;
    p.endpoint = std::move(peer);
    p.seats = seats;
    p.peers = {{ls::kHostPeer, at_peer}};
    p.self = 1;
    p.input_delay = kDelay;
    return p;
  }

  NetworkSim sim;
  std::shared_ptr<SimSocket> host_socket;
  std::shared_ptr<SimSocket> peer_socket;
  std::unique_ptr<net::Endpoint> host;
  std::unique_ptr<net::Endpoint> peer;
  net::ConnectionId at_host = 0;
  net::ConnectionId at_peer = 0;
  ls::SeatTable seats{};
  RecordingStepper other;
};

}  // namespace

TEST_CASE("online game: a host's open menu keeps the game running, with its pads at rest") {
  Room room("o2");
  std::unique_ptr<Session> session = start_session();
  std::size_t after_steps = 0;
  auto game = OnlineGame::create(room.host_parts(), *session, held, [&](Session&) { ++after_steps; });
  REQUIRE(game);
  REQUIRE(game->host() != nullptr);
  ls::PeerDriver peer(*room.peer, room.at_peer, room.seats, 1, kDelay, room.other, at_rest);

  std::size_t steps = 0;
  const auto run = [&](int ticks, bool menu) {
    for (int i = 0; i < ticks; ++i) {
      room.sim.advanceBy(kFrameUs);
      steps += game->tick(room.sim.now(), menu);
      peer.tick(room.sim.now());
    }
  };
  run(300, false);
  const std::uint64_t opened = session->frame();
  REQUIRE(opened > 200);
  run(300, true);
  const std::uint64_t closed = session->frame();
  CHECK(closed >= opened + 270);  // it did not stop
  run(300, false);

  CHECK(steps == session->frame());
  CHECK(after_steps == steps);
  const auto& frames = room.other.frames;
  REQUIRE(frames.size() > closed + 60);
  // The peer saw seat 0 held before, at rest during, and held after. A frame takes the sample of
  // kDelay frames earlier, so the edges are that much later than the menu.
  CHECK(frames[opened - 10].pads[0].buttons == kButtons);
  for (std::uint64_t f = opened + kDelay + 1; f < closed; ++f) {
    CAPTURE(f);
    REQUIRE(frames[f].pads[0].buttons == 0);
    REQUIRE(frames[f].pads[0].connected == 1);
  }
  CHECK(frames[closed + 40].pads[0].buttons == kButtons);
  CHECK(frames[closed + 40].pads[1].buttons == 0);

  // Same inputs, same states on both PCs.
  const auto& a = game->host()->trail();
  const auto& b = peer.trail();
  REQUIRE(b.size() > 700);
  for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) REQUIRE(a[i] == b[i]);
}

TEST_CASE("online game: a peer plays its own seat with its first port") {
  Room room;
  std::unique_ptr<Session> session = start_session();
  // Port 0 presses; the other ports press something else, which must reach no seat.
  const auto ports = [](std::uint64_t) {
    ls::Pads pads{};
    pads[0].buttons = kButtons;  // the device reports itself unplugged: the seat stays connected
    pads[1].connected = 1;
    pads[1].buttons = 0x8;
    return pads;
  };
  auto game = OnlineGame::create(room.peer_parts(), *session, ports, {});
  REQUIRE(game);
  REQUIRE(game->peer() != nullptr);
  ls::HostDriver host(*room.host, room.seats, {{1, room.at_host}}, kDelay, room.other, at_rest);
  for (int i = 0; i < 200; ++i) {
    room.sim.advanceBy(kFrameUs);
    host.tick(room.sim.now());
    (void)game->tick(room.sim.now(), false);
  }
  REQUIRE(room.other.frames.size() > 100);
  const InputFrame& f = room.other.frames[100];
  CHECK(f.pads[1].buttons == kButtons);
  CHECK(f.pads[1].connected == 1);
  CHECK(f.pads[0].buttons == 0);
}

TEST_CASE("online game: after the Session has stopped it ticks on until the others know why") {
  SUBCASE("the host stops: the peer reaches the end and is told that the host ended it") {
    Room room("o2");
    std::unique_ptr<Session> session = start_session();
    auto game = OnlineGame::create(room.host_parts(), *session, held, {});
    ls::PeerDriver peer(*room.peer, room.at_peer, room.seats, 1, kDelay, room.other, at_rest);
    const auto tick = [&] {
      room.sim.advanceBy(kFrameUs);
      (void)game->tick(room.sim.now(), false);
      peer.tick(room.sim.now());
    };
    for (int i = 0; i < 200; ++i) tick();
    CHECK_FALSE(game->ended());
    game->detach();
    const std::uint64_t last = session->frame();
    session.reset();  // the shell destroys the Session at once
    CHECK(game->ended());
    CHECK_FALSE(game->closed());
    int ticks = 0;
    for (; ticks < 600 && !game->closed(); ++ticks) tick();
    CHECK(game->closed());
    CHECK(ticks < 360);  // the host's linger is 5 s
    CHECK(peer.endReason() == ls::EndReason::host_ended);
    CHECK(room.other.frames.size() == last);  // every frame the host played
  }
  SUBCASE("a peer stops: the host learns of it at once, not by a timeout") {
    Room room("o2");
    std::unique_ptr<Session> session = start_session();
    auto game = OnlineGame::create(room.peer_parts(), *session, held, {});
    ls::HostDriver host(*room.host, room.seats, {{1, room.at_host}}, kDelay, room.other, at_rest);
    const auto tick = [&] {
      room.sim.advanceBy(kFrameUs);
      host.tick(room.sim.now());
      (void)game->tick(room.sim.now(), false);
    };
    for (int i = 0; i < 200; ++i) tick();
    game->detach();
    session.reset();
    int ticks = 0;
    for (; ticks < 600 && !game->closed(); ++ticks) tick();
    CHECK(game->closed());
    CHECK(ticks < 120);
    CHECK(host.state() == ls::SessionState::paused);
    CHECK(host.pauseCause() == ls::PauseCause::peer_lost);
  }
  SUBCASE("a peer whose host has vanished gives up in the end") {
    Room room;
    std::unique_ptr<Session> session = start_session();
    auto game = OnlineGame::create(room.peer_parts(), *session, held, {});
    room.sim.advanceBy(kFrameUs);
    (void)game->tick(room.sim.now(), false);
    game->detach();
    session.reset();
    std::uint64_t waited = 0;
    while (!game->closed() && waited < 20'000'000) {
      room.sim.advanceBy(kFrameUs);
      (void)game->tick(room.sim.now(), false);
      waited += kFrameUs;
    }
    CHECK(game->closed());
    CHECK(waited <= OnlineGame::kMaxClosingUs + kFrameUs);
  }
}

TEST_CASE("online game: a start that fails tells the other PC at once") {
  Room room;
  OnlineParts parts = room.host_parts();
  ls::PeerDriver peer(*room.peer, room.at_peer, room.seats, 1, kDelay, room.other, at_rest);
  OnlineGame::abandon(parts, room.sim.now());
  for (int i = 0; i < 30 && peer.state() != ls::SessionState::ended; ++i) {
    room.sim.advanceBy(kFrameUs);
    peer.tick(room.sim.now());
  }
  CHECK(peer.endReason() == ls::EndReason::host_lost);

  // Parts that are no game are refused.
  std::unique_ptr<Session> session = start_session();
  CHECK(OnlineGame::create(OnlineParts{}, *session, held, {}) == nullptr);
  Room other;
  OnlineParts no_host = other.peer_parts();
  no_host.peers.clear();
  CHECK(OnlineGame::create(std::move(no_host), *session, held, {}) == nullptr);
}
