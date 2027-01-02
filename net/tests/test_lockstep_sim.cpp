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
// With `until`, only frames before it diverge; with `lie_after_load`, the hash stays different
// after a state is loaded, as a peer whose cause is on its own side would.
struct DivergingStepper final : IStepper {
  DivergingStepper(test::FakeRuntime& r, std::uint64_t from, std::uint64_t until = UINT64_MAX, bool lie = false)
      : runtime(r), from_frame(from), until_frame(until), lie_after_load(lie) {}
  bool step(const InputFrame& in) override {
    InputFrame changed = in;
    if (in.frame >= from_frame && in.frame < until_frame) changed.pads[2].buttons ^= kButtonA;
    runtime.stepFrame(changed);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash() ^ (loaded && lie_after_load ? 1u : 0u); }
  std::optional<SaveState> saveState() override { return runtime.saveState(); }
  bool loadState(const SaveState& s) override {
    loaded = true;
    return runtime.loadState(s).ok();
  }
  test::FakeRuntime& runtime;
  std::uint64_t from_frame;
  std::uint64_t until_frame;
  bool lie_after_load;
  bool loaded = false;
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

// Saves like a runtime that is not running: a SaveState without data.
struct EmptySaveStepper final : IStepper {
  explicit EmptySaveStepper(test::FakeRuntime& r) : runtime(r) {}
  bool step(const InputFrame& in) override {
    runtime.stepFrame(in);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash(); }
  std::optional<SaveState> saveState() override {
    SaveState s = runtime.saveState();
    s.data.clear();
    return s;
  }
  test::FakeRuntime& runtime;
};

// Steps like RuntimeStepper but reports a Director digest that differs from frame `from` on, as
// a peer whose party logic diverged while the game state did not would.
struct DigestStepper final : IStepper {
  DigestStepper(test::FakeRuntime& r, std::uint64_t from) : runtime(r), from_frame(from) {}
  bool step(const InputFrame& in) override {
    last = in.frame;
    runtime.stepFrame(in);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash(); }
  std::uint64_t partyDigest() override { return last >= from_frame ? 0xD1 : 0; }
  test::FakeRuntime& runtime;
  std::uint64_t from_frame;
  std::uint64_t last = 0;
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
  std::optional<std::size_t> spectator;  // this peer holds no seat (its seat is a CPU)
  // ADR 0014 (P2-35): recovery on, every peer private unless listed in public_peers.
  bool recovery = false;
  std::vector<std::size_t> public_peers;
  std::uint64_t diverge_until = UINT64_MAX;
  bool lie_after_load = false;
  // This peer steps like everyone else but reports a different hash once it has loaded a state.
  std::optional<std::size_t> lies_after_load;
  std::uint64_t max_transfer_frame = kMaxTransferFrame;  // HostRecovery's (A8)
  bool host_saves_nothing = false;  // the host's saveState() gives an empty state (#212)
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
  PartyOptions opts;
  std::uint8_t input_delay = 2;
  crypto::Key32 host_public{};
  IdentityCompressor compressor;
  StateIdentity identity;

  JoinKind kindOf(std::size_t i) const {
    return std::find(opts.public_peers.begin(), opts.public_peers.end(), i) != opts.public_peers.end()
               ? JoinKind::public_room
               : JoinKind::private_room;
  }

  std::unique_ptr<PeerDriver> makePeerDriver(std::size_t i, Process& p, ConnectionId conn,
                                             std::optional<std::uint8_t> delay = std::nullopt) {
    const std::size_t seat = i + 1;
    return std::make_unique<PeerDriver>(p.endpoint, conn, seats, static_cast<PeerId>(i + 1), delay.value_or(input_delay),
                                        p.stepper(),
                                        [seat, two = opts.peer1_holds_seat3](std::uint64_t t) {
                                          Pads pads = changingPads(t, seat);
                                          if (seat == 1 && two) pads[3] = changingPads(t + 7, 3)[3];
                                          return pads;
                                        });
  }

  // Rule 9: peer i comes back as a new process on a new connection. Returns false if the host
  // refused.
  bool rejoin(std::size_t i, JoinKind kind, std::optional<std::uint64_t> diverge_from = std::nullopt,
              std::optional<std::uint64_t> digest_from = std::nullopt, std::size_t resim_per_tick = 600) {
    auto p = std::make_unique<Process>(net);
    if (diverge_from) p->custom = std::make_unique<DivergingStepper>(p->runtime, *diverge_from);
    if (digest_from) p->custom = std::make_unique<DigestStepper>(p->runtime, *digest_from);
    const ConnectionId conn = p->endpoint.connect(host->socket.address(), host_public, net.now());
    std::optional<ConnectionId> host_side;
    for (int t = 0; t < 300 && !host_side; ++t) {
      tick();
      p->endpoint.poll(net.now());
      for (const auto& c : host_driver->takeIncoming()) {
        if (c.remote == p->socket.address()) host_side = c.id;
      }
    }
    REQUIRE(host_side);
    if (!host_driver->rejoin(static_cast<PeerId>(i + 1), *host_side, kind)) return false;
    // Built with the session's first delay, all the app knew: RejoinAccepted brings the schedule
    // in force (A6, item 17).
    auto d = makePeerDriver(i, *p, conn, input_delay);
    d->enableRecovery(PeerRecovery{identity, &compressor, kind, true, resim_per_tick, {}});
    peer_drivers[i] = std::move(d);
    peers[i] = std::move(p);
    peer_conn[i] = conn;
    host_conns[static_cast<PeerId>(i + 1)] = *host_side;
    return true;
  }

