// net_sim_fake pacing (#195): PCs whose clocks are not in line. Unlike test_lockstep_sim.cpp, where
// every process ticks at the same instant, each PC here has a frame clock of its own: it can start
// late, miss ticks (a stall, after which the shell drops the backlog) and run fast or slow.
//
// Counted as qa did: ticks that stepped no frame, on every PC, per span of simulated time.

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "fake_runtime.h"
#include "mpt/net/lockstep/session.h"
#include "mpt/net/sim/network_sim.h"

using namespace mpt;
using namespace mpt::net;
using namespace mpt::net::lockstep;
using namespace mpt::net::sim;

namespace {

constexpr std::uint64_t kPeriodUs = 16'667;
constexpr double kSecond = 1e6;

Pads padsAt(std::uint64_t t, std::size_t seat) {
  Pads p{};
  const std::uint64_t x = (t + 1) * 2654435761u + seat * 40503u;
  p[seat].connected = 1;
  p[seat].buttons = (t % 2 == 0 ? kButtonA : 0u) | static_cast<std::uint32_t>((x >> 7) & kButtonB);
  p[seat].stick_x = static_cast<std::int16_t>(static_cast<std::int64_t>(x % 65535) - 32767);
  return p;
}

// A PC's frame clock and what goes wrong with it. Times are seconds since the game started.
struct Clock {
  double start_s = 0;    // its first tick
  double ppm = 0;        // positive: its frames are longer, so it is slow
  std::vector<std::pair<double, double>> stalls{};  // at, for how long
  // The shell runs the ticks of a short stall in a burst afterwards; past 250 ms it drops them.
  static constexpr double kMadeUpS = 0.25;
};

struct Pc final : IStepper {
  explicit Pc(NetworkSim& net) : ep(net.addEndpoint()), socket(net, ep), endpoint(socket) {
    VerifiedDump dump;
    dump.title = TitleId::mp4;
    RuntimeConfig config;
    config.seed = 195;
    REQUIRE(runtime.boot(dump, config).ok());
  }
  bool step(const InputFrame& in) override {
    stepped.push_back(in);
    runtime.stepFrame(in);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash(); }

  // When tick n runs, or nothing if a stall swallowed it.
  std::optional<double> dueUs() const {
    const double due = clock.start_s * kSecond + static_cast<double>(n) * kPeriodUs * (1 + clock.ppm / 1e6);
    for (const auto& [at, length] : clock.stalls) {
      if (due < at * kSecond || due >= (at + length) * kSecond) continue;
      if (length > Clock::kMadeUpS) return std::nullopt;
      return (at + length) * kSecond;
    }
    return due;
  }

  EndpointId ep;
  SimSocket socket;
  Endpoint endpoint;
  test::FakeRuntime runtime;
  std::vector<InputFrame> stepped;
  Clock clock;
  std::uint64_t n = 0;  // the next tick of its clock
  std::function<void(std::uint64_t)> tick;
  struct Tick {
    double at_s;
    std::size_t steps;
  };
  std::vector<Tick> ticks;
};

struct Lan {
  // clocks[0] is the host's, the rest one per peer.
  Lan(std::uint64_t seed, const char* profile, std::uint8_t input_delay, std::vector<Clock> clocks)
      : net(seed), delay(input_delay) {
    REQUIRE(crypto::initialize());
    net.setDefaultProfile(*profileByName(profile));
    for (std::size_t i = 0; i < clocks.size(); ++i) pcs.push_back(std::make_unique<Pc>(net));
    const auto keys = crypto::generateKeyPair();
    pcs[0]->endpoint.listen(keys);
    std::vector<ConnectionId> to_host(pcs.size());
    for (std::size_t i = 1; i < pcs.size(); ++i) {
      to_host[i] = pcs[i]->endpoint.connect(pcs[0]->socket.address(), keys.public_key, net.now());
    }
    std::map<PeerId, ConnectionId> peers;
    for (int t = 0; t < 300; ++t) {  // the lobby's time: long enough for everyone, and the same for all
      net.advanceBy(kPeriodUs);
      for (const auto& e : pcs[0]->endpoint.poll(net.now())) {
        const auto* c = std::get_if<EvConnected>(&e);
        for (std::size_t i = 1; c && i < pcs.size(); ++i) {
          if (c->remote == pcs[i]->socket.address()) peers[static_cast<PeerId>(i)] = c->id;
        }
      }
      for (std::size_t i = 1; i < pcs.size(); ++i) pcs[i]->endpoint.poll(net.now());
    }
    REQUIRE(peers.size() == pcs.size() - 1);
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      seats[s] = s < pcs.size() ? Seat{SeatKind::human, static_cast<PeerId>(s)} : Seat{SeatKind::cpu, kHostPeer};
    }
    host = std::make_unique<HostDriver>(pcs[0]->endpoint, seats, peers, delay, *pcs[0],
                                        [](std::uint64_t t) { return padsAt(t, 0); });
    pcs[0]->tick = [this](std::uint64_t now) { host->tick(now); };
    for (std::size_t i = 1; i < pcs.size(); ++i) {
      drivers.push_back(std::make_unique<PeerDriver>(pcs[i]->endpoint, to_host[i], seats, static_cast<PeerId>(i), delay,
                                                     *pcs[i], [i](std::uint64_t t) { return padsAt(t, i); }));
      pcs[i]->tick = [d = drivers.back().get()](std::uint64_t now) { d->tick(now); };
    }
    for (std::size_t i = 0; i < pcs.size(); ++i) {
      pcs[i]->clock = std::move(clocks[i]);
      pcs[i]->clock.start_s += 0.0037 * static_cast<double>(i);  // no two PCs tick at the same instant
    }
    start_us = net.now();
  }

