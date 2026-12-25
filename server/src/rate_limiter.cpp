#include "mpt/server/rate_limiter.h"

#include <algorithm>
#include <iterator>

#include <sodium.h>

namespace mpt::server {

namespace {

struct Limit {
  std::size_t count;
  std::int64_t window_ms;
};

Limit limitOf(Scope s) {
  switch (s) {
    case Scope::publish: return {5, 60'000};
    case Scope::join: return {20, 60'000};
    case Scope::list: return {60, 60'000};
    case Scope::patch: return {30, 60'000};
    case Scope::report: break;
  }
  return {10, 3'600'000};
}

void dropPassed(std::deque<std::int64_t>& times, std::int64_t window_ms, std::int64_t now_ms) {
  while (!times.empty() && now_ms - times.front() >= window_ms) times.pop_front();
}

}  // namespace

RateLimiter::RateLimiter(std::span<const std::uint8_t, kKeyBytes> key) { std::copy(key.begin(), key.end(), key_.begin()); }

std::string RateLimiter::hash(const net::NetAddress& ip) const {
  net::NetAddress source = ip.source();
  source.port = 0;
  source.scope_id = 0;
  const auto bytes = source.bytes();
  std::string out(16, '\0');
  crypto_generichash(reinterpret_cast<unsigned char*>(out.data()), out.size(), bytes.data(), bytes.size(), key_.data(),
                     key_.size());
  return out;
}

std::int64_t RateLimiter::take(Scope scope, const net::NetAddress& ip, std::int64_t now_ms) {
  const Limit limit = limitOf(scope);
  std::string id = hash(ip);
  id += static_cast<char>(scope);
  auto found = by_id_.find(id);
  if (found == by_id_.end()) {
    if (entries_.size() >= kMaxKeys) {
      by_id_.erase(entries_.front().id);
      entries_.pop_front();
    }
    entries_.push_back(Entry{id, scope, {}});
    found = by_id_.emplace(id, std::prev(entries_.end())).first;
  }
  auto& times = found->second->times;
  dropPassed(times, limit.window_ms, now_ms);
  if (times.size() >= limit.count) {
    return std::max<std::int64_t>(1, (times.front() + limit.window_ms - now_ms + 999) / 1000);
  }
  times.push_back(now_ms);
  return 0;
}

void RateLimiter::prune(std::int64_t now_ms) {
  if (now_ms - pruned_at_ < 1000) return;
  pruned_at_ = now_ms;
  for (auto it = entries_.begin(); it != entries_.end();) {
    dropPassed(it->times, limitOf(it->scope).window_ms, now_ms);
    if (it->times.empty()) {
      by_id_.erase(it->id);
      it = entries_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace mpt::server