  Party(std::uint64_t seed, const char* profile, std::uint8_t delay, PartyOptions options = {}) : net(seed) {
    const std::size_t peer_count = options.peer_count;
    REQUIRE(crypto::initialize());
    net.setDefaultProfile(*profileByName(profile));
    host = std::make_unique<Process>(net);
    for (std::size_t i = 0; i < peer_count; ++i) peers.push_back(std::make_unique<Process>(net));
    opts = options;
    input_delay = delay;
    if (options.diverge) {
      Process& p = *peers.at(options.diverge->first);
      p.custom = std::make_unique<DivergingStepper>(p.runtime, options.diverge->second, options.diverge_until,
                                                    options.lie_after_load);
    }
    if (options.lies_after_load) {
      Process& p = *peers.at(*options.lies_after_load);
      p.custom = std::make_unique<DivergingStepper>(p.runtime, UINT64_MAX, UINT64_MAX, true);
    }
    if (options.host_halts_at) host->custom = std::make_unique<HaltingStepper>(host->runtime, *options.host_halts_at);
    if (options.host_saves_nothing) host->custom = std::make_unique<EmptySaveStepper>(host->runtime);
    seats[0] = Seat{SeatKind::human, kHostPeer};
    for (std::size_t i = 0; i < kMaxPlayers - 1; ++i) {
      seats[i + 1] = i < peer_count ? Seat{SeatKind::human, static_cast<PeerId>(i + 1)} : Seat{SeatKind::cpu, kHostPeer};
    }
    if (options.peer1_holds_seat3) seats[3] = Seat{SeatKind::human, PeerId{1}};
    if (options.spectator) seats[*options.spectator + 1] = Seat{SeatKind::cpu, kHostPeer};

    // Connect every peer to the host over the real handshake.
    const auto keys = crypto::generateKeyPair();
    host_public = keys.public_key;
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
    for (std::size_t i = 0; i < peer_count; ++i) peer_drivers.push_back(makePeerDriver(i, *peers[i], peer_conn[i]));

    identity.build_id.fill(0x42);
    identity.module_sha256.fill(0x43);
    identity.platform = 1;
    identity.title = TitleId::mp4;
    identity.state_format_version = host->runtime.saveState().format_version;
    identity.state_raw_cap = 1 << 16;
    if (options.recovery) {
      HostRecovery hr{identity, &compressor, {}, options.max_transfer_frame};
      for (std::size_t i = 0; i < peer_count; ++i) hr.join_kinds[static_cast<PeerId>(i + 1)] = kindOf(i);
      host_driver->enableRecovery(hr);
      for (std::size_t i = 0; i < peer_count; ++i) {
        peer_drivers[i]->enableRecovery(PeerRecovery{identity, &compressor, kindOf(i), false, 600, {}});
      }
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
    std::printf(", peer %.3f %% (%zu held)", 100 * d->stats().waitShare(), d->core().heldFrames());
  }
  std::printf("\n");
  CHECK(worst < 0.01);
  for (const auto& d : party.peer_drivers) CHECK(d->core().heldFrames() <= 8);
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

// ---- ADR 0014: desync recovery and rejoin (P2-35) ----

namespace {

// Ticks until `done` holds or `limit` ticks pass.
template <typename F>
bool runUntil(Party& party, int limit, F done) {
  for (int t = 0; t < limit; ++t) {
    if (done()) return true;
    party.tick();
  }
  return done();
}

// Every peer (but `except`) stepped what the host stepped, from `from` on.
void checkInStepFrom(Party& party, std::uint64_t from, std::optional<std::size_t> except = std::nullopt) {
  const auto& host = party.host_driver->trail();
  for (std::size_t i = 0; i < party.peer_drivers.size(); ++i) {
    if (except && *except == i) continue;
    CAPTURE(i);
    const auto& t = party.peer_drivers[i]->trail();
    const std::size_t n = std::min(t.size(), host.size());
    REQUIRE(n > from + 60);
    CHECK(std::equal(t.begin() + static_cast<std::ptrdiff_t>(from), t.begin() + static_cast<std::ptrdiff_t>(n),
                     host.begin() + static_cast<std::ptrdiff_t>(from)));
  }
}

}  // namespace

TEST_CASE("net_sim_fake o2 (ADR 0014 rule 8): with every peer private, a desync is recovered and play resumes") {
  PartyOptions opts;
  opts.recovery = true;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
  opts.diverge_until = 155;  // a one-off: the load fixes it
  Party party(31, "o2", delayFor(100, 80), opts);
  REQUIRE(runUntil(party, 3000, [&] { return party.host_driver->lastResume().has_value(); }));
  const std::uint64_t f = *party.host_driver->lastResume();
  CHECK(f >= 180);  // the first checkpoint after 150 caught it
  CHECK(party.host_driver->recoveries() == 1);
  CHECK(party.host_driver->state() == SessionState::running);
  REQUIRE(runUntil(party, 3000, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->trail().size() < f + 600) return false;
    }
    return true;
  }));
  CHECK(party.host_driver->state() == SessionState::running);
  for (const auto& d : party.peer_drivers) {
    CHECK(d->state() == SessionState::running);
    CHECK_FALSE(d->awaitingResume());
  }
  checkInStepFrom(party, f);
  // Before the divergence everybody agreed, too.
  for (const auto& d : party.peer_drivers) {
    CHECK(std::equal(d->trail().begin(), d->trail().begin() + 150, party.host_driver->trail().begin()));
  }
}

TEST_CASE("net_sim_fake lan (rule 8): a peer whose hash still differs after the load is dropped") {
  PartyOptions opts;
  opts.recovery = true;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
  opts.diverge_until = 155;
  opts.lie_after_load = true;
  Party party(33, "lan", 2, opts);
  REQUIRE(runUntil(party, 3000, [&] { return party.host_driver->lostSeats() != 0; }));
  CHECK(party.host_driver->lostSeats() == 0b0100);  // peer 2 plays seat 2
  CHECK(party.host_driver->recoveries() == 1);
  party.ticks(120);
  CHECK(party.host_driver->state() == SessionState::paused);  // its seat is away: waits for a rejoin
  CHECK_FALSE(party.host_driver->lastResume());
  for (std::size_t i : {std::size_t{0}, std::size_t{2}}) CHECK(party.peer_drivers[i]->awaitingResume());
}

TEST_CASE("net_sim_fake lan (rule 8): a public peer means End{desync} instead of a recovery") {
  PartyOptions opts;
  opts.recovery = true;
  opts.public_peers = {2};
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
  Party party(35, "lan", 2, opts);
  REQUIRE(runUntil(party, 3000, [&] { return party.host_driver->state() == SessionState::ended; }));
  CHECK(party.host_driver->endReason() == EndReason::desync);
  CHECK(party.host_driver->recoveries() == 0);
  party.ticks(120);
  for (const auto& d : party.peer_drivers) CHECK(d->endReason() == EndReason::desync);
}

TEST_CASE("net_sim_fake lan (rule 8): after two recoveries the third desync ends the session") {
  PartyOptions opts;
  opts.recovery = true;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};  // diverges again after every load
  Party party(37, "lan", 2, opts);
  REQUIRE(runUntil(party, 6000, [&] { return party.host_driver->state() == SessionState::ended; }));
  CHECK(party.host_driver->recoveries() == HostDriver::kMaxRecoveries);
  CHECK(party.host_driver->endReason() == EndReason::desync);
}

TEST_CASE("net_sim_fake lan (rule 9): a private peer rejoins with the host's state and play resumes") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(39, "lan", 2, opts);
  party.runFrames(300);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  party.ticks(30);
  const std::uint64_t pause_frame = party.host_driver->core().nextFrame();
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  REQUIRE(runUntil(party, 600, [&] { return party.host_driver->lastResume().has_value(); }));
  CHECK(*party.host_driver->lastResume() == pause_frame);
  REQUIRE(runUntil(party, 3000, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->trail().size() < pause_frame + 600) return false;
    }
    return true;
  }));
  checkInStepFrom(party, pause_frame);
  const auto& back = party.peer_drivers[0]->trail();
  CHECK(std::all_of(back.begin(), back.begin() + static_cast<std::ptrdiff_t>(pause_frame),
                    [](std::uint64_t h) { return h == 0; }));  // loaded, not stepped
}

TEST_CASE("net_sim_fake o2 (rule 9): a public peer rejoins by re-simulating from frame 0") {
  PartyOptions opts;
  opts.recovery = true;
  opts.public_peers = {0};
  Party party(41, "o2", delayFor(100, 80), opts);
  party.runFrames(900);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  party.ticks(60);
  const std::uint64_t pause_frame = party.host_driver->core().nextFrame();
  REQUIRE(party.rejoin(0, JoinKind::public_room));
  REQUIRE(runUntil(party, 1200, [&] { return party.host_driver->lastResume().has_value(); }));
  CHECK(*party.host_driver->lastResume() == pause_frame);
  const bool ran = runUntil(party, 3000, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->trail().size() < pause_frame + 600) return false;
    }
    return true;
  });
  REQUIRE(ran);
  checkInStepFrom(party, 0);  // the returning peer stepped every frame itself
}

