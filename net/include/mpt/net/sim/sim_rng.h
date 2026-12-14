#pragma once

// Portable PRNG for the network simulator (ADR 0015 §8). Integer only, so a seed gives the
// same sequence on every OS, compiler and standard library (std:: distributions do not).
// Not for game logic and not for cryptography.

#include <cstdint>

namespace mpt::net::sim {

// SplitMix64 (Steele, Lea, Flood 2014). Used to expand one seed into many.
class SplitMix64 {
 public:
  explicit SplitMix64(std::uint64_t seed) : state_(seed) {}
  std::uint64_t next() {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }

 private:
  std::uint64_t state_;
};

// xoshiro256** 1.0 (Blackman, Vigna 2018), seeded through SplitMix64.
class SimRng {
 public:
  explicit SimRng(std::uint64_t seed) {
    SplitMix64 sm(seed);
    for (auto& word : s_) word = sm.next();
  }

  std::uint64_t next() {
    const std::uint64_t result = rotl(s_[1] * 5, 7) * 9;
    const std::uint64_t t = s_[1] << 17;
    s_[2] ^= s_[0];
    s_[3] ^= s_[1];
    s_[1] ^= s_[2];
    s_[0] ^= s_[3];
    s_[2] ^= t;
    s_[3] = rotl(s_[3], 45);
    return result;
  }

  // Uniform in [0, bound). bound 0 returns 0. Unbiased (rejection sampling).
  std::uint64_t below(std::uint64_t bound) {
    if (bound <= 1) return 0;
    const std::uint64_t threshold = (0 - bound) % bound;  // 2^64 mod bound
    for (;;) {
      const std::uint64_t r = next();
      if (r >= threshold) return r % bound;
    }
  }

  // True with probability ppm / 1'000'000. ppm >= 1'000'000 is always true.
  bool chancePpm(std::uint32_t ppm) {
    if (ppm == 0) return false;
    if (ppm >= 1'000'000u) return true;
    return below(1'000'000u) < ppm;
  }

 private:
  static std::uint64_t rotl(std::uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
  std::uint64_t s_[4]{};
};

}  // namespace mpt::net::sim
