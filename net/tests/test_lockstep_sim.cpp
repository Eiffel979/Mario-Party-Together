// net_sim_fake_*: lockstep over the network simulator with FakeRuntime (ADR 0015 §3.3-3.5, P2-33).
// A host and three peers, one human seat each, run the real transport (Noise handshake,
// encrypted channel, reliable layer) over simulated links. Each process ticks once per frame
// period of virtual time.

#include <doctest/doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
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

constexpr std::uint64_t kFrameUs = 16'667;  // 60 frames per second
constexpr std::uint64_t kSeed = 0x5EED2026;

// Each seat's pads change every frame: A toggles, the stick sweeps. Start and Select on port 0
// are left alone so FakeRuntime's save and rate hooks keep still.
Pads changingPads(std::uint64_t t, std::size_t seat) {
  Pads p{};
  PadState& s = p[seat];
  s.connected = 1;
  const std::uint64_t x = (t + 1) * 2654435761u + seat * 40503u;
  s.buttons = ((t + seat) % 2 == 0 ? kButtonA : 0u) | static_cast<std::uint32_t>((x >> 7) & kButtonB);
  s.stick_x = static_cast<std::int16_t>(static_cast<std::int64_t>(x % 65535) - 32767);
  s.stick_y = static_cast<std::int16_t>(static_cast<std::int64_t>((x >> 16) % 65535) - 32767);
  s.trigger_l = static_cast<std::uint8_t>(x >> 3);
  return p;
}

// Steps the runtime with a different seat-2 pad than the host's InputFrame from frame `from` on,
// as a peer whose game logic diverged would.
struct DivergingStepper final : IStepper {
  DivergingStepper(test::FakeRuntime& r, std::uint64_t from) : runtime(r), from_frame(from) {}
  bool step(const InputFrame& in) override {
    InputFrame changed = in;
    if (in.frame >= from_frame) changed.pads[2].buttons ^= kButtonA;
    runtime.stepFrame(changed);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash(); }
  test::FakeRuntime& runtime;
  std::uint64_t from_frame;
};

struct Process {
  Process(NetworkSim& net) : ep(net.addEndpoint()), socket(net, ep), endpoint(socket) {
    VerifiedDump dump;
    dump.title = TitleId::mp4;
    RuntimeConfig config;
    config.seed = kSeed;
    REQUIRE(runtime.boot(dump, config).ok());
  }
  EndpointId ep;
  SimSocket socket;
  Endpoint endpoint;
  test::FakeRuntime runtime;
  RuntimeStepper plain{runtime};
  std::unique_ptr<IStepper> custom;
  IStepper& stepper() { return custom ? *custom : static_cast<IStepper&>(plain); }
};

struct PartyOptions {
  std::size_t peer_count = 3;
  std::optional<std::pair<std::size_t, std::uint64_t>> diverge;  // peer index, first diverging frame
};

struct Party {
  NetworkSim net;
  std::unique_ptr<Process> host;
  std::vector<std::unique_ptr<Process>> peers;
  std::unique_ptr<HostDriver> host_driver;
  std::vector<std::unique_ptr<PeerDriver>> peer_drivers;
  SeatTable seats;

