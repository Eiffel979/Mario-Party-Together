#include "mpt/ui/model/net_status.h"

namespace mpt::ui {
namespace {

namespace ls = net::lockstep;

NetLink read_link(net::Endpoint& endpoint, net::ConnectionId id, std::uint8_t seats, std::uint64_t now_us) {
  NetLink link;
  link.seats = seats;
  if (const net::Connection* c = endpoint.connection(id)) {
    if (const auto rtt = c->link().smoothedRttUs()) link.ping_ms = static_cast<std::uint32_t>((*rtt + 500) / 1000);
    const std::uint64_t last = c->link().lastReceiveUs();
    link.silent_us = now_us > last ? now_us - last : 0;
  }
  return link;
}

}  // namespace

NetStatus read_status(const ls::HostDriver& driver, net::Endpoint& endpoint, const ls::SeatTable& seats,
                      const std::map<ls::PeerId, net::ConnectionId>& peers, const NetSetup& setup, std::uint64_t now_us) {
  NetStatus s;
  s.role = NetRole::host;
  s.state = driver.state();
  s.cause = driver.pauseCause();
  s.end = driver.endReason();
  s.next_frame = driver.core().nextFrame();
  s.input_delay = driver.core().schedule().delayFor(s.next_frame);
  s.frame_period_us = setup.frame_period_us;
  s.recovery = setup.recovery;
  s.syncing = driver.syncing();
  for (const auto& [peer, connection] : peers) {
    const std::uint8_t mask = ls::seatMaskOf(seats, peer);
    if (endpoint.connection(connection)) s.links.push_back(read_link(endpoint, connection, mask, now_us));
    // lostSeats() keeps seats whose player has come back; the core knows who takes part now. A
    // desync recovery leaves everyone in.
    if ((mask & driver.lostSeats()) != 0 && !driver.core().hasPeer(peer)) s.lost_seats = static_cast<std::uint8_t>(s.lost_seats | mask);
  }
  return s;
}

NetStatus read_status(const ls::PeerDriver& driver, net::Endpoint& endpoint, net::ConnectionId host, const ls::SeatTable& seats,
                      const NetSetup& setup, std::uint64_t now_us) {
  NetStatus s;
  s.role = NetRole::peer;
  s.state = driver.state();
  s.cause = driver.pauseCause();
  s.end = driver.endReason();
  s.next_frame = driver.core().nextFrame();
  s.input_delay = driver.core().schedule().delayFor(s.next_frame);
  s.frame_period_us = setup.frame_period_us;
  s.recovery = setup.recovery;
  // The driver does not say "rejoining" itself. Its ticks start with the first Resume.
  s.rejoining = setup.rejoining && driver.stats().ticks == 0;
  s.synced = driver.awaitingResume().has_value();
  s.lost_seats = driver.lostSeats();
  s.refusal = driver.refusal();
  if (endpoint.connection(host)) s.links.push_back(read_link(endpoint, host, ls::seatMaskOf(seats, ls::kHostPeer), now_us));
  return s;
}

}  // namespace mpt::ui
