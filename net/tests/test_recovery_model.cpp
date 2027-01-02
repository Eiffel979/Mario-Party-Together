// qa's randomized model of desync recovery and rejoin (review of #167), as a test.
//
// Each seed picks a link profile, one to three peers (sometimes one a spectator), private or
// public joins, a state size and an input delay. It then plays a session in which peers desync,
// leave, lose their link for a while (sometimes past the 10 s timeout) or one direction of it,
// freeze, and the host
// changes the input delay or ends the session. The app brings lost seated peers back, several at
// once. After a quiet tail every seated peer must be running in step with the host.
//
// Invariants, checked every tick:
//   - a Resume is never for a frame the host has not reached;
//   - every peer steps exactly the host's confirmed inputs, frame after frame, without a gap;
//   - an honest peer never ends as malformed, host_values, halted or resim_failed;
//   - the host recovers at most twice;
//   - the host never drops a seated peer for withholding acks (#156 A3);
//   - after End every peer ends;
//   - at the end, every seated peer runs, has stepped 600 frames past the quiet point, and its
//     trail matches the host's;
//   - the session never gets stuck.
//
// The default seeds run in about a minute in a Debug build. MPT_RECOVERY_MODEL_SEEDS=a-b runs the
// seeds from a to b - 1 instead (for runs by hand).

#include <doctest/doctest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "fake_runtime.h"
#include "mpt/net/lockstep/session.h"
#include "mpt/net/lockstep/zstd_compressor.h"
#include "mpt/net/sim/network_sim.h"

using namespace mpt;
using namespace mpt::net;
using namespace mpt::net::lockstep;
using namespace mpt::net::sim;

