#pragma once

// Rate limits per source address (ADR 0015 §5.2, §7.3). Counters are in memory only, under a
// keyed hash of the address whose key is random per process.

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <span>
#include <string>
#include <unordered_map>

#include "mpt/net/address.h"

namespace mpt::server {

enum class Scope : std::uint8_t {
  publish,  // 5 a minute
  join,     // join, invite lookup and attest together: 20 a minute
  list,     // 60 a minute
  patch,    // 30 a minute
  report,   // 10 an hour
};

class RateLimiter {
 public:
  static constexpr std::size_t kKeyBytes = 32;
  static constexpr std::size_t kMaxKeys = 10'000;  // the oldest key goes first

  explicit RateLimiter(std::span<const std::uint8_t, kKeyBytes> key);

  // The keyed hash of an address's source: the IPv4 address or the IPv6 /64.
  std::string hash(const net::NetAddress& ip) const;

  // 0 if the request is within the limit (and counted), else the seconds until one would be.
  std::int64_t take(Scope scope, const net::NetAddress& ip, std::int64_t now_ms);

  // Drops counters whose window has passed; at most one pass a second.
  void prune(std::int64_t now_ms);
  std::size_t size() const { return entries_.size(); }

 private:
  struct Entry {
    std::string id;
    Scope scope = Scope::publish;
    std::deque<std::int64_t> times;
  };
  std::array<std::uint8_t, kKeyBytes> key_{};
  std::list<Entry> entries_;  // oldest first
  std::unordered_map<std::string, std::list<Entry>::iterator> by_id_;
  std::int64_t pruned_at_ = 0;
};

}  // namespace mpt::server