TEST_CASE("net_sim_fake o2 (#195): after a lost peer, a pause and a rejoin nobody owes the time spent waiting") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(195, "o2", 11, opts);
  party.runFrames(300);
  party.net.disconnect(party.peers[0]->ep);  // the others wait 10 s for it, then the game pauses
  REQUIRE(runUntil(party, 900, [&] { return party.host_driver->state() == SessionState::paused; }));
  party.ticks(300);
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  REQUIRE(runUntil(party, 900, [&] { return party.host_driver->state() == SessionState::running; }));
  party.ticks(300);
  std::vector<const DriverStats*> stats{&party.host_driver->stats()};
  for (const auto& d : party.peer_drivers) stats.push_back(&d->stats());
  std::vector<std::uint64_t> before;
  for (const DriverStats* s : stats) before.push_back(s->wait_ticks);
  party.ticks(1800);
  for (std::size_t i = 0; i < stats.size(); ++i) {
    CAPTURE(i);
    CHECK(stats[i]->wait_ticks - before[i] < 18);
  }
  for (const auto& d : party.peer_drivers) CHECK(d->state() == SessionState::running);
}

TEST_CASE("net_sim_fake lan (rule 9): a public peer that misses a checkpoint while re-simulating is dropped") {
  PartyOptions opts;
  opts.recovery = true;
  opts.public_peers = {0};
  Party party(43, "lan", 2, opts);
  party.runFrames(400);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  party.ticks(30);
  REQUIRE(party.rejoin(0, JoinKind::public_room, 100));  // its runtime diverges from frame 100
  REQUIRE(runUntil(party, 600, [&] { return party.peer_drivers[0]->state() == SessionState::ended; }));
  CHECK(party.peer_drivers[0]->endReason() == EndReason::resim_failed);
  CHECK(party.peer_drivers[0]->trail().size() == 121);  // it stopped at checkpoint 120
  party.ticks(60);
  CHECK(party.host_driver->state() == SessionState::paused);
  CHECK(party.host_driver->syncing() == 0);
  CHECK_FALSE(party.host_driver->lastResume());
}

TEST_CASE("net_sim_fake lan (rule 9): the trail carries the party digest, and a re-simulation checks it") {
  PartyOptions opts;
  opts.recovery = true;
  opts.public_peers = {0};
  Party party(47, "lan", 2, opts);
  party.runFrames(400);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  party.ticks(30);
  REQUIRE(party.rejoin(0, JoinKind::public_room, std::nullopt, 100));  // same state, other digest
  REQUIRE(runUntil(party, 600, [&] { return party.peer_drivers[0]->state() == SessionState::ended; }));
  CHECK(party.peer_drivers[0]->endReason() == EndReason::resim_failed);
  CHECK(party.peer_drivers[0]->trail().size() == 121);
  // Its state hashes matched the host's all the way.
  CHECK(std::equal(party.peer_drivers[0]->trail().begin(), party.peer_drivers[0]->trail().end(),
                   party.host_driver->trail().begin()));
}

TEST_CASE("net_sim_fake lan (rule 6): a public peer refuses a state, and a rejoin needs a lost seat") {
  PartyOptions opts;
  opts.recovery = true;
  opts.public_peers = {0};
  Party party(45, "lan", 2, opts);
  party.runFrames(300);
  CHECK_FALSE(party.host_driver->rejoin(1, 99, JoinKind::private_room));  // running, and peer 1 is here
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  CHECK_FALSE(party.host_driver->rejoin(2, 99, JoinKind::private_room));  // peer 2 is connected
  CHECK_FALSE(party.host_driver->rejoin(7, 99, JoinKind::private_room));  // no seats
  // The returning process joined publicly but the host sends a state: it refuses before the body.
  auto p = std::make_unique<Process>(party.net);
  const ConnectionId conn = p->endpoint.connect(party.host->socket.address(), party.host_public, party.net.now());
  std::optional<ConnectionId> host_side;
  for (int t = 0; t < 300 && !host_side; ++t) {
    party.tick();
    p->endpoint.poll(party.net.now());
    for (const auto& c : party.host_driver->takeIncoming()) host_side = c.id;
  }
  REQUIRE(host_side);
  REQUIRE(party.host_driver->rejoin(1, *host_side, JoinKind::private_room));
  auto d = party.makePeerDriver(0, *p, conn);
  d->enableRecovery(PeerRecovery{party.identity, &party.compressor, JoinKind::public_room, true, 600, {}});
  for (int t = 0; t < 120 && d->state() != SessionState::ended; ++t) {
    party.tick();
    d->tick(party.net.now());
  }
  CHECK(d->state() == SessionState::ended);
  CHECK(d->endReason() == EndReason::host_values);
  CHECK(d->trail().empty());
}

TEST_CASE("net_sim_fake o2: a peer with no seat watches the whole session in step") {
  PartyOptions opts;
  opts.spectator = 2;
  Party party(49, "o2", delayFor(100, 80), opts);
  party.runFrames(900);
  CHECK(party.host_driver->state() == SessionState::running);
  CHECK(party.host_driver->lostSeats() == 0);
  REQUIRE(party.peer_drivers[2]->trail().size() >= 900);
  CHECK(party.peer_drivers[2]->state() == SessionState::running);
  CHECK(std::equal(party.peer_drivers[2]->trail().begin(), party.peer_drivers[2]->trail().begin() + 900,
                   party.host_driver->trail().begin()));
}

TEST_CASE("net_sim_fake lan (#156 A3): a peer that withholds acks is dropped before the host's memory grows") {
  PartyOptions opts;
  opts.spectator = 2;  // watches, so the host steps on without its inputs
  Party party(51, "lan", 2, opts);
  party.runFrames(120);
  // Its packets to the host stop for 5 s: under the 10 s link timeout, so only A3 can catch it.
  const SimTime start = party.net.now();
  party.net.addLinkOutage(party.peers[2]->ep, party.host->ep, start, start + 5'000'000);
  const std::uint64_t next = party.host_driver->core().nextFrame();
  REQUIRE(runUntil(party, 600, [&] { return party.host_driver->stats().stalled_peers != 0; }));
  const std::uint64_t dropped_at = party.host_driver->core().nextFrame();
  CHECK(dropped_at - next <= 2u + kInputWindowExtra + kCheckpointHoldFrames + 20);
  CHECK(party.net.now() - start < 5'000'000);
  CHECK(party.host_driver->state() == SessionState::running);  // it held no seat
  CHECK(party.host_driver->lostSeats() == 0);
  party.runFrames(dropped_at + 300);
  CHECK(party.host_driver->stats().stalled_peers == 1);  // the players keep acknowledging
  CHECK(party.host_driver->state() == SessionState::running);
}

