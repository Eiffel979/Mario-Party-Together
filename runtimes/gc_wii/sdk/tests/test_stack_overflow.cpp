// Issue #188: host libraries never run on an arena stack, and a frame that steps over a stack's canary
// is a deterministic fault. Synthetic code only: "host library" functions with frames larger than the
// SDK's 64 KiB test stacks, as webgpu_dawn.dll has. Nothing here uses the API that fixed the issue, so
// this file also compiles, and fails, against the SDK from before it.
#include <cstring>
#include <string>
#include <vector>

#include "harness.h"
#include "mpt_gc/coro.h"
#include "mpt_gc/dvd.h"
#include "mpt_gc/os.h"
#include "mpt_gc/vi.h"

// An ASan build keeps its own checks, and Linux has no probe hook yet: there only the band is checked.
#if defined(_WIN32)
#define MPT_TEST_STACK_PROBE 1
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#undef MPT_TEST_STACK_PROBE
#endif
#endif
#endif

using namespace mpt;
using namespace mpt::gc;
using namespace mpt::gc::test;

namespace {

constexpr std::uint32_t kStack = 64 * 1024;      // the smallest stack the SDK accepts
constexpr std::size_t kBigFrame = 77 * 1024;     // the frame size issue #188 found in Dawn
constexpr std::size_t kSlots = kMaxThreads + 1;  // SDK threads and the interrupt coroutine

const void* g_frame_seen = nullptr;

// A function with a large frame that touches only its lowest bytes: it steps over the canary.
__attribute__((noinline)) void bigFrame() {
  volatile std::byte frame[kBigFrame];
  frame[0] = std::byte{0x77};
  frame[1] = std::byte{0x78};
  g_frame_seen = const_cast<const std::byte*>(&frame[0]);
}

SdkConfig smallStacks() {
  SdkConfig c;
  c.thread_stack_bytes = kStack;
  return c;
}

std::byte* slotLo(const Sdk& sdk, std::size_t slot) {
  return sdk.arenaBase() + sdk.arenaSize() - (kSlots - slot) * kStack;
}

bool inArena(const Sdk& sdk, const void* p) {
  const auto* b = static_cast<const std::byte*>(p);
  return b >= sdk.arenaBase() && b < sdk.arenaBase() + sdk.arenaSize();
}

// The bytes below slot 0: the end of the memory-card region, which a blank card leaves zero.
constexpr std::size_t kBelow = 32 * 1024;
bool allZero(const std::byte* lo, std::size_t n) {
  return std::vector<std::byte>(lo, lo + n) == std::vector<std::byte>(n);
}
bool cleanBelowSlot0(const Sdk& sdk) { return allZero(slotLo(sdk, 0) - kBelow, kBelow); }

class BigFrameFiles final : public IFileSource {
 public:
  std::span<const FileSourceEntry> entries() const override { return inner_.entries(); }
  bool read(std::uint32_t entry, std::uint64_t offset, std::span<std::byte> dst) const override {
    bigFrame();
    return inner_.read(entry, offset, dst);
  }

 private:
  MemoryFileSource inner_{{{"a.bin", std::vector<std::byte>(64, std::byte{0x5A})}}};
};

// Every frame of the chain is just under 4 KiB, so the compiler probes none of them. Each gets the
// address of the one above it, so that the compiler cannot turn the recursion into a loop.
__attribute__((noinline)) int smallFrames(int depth, volatile std::byte* above) {
  volatile std::byte frame[3900];
  frame[0] = static_cast<std::byte>(depth);
  if (depth == 0) {
    g_frame_seen = const_cast<const std::byte*>(&frame[0]);
    return static_cast<int>(frame[0]);
  }
  const int below = smallFrames(depth - 1, frame);
  return below + static_cast<int>(frame[0]) + static_cast<int>(above[0]);
}

#if defined(MPT_TEST_STACK_PROBE)
OSThread g_thread;
void* threadBody(void*) {
  bigFrame();
  return nullptr;
}
#endif

}  // namespace

