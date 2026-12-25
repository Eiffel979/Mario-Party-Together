#pragma once

// Which client a connection or a request belongs to, for the HTTP front. Apart from the sockets,
// because tests can only connect from loopback.

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "mpt/net/address.h"

namespace mpt::server {

// The address a request counts for, or nothing if there is none. `peer`: the other end of the TCP
// connection. `header`: every line of the header in which a reverse proxy names its client, none if
// the server has no such header. It is believed only from a loopback peer: any other peer reached
// the port directly and could write what it likes.
std::optional<net::NetAddress> clientAddress(std::string_view peer, std::span<const std::string> header);

// Bounds the connections one client holds. IPv6 counts by /64. `proxied`: loopback peers are the
// proxy and do not count. Thread-safe.
class ConnectionLimit {
 public:
  ConnectionLimit(std::size_t max, bool proxied) : max_(max), proxied_(proxied) {}

  // Whether the peer may hold one more. Every enter() needs a leave(), allowed or not.
  bool enter(std::string_view peer);
  void leave(std::string_view peer);

 private:
  using Key = std::array<std::uint8_t, net::NetAddress::kBytesSize>;
  std::optional<Key> keyOf(std::string_view peer) const;

  const std::size_t max_;
  const bool proxied_;
  std::mutex mutex_;
  std::map<Key, std::size_t> connections_;
};

}  // namespace mpt::server