TEST_CASE("net_sim_fake lan (#156 A4): a peer keeps only a window of the host's checkpoints") {
  PartyOptions opts;
  opts.peer_count = 2;
  Party party(53, "lan", 2, opts);
  party.runFrames(1200);
  for (const auto& d : party.peer_drivers) {
    const auto& hc = d->hostCheckpoints();
    REQUIRE_FALSE(hc.empty());
    CHECK(hc.size() <= 6);
    // Pruned as checkpoints arrive, so it may trail by one interval.
    CHECK(hc.begin()->first + kCheckpointHoldFrames + kCheckpointInterval >= d->core().nextFrame());
    CHECK(hc.rbegin()->first <= d->core().nextFrame() + 2 + kInputWindowExtra + kCheckpointHoldFrames);
    for (const auto& [f, h] : hc) CHECK(party.host_driver->trail().at(static_cast<std::size_t>(f)) == h);
  }
}


TEST_CASE("net_sim_fake lan (#156 A2): the host waits at a growing delay until every peer holds it") {
  PartyOptions opts;
  opts.spectator = 2;  // sends no inputs, so only the gate can hold the host for it
  Party party(55, "lan", 2, opts);
  party.runFrames(300);
  // The change cannot reach the spectator for 2 s.
  const SimTime start = party.net.now();
  party.net.addLinkOutage(party.host->ep, party.peers[2]->ep, start, start + 2'000'000);
  REQUIRE(party.host_driver->changeInputDelay(12));
  const auto gate = party.host_driver->core().delayGate();
  REQUIRE(gate);
  party.ticks(90);  // 1.5 s: the outage is still on
  CHECK(party.host_driver->core().nextFrame() == *gate);
  CHECK(party.host_driver->core().delayGate() == gate);
  REQUIRE(runUntil(party, 600, [&] { return !party.host_driver->core().delayGate(); }));
  CHECK(party.net.now() >= start + 2'000'000);
  party.runFrames(*gate + 600);
  CHECK(party.host_driver->state() == SessionState::running);
  for (const auto& d : party.peer_drivers) {
    CHECK(d->state() == SessionState::running);
    REQUIRE(d->trail().size() >= *gate + 300);
    CHECK(std::equal(d->trail().begin(), d->trail().begin() + static_cast<std::ptrdiff_t>(*gate + 300),
                     party.host_driver->trail().begin()));
  }
}

TEST_CASE("net_sim_fake bad then lan (#156 A7): the jitter buffer shrinks once the link calms") {
  PartyOptions opts;
  opts.peer_count = 2;
  Party party(57, "bad", 6, opts);
  party.runFrames(1800);
  for (const auto& p : party.peers) party.net.setLinkBoth(party.host->ep, p->ep, *profileByName("lan"));
  party.ticks(120);  // what was still under way on the bad link arrives
  // What each peer holds after a tick is its buffer: the calm link needs none of it.
  std::size_t built = 0;
  for (const auto& d : party.peer_drivers) built = std::max(built, d->core().heldFrames());
  // The drivers before #195 stop here, before any shrinking: their lag was capped at 8 frames, so on
  // the bad link they chased the stream and held nothing.
  REQUIRE(built > 1);
  std::vector<DriverStats> before;
  for (const auto& d : party.peer_drivers) before.push_back(d->stats());
  // One frame per kHeadroomTicks: at least that fast (the limit), and no faster (below).
  const int limit = static_cast<int>((built + 1) * PeerDriver::kHeadroomTicks);
  CHECK(runUntil(party, limit, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->core().heldFrames() > 1) return false;
    }
    return true;
  }));
  for (const auto& d : party.peer_drivers) {
    CAPTURE(d->core().heldFrames());
    CHECK(d->state() == SessionState::running);
  }
  for (std::size_t i = 0; i < before.size(); ++i) {
    CAPTURE(i);
    const DriverStats& now = party.peer_drivers[i]->stats();
    // Every frame given back is one tick with two frames. One more: the count may have begun earlier.
    CHECK(now.catchup_ticks - before[i].catchup_ticks <= (now.ticks - before[i].ticks) / PeerDriver::kHeadroomTicks + 1);
  }
  party.ticks(1200);  // and it does not climb straight back
  for (const auto& d : party.peer_drivers) CHECK(d->core().heldFrames() <= 2);
  checkInStepFrom(party, 0);
}

TEST_CASE("net_sim_fake lan: connections nobody takes are capped, the oldest closed") {
  PartyOptions opts;
  opts.peer_count = 1;
  Party party(61, "lan", 2, opts);
  party.runFrames(60);
  std::vector<std::unique_ptr<Process>> strays;
  for (int i = 0; i < 12; ++i) {
    strays.push_back(std::make_unique<Process>(party.net));
    (void)strays.back()->endpoint.connect(party.host->socket.address(), party.host_public, party.net.now());
  }
  std::size_t most = 0;
  for (int t = 0; t < 300; ++t) {
    party.tick();
    for (auto& s : strays) s->endpoint.poll(party.net.now());
    most = std::max(most, party.host_driver->incomingCount());
  }
  CHECK(most == HostDriver::kMaxIncoming);
  CHECK(party.host_driver->incomingCount() == HostDriver::kMaxIncoming);
  // The 4 oldest were closed by the host; the session itself runs on.
  std::size_t open = 0;
  for (auto& s : strays) open += s->endpoint.connectionCount();
  CHECK(open == HostDriver::kMaxIncoming);
  CHECK(party.host_driver->state() == SessionState::running);
  CHECK(party.host_driver->takeIncoming().size() == HostDriver::kMaxIncoming);
  CHECK(party.host_driver->incomingCount() == 0);
}

TEST_CASE("net_sim_fake lan: a late mismatching checkpoint while a peer rejoins recovers everyone") {
  // Peer B (index 1) diverges for a few frames before checkpoint 300, and an outage holds its
  // checkpoint back. Meanwhile peer A (index 0) leaves and rejoins, and a cut on the host's link
  // to A keeps A's state in flight, so B's checkpoint lands while A is mid-rejoin.
  PartyOptions opts;
  opts.recovery = true;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 270};
  opts.diverge_until = 275;
  Party party(71, "lan", 15, opts);
  REQUIRE(runUntil(party, 3000, [&] { return party.peer_drivers[1]->trail().size() >= 296; }));
  party.net.addEndpointOutage(party.peers[1]->ep, party.net.now(), party.net.now() + 1 * kSecond);
  // B's inputs already cover the next 15 frames, so the host steps past 300 while B, cut off,
  // cannot step to 300 and send its checkpoint.
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->trail().size() > 302; }));
  CHECK(party.peer_drivers[1]->trail().size() <= 300);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  const std::uint64_t pause_frame = party.host_driver->core().nextFrame();
  CAPTURE(pause_frame);
  REQUIRE(pause_frame > 300);  // the host has its own checkpoint 300 to compare B's with
  CHECK(party.host_driver->recoveries() == 0);
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  party.net.addLinkOutage(party.host->ep, party.peers[0]->ep, party.net.now(), party.net.now() + 4 * kSecond);
  REQUIRE(runUntil(party, 600, [&] { return party.host_driver->recoveries() == 1; }));
  CHECK(party.host_driver->syncing() >= 1);  // A was still syncing when B's checkpoint came in
  CHECK_FALSE(party.host_driver->lastResume());
  REQUIRE(runUntil(party, 1800, [&] { return party.host_driver->lastResume().has_value(); }));
  CHECK(*party.host_driver->lastResume() == pause_frame);
  // Before the fix, A refused the recovery state queued behind its rejoin state (host_values) and
  // left, and the host stayed paused waiting for A's seat.
  REQUIRE(runUntil(party, 3000, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->trail().size() < pause_frame + 600) return false;
    }
    return true;
  }));
  CHECK(party.host_driver->state() == SessionState::running);
  CHECK(party.host_driver->lostSeats() == 0b0010);  // only A's leave, never B or the rejoined A
  for (const auto& d : party.peer_drivers) CHECK(d->state() == SessionState::running);
  checkInStepFrom(party, pause_frame);
}

