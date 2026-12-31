// src/state_frame.h: the frame sum of a state that a load must refuse when it wraps (issue #186).
#include <cstdint>
#include <cstdio>

#include "state_frame.h"

int main() {
  constexpr std::uint64_t kMax = ~std::uint64_t{0};
  struct Case {
    std::uint64_t base, sdk;
    bool ok;
    std::uint64_t sum;
  };
  const Case cases[] = {
      {0, 0, true, 0},         {0, 1500, true, 1500},     {9000, 1500, true, 10500}, {kMax, 0, true, kMax},
      {0, kMax, true, kMax},   {kMax - 7, 7, true, kMax}, {kMax - 7, 8, false, 0},   {kMax, 1, false, 0},
      {kMax, kMax, false, 0},
  };
  int failures = 0;
  for (const Case& c : cases) {
    std::uint64_t out = 42;
    const bool ok = mpt::mp4::state_frame(c.base, c.sdk, out);
    if (ok == c.ok && out == (c.ok ? c.sum : 42)) continue;
    std::fprintf(stderr, "%llu + %llu: %s, %llu\n", static_cast<unsigned long long>(c.base),
                 static_cast<unsigned long long>(c.sdk), ok ? "accepted" : "refused", static_cast<unsigned long long>(out));
    ++failures;
  }
  return failures == 0 ? 0 : 1;
}
