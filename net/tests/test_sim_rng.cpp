#include <doctest/doctest.h>

#include <array>
#include <cstdint>

#include "mpt/net/sim/sim_rng.h"

using mpt::net::sim::SimRng;
using mpt::net::sim::SplitMix64;

TEST_CASE("SplitMix64 matches the reference sequence for seed 0") {
  // Reference values of Vigna's splitmix64.c with x = 0.
  SplitMix64 sm(0);
  CHECK(sm.next() == 0xE220A8397B1DCDAFull);
  CHECK(sm.next() == 0x6E789E6AA1B965F4ull);
  CHECK(sm.next() == 0x06C45D188009454Full);
}

TEST_CASE("SimRng is reproducible and seed-dependent") {
  SimRng a(42), b(42), c(43);
  bool differs = false;
  for (int i = 0; i < 1000; ++i) {
    const std::uint64_t va = a.next();
    CHECK(va == b.next());
    differs = differs || va != c.next();
  }
  CHECK(differs);
}

TEST_CASE("SimRng::below stays in range and covers it") {
  SimRng rng(7);
  CHECK(rng.below(0) == 0);
  CHECK(rng.below(1) == 0);
  std::array<int, 10> counts{};
  for (int i = 0; i < 100'000; ++i) {
    const std::uint64_t v = rng.below(10);
    REQUIRE(v < 10);
    counts[v]++;
  }
  for (int c : counts) {
    CHECK(c > 9'000);  // expected 10'000 each
    CHECK(c < 11'000);
  }
  // A bound near 2^64 exercises the rejection threshold.
  const std::uint64_t big = 0xFFFFFFFFFFFFFFF0ull;
  for (int i = 0; i < 1000; ++i) CHECK(rng.below(big) < big);
}

TEST_CASE("SimRng::chancePpm honours the extremes and the rate") {
  SimRng rng(9);
  int hits = 0;
  for (int i = 0; i < 1000; ++i) {
    CHECK_FALSE(rng.chancePpm(0));
    CHECK(rng.chancePpm(1'000'000));
    CHECK(rng.chancePpm(2'000'000));
  }
  for (int i = 0; i < 200'000; ++i) hits += rng.chancePpm(250'000) ? 1 : 0;
  CHECK(hits > 48'000);  // expected 50'000
  CHECK(hits < 52'000);
}