TEST_CASE("a host file source with a large frame does not run on the game's stack (#188)") {
  g_frame_seen = nullptr;
  BigFrameFiles files;
  SdkConfig cfg = smallStacks();
  cfg.files = &files;
  std::byte got{};
  Game g{[&] {
    DVDFileInfo fi;
    CHECK(DVDOpen("/a.bin", &fi));
    alignas(32) std::byte buf[64];
    CHECK(DVDReadPrio(&fi, buf, 64, 0, 2) == 64);
    got = buf[63];
    DVDClose(&fi);
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g, cfg);
  CHECK(step(*sdk) == StepStatus::running);
  CHECK(got == std::byte{0x5A});
  REQUIRE(g_frame_seen != nullptr);
  CHECK_FALSE(inArena(*sdk, g_frame_seen));
  CHECK(cleanBelowSlot0(*sdk));
}

TEST_CASE("a host report sink with a large frame does not run on the game's stack (#188)") {
  g_frame_seen = nullptr;
  std::string text;
  Game g{[&] {
    VIWaitForRetrace();
    OSReport("value %d", 42);
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g, smallStacks());
  sdk->setReportSink([&](const char* t) {
    bigFrame();
    text = t;
  });
  stepN(*sdk, 3);
  CHECK(text == "value 42");
  REQUIRE(g_frame_seen != nullptr);
  CHECK_FALSE(inArena(*sdk, g_frame_seen));
  CHECK(cleanBelowSlot0(*sdk));
}

#if defined(MPT_TEST_STACK_PROBE)
TEST_CASE("a game frame that steps over the canary faults before it writes a byte (#188)") {
  Game g{[&] {
    VIWaitForRetrace();
    bigFrame();
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g, smallStacks());
  CHECK(step(*sdk) == StepStatus::running);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("stack overflow in SDK thread slot 0") != std::string::npos);
  CHECK(cleanBelowSlot0(*sdk));
  CHECK(step(*sdk) == StepStatus::faulted);  // and it stays faulted
}

TEST_CASE("a frame that steps over a thread's canary does not reach the stack below it (#188)") {
  std::vector<std::byte> below;
  Game g{[&] {
    OSCreateThread(&g_thread, &threadBody, nullptr, nullptr, 0, 20, 0);
    VIWaitForRetrace();
    OSResumeThread(&g_thread);
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g, smallStacks());
  CHECK(step(*sdk) == StepStatus::running);
  below.assign(slotLo(*sdk, 0) + 16 * 1024, slotLo(*sdk, 1));  // slot 0 is live and waits below slot 1
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("stack overflow in SDK thread slot 1") != std::string::npos);
  // The frame would have written 77 KiB below slot 1's top, that is about 13 KiB into slot 0.
  const std::byte* at = slotLo(*sdk, 1) - 14 * 1024;
  CHECK(std::memcmp(at, below.data() + below.size() - 14 * 1024, 2048) == 0);
}

TEST_CASE("a title coroutine's large frame faults too (#188)") {
  struct Co {
    void* sp = nullptr;
    void* back = nullptr;
  } co;
  static Co* s_co = nullptr;
  s_co = &co;
  std::byte* stack = nullptr;
  Game g{[&] {
    stack = static_cast<std::byte*>(OSAllocFromArenaLo(2 * kStack, 4096));
    std::memset(stack, 0, 2 * kStack);
    co.sp = mpt_gc_coro_make(
        stack + kStack, kStack,
        [](void*) {
          bigFrame();
          mpt_gc_coro_switch(&s_co->sp, s_co->back);
        },
        nullptr);
    mpt_gc_coro_switch(&co.back, co.sp);
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g, smallStacks());
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("stack overflow") != std::string::npos);
  CHECK(allZero(stack, kStack));
}
#endif

TEST_CASE("frames too small for a stack probe cannot cross the band either (#188)") {
  // More frames than fit, in several phases, so the chain's return addresses fall differently against
  // the canary each time. The deepest frame ends below the stack.
  for (int phase = 0; phase < 8; ++phase) {
    CAPTURE(phase);
    volatile int sink = 0;
    Game g{[&] {
      volatile std::byte* shift = static_cast<volatile std::byte*>(__builtin_alloca(16 + phase * 480));
      shift[0] = std::byte{1};
      sink = smallFrames(16, shift);
      for (;;) VIWaitForRetrace();
    }};
    auto sdk = boot(g, smallStacks());
    g_frame_seen = nullptr;
    CHECK(step(*sdk) == StepStatus::faulted);
    CHECK(static_cast<const std::byte*>(g_frame_seen) < slotLo(*sdk, 0));  // it did run off the stack
    CHECK(sdk->fault().find("stack overflow in SDK thread slot 0") != std::string::npos);
  }
}
