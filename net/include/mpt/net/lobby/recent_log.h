#pragma once

// The newest entries of a record that would otherwise grow with every event (ADR 0015's P2-34
// amendment, item 11): a refusal storm keeps at most N, and only the count grows.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>

namespace mpt::net::lobby {

template <class T, std::size_t N>
class RecentLog {
  static_assert(N > 0);

 public:
  static constexpr std::size_t kCapacity = N;

  void push(T value) {
    if (items_.size() == N) items_.pop_front();
    items_.push_back(std::move(value));
    ++total_;
  }
  // The newest entries, oldest first.
  std::size_t size() const { return items_.size(); }
  bool empty() const { return items_.empty(); }
  const T& operator[](std::size_t i) const { return items_[i]; }
  const T& back() const { return items_.back(); }
  auto begin() const { return items_.begin(); }
  auto end() const { return items_.end(); }
  // Every entry ever pushed, kept or not.
  std::uint64_t total() const { return total_; }

 private:
  std::deque<T> items_;
  std::uint64_t total_ = 0;
};

}  // namespace mpt::net::lobby