  Party(std::uint64_t seed, const char* profile, std::uint8_t delay, PartyOptions options = {}) : net(seed) {
    const std::size_t peer_count = options.peer_count;
    REQUIRE(crypto::initialize());
    net.setDefaultProfile(*profileByName(profile));
    host = std::make_unique<Process>(net);
    for (std::size_t i = 0; i < peer_count; ++i) peers.push_back(std::make_unique<Process>(net));
    if (options.diverge) {
      Process& p = *peers.at(options.diverge->first);
      p.custom = std::make_unique<DivergingStepper>(p.runtime, options.diverge->second);
    }
    seats[0] = Seat{SeatKind::human, kHostPeer};
    for (std::size_t i = 0; i < kMaxPlayers - 1; ++i) {
      seats[i + 1] = i < peer_count ? Seat{SeatKind::human, static_cast<PeerId>(i + 1)} : Seat{SeatKind::cpu, kHostPeer};
    }

    // Connect every peer to the host over the real handshake.
    const auto keys = crypto::generateKeyPair();
    host->endpoint.listen(keys);
    std::vector<ConnectionId> peer_conn(peer_count);
    for (std::size_t i = 0; i < peer_count; ++i) {
      peer_conn[i] = peers[i]->endpoint.connect(host->socket.address(), keys.public_key, net.now());
    }
    std::map<PeerId, ConnectionId> host_conns;
    for (int t = 0; t < 300 && host_conns.size() < peer_count; ++t) {
      net.advanceBy(kFrameUs);
      for (const auto& e : host->endpoint.poll(net.now())) {
        if (const auto* c = std::get_if<EvConnected>(&e)) {
          for (std::size_t i = 0; i < peer_count; ++i) {
            if (c->remote == peers[i]->socket.address()) host_conns[static_cast<PeerId>(i + 1)] = c->id;
          }
        }
      }
      for (auto& p : peers) p->endpoint.poll(net.now());
    }
    REQUIRE(host_conns.size() == peer_count);

    host_driver = std::make_unique<HostDriver>(host->endpoint, seats, host_conns, delay, host->stepper(),
                                               [](std::uint64_t t) { return changingPads(t, 0); });
    for (std::size_t i = 0; i < peer_count; ++i) {
      const std::size_t seat = i + 1;
      peer_drivers.push_back(std::make_unique<PeerDriver>(peers[i]->endpoint, peer_conn[i], seats,
                                                          static_cast<PeerId>(i + 1), delay, peers[i]->stepper(),
                                                          [seat](std::uint64_t t) { return changingPads(t, seat); }));
    }
  }

  void tick() {
    net.advanceBy(kFrameUs);
    host_driver->tick(net.now());
    for (auto& d : peer_drivers) d->tick(net.now());
  }

  // Runs until the host has stepped `frames` frames and every peer has too (or the limit).
  void runFrames(std::uint64_t frames) {
    for (std::uint64_t t = 0; t < frames * 2; ++t) {
      tick();
      bool done = host_driver->trail().size() >= frames;
      for (auto& d : peer_drivers) done = done && d->trail().size() >= frames;
      if (done || host_driver->state() != SessionState::running) return;
    }
  }
};

// §3.4: D = clamp(ceil((rtt + 2 * jitter) / frame period), 2, 15).
std::uint8_t delayFor(double rtt_ms, double jitter_ms) {
  const double frames = std::ceil((rtt_ms + 2 * jitter_ms) / (static_cast<double>(kFrameUs) / 1000.0));
  return static_cast<std::uint8_t>(std::clamp(frames, 2.0, 15.0));
}

}  // namespace

TEST_CASE("net_sim_fake o6: four changing seats stay in lockstep and rarely wait (R15-18)") {
  // o6: 150 ms RTT; the RTT spread is up to 2 x 2 x 20 ms of per-direction jitter.
  const std::uint8_t delay = delayFor(150, 80);
  CHECK(delay == 15);
  Party party(20261216, "o6", delay);
  const std::uint64_t frames = 3600;  // one minute
  party.runFrames(frames);

  REQUIRE(party.host_driver->state() == SessionState::running);
  const auto& host_trail = party.host_driver->trail();
  REQUIRE(host_trail.size() >= frames);
  for (const auto& d : party.peer_drivers) {
    REQUIRE(d->state() == SessionState::running);
    const auto& trail = d->trail();
    REQUIRE(trail.size() >= frames);
    CHECK(std::equal(trail.begin(), trail.begin() + static_cast<std::ptrdiff_t>(frames), host_trail.begin()));
  }

  // The share of frames that waited for input, host and peers (O9): reported, and under 1 %.
  double worst = party.host_driver->stats().waitShare();
  std::printf("net_sim_fake o6 (D = %u): host waited %.3f %% of %llu ticks", delay, 100 * worst,
              static_cast<unsigned long long>(party.host_driver->stats().ticks));
  for (const auto& d : party.peer_drivers) {
    worst = std::max(worst, d->stats().waitShare());
    std::printf(", peer %.3f %% (lag %llu)", 100 * d->stats().waitShare(), static_cast<unsigned long long>(d->playoutLag()));
  }
  std::printf("\n");
  CHECK(worst < 0.01);
  for (const auto& d : party.peer_drivers) CHECK(d->playoutLag() <= PeerDriver::kMaxPlayoutLag);
  CHECK_FALSE(party.host_driver->desync());
}

