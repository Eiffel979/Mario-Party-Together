#include "mpt/net/rate_limit.h"

#include <algorithm>
#include <iterator>

namespace mpt::net {

RateLimiter::RateLimiter(std::uint32_t burst, std::uint64_t interval_us, std::size_t max_sources)
    : interval_us_(std::max<std::uint64_t>(interval_us, 1)),
      capacity_us_(std::max<std::uint64_t>(burst, 1) * std::max<std::uint64_t>(interval_us, 1)),
      max_sources_(std::max<std::size_t>(max_sources, 1)) {}

std::uint64_t RateLimiter::creditNow(const Bucket& b, std::uint64_t now_us) const {
  const std::uint64_t elapsed = now_us > b.last_us ? now_us - b.last_us : 0;  // never backwards
  return elapsed >= capacity_us_ - b.credit_us ? capacity_us_ : b.credit_us + elapsed;
}

bool RateLimiter::allows(const NetAddress& from, std::uint64_t now_us) const {
  const auto it = index_.find(from.source().bytes());
  return it == index_.end() || creditNow(it->second->second, now_us) >= interval_us_;
}

bool RateLimiter::take(const NetAddress& from, std::uint64_t now_us) {
  const Key key = from.source().bytes();
  auto it = index_.find(key);
  if (it == index_.end()) {
    if (index_.size() >= max_sources_) {
      index_.erase(lru_.front().first);
      lru_.pop_front();
    }
    lru_.emplace_back(key, Bucket{capacity_us_, now_us});
    it = index_.emplace(key, std::prev(lru_.end())).first;
  } else {
    lru_.splice(lru_.end(), lru_, it->second);  // now the most recently used; iterators stay valid
  }
  Bucket& b = it->second->second;
  b.credit_us = creditNow(b, now_us);
  b.last_us = std::max(b.last_us, now_us);
  if (b.credit_us < interval_us_) return false;
  b.credit_us -= interval_us_;
  return true;
}

}  // namespace mpt::net
