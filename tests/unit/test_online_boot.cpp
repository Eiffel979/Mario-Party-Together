// Booting a game while its room stays connected (core/shell/online_boot.h, ADR 0015 amendment for
// #183). "Ours" is the shell's side: its boot runs through run_online_boot(), whose real helper thread
// ticks both PCs, and it plays as an OnlineGame. "The other" is a bare driver (online_room.h).
//
// The clock is simulated: each of the helper's ticks is one frame and they follow each other at once, so
// a boot of 15 s takes the tests a moment. A boot "takes" n s by not returning before then, and the
// simulated time stands still from then on until it has returned.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <variant>

#include "../shell/fake_title.h"
#include "../support/delegating_runtime.h"
#include "../support/lobby_pc.h"
#include "../support/online_room.h"
#include "mpt/core/title_registry.h"
#include "online_boot.h"
#include "online_game.h"

using namespace mpt;
using namespace mpt::shell;
namespace lb = mpt::net::lobby;
namespace ls = mpt::net::lockstep;

namespace {

constexpr std::uint64_t kFrameUs = 16'667;
constexpr std::uint64_t kSecondUs = 1'000'000;
constexpr std::uint64_t kLinkTimeoutUs = 10 * kSecondUs;

using BootHook = std::function<Result()>;

class HookedRuntime final : public test::DelegatingRuntime {
 public:
  explicit HookedRuntime(BootHook hook) : hook_(std::move(hook)) {}
  Result boot(const VerifiedDump& dump, const RuntimeConfig& config) override {
    if (Result r = hook_(); !r) return r;
    return inner_.boot(dump, config);
  }

 private:
  BootHook hook_;
};

// Works until it is told to throw, like a PC that runs out of memory.
class BreakableSocket final : public net::IDatagramSocket {
 public:
  explicit BreakableSocket(std::shared_ptr<net::IDatagramSocket> inner) : inner_(std::move(inner)) {}
  bool send(const net::NetAddress& to, std::span<const std::byte> payload) override {
    check();
    return inner_->send(to, payload);
  }
  std::optional<net::ReceivedDatagram> receive() override {
    check();
    return inner_->receive();
  }
  std::atomic<bool> broken = false;
  std::atomic<int> throws = 0;

 private:
  void check() {
    if (!broken) return;
    ++throws;
    throw std::runtime_error("test: broken socket");
  }
  std::shared_ptr<net::IDatagramSocket> inner_;
};

TitleRegistry registry_with(BootHook hook) {
  TitleRegistry registry;
  const auto adapter = [](ITitleRuntime& runtime) -> std::unique_ptr<ITitleAdapter> {
    return std::make_unique<test::FakeAdapter>(dynamic_cast<HookedRuntime&>(runtime).inner());
  };
  REQUIRE(registry.add(TitleId::mp4, [hook] { return std::make_unique<HookedRuntime>(hook); }, adapter).ok());
  return registry;
}

ls::Pads at_rest(std::uint64_t) { return {}; }

struct World {
  struct Booted {
    OnlineBootResult result;
    std::unique_ptr<Session> session;
  };

  // `we_host`: our PC is the host, or the joining one.
  explicit World(bool we_host_) : sim(7), we_host(we_host_) {
    REQUIRE(net::crypto::initialize());
    sim.setDefaultProfile(*net::sim::profileByName("lan"));
    const auto host_socket = std::make_shared<net::SimSocket>(sim, sim.addEndpoint());
    const auto peer_socket = std::make_shared<net::SimSocket>(sim, sim.addEndpoint());
    our_socket = std::make_shared<BreakableSocket>(we_host ? host_socket : peer_socket);
    ours = std::make_unique<test::LobbyPc>(our_socket);
    other = std::make_unique<test::LobbyPc>(we_host ? peer_socket : host_socket);
    const auto keys = net::crypto::generateKeyPair();
    host().open_room(keys, test::kRoomSeed);
    joiner().join(host_socket->address(), keys.public_key, sim.now());
    run_until([&] { return joiner().phase() == lb::LobbyPhase::lobby; });
  }

