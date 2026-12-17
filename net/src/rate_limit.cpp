#include "mpt/net/rate_limit.h"

#include <algorithm>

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
  const auto it = buckets_.find(from.source().bytes());
  return it == buckets_.end() || creditNow(it->second, now_us) >= interval_us_;
}

void RateLimiter::makeRoom(std::uint64_t now_us) {
  std::erase_if(buckets_, [&](const auto& kv) { return creditNow(kv.second, now_us) == capacity_us_; });
  if (buckets_.size() < max_sources_) return;
  const auto lru = std::min_element(buckets_.begin(), buckets_.end(),
                                    [](const auto& a, const auto& b) { return a.second.last_us < b.second.last_us; });
  buckets_.erase(lru);
}

bool RateLimiter::take(const NetAddress& from, std::uint64_t now_us) {
  const Key key = from.source().bytes();
  auto it = buckets_.find(key);
  if (it == buckets_.end()) {
    if (buckets_.size() >= max_sources_) makeRoom(now_us);
    it = buckets_.emplace(key, Bucket{capacity_us_, now_us}).first;
  }
  Bucket& b = it->second;
  b.credit_us = creditNow(b, now_us);
  b.last_us = std::max(b.last_us, now_us);
  if (b.credit_us < interval_us_) return false;
  b.credit_us -= interval_us_;
  return true;
}

}  // namespace mpt::net