TEST_CASE("net_sim_fake o2: CPU seats fill in and the session survives loss with one peer") {
  PartyOptions one;
  one.peer_count = 1;
  Party party(7, "o2", delayFor(100, 80), one);
  party.runFrames(1200);
  const auto& host_trail = party.host_driver->trail();
  const auto& peer_trail = party.peer_drivers[0]->trail();
  REQUIRE(peer_trail.size() >= 1200);
  CHECK(std::equal(peer_trail.begin(), peer_trail.begin() + 1200, host_trail.begin()));
  CHECK(party.seats[2].kind == SeatKind::cpu);
  CHECK(party.seats[3].kind == SeatKind::cpu);
}

TEST_CASE("net_sim_fake: a diverging peer is caught at the next checkpoint and every side ends") {
  PartyOptions opts;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};  // peer 2 (seat 2) from frame 150
  Party party(9, "o2", delayFor(100, 80), opts);
  party.runFrames(600);
  REQUIRE(party.host_driver->state() == SessionState::ended);
  CHECK(party.host_driver->endReason() == EndReason::desync);
  REQUIRE(party.host_driver->desync());
  CHECK(party.host_driver->desync()->frame == 180);  // the first checkpoint at or after 150
  CHECK(party.host_driver->desync()->hash == party.host_driver->trail()[180]);
  // The host never ran more than 120 frames past a checkpoint it lacked a hash for.
  CHECK(party.host_driver->trail().size() <= 180 + kCheckpointHoldFrames + 1);
  for (int t = 0; t < 120; ++t) party.tick();  // let the Desync message arrive
  for (const auto& d : party.peer_drivers) {
    CHECK(d->state() == SessionState::ended);
    CHECK(d->endReason() == EndReason::desync);
    REQUIRE(d->desync());
    CHECK(d->desync()->frame == 180);
  }
}

TEST_CASE("net_sim_fake o2: input delay changes during the session keep everyone in lockstep") {
  Party party(11, "o2", 12);
  party.runFrames(300);
  REQUIRE(party.host_driver->changeInputDelay(6));  // shrink: some samples are dropped
  party.runFrames(900);
  REQUIRE(party.host_driver->changeInputDelay(15));  // grow: some samples are applied twice
  party.runFrames(1500);
  CHECK_FALSE(party.host_driver->changeInputDelay(1));
  CHECK_FALSE(party.host_driver->changeInputDelay(16));
  REQUIRE(party.host_driver->state() == SessionState::running);
  const auto& host_trail = party.host_driver->trail();
  for (const auto& d : party.peer_drivers) {
    REQUIRE(d->state() == SessionState::running);
    REQUIRE(d->trail().size() >= 1500);
    CHECK(std::equal(d->trail().begin(), d->trail().begin() + 1500, host_trail.begin()));
    CHECK(d->core().schedule().current() == 15);
  }
}

TEST_CASE("net_sim_fake: a lost peer ends the host's session with peer_lost") {
  Party party(13, "lan", 2);
  party.runFrames(120);
  party.net.disconnect(party.peers[0]->ep);
  for (int t = 0; t < 60 * 12; ++t) party.tick();
  CHECK(party.host_driver->state() == SessionState::ended);
  CHECK(party.host_driver->endReason() == EndReason::peer_lost);
  // The other peers get no frames past what the host confirmed: they wait rather than run on.
  // (Telling them, with Pause/End, comes with the session states of §3.6.)
  const auto stalled_at = party.peer_drivers[1]->trail().size();
  for (int t = 0; t < 60; ++t) party.tick();
  CHECK(party.peer_drivers[1]->trail().size() == stalled_at);
  CHECK(stalled_at <= party.host_driver->trail().size());
}
