// read_status() against the real lockstep drivers, over the network simulator with FakeRuntime.

#include <doctest/doctest.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "mpt/net/crypto/noise.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/net/lobby/session_gate.h"
#include "mpt/net/lockstep/session.h"
#include "mpt/net/sim/network_sim.h"
#include "mpt/ui/model/net_overlay.h"
#include "mpt/ui/model/net_status.h"
#include "support/fake_runtime.h"

using namespace mpt;
using namespace mpt::net;
using namespace mpt::net::lockstep;

namespace {

constexpr std::uint64_t kTickUs = 16'667;

struct Pc {
  sim::EndpointId id;
  SimSocket socket;
  Endpoint endpoint;
  mpt::test::FakeRuntime runtime;
  RuntimeStepper stepper{runtime};
  explicit Pc(sim::NetworkSim& net) : id(net.addEndpoint()), socket(net, id), endpoint(socket) {
    VerifiedDump dump;
    dump.title = TitleId::mp4;
    RuntimeConfig config;
    config.seed = 7;
    REQUIRE(runtime.boot(dump, config).ok());
  }
};

// A host (seat 1) and two peers (seats 2 and 3); seat 4 is a CPU.
struct Room {
  sim::NetworkSim net{20261223};
  Pc host{net};
  std::vector<std::unique_ptr<Pc>> pcs;
  SeatTable seats;
  std::map<PeerId, ConnectionId> conns;
  std::vector<ConnectionId> to_host;
  std::unique_ptr<HostDriver> hd;
  std::vector<std::unique_ptr<PeerDriver>> pd;
  std::vector<bool> on = {true, true};
  ui::NetSetup setup;

  Room() {
    REQUIRE(crypto::initialize());
    net.setDefaultProfile(*sim::profileByName("o6"));
    const auto keys = crypto::generateKeyPair();
    host.endpoint.listen(keys);
    seats[0] = Seat{SeatKind::human, kHostPeer};
    seats[1] = Seat{SeatKind::human, PeerId{1}};
    seats[2] = Seat{SeatKind::human, PeerId{2}};
    seats[3] = Seat{SeatKind::cpu, kHostPeer};
    for (int i = 0; i < 2; ++i) {
      pcs.push_back(std::make_unique<Pc>(net));
      to_host.push_back(pcs.back()->endpoint.connect(host.socket.address(), keys.public_key, net.now()));
    }
    for (int t = 0; t < 300 && conns.size() < 2; ++t) {
      net.advanceBy(kTickUs);
      for (const auto& e : host.endpoint.poll(net.now())) {
        const auto* c = std::get_if<EvConnected>(&e);
        for (std::size_t i = 0; c && i < 2; ++i)
          if (c->remote == pcs[i]->socket.address()) conns[static_cast<PeerId>(i + 1)] = c->id;
      }
      for (auto& p : pcs) p->endpoint.poll(net.now());
    }
    REQUIRE(conns.size() == 2);
    const auto pads = [](std::uint64_t) { return Pads{}; };
    hd = std::make_unique<HostDriver>(host.endpoint, seats, conns, std::uint8_t{12}, host.stepper, pads);
    for (std::size_t i = 0; i < 2; ++i)
      pd.push_back(std::make_unique<PeerDriver>(pcs[i]->endpoint, to_host[i], seats, static_cast<PeerId>(i + 1), std::uint8_t{12},
                                                pcs[i]->stepper, pads));
  }
  void ticks(int n) {
    for (int t = 0; t < n; ++t) {
      net.advanceBy(kTickUs);
      hd->tick(net.now());
      for (std::size_t i = 0; i < 2; ++i)
        if (on[i]) pd[i]->tick(net.now());
    }
  }
  ui::NetStatus host_status() { return ui::read_status(*hd, host.endpoint, seats, conns, setup, net.now()); }
  ui::NetStatus peer_status(std::size_t i) {
    return ui::read_status(*pd[i], pcs[i]->endpoint, to_host[i], seats, setup, net.now());
  }
};

}  // namespace

