// Code that an optimizer of ours got wrong. These cases test the compiler and its options, not the
// project, and only mean something in an optimized build.
#include <doctest/doctest.h>

#include <algorithm>
#include <iterator>

#ifdef _MSC_VER
#define MPT_NOINLINE __declspec(noinline)
#else
#define MPT_NOINLINE __attribute__((noinline))
#endif

namespace {

struct Hash {
  char bytes[32];
};
struct Identity {
  Hash build;
  Hash module;
  char rest[16];
};

MPT_NOINLINE void fill(Identity& id) {
  std::fill(std::begin(id.build.bytes), std::end(id.build.bytes), char{1});
  std::fill(std::begin(id.module.bytes), std::end(id.module.bytes), char{67});
  std::fill(std::begin(id.rest), std::end(id.rest), char{2});
}

MPT_NOINLINE int module_sum(const Identity& id) {
  int sum = 0;
  for (char c : id.module.bytes) sum += c;
  return sum;
}

}  // namespace

// Issue #217, MSVC 14.52: the second copy still held the old member. See the top CMakeLists.txt.
TEST_CASE("compiler: a member zeroed in a copy stays zero when that is copied") {
  Identity original;
  fill(original);
  Identity blank = original;
  blank.module = {};
  Identity copy = blank;
  CHECK(module_sum(copy) == 0);
  CHECK(module_sum(original) == 32 * 67);
}
