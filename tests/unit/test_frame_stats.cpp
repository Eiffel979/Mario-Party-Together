// P1-24 (a): the E7 frame-time statistics in core/shell/frame_stats.h, with synthetic
// times. The arithmetic is pinned in docs/phases/phase-1.md, so the boundaries are exact.

#include <doctest/doctest.h>

#include <cstdint>
#include <limits>
#include <optional>

#include "frame_stats.h"

using mpt::FrameRate;
using mpt::shell::FrameStats;
using mpt::shell::format_stats_e7;

namespace {

constexpr FrameRate kNtsc{60000, 1001};
constexpr std::uint32_t kU32Max = std::numeric_limits<std::uint32_t>::max();

// N frames of 1..N microseconds, added in descending order so the sort matters.
FrameStats ramp(std::uint64_t n) {
  FrameStats stats;
  for (std::uint64_t i = n; i >= 1; --i) stats.add(i * 1000, kNtsc);
  return stats;
}

}  // namespace

TEST_CASE("frame_stats: no frames prints n/a") {
  const FrameStats stats;
  CHECK(stats.frames() == 0);
  CHECK_FALSE(stats.p99().has_value());
  CHECK_FALSE(stats.p999().has_value());
  CHECK(format_stats_e7(stats, std::nullopt, std::nullopt, std::nullopt) ==
        "stats-e7: frames 0, p99 n/a, p99.9 n/a, over-period 0, underrun-events n/a, audio-drops n/a, audio-refills n/a");
}

TEST_CASE("frame_stats: nearest-rank p99 and p99.9 at the rank boundaries") {
  struct Case {
    std::uint64_t n;
    std::uint32_t p99;
    std::uint32_t p999;
  };
  // rank (99N+99)/100 and (999N+999)/1000; with times 1..N us the value is the rank.
  const Case cases[] = {{1, 1, 1}, {99, 99, 99}, {100, 99, 100}, {101, 100, 101}, {1000, 990, 999}, {1001, 991, 1000}};
  for (const Case& c : cases) {
    CAPTURE(c.n);
    const FrameStats stats = ramp(c.n);
    CHECK(stats.frames() == c.n);
    CHECK(FrameStats::rank_p99(c.n) == c.p99);
    CHECK(FrameStats::rank_p999(c.n) == c.p999);
    REQUIRE(stats.p99().has_value());
    REQUIRE(stats.p999().has_value());
    CHECK(*stats.p99() == c.p99);
    CHECK(*stats.p999() == c.p999);
  }
}

TEST_CASE("frame_stats: microseconds saturate at UINT32_MAX") {
  CHECK(FrameStats::to_us(999) == 0);
  CHECK(FrameStats::to_us(1999) == 1);
  CHECK(FrameStats::to_us((std::uint64_t{kU32Max} - 1) * 1000 + 999) == kU32Max - 1);
  CHECK(FrameStats::to_us(std::uint64_t{kU32Max} * 1000) == kU32Max);
  CHECK(FrameStats::to_us((std::uint64_t{kU32Max} + 1) * 1000) == kU32Max);
  CHECK(FrameStats::to_us(std::numeric_limits<std::uint64_t>::max()) == kU32Max);

  FrameStats stats;
  stats.add(std::numeric_limits<std::uint64_t>::max(), kNtsc);
  CHECK(*stats.p99() == kU32Max);
  CHECK(stats.over_period_count() == 1);  // clamped to 2^40 ns, no overflow
}

TEST_CASE("frame_stats: over one period, exactly at and 1 ns past") {
  // 50/1: the period is exactly 20 ms.
  CHECK_FALSE(FrameStats::over_period(20'000'000, FrameRate{50, 1}));
  CHECK(FrameStats::over_period(20'000'001, FrameRate{50, 1}));
  // 60000/1001: the period is 16'683'333.33 ns, so 16'683'333 is within it and the next
  // nanosecond is past it (ns * 60000 > 1001e9).
  CHECK_FALSE(FrameStats::over_period(16'683'333, kNtsc));
  CHECK(FrameStats::over_period(16'683'334, kNtsc));
  // Never a rounded 16.68 ms.
  CHECK_FALSE(FrameStats::over_period(16'680'001, kNtsc));
  // Clamp to 2^40 ns. Without it, this ns times 60000 wraps to a value below the period.
  CHECK(FrameStats::over_period(std::numeric_limits<std::uint64_t>::max(), kNtsc));
  CHECK(FrameStats::over_period(std::numeric_limits<std::uint64_t>::max() / 60000 + 1, kNtsc));
  // The multiply is used below a 2^24 numerator only: 2^40 * 2^24 would wrap to 0.
  CHECK(FrameStats::over_period(std::numeric_limits<std::uint64_t>::max(), FrameRate{(1u << 24) - 1, 1000}));
  CHECK(FrameStats::over_period(std::numeric_limits<std::uint64_t>::max(), FrameRate{1u << 24, 1000}));
  // An invalid rate counts as 60 Hz (as FramePacer).
  CHECK_FALSE(FrameStats::over_period(16'666'666, FrameRate{0, 1}));
  CHECK(FrameStats::over_period(16'666'667, FrameRate{60, 0}));
  // A numerator of 2^24 or more uses the division form; same answer.
  CHECK_FALSE(FrameStats::over_period(0, FrameRate{1u << 30, 1}));
  CHECK(FrameStats::over_period(1, FrameRate{1u << 30, 1}));
  CHECK_FALSE(FrameStats::over_period(59'604, FrameRate{1u << 24, 1000}));  // period 59604.6 ns
  CHECK(FrameStats::over_period(59'605, FrameRate{1u << 24, 1000}));

  FrameStats stats;
  stats.add(16'683'333, kNtsc);
  stats.add(16'683'334, kNtsc);
  stats.add(16'683'334, FrameRate{50, 1});  // the rate read after that step counts
  CHECK(stats.over_period_count() == 1);
}

TEST_CASE("frame_stats: the stats-e7 line") {
  FrameStats stats = ramp(100);
  stats.add(20'000'000, kNtsc);
  CHECK(format_stats_e7(stats, 3, 2, 1) ==
        "stats-e7: frames 101, p99 100 us, p99.9 20000 us, over-period 1, underrun-events 3, audio-drops 2, audio-refills 1");
}