TEST_CASE("net status: a running game, a late player, a lost one, and the end") {
  Room room;
  room.ticks(180);
  ui::NetStatus h = room.host_status();
  CHECK(h.role == ui::NetRole::host);
  CHECK(h.state == SessionState::running);
  CHECK(h.input_delay == 12);
  REQUIRE(h.links.size() == 2);
  CHECK(h.links[0].seats == 0b0010);
  CHECK(h.links[1].seats == 0b0100);
  REQUIRE(h.links[0].ping_ms);
  CHECK(*h.links[0].ping_ms > 100);  // o6: 150 ms and jitter
  CHECK(*h.links[0].ping_ms < 260);
  CHECK(h.links[0].silent_us < 500'000);
  ui::NetStatus p = room.peer_status(0);
  CHECK(p.role == ui::NetRole::peer);
  CHECK(p.next_frame > 60);
  REQUIRE(p.links.size() == 1);
  CHECK(p.links[0].seats == 0b0001);

  // Player 3's PC hangs.
  ui::NetOverlay host_view;
  ui::NetOverlay peer_view;
  room.on[1] = false;
  for (int i = 0; i < 180; ++i) {
    room.ticks(1);
    host_view.update(room.host_status(), room.net.now());
    peer_view.update(room.peer_status(0), room.net.now());
  }
  CHECK(host_view.view().note.find("Waiting for Player 3.") == 0);
  CHECK(peer_view.view().note.find("Waiting for the other players.") == 0);
  room.ticks(600);
  h = room.host_status();
  CHECK(h.state == SessionState::paused);
  CHECK(h.cause == PauseCause::peer_lost);
  CHECK(h.lost_seats == 0b0100);
  CHECK(h.links.size() == 1);
  p = room.peer_status(0);
  CHECK(p.state == SessionState::paused);
  CHECK(p.lost_seats == 0b0100);
  CHECK_FALSE(p.rejoining);

  room.hd->endSession();
  room.ticks(120);
  CHECK(room.host_status().end == EndReason::host_ended);
  p = room.peer_status(0);
  CHECK(p.end == EndReason::host_ended);
  CHECK(p.links.empty());
}

TEST_CASE("net status: reading changes nothing in the game") {
  Room plain;
  Room read;
  for (int i = 0; i < 300; ++i) {
    plain.ticks(1);
    read.ticks(1);
    read.host_status();
    read.peer_status(0);
  }
  CHECK(plain.hd->trail().size() > 200);
  CHECK(plain.hd->trail() == read.hd->trail());
  CHECK(plain.pd[0]->trail() == read.pd[0]->trail());
}

TEST_CASE("net status: a player who comes back is catching up until its first go") {
  Room room;
  room.ticks(60);
  room.setup.rejoining = true;
  CHECK_FALSE(room.peer_status(0).rejoining);  // it plays
  PeerRecovery recovery;
  recovery.rejoining = true;
  PeerDriver back(room.pcs[1]->endpoint, room.to_host[1], room.seats, PeerId{2}, 12, room.pcs[1]->stepper,
                  [](std::uint64_t) { return Pads{}; });
  back.enableRecovery(recovery);
  CHECK(ui::read_status(back, room.pcs[1]->endpoint, room.to_host[1], room.seats, room.setup, room.net.now()).rejoining);
}

TEST_CASE("net status: the host's reason for not taking a player back") {
  Room room;
  room.setup.rejoining = true;
  PeerRecovery recovery;
  recovery.rejoining = true;
  recovery.refusal = lobby::rejoinRefusal();
  PeerDriver back(room.pcs[1]->endpoint, room.to_host[1], room.seats, PeerId{2}, 12, room.pcs[1]->stepper,
                  [](std::uint64_t) { return Pads{}; });
  back.enableRecovery(recovery);
  const auto status = [&] {
    return ui::read_status(back, room.pcs[1]->endpoint, room.to_host[1], room.seats, room.setup, room.net.now());
  };
  CHECK_FALSE(status().refusal);
  REQUIRE(room.host.endpoint.sendReliable(room.conns.at(PeerId{2}), recovery.refusal.type,
                                          lobby::encodeRefuse({lobby::RefuseReason::banned, {}}), true));
  for (int t = 0; t < 60; ++t) {
    room.net.advanceBy(kTickUs);
    room.host.endpoint.poll(room.net.now());
    back.tick(room.net.now());
  }
  CHECK(status().end == EndReason::refused);
  CHECK(status().refusal == static_cast<std::uint8_t>(lobby::RefuseReason::banned));
}
