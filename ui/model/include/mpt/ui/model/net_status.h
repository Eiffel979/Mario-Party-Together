#pragma once

// Reads a lockstep driver into the NetStatus that NetOverlay shows. Only reads: it calls no
// driver function that changes anything. Call it on the thread that ticks the driver, between
// ticks, and hand the copy to the UI.

#include <cstdint>
#include <map>

#include "mpt/net/endpoint.h"
#include "mpt/net/lockstep/session.h"
#include "mpt/ui/model/net_overlay.h"

namespace mpt::ui {

// What the driver does not tell, from the code that set it up.
struct NetSetup {
  std::uint64_t frame_period_us = 16'667;
  bool recovery = false;   // enableRecovery() was called, and the app can take a player back
  bool rejoining = false;  // peer: PeerRecovery::rejoining
};

// `peers`: each peer's connection now, a returned one's new connection. `now_us` is the network
// layer's time, as passed to tick().
NetStatus read_status(const net::lockstep::HostDriver& driver, net::Endpoint& endpoint, const net::lockstep::SeatTable& seats,
                      const std::map<net::lockstep::PeerId, net::ConnectionId>& peers, const NetSetup& setup, std::uint64_t now_us);
NetStatus read_status(const net::lockstep::PeerDriver& driver, net::Endpoint& endpoint, net::ConnectionId host,
                      const net::lockstep::SeatTable& seats, const NetSetup& setup, std::uint64_t now_us);

}  // namespace mpt::ui
