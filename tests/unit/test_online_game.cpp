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
#include "../support/delegating_runtime.h"
#include "../support/online_room.h"
#include "../support/sound_queue.h"
#include "mpt/core/session.h"
#include "mpt/core/title_registry.h"
#include "online_game.h"

using namespace mpt;
using namespace mpt::shell;
namespace ls = mpt::net::lockstep;
using mpt::test::kRoomDelay;

namespace {

constexpr std::uint64_t kFrameUs = 16'667;
constexpr std::uint32_t kButtons = 0x5;

TitleRegistry fake_registry() {
  TitleRegistry registry;
  const ShellTitle title = test::fake_shell_title();
  REQUIRE(registry.add(title.id, title.runtime, title.adapter).ok());
  return registry;
}

std::unique_ptr<Session> start_session(const TitleRegistry& registry = fake_registry()) {
  SessionConfig config;
  config.dump = test::fake_shell_dump();
  config.runtime.seed = test::kRoomSeed;
  auto started = Session::start(registry, config);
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

// The room, connected.
struct Room : test::OnlineRoom {
  explicit Room(const char* profile = "lan") : OnlineRoom(profile) { REQUIRE(ready()); }
};

// Halts in the step of frame kHaltAt.
constexpr std::uint64_t kHaltAt = 100;
class HaltingRuntime final : public test::DelegatingRuntime {
 public:
  void stepFrame(const InputFrame& inputs) override {
    inner_.stepFrame(inputs);
    halted_ = inputs.frame >= kHaltAt;
  }
  RuntimeHealth status() const override {
    RuntimeHealth health = inner_.status();
    if (halted_) {
      health.status = RuntimeStatus::halted;
      health.message = "test halt";
    }
    return health;
  }

 private:
  bool halted_ = false;
};

}  // namespace

TEST_CASE("online game: a host's open menu keeps the game running, with its pads at rest") {
  Room room("o2");
  std::unique_ptr<Session> session = start_session();
  std::size_t after_steps = 0;
  auto game = OnlineGame::create(room.host_parts(), *session, held, [&](Session&) { ++after_steps; });
  REQUIRE(game);
  REQUIRE(game->host() != nullptr);
  ls::PeerDriver peer(*room.peer, room.at_peer, room.seats, 1, kRoomDelay, room.other, at_rest);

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
  // kRoomDelay frames earlier, so the edges are that much later than the menu.
  CHECK(frames[opened - 10].pads[0].buttons == kButtons);
  for (std::uint64_t f = opened + kRoomDelay + 1; f < closed; ++f) {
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
  ls::HostDriver host(*room.host, room.seats, {{1, room.at_host}}, kRoomDelay, room.other, at_rest);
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
    ls::PeerDriver peer(*room.peer, room.at_peer, room.seats, 1, kRoomDelay, room.other, at_rest);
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
    ls::HostDriver host(*room.host, room.seats, {{1, room.at_host}}, kRoomDelay, room.other, at_rest);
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

TEST_CASE("online game: each seat of a PC plays with the pad the lobby agreed") {
  Room room;
  // The peer holds seats 1 and 2, and the lobby gave seat 1 its second pad: that happens when
  // somebody else leaves seat 1 and the peer takes it as well.
  room.seats[2] = {ls::SeatKind::human, 1};
  std::unique_ptr<Session> session = start_session();
  const auto ports = [](std::uint64_t) {
    ls::Pads pads{};
    for (std::size_t i = 0; i < pads.size(); ++i) pads[i].stick_x = static_cast<std::int16_t>(100 + i);
    return pads;
  };
  OnlineParts parts = room.peer_parts();
  parts.local_pads = {0, 1, 0, 0};
  auto game = OnlineGame::create(std::move(parts), *session, ports, {});
  REQUIRE(game);
  auto host = room.host_driver(at_rest);
  for (int i = 0; i < 100; ++i) {
    room.sim.advanceBy(kFrameUs);
    host->tick(room.sim.now());
    (void)game->tick(room.sim.now(), false);
  }
  REQUIRE(room.other.frames.size() > 60);
  CHECK(room.other.frames[60].pads[1].stick_x == 101);
  CHECK(room.other.frames[60].pads[2].stick_x == 100);

  // One pad for two seats, or a pad that does not exist, is no game.
  for (const std::uint8_t pad : {std::uint8_t{0}, std::uint8_t{4}}) {
    Room bad;
    bad.seats[2] = {ls::SeatKind::human, 1};
    OnlineParts p = bad.peer_parts();
    p.local_pads = {0, pad, 0, 0};
    CHECK(OnlineGame::create(std::move(p), *session, ports, {}) == nullptr);
    CHECK(p.endpoint != nullptr);  // still there for abandon()
  }
}

TEST_CASE("online game: what the lobby polled after Go reaches the driver") {
  SUBCASE("host: the peer has left already") {
    Room room;
    std::unique_ptr<Session> session = start_session();
    auto peer = room.peer_driver(at_rest);
    peer->leave();
    OnlineParts parts = room.host_parts();
    for (int i = 0; i < 60; ++i) {
      room.sim.advanceBy(kFrameUs);
      peer->tick(room.sim.now());
      for (auto& e : parts.endpoint->poll(room.sim.now())) parts.leftover.push_back(std::move(e));
    }
    REQUIRE_FALSE(parts.leftover.empty());
    auto game = OnlineGame::create(std::move(parts), *session, held, {});
    REQUIRE(game);
    CHECK(game->host()->state() == ls::SessionState::paused);
    CHECK_FALSE(game->playing());
  }
  SUBCASE("peer: the host has ended the game already") {
    Room room;
    std::unique_ptr<Session> session = start_session();
    auto host = room.host_driver(at_rest);
    REQUIRE(host->endSession());
    OnlineParts parts = room.peer_parts();
    for (int i = 0; i < 60; ++i) {
      room.sim.advanceBy(kFrameUs);
      host->tick(room.sim.now());
      for (auto& e : parts.endpoint->poll(room.sim.now())) parts.leftover.push_back(std::move(e));
    }
    REQUIRE_FALSE(parts.leftover.empty());
    auto game = OnlineGame::create(std::move(parts), *session, held, {});
    REQUIRE(game);
    room.sim.advanceBy(kFrameUs);
    (void)game->tick(room.sim.now(), false);
    CHECK(game->peer()->endReason() == ls::EndReason::host_ended);
  }
}

TEST_CASE("online game: a stranger who connects during the game is sent away") {
  for (const bool with_door : {false, true}) {
    CAPTURE(with_door);
    Room room;
    std::unique_ptr<Session> session = start_session();
    auto peer = room.peer_driver(at_rest);
    OnlineParts parts = room.host_parts();
    if (with_door) parts.door.emplace();
    auto game = OnlineGame::create(std::move(parts), *session, held, {});
    REQUIRE(game);
    net::SimSocket socket(room.sim, room.sim.addEndpoint());
    net::Endpoint stranger(socket);
    (void)stranger.connect(room.host_socket->address(), room.keys.public_key, room.sim.now());
    bool connected = false;
    bool closed = false;
    // The door waits 5 s for a Hello, and then lets go of the connection.
    for (int i = 0; i < 480 && !closed; ++i) {
      room.sim.advanceBy(kFrameUs);
      (void)game->tick(room.sim.now(), false);
      peer->tick(room.sim.now());
      for (const auto& e : stranger.poll(room.sim.now())) {
        connected = connected || std::holds_alternative<net::EvConnected>(e);
        closed = closed || std::holds_alternative<net::EvClosed>(e);
      }
    }
    CHECK(connected);
    CHECK(closed);
    CHECK(game->playing());
    CHECK(game->endpoint().connectionCount() == 1);
  }
}

TEST_CASE("online game: a title that halts ends the game and says why") {
  Room room;
  TitleRegistry registry;
  REQUIRE(registry
              .add(TitleId::mp4, [] { return std::make_unique<HaltingRuntime>(); },
                   [](ITitleRuntime& runtime) -> std::unique_ptr<ITitleAdapter> {
                     return std::make_unique<test::FakeAdapter>(dynamic_cast<const HaltingRuntime&>(runtime).inner());
                   })
              .ok());
  std::unique_ptr<Session> session = start_session(registry);
  std::size_t after_steps = 0;
  auto game = OnlineGame::create(room.host_parts(), *session, held, [&](Session&) { ++after_steps; });
  REQUIRE(game);
  auto peer = room.peer_driver(at_rest);
  for (int i = 0; i < 300 && !peer->hostClose(); ++i) {
    room.sim.advanceBy(kFrameUs);
    (void)game->tick(room.sim.now(), false);
    peer->tick(room.sim.now());
  }
  CHECK(game->ended());
  CHECK(game->host()->endReason() == ls::EndReason::halted);
  CHECK(game->step_error().find("halted at frame 100") != std::string::npos);
  CHECK(after_steps == kHaltAt + 1);  // the frame it halted in still happened (ADR 0011)
  CHECK(peer->endReason() == ls::EndReason::halted);
}

TEST_CASE("online game: close_now reaches a PC that missed the goodbye") {
  Room room;
  std::unique_ptr<Session> session = start_session();
  auto game = OnlineGame::create(room.host_parts(), *session, held, {});
  REQUIRE(game);
  auto peer = room.peer_driver(at_rest);
  const auto run = [&](int frames) {
    for (int i = 0; i < frames; ++i) {
      room.sim.advanceBy(kFrameUs);
      (void)game->tick(room.sim.now(), false);
      peer->tick(room.sim.now());
    }
  };
  run(60);
  const auto down = room.sim.now();
  room.sim.addLinkOutage(room.host_id, room.peer_id, down, down + 1'000'000);
  game->detach();
  run(55);
  REQUIRE(peer->state() != ls::SessionState::ended);
  room.sim.advanceTo(down + 1'000'000);
  // The application is over: nothing ticks the game after this.
  game->close_now(room.sim.now());
  for (int i = 0; i < 60 && peer->state() != ls::SessionState::ended; ++i) {
    room.sim.advanceBy(kFrameUs);
    peer->tick(room.sim.now());
  }
  CHECK(peer->state() == ls::SessionState::ended);
}

TEST_CASE("online game: a start that fails tells the other PC at once") {
  Room room;
  OnlineParts parts = room.host_parts();
  ls::PeerDriver peer(*room.peer, room.at_peer, room.seats, 1, kRoomDelay, room.other, at_rest);
  OnlineGame::abandon(parts, room.sim.now());
  for (int i = 0; i < 30 && peer.state() != ls::SessionState::ended; ++i) {
    room.sim.advanceBy(kFrameUs);
    peer.tick(room.sim.now());
  }
  CHECK(peer.endReason() == ls::EndReason::host_lost);

  // So do connections that were still at the lobby's door.
  for (const bool refused : {false, true}) {
    CAPTURE(refused);
    Room lobby;
    OnlineParts with_door = lobby.host_parts();
    with_door.peers.clear();
    with_door.door.emplace();
    if (refused) {
      with_door.door->handoff.closing.emplace(lobby.at_host, 0);
    } else {
      with_door.door->handoff.awaiting.emplace_back(lobby.at_host, 0);
    }
    OnlineGame::abandon(with_door, lobby.sim.now());
    bool closed = false;
    for (int i = 0; i < 30 && !closed; ++i) {
      lobby.sim.advanceBy(kFrameUs);
      for (const auto& e : lobby.peer->poll(lobby.sim.now())) {
        closed = closed || std::holds_alternative<net::EvClosed>(e);
      }
    }
    CHECK(closed);
  }

  // Parts that are no game are refused.
  std::unique_ptr<Session> session = start_session();
  CHECK(OnlineGame::create(OnlineParts{}, *session, held, {}) == nullptr);
  Room other;
  OnlineParts no_host = other.peer_parts();
  no_host.peers.clear();
  CHECK(OnlineGame::create(std::move(no_host), *session, held, {}) == nullptr);
}

TEST_CASE("online game: waits spread over it leave no gap in the sound (#201)") {
  Room room;
  std::unique_ptr<Session> session = start_session();
  test::SoundQueue sound;
  test::SoundQueue at_normal_speed;  // the same frames without the fix
  at_normal_speed.slows_down = false;
  auto game = OnlineGame::create(room.host_parts(), *session, held, [&](Session&) {
    sound.push(kFrameUs);
    at_normal_speed.push(kFrameUs);
  });
  REQUIRE(game);
  const auto peer = room.peer_driver(at_rest);
  const auto waits = [&] { return game->host()->stats().wait_ticks; };

  // One minute. Every 160 ticks, 0.63 % of them as in qa's worst case, the other PC stands still
  // until this one has waited for one more frame.
  std::uint64_t wanted = 0;
  for (int i = 0; i < 3600; ++i) {
    room.sim.advanceBy(kFrameUs);
    sound.advance_to(room.sim.now());
    at_normal_speed.advance_to(room.sim.now());
    game->tick(room.sim.now(), false);
    if (i >= 300 && i % 160 == 0) wanted = waits() + 1;
    if (waits() >= wanted) peer->tick(room.sim.now());
  }
  REQUIRE(game->playing());
  CHECK(waits() >= 20);
  CHECK(waits() <= 30);
  CHECK(sound.refills == 0);
  CHECK(sound.underruns == 0);
  CHECK(sound.drops == 0);
  CHECK(at_normal_speed.refills >= 1);
}