TEST_CASE("net_sim_fake lan: losing a seatless peer that was the last one syncing resumes the others") {
  for (const bool wrong_hash : {false, true}) {
    CAPTURE(wrong_hash);
    PartyOptions opts;
    opts.recovery = true;
    opts.spectator = 2;  // peer 3 holds no seat
    // Peer 2 diverges once, so every peer gets the host's state.
    opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
    opts.diverge_until = 155;
    if (wrong_hash) opts.lies_after_load = 2;  // the spectator's Synced hash will differ
    Party party(wrong_hash ? 73 : 75, "lan", 2, opts);
    // The host's link to the spectator goes down just before checkpoint 180, so its state is the
    // last to arrive: the others sync first.
    REQUIRE(runUntil(party, 3000, [&] { return party.host_driver->trail().size() >= 175; }));
    party.net.addLinkOutage(party.host->ep, party.peers[2]->ep, party.net.now(), party.net.now() + 2 * kSecond);
    REQUIRE(runUntil(party, 600, [&] { return party.host_driver->recoveries() == 1; }));
    REQUIRE(runUntil(party, 600, [&] { return party.host_driver->syncing() == 1; }));  // only the spectator
    CHECK_FALSE(party.host_driver->lastResume());
    if (!wrong_hash) party.peer_drivers[2]->leave();  // lost mid-transfer
    // Lost (Leave, or rule 8 on its Synced hash): nothing else would end the pause.
    REQUIRE(runUntil(party, 600, [&] { return party.host_driver->lastResume().has_value(); }));
    const std::uint64_t f = *party.host_driver->lastResume();
    CHECK(party.host_driver->lostSeats() == 0);  // it held no seat
    REQUIRE(runUntil(party, 3000, [&] {
      return party.peer_drivers[0]->trail().size() >= f + 600 && party.peer_drivers[1]->trail().size() >= f + 600;
    }));
    CHECK(party.host_driver->state() == SessionState::running);
    checkInStepFrom(party, f, 2);
  }
}

namespace {

std::uint16_t type(RecoveryMsg m) { return static_cast<std::uint16_t>(m); }
std::uint16_t type(MsgType m) { return static_cast<std::uint16_t>(m); }

// Sends one object as the host would: its header, then its chunks.
void sendObject(Endpoint& from, ConnectionId to, const OutgoingTransfer& t) {
  REQUIRE(from.sendReliable(to, type(RecoveryMsg::transfer_begin), encodeTransferBegin(t.header), true));
  for (std::size_t off = 0; off < t.data->size(); off += kChunkSize) {
    const std::size_t n = std::min(kChunkSize, t.data->size() - off);
    REQUIRE(from.sendReliable(to, type(RecoveryMsg::transfer_chunk),
                              encodeTransferChunk(t.header.transfer_id, off,
                                                  std::span<const std::byte>(t.data->data() + off, n)),
                              true));
  }
}

// A rejoining peer whose "host" is the test: the host's endpoint takes the connection, but the
// HostDriver is never told, so only what the test sends reaches the peer.
struct HostileRejoin {
  // `accept`: the scripted host first answers with RejoinAccepted, as HostDriver::rejoin() does.
  HostileRejoin(Party& p, JoinKind kind, bool accept = true) : party(p) {
    proc = std::make_unique<Process>(party.net);
    conn = proc->endpoint.connect(party.host->socket.address(), party.host_public, party.net.now());
    std::optional<ConnectionId> side;
    for (int t = 0; t < 300 && !side; ++t) {
      party.tick();
      proc->endpoint.poll(party.net.now());
      for (const auto& c : party.host_driver->takeIncoming()) {
        if (c.remote == proc->socket.address()) side = c.id;
      }
    }
    REQUIRE(side);
    host_side = *side;
    driver = party.makePeerDriver(0, *proc, conn);
    driver->enableRecovery(PeerRecovery{party.identity, &party.compressor, kind, true, 600, {}});
    if (accept) {
      REQUIRE(party.host->endpoint.sendReliable(host_side, type(RecoveryMsg::rejoin_accepted),
                                                encodeRejoinAccepted(RejoinAccepted{party.input_delay, 0, 0}), true));
    }
  }
  void ticks(int n) {
    for (int t = 0; t < n; ++t) {
      party.tick();
      driver->tick(party.net.now());
    }
  }
  Party& party;
  std::unique_ptr<Process> proc;
  ConnectionId conn = 0;
  ConnectionId host_side = 0;
  std::unique_ptr<PeerDriver> driver;
};

std::vector<InputFrame> blankFrames(std::uint64_t n) {
  std::vector<InputFrame> out(static_cast<std::size_t>(n));
  for (std::uint64_t f = 0; f < n; ++f) out[static_cast<std::size_t>(f)].frame = f;
  return out;
}

// A state header the peer would take but for what the test changes.
OutgoingTransfer stateFor(Party& party, std::uint32_t id, std::uint64_t frame) {
  const auto s = party.host->runtime.saveState();
  return makeTransfer(id, TransferKind::state, TransferPurpose::recovery, frame, party.identity, s.data, party.compressor,
                      static_cast<std::uint8_t>(s.title), s.format_version);
}

}  // namespace

TEST_CASE("net_sim_fake lan (#167 B1): the host resumes only once every bystander holds its Pause") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(81, "lan", 2, opts);
  party.runFrames(300);
  // Peer 3 hears nothing from the host for 3 s: its Pause is held up, and the ConfirmedInputs
  // after a Resume would reach it first and step it past the pause frame.
  const SimTime start = party.net.now();
  party.net.addLinkOutage(party.host->ep, party.peers[2]->ep, start, start + 3 * kSecond);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  const std::uint64_t pause_frame = party.host_driver->core().nextFrame();
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->syncing() == 0; }));
  REQUIRE(party.net.now() < start + 2 * kSecond);  // the rejoiner synced well inside the outage
  party.ticks(30);
  CHECK_FALSE(party.host_driver->lastResume());  // peer 3 does not hold its Pause yet
  REQUIRE(runUntil(party, 600, [&] { return party.host_driver->lastResume().has_value(); }));
  CHECK(party.net.now() >= start + 3 * kSecond);
  CHECK(*party.host_driver->lastResume() == pause_frame);
  REQUIRE(runUntil(party, 3000, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->trail().size() < pause_frame + 600) return false;
    }
    return true;
  }));
  for (const auto& d : party.peer_drivers) CHECK(d->state() == SessionState::running);
  checkInStepFrom(party, pause_frame);
}