  // Runs every PC's clock up to `seconds` after the start.
  void runTo(double seconds) {
    for (;;) {
      Pc* next = nullptr;
      double at = seconds * kSecond;
      for (const auto& pc : pcs) {
        while (!pc->dueUs()) ++pc->n;
        if (*pc->dueUs() < at) {
          next = pc.get();
          at = *pc->dueUs();
        }
      }
      if (next == nullptr) return;
      ++next->n;
      net.advanceTo(start_us + static_cast<std::uint64_t>(at));
      const std::size_t before = next->stepped.size();
      next->tick(net.now());
      next->ticks.push_back({at / kSecond, next->stepped.size() - before});
    }
  }

  // The share of PC i's ticks in [from, to) that stepped nothing.
  double waits(std::size_t i, double from, double to) const {
    std::size_t all = 0;
    std::size_t empty = 0;
    for (const Pc::Tick& t : pcs[i]->ticks) {
      if (t.at_s < from || t.at_s >= to) continue;
      ++all;
      empty += t.steps == 0 ? 1 : 0;
    }
    return all == 0 ? 1.0 : static_cast<double>(empty) / static_cast<double>(all);
  }
  double worstWaits(double from, double to) const {
    double worst = 0;
    for (std::size_t i = 0; i < pcs.size(); ++i) worst = std::max(worst, waits(i, from, to));
    return worst;
  }

  // Frames PC i stepped in [from, to), as a share of what real time asks for.
  // Every tick owes one frame, so while few ticks are empty this is high too: it states the goal, and
  // checkTicks() is what notices a wait charged twice.
  double speed(std::size_t i, double from, double to) const {
    std::size_t frames = 0;
    for (const Pc::Tick& t : pcs[i]->ticks) frames += t.at_s >= from && t.at_s < to ? t.steps : 0;
    return static_cast<double>(frames) * kPeriodUs / ((to - from) * kSecond);
  }

  // What each driver may do with a tick. A tick steps nothing only because the next frame was missing:
  // charging a wait twice would add empty ticks that are no waits. Two frames in one tick happen only
  // on a peer, at most once per kHeadroomTicks; the host never owes more than one frame.
  void checkTicks() const {
    for (std::size_t i = 0; i < pcs.size(); ++i) {
      CAPTURE(i);
      const DriverStats& stats = i == 0 ? host->stats() : drivers[i - 1]->stats();
      const auto& all = pcs[i]->ticks;
      // A peer counts from the tick that has frame 0, which it steps at once.
      const auto first = i == 0 ? all.begin() : std::find_if(all.begin(), all.end(), [](const auto& t) { return t.steps != 0; });
      const auto empty = std::count_if(first, all.end(), [](const auto& t) { return t.steps == 0; });
      CHECK(static_cast<std::uint64_t>(empty) == stats.wait_ticks);
      CHECK(stats.catchup_ticks <= (i == 0 ? 0 : stats.ticks / PeerDriver::kHeadroomTicks));
    }
  }