namespace {

constexpr std::uint64_t kTick = 16'667;

std::uint64_t mix(std::uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

// A seat's pads at local frame t; `salt` changes per driver, so a rejoined process samples anew.
Pads padsFor(std::uint64_t t, std::size_t seat, std::uint64_t salt) {
  Pads p{};
  const std::uint64_t x = mix(t * 131 + seat * 7 + salt * 1000003);
  p[seat].connected = 1;
  p[seat].buttons = ((x & 1) ? kButtonA : 0u) | ((x & 2) ? kButtonB : 0u);
  p[seat].stick_x = static_cast<std::int16_t>((x >> 8) % 30000);
  return p;
}

// FakeRuntime with a state padded to `padding` bytes (so transfers take many chunks), a log of
// what it stepped, and a one-shot poke that makes it diverge.
struct Stepper final : IStepper {
  explicit Stepper(std::size_t padding) {
    VerifiedDump dump;
    dump.title = TitleId::mp4;
    RuntimeConfig config;
    config.seed = 77;
    REQUIRE(runtime.boot(dump, config).ok());
    filler.resize(padding);
    std::uint64_t x = 5;
    for (auto& b : filler) {
      x = mix(x + 1);
      b = static_cast<std::byte>(x & 0xff);
    }
  }
  bool step(const InputFrame& in) override {
    log.push_back(in);
    InputFrame c = in;
    if (poke) {
      c.pads[2].stick_x = static_cast<std::int16_t>(c.pads[2].stick_x > 0 ? -30000 : 30000);
      poke = false;
    }
    runtime.stepFrame(c);
    return true;
  }
  std::uint64_t stateHash() override { return runtime.stateHash(); }
  std::optional<SaveState> saveState() override {
    auto s = runtime.saveState();
    s.data.insert(s.data.end(), filler.begin(), filler.end());
    return s;
  }
  bool loadState(const SaveState& s) override {
    if (s.data.size() < filler.size()) return false;
    SaveState t = s;
    t.data.resize(t.data.size() - filler.size());
    log.clear();
    return runtime.loadState(t).ok();
  }
  test::FakeRuntime runtime;
  std::vector<std::byte> filler;
  std::vector<InputFrame> log;  // what it stepped, newest last
  bool poke = false;
};

struct Proc {
  Proc(NetworkSim& net, std::size_t padding) : ep(net.addEndpoint()), socket(net, ep), endpoint(socket), stepper(padding) {}
  EndpointId ep;
  SimSocket socket;
  Endpoint endpoint;
  Stepper stepper;
};

struct Peer {
  std::unique_ptr<Proc> proc;
  std::unique_ptr<PeerDriver> driver;
  ConnectionId conn = 0;
  bool rejoined = false;
  std::uint64_t frozen_until = 0;
};

struct World {
  World(std::uint64_t seed, const LinkProfile& profile, std::size_t n, std::uint8_t delay, std::optional<std::size_t> spectator,
        const std::vector<JoinKind>& kinds, std::size_t padding)
      : net(seed), pad(padding) {
    net.setDefaultProfile(profile);
    host = std::make_unique<Proc>(net, pad);
    for (std::size_t i = 0; i < n; ++i) {
      Peer p;
      p.proc = std::make_unique<Proc>(net, pad);
      peers.push_back(std::move(p));
    }
    seats[0] = Seat{SeatKind::human, kHostPeer};
    for (std::size_t s = 1; s < kMaxPlayers; ++s) {
      const bool human = s <= n && !(spectator && *spectator == s - 1);
      seats[s] = human ? Seat{SeatKind::human, static_cast<PeerId>(s)} : Seat{SeatKind::cpu, kHostPeer};
    }
    const auto keys = crypto::generateKeyPair();
    host_public = keys.public_key;
    host->endpoint.listen(keys);
    std::map<PeerId, ConnectionId> host_conns;
    for (auto& p : peers) p.conn = p.proc->endpoint.connect(host->socket.address(), host_public, net.now());
    for (int t = 0; t < 900 && host_conns.size() < n; ++t) {
      net.advanceBy(kTick);
      for (const auto& e : host->endpoint.poll(net.now())) {
        if (const auto* c = std::get_if<EvConnected>(&e)) {
          for (std::size_t i = 0; i < n; ++i) {
            if (c->remote == peers[i].proc->socket.address()) host_conns[static_cast<PeerId>(i + 1)] = c->id;
          }
        }
      }
      for (auto& p : peers) p.proc->endpoint.poll(net.now());
    }
    if (host_conns.size() < n) return;  // never on the profiles used; such a seed checks nothing
    start_delay = delay;
    host_driver = std::make_unique<HostDriver>(host->endpoint, seats, host_conns, delay, host->stepper,
                                               [](std::uint64_t t) { return padsFor(t, 0, 0); });
    identity.build_id.fill(9);
    identity.module_sha256.fill(10);
    identity.platform = 1;
    identity.title = TitleId::mp4;
    identity.state_format_version = host->stepper.runtime.saveState().format_version;
    identity.state_raw_cap = 64u << 20;
    HostRecovery hr{identity, &compressor, {}};
    for (std::size_t i = 0; i < n; ++i) hr.join_kinds[static_cast<PeerId>(i + 1)] = kinds[i];
    host_driver->enableRecovery(hr);
    for (std::size_t i = 0; i < n; ++i) {
      peers[i].driver = makeDriver(i, *peers[i].proc, peers[i].conn, delay);
      peers[i].driver->enableRecovery(PeerRecovery{identity, &compressor, kinds[i], false, 600, {}});
    }
  }

  std::unique_ptr<PeerDriver> makeDriver(std::size_t i, Proc& p, ConnectionId conn, std::uint8_t delay) {
    const std::uint64_t salt = ++salts;
    return std::make_unique<PeerDriver>(p.endpoint, conn, seats, static_cast<PeerId>(i + 1), delay, p.stepper,
                                        [i, salt](std::uint64_t t) { return padsFor(t, i + 1, salt); });
  }

  void tick() {
    net.advanceBy(kTick);
    host_driver->tick(net.now());
    for (auto& p : peers) {
      if (p.driver && net.now() >= p.frozen_until) p.driver->tick(net.now());
    }
  }
  bool seated(std::size_t i) const { return seatMaskOf(seats, static_cast<PeerId>(i + 1)) != 0; }

  NetworkSim net;
  std::size_t pad;
  std::unique_ptr<Proc> host;
  std::unique_ptr<HostDriver> host_driver;
  std::uint8_t start_delay = 0;  // the session's first input delay
  std::vector<Peer> peers;
  std::vector<Peer> gone;  // replaced by a rejoin; kept alive, their drivers are not ticked
  SeatTable seats;
  crypto::Key32 host_public{};
  ZstdCompressor compressor;
  StateIdentity identity;
  std::uint64_t salts = 0;
};

bool honest(EndReason r) {
  return r != EndReason::malformed && r != EndReason::host_values && r != EndReason::halted &&
         r != EndReason::resim_failed;
}

// Runs one seed. nullopt if every invariant held, else what broke, with the seed and the state.
// `profile_out` gets the link profile the seed picked.
std::optional<std::string> runSeed(std::uint64_t seed, std::string& profile_out) {
  std::mt19937_64 rng(seed);
  auto rnd = [&](std::uint64_t n) { return rng() % n; };
  const char* profiles[] = {"perfect", "lan", "o2", "o6", "bad"};
  const char* profile = profiles[rnd(5)];
  profile_out = profile;
  const std::size_t n = 1 + rnd(3);
  std::optional<std::size_t> spectator;
  if (n > 1 && rnd(4) == 0) spectator = n - 1;
  std::vector<JoinKind> kinds;
  const bool all_private = rnd(4) != 0;
  for (std::size_t i = 0; i < n; ++i) {
    kinds.push_back(all_private || rnd(2) ? JoinKind::private_room : JoinKind::public_room);
  }
  const std::size_t pad = rnd(3) == 0 ? 100000 + rnd(400000) : rnd(3000);
  const auto delay = static_cast<std::uint8_t>(2 + rnd(14));
  World w(seed, *profileByName(profile), n, delay, spectator, kinds, pad);
  if (!w.host_driver) return std::nullopt;

  auto fail = [&](const std::string& what) {
    char head[256];
    std::snprintf(head, sizeof head, "seed %llu (%s, %zu peers, spectator %d, state +%zu B, D %u): ",
                  static_cast<unsigned long long>(seed), profile, n, spectator ? static_cast<int>(*spectator) : -1, pad,
                  static_cast<unsigned>(delay));
    std::string out = head + what;
    char line[256];
    std::snprintf(line, sizeof line, "\n  host state %d cause %d next %llu syncing %zu recoveries %u",
                  static_cast<int>(w.host_driver->state()), static_cast<int>(w.host_driver->pauseCause()),
                  static_cast<unsigned long long>(w.host_driver->core().nextFrame()), w.host_driver->syncing(),
                  w.host_driver->recoveries());
    out += line;
    for (std::size_t i = 0; i < w.peers.size(); ++i) {
      const auto& d = *w.peers[i].driver;
      std::snprintf(line, sizeof line, "\n  peer %zu state %d end %d cause %d next %llu rejoined %d", i,
                    static_cast<int>(d.state()), static_cast<int>(d.endReason()), static_cast<int>(d.pauseCause()),
                    static_cast<unsigned long long>(d.core().nextFrame()), w.peers[i].rejoined ? 1 : 0);
      out += line;
    }
    return std::optional<std::string>(out);
  };

  struct Join {
    std::size_t i;
    Peer peer;
    JoinKind kind;
    int since;
  };
  std::vector<Join> joins;
  std::optional<std::uint64_t> last_resume;
  const int active = 2500 + static_cast<int>(rnd(2500));
  int after_end = 0;
  std::uint64_t quiet_from = 0;
  bool quiet_running = false;

  for (int t = 0; t < active + 14000; ++t) {
    if (t > 60 && t < active && w.host_driver->state() != SessionState::ended) {
      if (rnd(700) == 0) {
        auto& p = w.peers[rnd(n)];
        if (p.driver->state() == SessionState::running) p.proc->stepper.poke = true;  // a desync
      }
      if (rnd(900) == 0) {
        auto& p = w.peers[rnd(n)];
        if (p.driver->state() != SessionState::ended) p.driver->leave();
      }
      if (rnd(400) == 0) {
        const auto& p = w.peers[rnd(n)];
        // One draw per statement: C++ leaves the order of two calls in one expression open, so the
        // seeds would differ between builds (#171).
        const std::uint64_t seconds = rnd(3);
        const std::uint64_t ms = rnd(900);
        w.net.addEndpointOutage(p.proc->ep, w.net.now(), w.net.now() + seconds * kSecond + ms * 1000);
      }
      if (rnd(2500) == 0) {
        const auto& p = w.peers[rnd(n)];
        w.net.addEndpointOutage(p.proc->ep, w.net.now(), w.net.now() + 11 * kSecond);  // past the timeout
      }
      if (rnd(450) == 0) {  // one direction only: its datagrams, or the host's to it
        const auto& p = w.peers[rnd(n)];
        const bool from_peer = rnd(2) == 0;
        const std::uint64_t seconds = rnd(4);
        const std::uint64_t ms = rnd(900);
        const SimTime until = w.net.now() + seconds * kSecond + ms * 1000;
        if (from_peer) {
          w.net.addLinkOutage(p.proc->ep, w.host->ep, w.net.now(), until);
        } else {
          w.net.addLinkOutage(w.host->ep, p.proc->ep, w.net.now(), until);
        }
      }
      if (rnd(600) == 0) w.peers[rnd(n)].frozen_until = w.net.now() + rnd(2500) * 1000;
      if (rnd(250) == 0) (void)w.host_driver->changeInputDelay(static_cast<std::uint8_t>(2 + rnd(14)));
      if (rnd(9000) == 0) (void)w.host_driver->endSession();
    }
    w.tick();

    // The app brings lost seated peers back on new connections, several at once.
    if (w.host_driver->state() == SessionState::paused) {
      for (std::size_t i = 0; i < n; ++i) {
        if (!w.seated(i) || w.peers[i].driver->state() != SessionState::ended) continue;
        bool waiting = false;
        for (const auto& j : joins) waiting = waiting || j.i == i;
        if (waiting || rnd(20) != 0) continue;
        Join j{i, Peer{}, rnd(3) == 0 ? JoinKind::public_room : JoinKind::private_room, t};
        j.peer.proc = std::make_unique<Proc>(w.net, pad);
        j.peer.conn = j.peer.proc->endpoint.connect(w.host->socket.address(), w.host_public, w.net.now());
        joins.push_back(std::move(j));
      }
    }
    for (auto& j : joins) j.peer.proc->endpoint.poll(w.net.now());
    for (const auto& c : w.host_driver->takeIncoming()) {
      for (auto it = joins.begin(); it != joins.end(); ++it) {
        if (c.remote != it->peer.proc->socket.address()) continue;
        const std::size_t i = it->i;
        if (w.host_driver->rejoin(static_cast<PeerId>(i + 1), c.id, it->kind)) {
          // Built with the session's first delay: RejoinAccepted brings the schedule in force.
          it->peer.driver = w.makeDriver(i, *it->peer.proc, it->peer.conn, w.start_delay);
          it->peer.driver->enableRecovery(PeerRecovery{w.identity, &w.compressor, it->kind, true, 600, {}});
          it->peer.rejoined = true;
          w.gone.push_back(std::move(w.peers[i]));
          w.peers[i] = std::move(it->peer);
        } else {
          w.host->endpoint.close(c.id, CloseReason::normal);
        }
        joins.erase(it);
        break;
      }
    }
    std::erase_if(joins, [&](const Join& j) { return t - j.since > 900; });

    // Invariants.
    if (w.host_driver->lastResume() != last_resume) {
      last_resume = w.host_driver->lastResume();
      if (*last_resume > w.host_driver->core().nextFrame()) return fail("a Resume past the host's next frame");
    }
    const auto& confirmed = w.host_driver->core().confirmed();
    for (std::size_t i = 0; i < n; ++i) {
      const auto& p = w.peers[i];
      const auto& log = p.proc->stepper.log;
      if (!log.empty()) {
        const InputFrame& last = log.back();
        if (last.frame >= confirmed.size() || !(confirmed[static_cast<std::size_t>(last.frame)] == last)) {
          return fail("peer " + std::to_string(i) + " stepped other inputs than the host confirmed");
        }
        if (log.size() > 1 && log[log.size() - 2].frame + 1 != last.frame) {
          return fail("peer " + std::to_string(i) + " skipped a frame");
        }
      }
      if (p.driver->state() == SessionState::ended && !honest(p.driver->endReason())) {
        return fail("honest peer " + std::to_string(i) + " ended with reason " +
                    std::to_string(static_cast<int>(p.driver->endReason())));
      }
    }
    if (w.host_driver->recoveries() > HostDriver::kMaxRecoveries) return fail("more than two recoveries");
    if (w.host_driver->stats().stalled_peers != 0 && !spectator) return fail("a seated peer dropped as stalled");
    if (w.host_driver->state() == SessionState::ended) {
      bool all = true;
      for (const auto& p : w.peers) all = all && p.driver->state() == SessionState::ended;
      if (all) return std::nullopt;
      if (++after_end > 1500) return fail("a peer has not ended 25 s after End");
      continue;
    }
    if (t >= active) {
      if (w.host_driver->state() != SessionState::running) {
        quiet_running = false;
        continue;
      }
      if (!quiet_running) {
        quiet_running = true;
        quiet_from = w.host_driver->core().nextFrame();
      }
      if (w.host_driver->core().nextFrame() <= quiet_from + 900) continue;
      for (std::size_t i = 0; i < n; ++i) {
        if (!w.seated(i)) continue;  // spectators can lag (#156); not checked here
        const auto& d = *w.peers[i].driver;
        if (d.state() != SessionState::running) return fail("peer " + std::to_string(i) + " not running at the end");
        const auto& a = d.trail();
        const auto& b = w.host_driver->trail();
        if (a.size() < quiet_from + 600) return fail("peer " + std::to_string(i) + " behind at the end");
        for (std::size_t f = static_cast<std::size_t>(quiet_from) + 200; f < a.size() && f < b.size(); ++f) {
          if (a[f] != b[f]) return fail("peer " + std::to_string(i) + "'s trail differs at frame " + std::to_string(f));
        }
      }
      return std::nullopt;
    }
  }
  return fail("stuck: no quiet running end");
}

std::string seedRange() {
#ifdef _MSC_VER
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, "MPT_RECOVERY_MODEL_SEEDS") != 0 || value == nullptr) return {};
  std::string out(value);
  std::free(value);
  return out;
#else
  const char* value = std::getenv("MPT_RECOVERY_MODEL_SEEDS");
  return value ? value : "";
#endif
}

