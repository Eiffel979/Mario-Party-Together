#pragma once

// Per-source token buckets for the host's unauthenticated work (ADR 0015 §1.2, §2.4; qa A2, A3
// in #153). A source is NetAddress::source(): the IPv4 address, the IPv6 /64 or the sim endpoint.
// Nothing here reads a clock: callers pass the monotonic time.

#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <map>
#include <utility>

#include "mpt/net/address.h"

namespace mpt::net {

class RateLimiter {
 public:
  static constexpr std::size_t kDefaultMaxSources = 4096;

  // Each source may spend `burst` tokens at once; one token comes back every `interval_us`.
  // At most `max_sources` sources are tracked; a full table forgets the least recently used one
  // in O(1) (#159 A1). It is the one most likely to have refilled, and a forgotten source starts
  // again with a full bucket.
  RateLimiter(std::uint32_t burst, std::uint64_t interval_us, std::size_t max_sources = kDefaultMaxSources);

  // Spends a token for `from`'s source. False (spending nothing) if its bucket is empty.
  bool take(const NetAddress& from, std::uint64_t now_us);
  // Whether `from`'s source has a token now, without spending it.
  bool allows(const NetAddress& from, std::uint64_t now_us) const;
  std::size_t tracked() const { return index_.size(); }

 private:
  using Key = std::array<std::uint8_t, NetAddress::kBytesSize>;
  // The credit is kept in microseconds of refill time: a token costs interval_us, and the
  // bucket holds burst * interval_us at most.
  struct Bucket {
    std::uint64_t credit_us = 0;
    std::uint64_t last_us = 0;
  };
  using Lru = std::list<std::pair<Key, Bucket>>;  // least recently used first
  std::uint64_t creditNow(const Bucket& b, std::uint64_t now_us) const;

  std::uint64_t interval_us_;
  std::uint64_t capacity_us_;
  std::size_t max_sources_;
  Lru lru_;
  std::map<Key, Lru::iterator> index_;
};

}  // namespace mpt::net
