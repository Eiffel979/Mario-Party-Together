#pragma once

// This PC's own addresses, for the LAN candidates (ADR 0015 §4.1, amendment for P2-60, item 3) and
// the direct invite. They are personal data: never log them.

#include <cstdint>
#include <span>
#include <vector>

#include "mpt/net/address.h"

namespace mpt::net {

// What the system says about one network adapter.
struct LocalInterface {
  std::vector<NetAddress> addresses;  // ports and scope ids are not used
  bool up = false;
  bool loopback = false;
  bool physical = false;     // a real network card, not a VPN's or a virtual machine's
  bool has_gateway = false;  // it leads to a router
  std::uint32_t metric = 0;  // the system prefers the lower one
};

// The addresses another PC can use, without ports and each one once: of interfaces that are up, no
// loopback, no link-local. The best guess for the home network comes first: a real card that leads
// to a router, then another interface that does, then a real card without one, then the rest (most
// VPNs and virtual adapters). Within each of these IPv4 comes first, then the lower metric.
std::vector<NetAddress> orderLanAddresses(std::span<const LocalInterface> interfaces);

// The same for this PC as it is now. Asks the system, which takes a few milliseconds: not for every
// tick. Empty if there is no network, or if the system does not answer.
std::vector<NetAddress> listLanAddresses();

}  // namespace mpt::net