std::vector<std::uint64_t> seedsToRun() {
  if (const std::string range = seedRange(); !range.empty()) {
    char* dash = nullptr;
    const std::uint64_t a = std::strtoull(range.c_str(), &dash, 10);
    const std::uint64_t b = dash && *dash == '-' ? std::strtoull(dash + 1, nullptr, 10) : a + 1;
    std::vector<std::uint64_t> out;
    for (std::uint64_t s = a; s < b; ++s) out.push_back(s);
    return out;
  }
  // Fixed seeds: each of these fails on 1557094 (the head qa reviewed) in Debug and in Release,
  // as host_values from a shrinking delay change or as malformed from a Pause overtaken by a
  // Resume or an End reaching an unsynced rejoiner. Every profile and peer count is among them.
  return {2, 14, 17, 20, 27, 34, 45, 47, 53, 64, 66, 67, 74, 78, 83, 84, 87, 88, 105, 125, 128};
}

}  // namespace

TEST_CASE("recovery_model: randomized desyncs, losses, rejoins and delay changes keep every peer in step") {
  REQUIRE(crypto::initialize());
  const auto seeds = seedsToRun();
  std::size_t failed = 0;
  std::map<std::string, std::size_t> per_profile;
  for (const std::uint64_t seed : seeds) {
    std::string profile;
    const auto err = runSeed(seed, profile);
    ++per_profile[profile];
    if (err) {
      ++failed;
      std::printf("recovery model FAILED %s\n", err->c_str());
      // The details are on the line above; doctest repeating them would print the dump twice.
      FAIL_CHECK("recovery model seed " << seed << " failed");
    }
  }
  // CI reads "recovery model FAILED seed N" and "recovery model: N seeds, M failed": keep both
  // beginnings; a failure's further lines are indented by two spaces.
  std::string profiles;
  for (const char* name : {"perfect", "lan", "o2", "o6", "bad"}) {
    profiles += (profiles.empty() ? "" : ", ") + std::string(name) + " " + std::to_string(per_profile[name]);
  }
  std::printf("recovery model: %zu seeds, %zu failed (%s)\n", seeds.size(), failed, profiles.c_str());
}