TEST_CASE("net_sim_fake lan (#171): a delivered delay change does not stand in for the Pause after it") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(105, "lan", 2, opts);
  party.runFrames(300);
  PeerDriver& bystander = *party.peer_drivers[2];
  // Peer 3's acks reach the host only after 0.5 s, so its acknowledgement of the delay change is
  // still on its way when the Pause goes out.
  const SimTime start = party.net.now();
  party.net.addLinkOutage(party.peers[2]->ep, party.host->ep, start, start + kSecond / 2);
  REQUIRE(party.host_driver->changeInputDelay(4));
  REQUIRE(runUntil(party, 30, [&] { return bystander.core().schedule().pending(); }));
  // From now the host's datagrams to peer 3 are lost for 3 s: it holds the change, not the Pause.
  party.net.addLinkOutage(party.host->ep, party.peers[2]->ep, party.net.now(), party.net.now() + 3 * kSecond);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  const std::uint64_t pause_frame = party.host_driver->core().nextFrame();
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->syncing() == 0; }));
  REQUIRE(runUntil(party, 60, [&] { return party.net.now() >= start + kSecond; }));
  // The change's tag was delivered (the gate is gone), and the Pause's was not.
  CHECK_FALSE(party.host_driver->core().delayGate());
  CHECK_FALSE(party.host_driver->lastResume());
  REQUIRE(runUntil(party, 600, [&] { return party.host_driver->lastResume().has_value(); }));
  CHECK(*party.host_driver->lastResume() == pause_frame);
  REQUIRE(runUntil(party, 3000, [&] {
    for (const auto& d : party.peer_drivers) {
      if (d->trail().size() < pause_frame + 600) return false;
    }
    return true;
  }));
  for (const auto& d : party.peer_drivers) CHECK(d->state() == SessionState::running);
  checkInStepFrom(party, pause_frame);
}

TEST_CASE("net_sim_fake lan (#167 B3): a rejoin on a closed connection is refused") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(83, "lan", 2, opts);
  party.runFrames(300);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  auto p = std::make_unique<Process>(party.net);
  p->endpoint.connect(party.host->socket.address(), party.host_public, party.net.now());
  std::optional<ConnectionId> side;
  for (int t = 0; t < 300 && !side; ++t) {
    party.tick();
    p->endpoint.poll(party.net.now());
    for (const auto& c : party.host_driver->takeIncoming()) {
      if (c.remote == p->socket.address()) side = c.id;
    }
  }
  REQUIRE(side);
  party.host->endpoint.close(*side, CloseReason::normal);  // gone at the endpoint's next poll
  REQUIRE(runUntil(party, 60, [&] { return party.host->endpoint.connection(*side) == nullptr; }));
  CHECK_FALSE(party.host_driver->rejoin(PeerId{1}, *side, JoinKind::private_room));
  CHECK(party.host_driver->syncing() == 0);
  CHECK(party.host_driver->lostSeats() == 0b0010);
  // A real rejoin still works.
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  REQUIRE(runUntil(party, 600, [&] { return party.host_driver->lastResume().has_value(); }));
}

TEST_CASE("net_sim_fake lan (#167 B3): a syncing peer whose connection is gone is lost, not skipped") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(85, "lan", 2, opts);
  party.runFrames(300);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  REQUIRE(party.rejoin(0, JoinKind::private_room));
  REQUIRE(party.host_driver->syncing() == 1);
  party.host->endpoint.close(party.host_conns.at(1), CloseReason::normal);  // under the driver
  REQUIRE(runUntil(party, 60, [&] { return party.host_driver->syncing() == 0; }));
  CHECK(party.host_driver->lostSeats() == 0b0010);
  CHECK(party.host_driver->state() == SessionState::paused);
  CHECK_FALSE(party.host_driver->lastResume());
}

TEST_CASE("net_sim_fake lan (#167 A3): a rejoiner that gets End before it synced ends as host_ended") {
  PartyOptions opts;
  opts.recovery = true;
  Party party(87, "lan", 2, opts);
  party.runFrames(400);
  party.peer_drivers[0]->leave();
  REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
  REQUIRE(party.rejoin(0, JoinKind::public_room));  // re-simulates: syncing for a while
  REQUIRE(party.host_driver->endSession());
  REQUIRE(runUntil(party, 600, [&] { return party.peer_drivers[0]->state() == SessionState::ended; }));
  CHECK(party.peer_drivers[0]->endReason() == EndReason::host_ended);
}

TEST_CASE("net_sim_fake lan (#167 A4): a rejoiner refuses a second input log or a second trail") {
  for (const bool trail : {false, true}) {
    CAPTURE(trail);
    PartyOptions opts;
    opts.recovery = true;
    Party party(89, "lan", 2, opts);
    party.runFrames(100);
    HostileRejoin r(party, JoinKind::public_room);
    const std::uint64_t f = 130;
    const auto raw = trail ? encodeTrail({}, {}, f) : encodeInputLog(blankFrames(f));
    const auto kind = trail ? TransferKind::trail : TransferKind::input_log;
    sendObject(party.host->endpoint, r.host_side,
               makeTransfer(1, kind, TransferPurpose::rejoin, f, party.identity, raw, party.compressor));
    r.ticks(30);
    REQUIRE(r.driver->state() != SessionState::ended);  // the first is fine
    sendObject(party.host->endpoint, r.host_side,
               makeTransfer(2, kind, TransferPurpose::rejoin, f, party.identity, raw, party.compressor));
    r.ticks(30);
    CHECK(r.driver->state() == SessionState::ended);
    CHECK(r.driver->endReason() == EndReason::host_values);
  }
}

TEST_CASE("net_sim_fake lan (#167 A7): a recovery state is refused without a Desync") {
  for (const bool paused : {false, true}) {
    CAPTURE(paused);
    PartyOptions opts;
    opts.recovery = true;
    Party party(91, "lan", 2, opts);
    party.runFrames(200);
    PeerDriver& peer = *party.peer_drivers[0];
    Endpoint& host = party.host->endpoint;
    const ConnectionId to = party.host_conns.at(1);
    if (paused) {  // paused, but for a lost peer
      REQUIRE(host.sendReliable(to, type(MsgType::pause),
                                encodePause(Pause{PauseReason::peer_lost, 0b0100, peer.core().nextFrame() + 20}), true));
      REQUIRE(runUntil(party, 60, [&] { return peer.state() == SessionState::paused; }));
    }
    REQUIRE(host.sendReliable(to, type(RecoveryMsg::transfer_begin),
                              encodeTransferBegin(stateFor(party, 1, peer.core().nextFrame() + 20).header), true));
    party.ticks(30);
    CHECK(peer.state() == SessionState::ended);
    CHECK(peer.endReason() == EndReason::host_values);
  }
}

