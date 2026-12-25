#pragma once

// Two PCs connected over the network simulator, for tests of the shell's online game: one side
// becomes an OnlineGame, the other a bare lockstep driver over its own FakeRuntime, because a
// process can hold one Session per title (ADR 0002 rule 10).
// Seat 0 is the host's, seat 1 the peer's, seats 2 and 3 are CPUs, unless a test changes them.

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "../shell/fake_title.h"
#include "fake_runtime.h"
#include "mpt/net/sim/network_sim.h"
#include "online_game.h"

namespace mpt::test {

inline constexpr std::uint64_t kRoomSeed = 0x1234;
// The o2 profile's 100 ms round trip with its jitter needs this much; with less the host waits.
inline constexpr std::uint8_t kRoomDelay = 11;

// Remembers the inputs that lockstep confirmed.
struct RecordingStepper final : net::lockstep::IStepper {
  bool step(const InputFrame& inputs) override {
    frames.push_back(inputs);
    return inner.step(inputs);
  }
  std::uint64_t stateHash() override { return inner.stateHash(); }
  FakeRuntime runtime;
  net::lockstep::RuntimeStepper inner{runtime};
  std::vector<InputFrame> frames;
};

struct OnlineRoom {
  // `start_us`: the simulated time to begin at. Check ready() before use.
  explicit OnlineRoom(const char* profile = "lan", std::uint64_t start_us = 0, std::uint64_t step_us = 16'667) : sim(5) {
    if (!net::crypto::initialize()) return;
    sim.advanceBy(start_us);
    sim.setDefaultProfile(*net::sim::profileByName(profile));
    host_id = sim.addEndpoint();
    peer_id = sim.addEndpoint();
    host_socket = std::make_shared<net::SimSocket>(sim, host_id);
    peer_socket = std::make_shared<net::SimSocket>(sim, peer_id);
    host = std::make_unique<net::Endpoint>(*host_socket);
    peer = std::make_unique<net::Endpoint>(*peer_socket);
    keys = net::crypto::generateKeyPair();
    host->listen(keys);
    at_peer = peer->connect(host_socket->address(), keys.public_key, sim.now());
    bool host_up = false;
    bool peer_up = false;
    for (int i = 0; i < 600 && !(host_up && peer_up); ++i) {
      sim.advanceBy(step_us);
      for (const net::EndpointEvent& e : host->poll(sim.now())) {
        if (const auto* c = std::get_if<net::EvConnected>(&e)) {
          at_host = c->id;
          host_up = true;
        }
      }
      for (const net::EndpointEvent& e : peer->poll(sim.now())) {
        if (std::holds_alternative<net::EvConnected>(e)) peer_up = true;
      }
    }
    seats[0] = {net::lockstep::SeatKind::human, net::lockstep::kHostPeer};
    seats[1] = {net::lockstep::SeatKind::human, 1};
    seats[2] = {net::lockstep::SeatKind::cpu, net::lockstep::kHostPeer};
    seats[3] = {net::lockstep::SeatKind::cpu, net::lockstep::kHostPeer};
    RuntimeConfig config;
    config.seed = kRoomSeed;
    ready_ = other.runtime.boot(fake_shell_dump(), config).ok() && host_up && peer_up;
  }
  bool ready() const { return ready_; }

  shell::OnlineParts host_parts() {
    shell::OnlineParts p;
    p.resources = host_socket;
    p.endpoint = std::move(host);
    p.seats = seats;
    p.peers = {{1, at_host}};
    p.input_delay = kRoomDelay;
    return p;
  }
  shell::OnlineParts peer_parts() {
    shell::OnlineParts p;
    p.resources = peer_socket;
    p.endpoint = std::move(peer);
    p.seats = seats;
    p.peers = {{net::lockstep::kHostPeer, at_peer}};
    p.self = 1;
    p.input_delay = kRoomDelay;
    return p;
  }
  // The other PC's driver, over `other`.
  std::unique_ptr<net::lockstep::PeerDriver> peer_driver(net::lockstep::PadSource pads) {
    return std::make_unique<net::lockstep::PeerDriver>(*peer, at_peer, seats, 1, kRoomDelay, other, std::move(pads));
  }
  std::unique_ptr<net::lockstep::HostDriver> host_driver(net::lockstep::PadSource pads) {
    return std::make_unique<net::lockstep::HostDriver>(
        *host, seats, std::map<net::lockstep::PeerId, net::ConnectionId>{{1, at_host}}, kRoomDelay, other,
        std::move(pads));
  }

  net::sim::NetworkSim sim;
  net::sim::EndpointId host_id{};  // for outages
  net::sim::EndpointId peer_id{};
  net::crypto::KeyPair keys{};
  std::shared_ptr<net::SimSocket> host_socket;
  std::shared_ptr<net::SimSocket> peer_socket;
  std::unique_ptr<net::Endpoint> host;
  std::unique_ptr<net::Endpoint> peer;
  net::ConnectionId at_host = 0;
  net::ConnectionId at_peer = 0;
  net::lockstep::SeatTable seats{};
  RecordingStepper other;

 private:
  bool ready_ = false;
};

}  // namespace mpt::test