  // Timing decided only when a frame ran, never what went into it: every frame has the pads that the
  // agreed delay gives it, and every PC stepped the same frames to the same hashes.
  void checkSameGame() const {
    REQUIRE(host->state() == SessionState::running);
    CHECK_FALSE(host->desync());
    const auto& truth = pcs[0]->stepped;
    REQUIRE(host->core().schedule().current() == delay);
    std::size_t wrong = 0;
    for (std::uint64_t f = 0; f < truth.size(); ++f) {
      wrong += truth[f].frame == f ? 0 : 1;
      for (std::size_t s = 0; s < pcs.size(); ++s) {
        const PadState want = f < delay ? humanIdlePad() : padsAt(f - delay, s)[s];
        wrong += truth[f].pads[s] == want ? 0 : 1;
      }
    }
    CHECK(wrong == 0);
    for (std::size_t i = 1; i < pcs.size(); ++i) {
      CAPTURE(i);
      const PeerDriver& d = *drivers[i - 1];
      REQUIRE(d.state() == SessionState::running);
      const auto& mine = pcs[i]->stepped;
      const std::size_t both = std::min(mine.size(), truth.size());
      CHECK(both + 30 >= truth.size());  // and it keeps up with the host
      CHECK(std::equal(mine.begin(), mine.begin() + static_cast<std::ptrdiff_t>(both), truth.begin()));
      CHECK(std::equal(d.trail().begin(), d.trail().begin() + static_cast<std::ptrdiff_t>(both), host->trail().begin()));
    }
  }

  NetworkSim net;
  std::uint8_t delay;
  std::uint64_t start_us = 0;
  SeatTable seats{};
  std::vector<std::unique_ptr<Pc>> pcs;
  std::unique_ptr<HostDriver> host;
  std::vector<std::unique_ptr<PeerDriver>> drivers;
};

struct Net {
  const char* profile;
  std::uint8_t delay;
};
// The exit tests' profiles. o2 at 11 is qa's measurement and has the least to spare.
constexpr Net kNets[] = {{"lan", 2}, {"o2", 11}, {"o6", 15}};

struct Scenario {
  const char* name;
  std::vector<Clock> clocks;
  double settled_s;  // from here on play must be even again
  double end_s;
};

std::vector<Scenario> scenarios() {
  const double miss60 = 60 * kPeriodUs / kSecond;
  std::vector<std::pair<double, double>> often;
  for (int i = 0; i < 8; ++i) often.emplace_back(5 + 2.5 * i, 0.3 + 0.1 * (i % 3));
  std::vector<std::pair<double, double>> hitches;
  for (int i = 0; i < 12; ++i) hitches.emplace_back(5 + 1.5 * i, 0.12 + 0.03 * (i % 4));
  return {
      {"in line", {{}, {}}, 5, 25},
      {"host stall", {{0, 0, {{10, miss60}}}, {}}, 16, 36},
      {"peer stall", {{}, {0, 0, {{10, miss60}}}}, 16, 36},
      {"late peer", {{}, {miss60}}, 6, 26},
      {"late host", {{miss60}, {}}, 6, 26},
      // A slow boot after Go: MP4 takes about 3 s on an idle PC and 8 s or more on a busy one.
      {"slow boots", {{}, {3.0}, {8.0}}, 13, 33},
      {"slow host boot", {{8.0}, {}}, 13, 33},
      {"two late peers", {{}, {0.5}, {2.0}}, 7, 27},
      {"one of three stalls", {{}, {}, {0, 0, {{10, miss60}}}, {}}, 16, 36},
      {"repeated stalls", {{}, {0, 0, often}}, 28, 48},
      {"host hitches", {{0, 0, hitches}, {}}, 28, 48},
      {"peer hitches", {{}, {0, 0, hitches}}, 28, 48},
      // 100 s at 2000 ppm drift as far as 1000 s at 200 ppm, a bad pair of real clocks.
      {"slow peer", {{}, {0, 2000}}, 80, 100},
      {"slow host", {{0, 2000}, {}}, 80, 100},
  };
}

}  // namespace

TEST_CASE("net_sim_fake pacing (#195): play is even again a few seconds after the PCs fell out of line") {
  for (const Scenario& s : scenarios()) {
    for (const Net& n : kNets) {
      const std::string where = std::string(s.name) + ", " + n.profile;
      CAPTURE(where);
      Lan room(195, n.profile, n.delay, s.clocks);
      room.runTo(s.end_s);
      std::printf("pacing %-20s %-4s", s.name, n.profile);
      for (std::size_t i = 0; i < room.pcs.size(); ++i) std::printf("  %6.2f %%", 100 * room.waits(i, s.settled_s, s.end_s));
      std::printf("\n");
      CHECK(room.worstWaits(s.settled_s, s.end_s) < 0.01);
      for (std::size_t i = 0; i < room.pcs.size(); ++i) CHECK(room.speed(i, s.settled_s, s.end_s) >= 0.99);
      room.checkTicks();
      room.checkSameGame();
    }
  }
}