TEST_CASE("net_sim_fake lan (#167 A7): a recovery state past next + D + 64 + 120 is refused") {
  for (const bool past : {false, true}) {
    CAPTURE(past);
    PartyOptions opts;
    opts.recovery = true;
    Party party(93, "lan", 2, opts);
    party.runFrames(200);
    PeerDriver& peer = *party.peer_drivers[0];
    Endpoint& host = party.host->endpoint;
    const ConnectionId to = party.host_conns.at(1);
    REQUIRE(host.sendReliable(to, type(MsgType::desync), encodeFrameHash(FrameHash{180, 1}), true));
    REQUIRE(runUntil(party, 60, [&] { return peer.state() == SessionState::paused; }));
    party.ticks(10);
    const std::uint64_t max_end =
        peer.core().nextFrame() + peer.core().schedule().current() + kInputWindowExtra + kCheckpointHoldFrames;
    const std::uint64_t frame = max_end + (past ? 1 : 0);
    // Its chunks never come: the peer that takes it waits for them.
    REQUIRE(host.sendReliable(to, type(RecoveryMsg::transfer_begin), encodeTransferBegin(stateFor(party, 1, frame).header),
                              true));
    party.ticks(30);
    if (past) {
      CHECK(peer.state() == SessionState::ended);
      CHECK(peer.endReason() == EndReason::host_values);
    } else {
      CHECK(peer.state() == SessionState::paused);
    }
  }
}

TEST_CASE("net_sim_fake lan (#167 A7): a Resume for another frame than the pause frame is malformed") {
  for (const std::int64_t off : {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1}}) {
    CAPTURE(off);
    PartyOptions opts;
    opts.recovery = true;
    Party party(95, "lan", 2, opts);
    party.runFrames(200);
    PeerDriver& peer = *party.peer_drivers[0];
    Endpoint& host = party.host->endpoint;
    const ConnectionId to = party.host_conns.at(1);
    const std::uint64_t f = peer.core().nextFrame() + 30;
    REQUIRE(host.sendReliable(to, type(MsgType::pause), encodePause(Pause{PauseReason::peer_lost, 0b0100, f}), true));
    REQUIRE(runUntil(party, 120, [&] { return peer.state() == SessionState::paused && peer.core().nextFrame() == f; }));
    REQUIRE(host.sendReliable(to, type(RecoveryMsg::resume), encodeResume(static_cast<std::uint64_t>(static_cast<std::int64_t>(f) + off)),
                              true));
    party.ticks(30);
    if (off == 0) {
      CHECK(peer.state() == SessionState::running);
    } else {
      CHECK(peer.state() == SessionState::ended);
      CHECK(peer.endReason() == EndReason::malformed);
    }
  }
}

TEST_CASE("net_sim_fake lan (#189): a state from another module is refused with the runtime unchanged") {
  PartyOptions opts;
  opts.recovery = true;
  opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
  opts.diverge_until = 155;  // one that the host's state would fix
  Party party(101, "lan", 2, opts);
  StateIdentity other = party.identity;
  other.module_sha256[31] ^= 1;
  PeerDriver& peer = *party.peer_drivers[1];
  peer.enableRecovery(PeerRecovery{other, &party.compressor, JoinKind::private_room, false, 600, {}});
  Process& proc = *party.peers[1];
  REQUIRE(runUntil(party, 3000, [&] { return peer.state() == SessionState::ended; }));
  CHECK(peer.endReason() == EndReason::host_values);
  // Still at the last frame it stepped, with its own diverged state.
  REQUIRE(peer.trail().size() > 155);
  CHECK(proc.runtime.stateHash() == peer.trail().back());
  CHECK(peer.trail().back() != party.host_driver->trail()[peer.trail().size() - 1]);
  CHECK_FALSE(static_cast<DivergingStepper&>(*proc.custom).loaded);
  // It left; the peers with the host's module took the state.
  party.ticks(60);
  CHECK(party.host_driver->recoveries() == 1);
  CHECK(party.host_driver->syncing() == 0);
  CHECK(party.peer_drivers[0]->awaitingResume().has_value());
  CHECK(party.peer_drivers[2]->awaitingResume().has_value());
}

TEST_CASE("net_sim_fake lan (#189): a returning player refuses another module's state on its header alone") {
  for (const int change : {0, 1, 2}) {  // the host's module, another one, none
    CAPTURE(change);
    PartyOptions opts;
    opts.recovery = true;
    Party party(103, "lan", 2, opts);
    party.runFrames(100);
    HostileRejoin r(party, JoinKind::private_room);
    const std::uint64_t before = r.proc->runtime.stateHash();
    TransferBegin h = stateFor(party, 1, 50).header;
    h.purpose = TransferPurpose::rejoin;
    if (change == 1) h.module_sha256[0] ^= 1;
    if (change == 2) h.module_sha256 = {};
    // No chunk ever follows: the peer that takes the header waits for them.
    REQUIRE(party.host->endpoint.sendReliable(r.host_side, type(RecoveryMsg::transfer_begin), encodeTransferBegin(h), true));
    r.ticks(30);
    CHECK(r.proc->runtime.stateHash() == before);
    if (change == 0) {
      CHECK(r.driver->state() != SessionState::ended);
    } else {
      CHECK(r.driver->state() == SessionState::ended);
      CHECK(r.driver->endReason() == (change == 1 ? EndReason::host_values : EndReason::malformed));
    }
  }
}

TEST_CASE("net_sim_fake lan (#212): a host whose saveState() gives no data ends on a desync and refuses a rejoin") {
  {
    PartyOptions opts;
    opts.recovery = true;
    opts.host_saves_nothing = true;
    opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
    opts.diverge_until = 155;  // one that a recovery would fix
    Party party(105, "lan", 2, opts);
    REQUIRE(runUntil(party, 3000, [&] { return party.host_driver->state() == SessionState::ended; }));
    CHECK(party.host_driver->endReason() == EndReason::desync);
    CHECK(party.host_driver->recoveries() == 0);
    CHECK(party.host_driver->syncing() == 0);
  }
  {
    PartyOptions opts;
    opts.recovery = true;
    opts.host_saves_nothing = true;
    Party party(107, "lan", 2, opts);
    party.runFrames(300);
    party.peer_drivers[0]->leave();
    REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
    CHECK_FALSE(party.rejoin(0, JoinKind::private_room));
    CHECK(party.host_driver->syncing() == 0);
    // A public player needs no state, so it still comes back.
    CHECK(party.rejoin(0, JoinKind::public_room));
    REQUIRE(runUntil(party, 600, [&] { return party.host_driver->lastResume().has_value(); }));
    CHECK(party.host_driver->state() == SessionState::running);
  }
}

TEST_CASE("net_sim_fake lan (#167 A8): past max_transfer_frame a rejoin is refused and a desync ends") {
  {
    PartyOptions opts;
    opts.recovery = true;
    opts.max_transfer_frame = 250;
    Party party(97, "lan", 2, opts);
    party.runFrames(300);
    party.peer_drivers[0]->leave();
    REQUIRE(runUntil(party, 120, [&] { return party.host_driver->state() == SessionState::paused; }));
    CHECK_FALSE(party.rejoin(0, JoinKind::private_room));
    CHECK(party.host_driver->syncing() == 0);
  }
  {
    PartyOptions opts;
    opts.recovery = true;
    opts.max_transfer_frame = 100;
    opts.diverge = std::pair<std::size_t, std::uint64_t>{1, 150};
    opts.diverge_until = 155;  // one that a recovery would fix
    Party party(99, "lan", 2, opts);
    REQUIRE(runUntil(party, 3000, [&] { return party.host_driver->state() == SessionState::ended; }));
    CHECK(party.host_driver->endReason() == EndReason::desync);
    CHECK(party.host_driver->recoveries() == 0);
  }
}