  test::LobbyPc& host() { return we_host ? *ours : *other; }
  test::LobbyPc& joiner() { return we_host ? *other : *ours; }

  // One frame of both PCs. The other one boots as soon as it is asked to.
  void step() {
    sim.advanceBy(kFrameUs);
    const std::uint64_t now = sim.now();
    if (game) {
      (void)game->tick(now, false);
    } else if (!we_are_silent && ours->in_room()) {
      ours->tick(now);
    }
    if (other_is_gone) return;
    if (other_host) return other_host->tick(now);
    if (other_peer) return other_peer->tick(now);
    other->tick(now);
    if (const auto p = other->pending()) {
      RuntimeConfig config;
      config.seed = p->seed;
      REQUIRE(stepper.runtime.boot(test::fake_shell_dump(), config).ok());
      REQUIRE((other->host ? other->host->booted(p->start_id) : other->peer->booted(p->start_id)));
    }
    if (other->phase() != lb::LobbyPhase::started) return;
    parts = other->hand_over();
    if (we_host) {
      other_peer = std::make_unique<ls::PeerDriver>(*parts.endpoint, parts.peers.at(ls::kHostPeer), parts.seats,
                                                    parts.self, parts.input_delay, stepper, at_rest);
      for (const auto& e : parts.leftover) other_peer->deliver(e);
    } else {
      other_host = std::make_unique<ls::HostDriver>(*parts.endpoint, parts.seats, parts.peers, parts.input_delay,
                                                    stepper, at_rest);
      for (const auto& e : parts.leftover) other_host->deliver(e);
    }
  }
  void run(std::uint64_t us) {
    for (const std::uint64_t end = sim.now() + us; sim.now() < end;) step();
  }
  template <typename F>
  void run_until(F done) {
    for (const std::uint64_t end = sim.now() + 5 * kSecondUs; !done() && sim.now() < end;) step();
    REQUIRE(done());
  }

  // The host starts, and our PC has something to boot.
  void start() {
    REQUIRE(joiner().peer->setReady(true));
    run_until([&] { return !host().host->peers().empty() && host().host->isReady(host().host->peers()[0]); });
    REQUIRE(host().host->start());
    run_until([&] { return ours->pending().has_value(); });
  }

