#pragma once

// Connection candidates (ADR 0015 §4.1, P2-37): the addresses a side offers for punching. At most
// 4 per side (R15-13). A manual candidate is what the user typed: a forwarded port on a public
// address, or a direct address for the long invite form and LAN play (§4.5).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/net/address.h"

namespace mpt::net {

inline constexpr std::size_t kMaxCandidates = 4;  // per side (R15-13)

enum class CandidateKind : std::uint8_t {
  server_reflexive = 1,  // from STUN
  upnp = 2,              // a UPnP-IGD port mapping
  manual = 3,            // typed by the user
  lan = 4,               // only used when both sides share a public address (§4.1)
};

struct Candidate {
  CandidateKind kind = CandidateKind::server_reflexive;
  NetAddress address;
  friend bool operator==(const Candidate&, const Candidate&) = default;
};

// Adds `c` unless its address is already listed or the list is full. Earlier entries win, so
// callers add in order of preference. Returns whether it was added.
bool addCandidate(std::vector<Candidate>& list, const Candidate& c);

// An IP literal: "203.0.113.5" or "2001:db8::1" (no brackets, no zone). The port is left 0.
std::optional<NetAddress> parseIpLiteral(std::string_view text);

// The address of a candidate from the room-listing service or on its way there (P2-36 amendment item
// 5): parseIpLiteral() without the addresses no peer can have (unspecified, multicast, broadcast) and
// without IPv4 written as IPv6, so that one address has one spelling.
std::optional<NetAddress> parseCandidateIp(std::string_view text);

// Private, link-local or loopback: the only addresses a LAN candidate may name.
bool isLocalAddress(const NetAddress& a);

// An address that another PC may reach this one at, for the LAN candidates and the direct invite: IPv4
// or IPv6, not unspecified, loopback, link-local, multicast, reserved or IPv4 written as IPv6. Ports
// and scopes are not looked at.
bool isHostAddress(const NetAddress& a);

// What the user typed for a manual candidate or a direct join: "203.0.113.5:40000",
// "[2001:db8::1]:40000" or "host.example:40000". The port is required (1-65535).
struct HostPort {
  std::string host;                  // the name or literal, without brackets
  std::uint16_t port = 0;
  std::optional<NetAddress> literal; // set when host is an IP literal (no lookup needed)
};
std::optional<HostPort> parseHostPort(std::string_view text);

// "203.0.113.5:40000" or "[2001:db8::1]:40000" (IPv6 in RFC 5952 short form).
std::string formatAddress(const NetAddress& a);

}  // namespace mpt::net
