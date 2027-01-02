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

TEST_CASE("auto delay: the median round trip plus twice the spread, rounded up to frames") {
  CHECK(autoInputDelay(Samples{{3 * kFrame}}, kFrame) == 3);
  CHECK(autoInputDelay(Samples{{3 * kFrame + 1}}, kFrame) == 4);
  // Median 60 ms, not the mean (62); spread 20 ms: 60 + 40 = 100 ms is 6 frames of 16.667 ms.
  CHECK(autoInputDelay(Samples{{70 * kMs, 60 * kMs, 50 * kMs, 70 * kMs, 60 * kMs}}, kFrame) == 6);
  // One outlier moves the spread, not the median: 10 + 2 * 50 = 110 ms.
  CHECK(autoInputDelay(Samples{{10 * kMs, 10 * kMs, 60 * kMs}}, 10 * kMs) == 11);
  // An even count: between the middle two, 30 + 2 * 20 = 70 ms.
  CHECK(autoInputDelay(Samples{{40 * kMs, 20 * kMs}}, 10 * kMs) == 7);
  // The frame period counts: 50 fps.
  CHECK(autoInputDelay(Samples{{100 * kMs}}, 20 * kMs) == 5);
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
