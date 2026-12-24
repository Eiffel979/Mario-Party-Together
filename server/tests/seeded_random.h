#pragma once

// The tests' random source: the same stream as seededRandom in server/worker/tests/test_entry.ts,
// so two servers with one seed hand out the same ids. Never used outside tests.

#include <cstdint>
#include <span>

namespace mpt::server::test {

class SeededRandom {
 public:
  explicit SeededRandom(std::uint32_t seed) : x_(seed != 0 ? seed : 1) {}
  void operator()(std::span<std::uint8_t> out) {
    for (std::uint8_t& b : out) {
      x_ ^= x_ << 13;
      x_ ^= x_ >> 17;
      x_ ^= x_ << 5;
      b = static_cast<std::uint8_t>(x_ & 0xFF);
    }
  }

 private:
  std::uint32_t x_;
};

}  // namespace mpt::server::test
