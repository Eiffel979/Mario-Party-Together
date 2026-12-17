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

// Halts the title at frame `at`, as a runtime that faulted would.
struct HaltingStepper final : IStepper {
  HaltingStepper(test::FakeRuntime& r, std::uint64_t at) : runtime(r), halt_at(at) {}
  bool step(const InputFrame& in) override {
    if (in.frame >= halt_at) return false;
    runtime.stepFrame(in);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash(); }
  test::FakeRuntime& runtime;
  std::uint64_t halt_at;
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
  std::optional<std::uint64_t> host_halts_at;
  bool peer1_holds_seat3 = false;  // peer 1 plays seats 1 and 3 (needs peer_count <= 2)
};

struct Party {
  NetworkSim net;
  std::unique_ptr<Process> host;
  std::vector<std::unique_ptr<Process>> peers;
  std::unique_ptr<HostDriver> host_driver;
  std::vector<std::unique_ptr<PeerDriver>> peer_drivers;
  std::vector<ConnectionId> peer_conn;  // each peer's connection to the host
  std::map<PeerId, ConnectionId> host_conns;  // the host's connection to each peer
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
    if (options.host_halts_at) host->custom = std::make_unique<HaltingStepper>(host->runtime, *options.host_halts_at);
    seats[0] = Seat{SeatKind::human, kHostPeer};
    for (std::size_t i = 0; i < kMaxPlayers - 1; ++i) {
      seats[i + 1] = i < peer_count ? Seat{SeatKind::human, static_cast<PeerId>(i + 1)} : Seat{SeatKind::cpu, kHostPeer};
    }
    if (options.peer1_holds_seat3) seats[3] = Seat{SeatKind::human, PeerId{1}};

    // Connect every peer to the host over the real handshake.
    const auto keys = crypto::generateKeyPair();
    host->endpoint.listen(keys);
    peer_conn.resize(peer_count);
    for (std::size_t i = 0; i < peer_count; ++i) {
      peer_conn[i] = peers[i]->endpoint.connect(host->socket.address(), keys.public_key, net.now());
    }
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
                                                          [seat, two = options.peer1_holds_seat3](std::uint64_t t) {
                                                            Pads p = changingPads(t, seat);
                                                            if (seat == 1 && two) p[3] = changingPads(t + 7, 3)[3];
                                                            return p;
                                                          }));
    }
  }

  void tick() {
    net.advanceBy(kFrameUs);
    host_driver->tick(net.now());
    for (auto& d : peer_drivers) d->tick(net.now());
  }
  void ticks(int n) {
    for (int t = 0; t < n; ++t) tick();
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

// qa B1: after End, every peer (but `except`) has ended with `reason`, closed, and stepped exactly
// the frames the host stepped.
void checkEndedInStep(Party& party, EndReason reason, std::optional<std::size_t> except = std::nullopt) {
  const auto& host_trail = party.host_driver->trail();
  for (std::size_t i = 0; i < party.peer_drivers.size(); ++i) {
    if (except && *except == i) continue;
    CAPTURE(i);
    const auto& d = *party.peer_drivers[i];
    CHECK(d.state() == SessionState::ended);
    CHECK(d.endReason() == reason);
    CHECK(d.trail() == host_trail);
    CHECK(party.peers[i]->endpoint.connection(party.peer_conn[i]) == nullptr);
  }
}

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

TEST_CASE("net_sim_fake: a diverging peer is caught at the next checkpoint, pauses everyone, and the host ends") {
  PartyOptions opts;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};  // peer 2 (seat 2) from frame 150
  Party party(9, "o2", delayFor(100, 80), opts);
  party.runFrames(600);
  REQUIRE(party.host_driver->state() == SessionState::paused);
  CHECK(party.host_driver->pauseCause() == PauseCause::desync);
  REQUIRE(party.host_driver->desync());
  CHECK(party.host_driver->desync()->frame == 180);  // the first checkpoint at or after 150
  CHECK(party.host_driver->desync()->hash == party.host_driver->trail()[180]);
  // The host never ran more than 120 frames past a checkpoint it lacked a hash for.
  CHECK(party.host_driver->trail().size() <= 180 + kCheckpointHoldFrames + 1);
  const auto host_frames = party.host_driver->trail().size();
  party.ticks(120);  // let the Desync message arrive
  CHECK(party.host_driver->trail().size() == host_frames);  // paused: nothing more is confirmed
  CHECK_FALSE(party.host_driver->changeInputDelay(6));
  for (const auto& d : party.peer_drivers) {
    CHECK(d->state() == SessionState::paused);
    CHECK(d->pauseCause() == PauseCause::desync);
    REQUIRE(d->desync());
    CHECK(d->desync()->frame == 180);
  }

  // §3.5: before ADR 0014 the host's only way on is to end, with ended(desync) on every side.
  REQUIRE(party.host_driver->endSession());
  CHECK_FALSE(party.host_driver->endSession());
  CHECK(party.host_driver->state() == SessionState::ended);
  CHECK(party.host_driver->endReason() == EndReason::desync);
  party.ticks(120);
  checkEndedInStep(party, EndReason::desync, 1);  // peer 2 diverged: same length, other hashes
  CHECK(party.peer_drivers[1]->state() == SessionState::ended);
  CHECK(party.peer_drivers[1]->trail().size() == party.host_driver->trail().size());
}