  // Our boot, which returns once the helper has brought the room `us` further. `during` runs on the
  // helper thread, after each frame. `last` is what the boot does in the end.
  Booted boot(std::uint64_t us, std::function<void(std::uint64_t elapsed)> during = {}, BootHook last = {}) {
    const lb::PendingStart p = *ours->pending();
    const std::uint64_t begin = sim.now();
    const auto main_thread = std::this_thread::get_id();
    std::atomic<std::uint64_t> clock = begin;
    std::atomic<bool> on_main = false;
    std::atomic<bool> broken = false;  // the helper's tick threw
    std::atomic<int> calls = 0;
    const TitleRegistry registry = registry_with([&]() -> Result {
      const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(60);
      while (clock < begin + us && !broken) {
        if (std::chrono::steady_clock::now() > give_up) return Result::failure("the helper does not tick");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return last ? last() : Result::success();
    });
    OnlineBootRun ran = run_online_boot(
        registry, test::LobbyPc::config_for(p),
        [&](std::uint64_t) {
          ++calls;
          if (std::this_thread::get_id() == main_thread) on_main = true;
          if (sim.now() >= begin + us) return;
          try {
            step();
            if (during) during(sim.now() - begin);
          } catch (...) {
            broken = true;
            throw;
          }
          clock = sim.now();
        },
        [&] { return sim.now(); }, std::chrono::milliseconds(0));
    CHECK_FALSE(on_main);
    // The helper is gone, however the boot ended.
    const int after = calls;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(calls == after);

    Booted out;
    out.result.start_id = p.start_id;
    out.result.room_error = ran.room_error;
    if (auto* started = std::get_if<std::unique_ptr<Session>>(&ran.session)) {
      out.session = std::move(*started);
      out.result.booted = true;
    } else {
      out.result.error = std::get<Result>(ran.session).error();
    }
    return out;
  }
  BootAnswer answer(const Booted& b) { return ours->answer(b.result, sim.now()); }

  // From our answer `booted` to a running game, with its first frames on time.
  void play(Booted booted) {
    run_until([&] { return ours->phase() == lb::LobbyPhase::started; });
    session = std::move(booted.session);
    CHECK(session->frame() == 0);
    game = OnlineGame::create(ours->hand_over(), *session, at_rest, {});
    REQUIRE(game);
    run(kSecondUs / 2);
    CHECK(session->frame() >= 20);
    CHECK(stepper.frames.size() >= 20);
    run(kSecondUs);
    CHECK(session->frame() >= 80);
    CHECK(game->playing());
    CHECK((game->host() ? game->host()->state() : game->peer()->state()) == ls::SessionState::running);
  }
  // A whole start that works.
  void start_well() {
    start();
    Booted b = boot(kSecondUs);
    REQUIRE(b.result.booted);
    REQUIRE(answer(b) == BootAnswer::booted);
    play(std::move(b));
  }

  net::sim::NetworkSim sim;
  bool we_host;
  bool we_are_silent = false;  // our room is not ticked
  bool other_is_gone = false;  // the other PC is off
  std::shared_ptr<BreakableSocket> our_socket;
  std::unique_ptr<test::LobbyPc> ours;
  std::unique_ptr<test::LobbyPc> other;
  test::RecordingStepper stepper;  // the other's game
  OnlineParts parts;               // and its half of the room, after Go
  std::unique_ptr<ls::HostDriver> other_host;
  std::unique_ptr<ls::PeerDriver> other_peer;
  std::unique_ptr<Session> session;
  std::unique_ptr<OnlineGame> game;
};

}  // namespace

TEST_CASE("online boot: the links outlive a boot of 3 s and of 15 s, and the game starts on time") {
  for (const bool we_host : {false, true}) {
    for (const std::uint64_t seconds : {3, 15}) {
      CAPTURE(we_host);
      CAPTURE(seconds);
      World w(we_host);
      w.start();
      World::Booted b = w.boot(seconds * kSecondUs);
      REQUIRE(b.result.booted);
      CHECK(b.result.room_error.empty());
      CHECK(w.ours->phase() == lb::LobbyPhase::starting);  // Go never comes during the boot
      CHECK(w.other->phase() == lb::LobbyPhase::starting);
      REQUIRE(w.answer(b) == BootAnswer::booted);
      w.play(std::move(b));
    }
  }
}

TEST_CASE("online boot: without the helper a boot of 15 s loses the room") {
  for (const bool we_host : {false, true}) {
    CAPTURE(we_host);
    World w(we_host);
    w.start();
    w.we_are_silent = true;
    const World::Booted b = w.boot(15 * kSecondUs);
    w.we_are_silent = false;
    w.run(kLinkTimeoutUs + kSecondUs);  // what is still in the socket counts as heard now
    CHECK(w.answer(b) == (we_host ? BootAnswer::over : BootAnswer::room_closed));
  }
}

TEST_CASE("online boot: the host cancels during a peer's boot, and the next start works") {
  World w(false);
  w.start();
  bool cancelled = false;
  World::Booted b = w.boot(3 * kSecondUs, [&](std::uint64_t t) {
    if (t >= kSecondUs && !std::exchange(cancelled, true)) CHECK(w.other->host->cancelStart());
  });
  REQUIRE(b.result.booted);
  CHECK(w.answer(b) == BootAnswer::over);
  CHECK_FALSE(w.ours->pending());
  CHECK(w.ours->phase() == lb::LobbyPhase::lobby);
  b.session.reset();
  w.start_well();
}

TEST_CASE("online boot: a newer attempt that came during a boot is booted for next") {
  for (const bool boots : {true, false}) {
    CAPTURE(boots);
    World w(false);
    w.start();
    int phase = 0;
    World::Booted b = w.boot(
        3 * kSecondUs,
        [&](std::uint64_t) {
          lb::HostLobby& host = *w.other->host;
          if (phase == 0) {
            CHECK(host.cancelStart());
            phase = 1;
          } else if (phase == 1 && w.ours->phase() == lb::LobbyPhase::lobby) {
            CHECK(w.ours->peer->setReady(true));  // stands in for the SetReady that crossed the cancel
            phase = 2;
          } else if (phase == 2 && host.isReady(host.peers().at(0))) {
            CHECK(host.start());
            phase = 3;
          }
        },
        [&] { return boots ? Result::success() : Result::failure("test: no boot"); });
    REQUIRE(phase == 3);
    CHECK(b.result.booted == boots);
    // Neither a Ready nor a StartFailed for the new attempt.
    CHECK(w.answer(b) == BootAnswer::over);
    REQUIRE(w.ours->pending());
    CHECK(w.ours->pending()->start_id == b.result.start_id + 1);
    b.session.reset();
    World::Booted again = w.boot(kSecondUs);
    REQUIRE(w.answer(again) == BootAnswer::booted);
    w.play(std::move(again));
  }
}

TEST_CASE("online boot: the other PC is lost during a boot") {
  for (const bool we_host : {false, true}) {
    CAPTURE(we_host);
    {
      World w(we_host);
      w.start();
      const World::Booted b = w.boot(kLinkTimeoutUs + 3 * kSecondUs, [&](std::uint64_t) { w.other_is_gone = true; });
      REQUIRE(b.result.booted);
      CHECK(w.answer(b) == (we_host ? BootAnswer::over : BootAnswer::room_closed));
      CHECK(w.ours->phase() == (we_host ? lb::LobbyPhase::lobby : lb::LobbyPhase::closed));
    }
    World(we_host).start_well();  // another room
  }
}

TEST_CASE("online boot: a boot that fails cancels the attempt, and the next start works") {
  for (const bool we_host : {false, true}) {
    for (const bool throws : {false, true}) {
      CAPTURE(we_host);
      CAPTURE(throws);
      World w(we_host);
      w.start();
      const World::Booted b = w.boot(kSecondUs, {}, [&]() -> Result {
        if (throws) throw std::runtime_error("test: broken");
        return Result::failure("test: broken");
      });
      CHECK_FALSE(b.result.booted);
      CHECK(b.result.error.find("test: broken") != std::string::npos);
      CHECK(w.answer(b) == BootAnswer::failed);
      w.run(kSecondUs / 2);
      CHECK(w.ours->phase() == lb::LobbyPhase::lobby);
      CHECK(w.other->phase() == lb::LobbyPhase::lobby);
      if (!we_host) {
        REQUIRE(w.other->host->startProblem());
        CHECK(w.other->host->startProblem()->kind == lb::HostLobby::StartProblem::Kind::boot_failed);
      }
      w.start_well();
    }
  }
}

TEST_CASE("online boot: a player who gives up ends the attempt, everyone stays, and the next start works") {
  for (const bool we_host : {false, true}) {
    CAPTURE(we_host);
    World w(we_host);
    w.start();
    World::Booted b = w.boot(kSecondUs);
    REQUIRE(b.result.booted);
    // As the shell says it (app.cpp; the shell_online and shell_lan tests cover that side).
    b.session.reset();
    b.result.booted = false;
    b.result.given_up = true;
    CHECK(w.answer(b) == BootAnswer::given_up);
    w.run(kSecondUs / 2);
    CHECK(w.ours->phase() == lb::LobbyPhase::lobby);
    CHECK(w.other->phase() == lb::LobbyPhase::lobby);
    lb::HostLobby& host = *w.host().host;
    REQUIRE(host.peers().size() == 1);
    CHECK_FALSE(host.isReady(host.peers()[0]));
    const auto problem = host.startProblem();
    REQUIRE(problem.has_value() == !we_host);
    if (problem) CHECK(problem->kind == lb::HostLobby::StartProblem::Kind::boot_failed);
    w.start_well();
  }
}

TEST_CASE("online boot: giving up says nothing about an attempt that is over already") {
  World w(false);
  w.start();
  World::Booted b = w.boot(kSecondUs, [&](std::uint64_t) { (void)w.other->host->cancelStart(); });
  b.session.reset();
  b.result.booted = false;
  b.result.given_up = true;
  CHECK(w.answer(b) == BootAnswer::over);
  b.result.quit = true;
  CHECK(w.answer(b) == BootAnswer::left);
}

TEST_CASE("online boot: a room that throws on the helper and again at the goodbye is left all the same") {
  for (const bool we_host : {false, true}) {
    CAPTURE(we_host);
    World w(we_host);
    w.start();
    const World::Booted b = w.boot(kSecondUs, [&](std::uint64_t) { w.our_socket->broken = true; });
    CHECK(b.result.room_error == "test: broken socket");
    CHECK(w.our_socket->throws == 1);
    BootAnswer answer{};
    CHECK_NOTHROW(answer = w.answer(b));
    CHECK(w.our_socket->throws == 2);  // it was tried
    CHECK(answer == BootAnswer::left);
    CHECK(w.ours->phase() == lb::LobbyPhase::closed);
  }
}

TEST_CASE("online boot: closing the application during a boot leaves the room, without a Ready") {
  for (const bool we_host : {false, true}) {
    CAPTURE(we_host);
    {
      World w(we_host);
      w.start();
      World::Booted b = w.boot(3 * kSecondUs);
      REQUIRE(b.result.booted);
      b.result.quit = true;
      CHECK(w.answer(b) == BootAnswer::left);
      CHECK(w.ours->phase() == lb::LobbyPhase::closed);
      // answer_boot said goodbye by itself: the application does not tick the room again.
      w.we_are_silent = true;
      w.run(kSecondUs / 2);
      if (we_host) {
        CHECK(w.other->phase() == lb::LobbyPhase::closed);
      } else {
        CHECK(w.other->phase() == lb::LobbyPhase::lobby);
        CHECK(w.other->host->peers().empty());
        CHECK_FALSE(w.other->host->startProblem());
      }
    }
    World(we_host).start_well();
  }
}

TEST_CASE("online boot: an exception on the helper closes the room after the boot") {
  for (const bool we_host : {false, true}) {
    CAPTURE(we_host);
    World w(we_host);
    w.start();
    int throws = 0;
    const World::Booted b = w.boot(kSecondUs, [&](std::uint64_t) {
      ++throws;
      throw std::runtime_error("test: no memory");
    });
    CHECK(throws == 1);  // never called again
    CHECK(b.result.booted);
    CHECK(b.result.room_error == "test: no memory");
    CHECK(w.answer(b) == BootAnswer::left);
    CHECK(w.ours->phase() == lb::LobbyPhase::closed);
  }
}

TEST_CASE("online boot: the room helper ticks until it is stopped, and no longer") {
  std::atomic<int> ticks = 0;
  std::atomic<bool> inside = false;
  const auto tick = [&](std::uint64_t now) {
    CHECK(now == 42);
    inside = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));  // stop() has to wait for it
    ++ticks;
    inside = false;
  };
  const auto clock = [] { return std::uint64_t{42}; };
  const auto wait_inside = [&] {
    while (!inside) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  };
  {
    RoomHelper helper(tick, clock);
    while (ticks < 2) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    wait_inside();
    CHECK(helper.stop().empty());
    CHECK_FALSE(inside);
    const int stopped_at = ticks;
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(ticks == stopped_at);
    CHECK(helper.stop().empty());  // a second time does nothing
  }
  {
    RoomHelper helper(tick, clock);
    wait_inside();
  }
  CHECK_FALSE(inside);  // the destructor joins too
}
