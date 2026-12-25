#pragma once

// E7 frame-time statistics for shell --stats (P1-24). Pure: no clock is read here, the
// shell passes each frame's host time and the frame rate in, so the arithmetic is unit
// tested with synthetic times. Host-side diagnostics only: nothing here reaches game
// logic, the state hash, replays or ITitleRuntime (ADR 0003 rule 3, CLAUDE.md rule 4).
//
// Pinned arithmetic (docs/phases/phase-1.md, P1-24 a):
// - each frame is kept in microseconds as a uint32_t that saturates at UINT32_MAX;
// - with N frames, p99 is the value at 1-based rank (99*N+99)/100 of the sorted times and
//   p99.9 at rank (999*N+999)/1000, in 64-bit integers; N = 0 has no percentile ("n/a");
// - a frame is over one period when ns * numerator > 1e9 * denominator, with the rate
//   frameRate() reported after that step and ns clamped to 2^40 first.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "mpt/core/title_runtime.h"

namespace mpt::shell {

class FrameStats {
 public:
  static constexpr std::uint64_t kNsPerSecond = 1'000'000'000ull;
  static constexpr std::uint64_t kMaxNs = std::uint64_t{1} << 40;

  void reserve(std::size_t frames) { us_.reserve(frames); }

  // One stepped frame: its host time in nanoseconds and the rate read after that step.
  void add(std::uint64_t ns, FrameRate rate) {
    us_.push_back(to_us(ns));
    if (over_period(ns, rate)) ++over_period_;
  }

  std::uint64_t frames() const { return us_.size(); }
  std::uint64_t over_period_count() const { return over_period_; }

  // Nearest-rank percentiles; nullopt when no frame was added.
  std::optional<std::uint32_t> p99() const { return at_rank(rank_p99(frames())); }
  std::optional<std::uint32_t> p999() const { return at_rank(rank_p999(frames())); }

  static constexpr std::uint64_t rank_p99(std::uint64_t n) { return (99 * n + 99) / 100; }
  static constexpr std::uint64_t rank_p999(std::uint64_t n) { return (999 * n + 999) / 1000; }

  static constexpr std::uint32_t to_us(std::uint64_t ns) {
    const std::uint64_t us = ns / 1000;
    return us > std::numeric_limits<std::uint32_t>::max() ? std::numeric_limits<std::uint32_t>::max()
                                                          : static_cast<std::uint32_t>(us);
  }

  // ns * numerator > 1e9 * denominator. With ns clamped to 2^40 the product fits in 64
  // bits for any numerator below 2^24 (60000/1001 and every real rate). A larger
  // numerator uses ns > floor(1e9 * denominator / numerator), which is the same test for
  // integers. An invalid rate (a zero term) counts as 60 Hz, as in FramePacer.
  static constexpr bool over_period(std::uint64_t ns, FrameRate rate) {
    if (rate.numerator == 0 || rate.denominator == 0) rate = FrameRate{};
    if (ns > kMaxNs) ns = kMaxNs;
    const std::uint64_t period = kNsPerSecond * rate.denominator;
    if (rate.numerator < (std::uint32_t{1} << 24)) return ns * rate.numerator > period;
    return ns > period / rate.numerator;
  }

 private:
  std::optional<std::uint32_t> at_rank(std::uint64_t rank) const {
    if (us_.empty() || rank == 0) return std::nullopt;
    std::vector<std::uint32_t> sorted = us_;  // once, at exit
    const auto nth = sorted.begin() + static_cast<std::ptrdiff_t>(rank - 1);
    std::nth_element(sorted.begin(), nth, sorted.end());
    return *nth;
  }

  std::vector<std::uint32_t> us_;
  std::uint64_t over_period_ = 0;
};

// The line after "stats:" (P1-24 c). Audio counts are nullopt when there is no audio
// output (headless, or no device), printed "n/a".
inline std::string format_stats_e7(const FrameStats& stats, std::optional<std::uint64_t> underrun_events,
                                   std::optional<std::uint64_t> audio_drops,
                                   std::optional<std::uint64_t> audio_refills) {
  const auto num = [](std::optional<std::uint64_t> v) {
    return v ? std::to_string(*v) : std::string("n/a");
  };
  const auto us = [](std::optional<std::uint32_t> v) {
    return v ? std::to_string(*v) + " us" : std::string("n/a");
  };
  return "stats-e7: frames " + std::to_string(stats.frames()) + ", p99 " + us(stats.p99()) + ", p99.9 " +
         us(stats.p999()) + ", over-period " + std::to_string(stats.over_period_count()) + ", underrun-events " +
         num(underrun_events) + ", audio-drops " + num(audio_drops) + ", audio-refills " + num(audio_refills);
}

}  // namespace mpt::shell