TEST_CASE("net_sim_fake o2 (qa B1): End right after a Desync still ends every trail at End.frame") {
  PartyOptions opts;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
  Party party(10, "o2", delayFor(100, 80), opts);
  party.runFrames(600);
  REQUIRE(party.host_driver->pauseCause() == PauseCause::desync);
  REQUIRE(party.host_driver->endSession());  // at once: the peers are still behind the host
  party.ticks(300);
  checkEndedInStep(party, EndReason::desync, 1);
  CHECK(party.peer_drivers[1]->trail().size() == party.host_driver->trail().size());
}

TEST_CASE("net_sim_fake o2 (qa B1): End while running ends every trail at End.frame") {
  Party party(23, "o2", delayFor(100, 80));
  party.runFrames(300);
  // The peers play out behind the host and frames are still in flight under o2's loss.
  bool behind = false;
  for (const auto& d : party.peer_drivers) behind = behind || d->trail().size() < party.host_driver->trail().size();
  CHECK(behind);
  REQUIRE(party.host_driver->endSession());
  const auto frames = party.host_driver->trail().size();
  party.ticks(300);
  CHECK(party.host_driver->trail().size() == frames);
  checkEndedInStep(party, EndReason::host_ended);
}

TEST_CASE("net_sim_fake o2 (qa B1): End right after a Pause ends every trail at the pause frame") {
  Party party(25, "o2", delayFor(100, 80));
  party.runFrames(300);
  party.peer_drivers[2]->leave();
  for (int t = 0; t < 600 && party.host_driver->state() != SessionState::paused; ++t) party.tick();
  REQUIRE(party.host_driver->state() == SessionState::paused);
  REQUIRE(party.host_driver->endSession());  // before the Pause has reached the others
  party.ticks(300);
  checkEndedInStep(party, EndReason::host_ended, 2);
}