// Not part of the suite: the table for a change of the pacing (--no-skip), one case per profile so
// they can run side by side. Per scenario, over the seeds: the median and the worst of each room's
// worst PC, in % of ticks that stepped nothing; then the seeds that missed 1 %.
namespace {
void printTable(const Net& n) {
  constexpr std::uint64_t kSeeds = 12;
  std::vector<Scenario> all = scenarios();
  all.push_back({"slow peer, 200 ppm", {{}, {0, 200}}, 5, 1200});
  all.push_back({"slow host, 200 ppm", {{0, 200}, {}}, 5, 1200});
  for (const Scenario& s : all) {
    const std::uint64_t seeds = s.end_s > 1000 ? 1 : kSeeds;
    std::vector<double> worst;
    for (std::uint64_t seed = 1; seed <= seeds; ++seed) {
      Lan room(seed, n.profile, n.delay, s.clocks);
      room.runTo(s.end_s);
      room.checkSameGame();
      worst.push_back(100 * room.worstWaits(s.settled_s, s.end_s));
    }
    std::sort(worst.begin(), worst.end());
    const auto missed = std::count_if(worst.begin(), worst.end(), [](double w) { return w >= 1; });
    std::printf("| %s | %s | %.2f | %.2f | %d of %d |\n", s.name, n.profile, worst[worst.size() / 2], worst.back(),
                static_cast<int>(missed), static_cast<int>(seeds));
    std::fflush(stdout);
  }
}
}  // namespace

// How a boot past the link's 10 s timeout ends, for the report: pacing cannot help there.
TEST_CASE("pacing table 13 s boot" * doctest::skip()) {
  Lan room(1, "o2", 11, {{}, {13.0}});
  room.runTo(40);
  std::printf("host state %d cause %d, peer state %d end %d, host stepped %zu\n", static_cast<int>(room.host->state()),
              static_cast<int>(room.host->pauseCause()), static_cast<int>(room.drivers[0]->state()),
              static_cast<int>(room.drivers[0]->endReason()), room.pcs[0]->stepped.size());
}

// A delay too small for its link: every PC waits, and the game is slow. How fast it still runs.
TEST_CASE("pacing table speed" * doctest::skip()) {
  constexpr Net kShort[] = {{"o2", 4}, {"o2", 7}, {"o2", 9}, {"o6", 11}, {"bad", 6}, {"bad", 15}};
  for (const Net& n : kShort) {
    for (std::size_t pcs : {std::size_t{2}, std::size_t{4}}) {
      Lan room(7, n.profile, n.delay, std::vector<Clock>(pcs));
      room.runTo(60);
      room.checkSameGame();
      const double speed = static_cast<double>(room.pcs[0]->stepped.size()) / static_cast<double>(room.pcs[0]->ticks.size());
      std::printf("| %s, delay %u, %zu PCs | speed %.1f %% | host waits %.1f %% | worst peer waits %.1f %% |\n", n.profile, n.delay, pcs,
                  100 * speed, 100 * room.waits(0, 5, 60), 100 * room.worstWaits(5, 60));
      std::fflush(stdout);
    }
  }
}

TEST_CASE("pacing table lan" * doctest::skip()) { printTable(kNets[0]); }
TEST_CASE("pacing table o2" * doctest::skip()) { printTable(kNets[1]); }
TEST_CASE("pacing table o6" * doctest::skip()) { printTable(kNets[2]); }

// What an input delay costs on each profile: ticks that stepped nothing, in % of the worst PC.
TEST_CASE("pacing table delay" * doctest::skip()) {
  constexpr struct {
    const char* profile;
    std::uint8_t from, to;
  } kRows[] = {{"lan", 2, 3}, {"o2", 7, 12}, {"o6", 10, 15}, {"bad", 13, 15}};
  constexpr std::uint64_t kSeeds = 12;
  for (const auto& row : kRows) {
    for (std::uint8_t delay = row.from; delay <= row.to; ++delay) {
      for (const std::size_t pcs : {std::size_t{2}, std::size_t{4}}) {
        std::vector<double> worst;
        double slowest = 1;
        for (std::uint64_t seed = 1; seed <= kSeeds; ++seed) {
          Lan room(seed, row.profile, delay, std::vector<Clock>(pcs));
          room.runTo(65);
          room.checkSameGame();
          worst.push_back(100 * room.worstWaits(5, 65));
          slowest = std::min(slowest, room.speed(0, 5, 65));
        }
        std::sort(worst.begin(), worst.end());
        const auto missed = std::count_if(worst.begin(), worst.end(), [](double w) { return w >= 1; });
        std::printf("| %s | %u | %zu PCs | median %.2f | worst %.2f | %d of %d at 1 %% or more | speed %.1f %% |\n", row.profile, delay,
                    pcs, worst[worst.size() / 2], worst.back(), static_cast<int>(missed), static_cast<int>(kSeeds), 100 * slowest);
        std::fflush(stdout);
      }
    }
  }
}
