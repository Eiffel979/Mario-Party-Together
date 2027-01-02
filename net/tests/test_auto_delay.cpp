#include <doctest/doctest.h>

#include <cstdint>
#include <optional>
#include <vector>

#include "mpt/net/lobby/auto_delay.h"

using mpt::net::lobby::autoInputDelay;
using Samples = std::vector<std::vector<std::uint64_t>>;

namespace {
constexpr std::uint64_t kFrame = 16'667;  // 60 fps
constexpr std::uint64_t kMs = 1000;
}  // namespace

TEST_CASE("auto delay: the median round trip plus twice the jitter, rounded up to frames") {
  CHECK(autoInputDelay(Samples{{3 * kFrame}}, kFrame) == 3);
  CHECK(autoInputDelay(Samples{{3 * kFrame + 1}}, kFrame) == 4);
  // Median 60 ms, not the mean (62); p90 is number 5 of 5: 60 + 2 * 10 = 80 ms is 5 frames.
  CHECK(autoInputDelay(Samples{{70 * kMs, 60 * kMs, 50 * kMs, 70 * kMs, 60 * kMs}}, kFrame) == 5);
  // Three samples: p90 is the largest, 10 + 2 * 50 = 110 ms.
  CHECK(autoInputDelay(Samples{{10 * kMs, 10 * kMs, 60 * kMs}}, 10 * kMs) == 11);
  // An even count: between the middle two, 30 + 2 * 10 = 50 ms.
  CHECK(autoInputDelay(Samples{{40 * kMs, 20 * kMs}}, 10 * kMs) == 5);
  // The frame period counts: 50 fps.
  CHECK(autoInputDelay(Samples{{100 * kMs}}, 20 * kMs) == 5);
}

TEST_CASE("auto delay: the jitter is the 90th percentile by nearest rank, less the median") {
  // 10, 20, ... 10n ms, out of order. With a 10 ms frame the answers can be read off.
  const auto steps = [](std::uint64_t n) {
    std::vector<std::uint64_t> s;
    for (std::uint64_t i = 1; i <= n; ++i) s.push_back((i * 7 % (n + 1)) * 10 * kMs);
    return s;
  };
  CHECK(autoInputDelay(Samples{steps(1)}, 10 * kMs) == 2);  // 10 + 0 ms: the floor
  CHECK(autoInputDelay(Samples{steps(5)}, 10 * kMs) == 7);  // number 5 of 5: 30 + 2 * 20
  CHECK(autoInputDelay(Samples{steps(9)}, 10 * kMs) == 13);  // 9 of 9: 50 + 2 * 40
  CHECK(autoInputDelay(Samples{steps(10)}, 20 * kMs) == 7);  // 9 of 10: 55 + 2 * 35 = 125 ms
  CHECK(autoInputDelay(Samples{steps(11)}, 20 * kMs) == 7);  // 10 of 11: 60 + 2 * 40 = 140 ms
  CHECK(autoInputDelay(Samples{steps(50)}, 100 * kMs) == 7);  // 45 of 50: 255 + 2 * 195 = 645 ms
}

TEST_CASE("auto delay: a few late packets among 50 change nothing") {
  std::vector<std::uint64_t> s;
  for (std::uint64_t i = 0; i < 50; ++i) s.push_back((60 + i % 5) * kMs);  // 62 + 2 * 2 = 66 ms
  const std::uint8_t calm = autoInputDelay(Samples{s}, 10 * kMs);
  CHECK(calm == 7);
  for (const std::size_t late : {1u, 2u, 5u}) {
    CAPTURE(late);
    auto t = s;
    for (std::size_t k = 0; k < late; ++k) t[k * 10 + 2] = 900 * kMs;  // five of the 62s
    CHECK(autoInputDelay(Samples{t}, 10 * kMs) == calm);
  }
  auto often = s;
  for (std::size_t k = 0; k < 6; ++k) often[k * 8 + 1] = 900 * kMs;  // more than a tenth is no outlier
  CHECK(autoInputDelay(Samples{often}, 10 * kMs) == 15);
}

TEST_CASE("auto delay: the worst peer decides, whoever that is") {
  const std::vector<std::uint64_t> far{80 * kMs, 80 * kMs};
  const std::vector<std::uint64_t> shaky{20 * kMs, 20 * kMs, 60 * kMs};  // 20 + 80 = 100 ms
  CHECK(autoInputDelay(Samples{far, shaky}, 10 * kMs) == 10);
  CHECK(autoInputDelay(Samples{shaky, far}, 10 * kMs) == 10);
  CHECK(autoInputDelay(Samples{far, {}}, 10 * kMs) == 8);  // not measured yet
}

TEST_CASE("auto delay: always 2 to 15") {
  CHECK(autoInputDelay(Samples{}, kFrame) == 2);
  CHECK(autoInputDelay(Samples{{}}, kFrame) == 2);
  CHECK(autoInputDelay(Samples{{500}}, kFrame) == 2);
  CHECK(autoInputDelay(Samples{{15 * kFrame}}, kFrame) == 15);
  CHECK(autoInputDelay(Samples{{900 * kMs}}, kFrame) == 15);
  CHECK(autoInputDelay(Samples{{3000 * kFrame}}, kFrame) == 15);
  CHECK(autoInputDelay(Samples{{100 * kMs}}, 0) == 15);  // no division by zero
}

TEST_CASE("auto delay: the host's own choice wins within 2 to 15") {
  const Samples s{{5 * kFrame}};
  CHECK(autoInputDelay(s, kFrame, std::nullopt) == 5);
  CHECK(autoInputDelay(s, kFrame, 2) == 2);
  CHECK(autoInputDelay(s, kFrame, 15) == 15);
  for (const int bad : {0, 1, 16, 255}) {
    CAPTURE(bad);
    CHECK(autoInputDelay(s, kFrame, static_cast<std::uint8_t>(bad)) == 5);
  }
}
