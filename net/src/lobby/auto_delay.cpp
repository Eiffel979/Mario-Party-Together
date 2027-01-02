#include "mpt/net/lobby/auto_delay.h"

#include <algorithm>

namespace mpt::net::lobby {

std::uint8_t autoInputDelay(std::span<const std::vector<std::uint64_t>> samples_us, std::uint64_t frame_period_us,
                            std::optional<std::uint8_t> chosen) {
  if (chosen && *chosen >= kMinAutoDelay && *chosen <= kMaxAutoDelay) return *chosen;
  const std::uint64_t period = std::max<std::uint64_t>(frame_period_us, 1);
  std::uint64_t worst = 0;
  for (std::vector<std::uint64_t> s : samples_us) {
    if (s.empty()) continue;
    std::sort(s.begin(), s.end());
    const std::size_t mid = s.size() / 2;
    const std::uint64_t median = s.size() % 2 == 1 ? s[mid] : s[mid - 1] + (s[mid] - s[mid - 1]) / 2;
    const std::uint64_t p90 = s[(s.size() * 9 + 9) / 10 - 1];  // nearest rank: number ceil(0.9 * n) from 1
    // With an even count the median lies between two samples, but p90 is never below the upper one.
    worst = std::max(worst, median + 2 * (p90 - median));
  }
  const std::uint64_t frames = worst / period + (worst % period != 0 ? 1 : 0);
  return static_cast<std::uint8_t>(std::clamp<std::uint64_t>(frames, kMinAutoDelay, kMaxAutoDelay));
}

}  // namespace mpt::net::lobby