TEST_CASE("net_sim_fake (qa B1): the host stops sending after 5 s if a peer never reaches End.frame") {
  Party party(27, "lan", 2);
  party.runFrames(120);
  party.net.disconnect(party.peers[0]->ep);  // gone silently: neither closes nor reaches End.frame
  REQUIRE(party.host_driver->endSession());
  party.ticks(60);
  checkEndedInStep(party, EndReason::host_ended, 0);
  CHECK(party.host->endpoint.connectionCount() == 1);  // still sending to peer 1
  party.ticks(60 * 4 + 30);  // 5.5 s after End, before the 10 s link timeout
  CHECK(party.host->endpoint.connectionCount() == 0);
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

TEST_CASE("net_sim_fake lan (qa A1): a change to 15 and then to 2 keeps everyone in lockstep") {
  Party party(12, "lan", 2);
  party.runFrames(120);
  REQUIRE(party.host_driver->changeInputDelay(15));
  CHECK_FALSE(party.host_driver->changeInputDelay(2));  // one at a time on the host
  int waited = 0;
  while (party.host_driver->core().schedule().pending() && waited < 600) {
    party.tick();
    ++waited;
  }
  REQUIRE_FALSE(party.host_driver->core().schedule().pending());
  REQUIRE(party.host_driver->changeInputDelay(2));  // at once: peers behind may hold both
  party.runFrames(1200);
  REQUIRE(party.host_driver->state() == SessionState::running);
  const auto& host_trail = party.host_driver->trail();
  for (const auto& d : party.peer_drivers) {
    REQUIRE(d->state() == SessionState::running);
    REQUIRE(d->trail().size() >= 1200);
    CHECK(std::equal(d->trail().begin(), d->trail().begin() + 1200, host_trail.begin()));
    CHECK(d->core().schedule().current() == 2);
  }
}

TEST_CASE("net_sim_fake: a lost peer pauses everyone at one frame, and the host ends the session") {
  Party party(13, "lan", 2);
  party.runFrames(120);
  party.net.disconnect(party.peers[0]->ep);
  party.ticks(60 * 9);
  CHECK(party.host_driver->state() == SessionState::running);  // late, not lost, before 10 s
  party.ticks(60 * 3);
  REQUIRE(party.host_driver->state() == SessionState::paused);
  CHECK(party.host_driver->pauseCause() == PauseCause::peer_lost);
  CHECK(party.host_driver->lostSeats() == 0b0010);  // peer 1 plays seat 1
  party.ticks(60);
  // The others step every frame the host confirmed and none after: all three trails are equal.
  const auto& host_trail = party.host_driver->trail();
  for (std::size_t i = 1; i < party.peer_drivers.size(); ++i) {
    const auto& d = *party.peer_drivers[i];
    CHECK(d.state() == SessionState::paused);
    CHECK(d.pauseCause() == PauseCause::peer_lost);
    CHECK(d.lostSeats() == 0b0010);
    CHECK(d.trail() == host_trail);
  }
  const auto frames = host_trail.size();
  party.ticks(60);
  CHECK(party.host_driver->trail().size() == frames);
  CHECK(party.peer_drivers[1]->trail().size() == frames);

  REQUIRE(party.host_driver->endSession());
  CHECK(party.host_driver->endReason() == EndReason::host_ended);
  party.ticks(60);
  checkEndedInStep(party, EndReason::host_ended, 0);
}

TEST_CASE("net_sim_fake o2: a peer that leaves cleanly is dropped at once, not after 10 s") {
  Party party(15, "o2", delayFor(100, 80));
  party.runFrames(300);
  party.peer_drivers[2]->leave();
  CHECK(party.peer_drivers[2]->state() == SessionState::ended);
  CHECK(party.peer_drivers[2]->endReason() == EndReason::left);
  party.ticks(60);  // one second, under o2's loss
  REQUIRE(party.host_driver->state() == SessionState::paused);
  CHECK(party.host_driver->lostSeats() == 0b1000);
  CHECK(party.peers[2]->endpoint.connection(party.peer_conn[2]) == nullptr);
  party.ticks(60);
  for (std::size_t i = 0; i < 2; ++i) {
    CHECK(party.peer_drivers[i]->state() == SessionState::paused);
    CHECK(party.peer_drivers[i]->lostSeats() == 0b1000);
    CHECK(party.peer_drivers[i]->trail() == party.host_driver->trail());
  }
}

TEST_CASE("net_sim_fake: an End.frame beyond next + D + 64 + 120 is malformed") {
  Party party(29, "lan", 2);
  party.runFrames(120);
  PeerDriver& peer = *party.peer_drivers[0];
  // Far past anything this peer's inputs could have let the host confirm: a host could keep the
  // peer "ending" for ever.
  const std::uint64_t far = peer.core().nextFrame() + 2 + kInputWindowExtra + kCheckpointHoldFrames + 1000;
  REQUIRE(party.host->endpoint.sendReliable(party.host_conns.at(1), static_cast<std::uint16_t>(MsgType::end),
                                            encodeEnd(End{EndWireReason::host_ended, far}), true));
  party.ticks(30);
  CHECK(peer.state() == SessionState::ended);
  CHECK(peer.endReason() == EndReason::malformed);
  CHECK(peer.trail().size() < far);
}

TEST_CASE("net_sim_fake: a peer that breaks the protocol is dropped and the others pause") {
  Party party(17, "lan", 2);
  party.runFrames(120);
  // A malformed Inputs body from peer 2: the host drops that peer, not the session.
  const std::byte junk[3] = {std::byte{1}, std::byte{2}, std::byte{3}};
  party.peers[1]->endpoint.sendReliable(party.peer_conn[1], static_cast<std::uint16_t>(MsgType::inputs), junk, true);
  party.ticks(30);
  REQUIRE(party.host_driver->state() == SessionState::paused);
  CHECK(party.host_driver->lostSeats() == 0b0100);
  // qa A9: peer 2 was closed as malformed; the others paused with the host's trail.
  CHECK(party.peer_drivers[1]->hostClose() == CloseReason::malformed);
  CHECK(party.peer_drivers[1]->state() == SessionState::ended);
  for (std::size_t i : {std::size_t{0}, std::size_t{2}}) {
    CHECK(party.peer_drivers[i]->state() == SessionState::paused);
    CHECK(party.peer_drivers[i]->trail() == party.host_driver->trail());
  }
}

TEST_CASE("net_sim_fake: a lost host ends every peer's session with host_lost") {
  Party party(19, "lan", 2);
  party.runFrames(120);
  party.net.disconnect(party.host->ep);
  party.ticks(60 * 9);
  for (const auto& d : party.peer_drivers) CHECK(d->state() == SessionState::running);  // waiting
  party.ticks(60 * 3);
  for (const auto& d : party.peer_drivers) {
    CHECK(d->state() == SessionState::ended);
    CHECK(d->endReason() == EndReason::host_lost);
  }
}

TEST_CASE("net_sim_fake: a host whose title halts ends every peer's session with halted") {
  PartyOptions opts;
  opts.host_halts_at = 200;
  Party party(21, "lan", 2, opts);
  party.runFrames(400);
  CHECK(party.host_driver->state() == SessionState::ended);
  CHECK(party.host_driver->endReason() == EndReason::halted);
  CHECK(party.host_driver->trail().size() == 200);  // frame 200 failed: its hash is in no trail
  party.ticks(60);
  // qa B1: End.frame is 200; every peer steps 0-199 and never 200.
  checkEndedInStep(party, EndReason::halted);
}

TEST_CASE("net_sim_fake: losing a peer that holds two seats names both in Pause") {
  PartyOptions opts;
  opts.peer_count = 2;
  opts.peer1_holds_seat3 = true;
  Party party(23, "lan", 2, opts);
  party.runFrames(180);
  REQUIRE(party.host_driver->state() == SessionState::running);
  CHECK(party.peer_drivers[1]->trail() == std::vector<std::uint64_t>(party.host_driver->trail().begin(),
                                                                      party.host_driver->trail().begin() +
                                                                          static_cast<std::ptrdiff_t>(party.peer_drivers[1]->trail().size())));
  party.peer_drivers[0]->leave();
  party.ticks(60);
  REQUIRE(party.host_driver->state() == SessionState::paused);
  CHECK(party.host_driver->lostSeats() == 0b1010);
  CHECK(party.peer_drivers[1]->state() == SessionState::paused);
  CHECK(party.peer_drivers[1]->lostSeats() == 0b1010);
  CHECK(party.peer_drivers[1]->trail() == party.host_driver->trail());
}