TEST_CASE("net_sim_fake lan (#167 B2): the host waits at a shrinking delay until every peer holds it") {
  PartyOptions opts;
  opts.spectator = 2;  // sends no inputs, so only the gate can hold the host for it
  Party party(101, "lan", 15, opts);
  party.runFrames(300);
  const SimTime start = party.net.now();
  party.net.addLinkOutage(party.host->ep, party.peers[2]->ep, start, start + 2 * kSecond);
  const std::uint64_t next = party.host_driver->core().nextFrame();
  REQUIRE(party.host_driver->changeInputDelay(2));
  const auto gate = party.host_driver->core().delayGate();
  REQUIRE(gate);
  CHECK(*gate == next + 15 + kDelayChangeLead - 15);  // E - D_old
  party.ticks(90);
  CHECK(party.host_driver->core().nextFrame() == *gate);
  REQUIRE(runUntil(party, 600, [&] { return !party.host_driver->core().delayGate(); }));
  party.runFrames(*gate + 600);
  CHECK(party.host_driver->state() == SessionState::running);
  for (const auto& d : party.peer_drivers) {
    CHECK(d->state() == SessionState::running);
    REQUIRE(d->trail().size() >= *gate + 300);
    CHECK(std::equal(d->trail().begin(), d->trail().begin() + static_cast<std::ptrdiff_t>(*gate + 300),
                     party.host_driver->trail().begin()));
  }
}

TEST_CASE("net_sim_fake lan (#167 A7): after a load, a Resume for another frame than the state's is malformed") {
  for (const std::int64_t off : {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1}}) {
    CAPTURE(off);
    PartyOptions opts;
    opts.recovery = true;
    Party party(103, "lan", 2, opts);
    party.runFrames(200);
    PeerDriver& peer = *party.peer_drivers[0];
    Endpoint& host = party.host->endpoint;
    const ConnectionId to = party.host_conns.at(1);
    REQUIRE(host.sendReliable(to, type(MsgType::desync), encodeFrameHash(FrameHash{180, 1}), true));
    REQUIRE(runUntil(party, 60, [&] { return peer.state() == SessionState::paused; }));
    // The host's own state, for the frame it holds: the peer loads it.
    const std::uint64_t f = party.host->runtime.saveState().frame;
    REQUIRE(f >= peer.core().nextFrame());
    // The state, then at once the Resume: both reach the peer before the real host can react to
    // its Synced.
    sendObject(host, to, stateFor(party, 1, f));
    REQUIRE(host.sendReliable(to, type(RecoveryMsg::resume),
                              encodeResume(static_cast<std::uint64_t>(static_cast<std::int64_t>(f) + off)), true));
    REQUIRE(runUntil(party, 60, [&] { return peer.state() != SessionState::paused; }));
    if (off == 0) {
      CHECK(peer.state() == SessionState::running);
      CHECK(peer.core().nextFrame() >= f);
    } else {
      CHECK(peer.state() == SessionState::ended);
      CHECK(peer.endReason() == EndReason::malformed);
    }
  }
}

TEST_CASE("net_sim_fake lan (#168): RejoinAccepted comes once, to a rejoiner, before its transfers") {
  PartyOptions opts;
  opts.recovery = true;
  SUBCASE("a transfer before it is malformed") {
    Party party(93, "lan", 2, opts);
    party.runFrames(100);
    HostileRejoin r(party, JoinKind::public_room, false);
    sendObject(party.host->endpoint, r.host_side,
               makeTransfer(1, TransferKind::input_log, TransferPurpose::rejoin, 130, party.identity,
                            encodeInputLog(blankFrames(130)), party.compressor));
    r.ticks(30);
    CHECK(r.driver->endReason() == EndReason::malformed);
    CHECK_FALSE(r.driver->rejoinAccepted());
  }
  SUBCASE("a second one is malformed") {
    Party party(93, "lan", 2, opts);
    party.runFrames(100);
    HostileRejoin r(party, JoinKind::public_room);
    r.ticks(10);
    REQUIRE(r.driver->rejoinAccepted());
    REQUIRE(r.driver->state() != SessionState::ended);
    REQUIRE(party.host->endpoint.sendReliable(r.host_side, type(RecoveryMsg::rejoin_accepted),
                                              encodeRejoinAccepted(RejoinAccepted{party.input_delay, 0, 0}), true));
    r.ticks(30);
    CHECK(r.driver->endReason() == EndReason::malformed);
  }
  SUBCASE("one to a peer that is not rejoining is malformed") {
    Party party(93, "lan", 2, opts);
    party.runFrames(100);
    REQUIRE(party.host->endpoint.sendReliable(party.host_conns.at(1), type(RecoveryMsg::rejoin_accepted),
                                              encodeRejoinAccepted(RejoinAccepted{party.input_delay, 0, 0}), true));
    REQUIRE(runUntil(party, 60, [&] { return party.peer_drivers[0]->state() == SessionState::ended; }));
    CHECK(party.peer_drivers[0]->endReason() == EndReason::malformed);
  }
  SUBCASE("it sets the rejoiner's schedule, pending change included") {
    Party party(93, "lan", 2, opts);
    party.runFrames(100);
    HostileRejoin r(party, JoinKind::public_room, false);
    REQUIRE(party.host->endpoint.sendReliable(r.host_side, type(RecoveryMsg::rejoin_accepted),
                                              encodeRejoinAccepted(RejoinAccepted{7, 11, 500}), true));
    r.ticks(10);
    REQUIRE(r.driver->rejoinAccepted());
    CHECK(r.driver->core().schedule().delayFor(499) == 7);
    CHECK(r.driver->core().schedule().delayFor(500) == 11);
  }
}

TEST_CASE("RejoinAccepted round-trips and rejects anything else") {
  const RejoinAccepted a{4, 9, 1234};
  CHECK(decodeRejoinAccepted(encodeRejoinAccepted(a)) == a);
  CHECK(decodeRejoinAccepted(encodeRejoinAccepted(RejoinAccepted{15, 0, 0})) == RejoinAccepted{15, 0, 0});
  CHECK_FALSE(decodeRejoinAccepted(encodeRejoinAccepted(RejoinAccepted{1, 0, 0})));     // delay below 2
  CHECK_FALSE(decodeRejoinAccepted(encodeRejoinAccepted(RejoinAccepted{16, 0, 0})));    // above 15
  CHECK_FALSE(decodeRejoinAccepted(encodeRejoinAccepted(RejoinAccepted{4, 16, 9})));    // pending above 15
  CHECK_FALSE(decodeRejoinAccepted(encodeRejoinAccepted(RejoinAccepted{4, 0, 9})));     // no change, a frame
  CHECK_FALSE(decodeRejoinAccepted(encodeRejoinAccepted(RejoinAccepted{4, 9, 0})));     // a change, no frame
  auto body = encodeRejoinAccepted(a);
  CHECK(body.size() == 10);
  body.push_back(std::byte{0});
  CHECK_FALSE(decodeRejoinAccepted(body));
  CHECK_FALSE(decodeRejoinAccepted(std::span(body).first(9)));
}
