// Host calls (mpt/gc/host_call.h, issue #188): where they run, what they may not do, and that nothing of
// them enters a save state. Synthetic code only.
#include <xmmintrin.h>

#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "../src/context.h"
#include "harness.h"
#include "mpt/gc/host_call.h"
#include "mpt_gc/coro.h"
#include "mpt_gc/os.h"
#include "mpt_gc/vi.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using namespace mpt;
using namespace mpt::gc;
using namespace mpt::gc::test;

namespace {

#if defined(_WIN32)  // for the leak test, which needs the thread's stack limits
__attribute__((noinline)) std::uintptr_t deepHostFrame(int fill) {
  volatile std::uintptr_t frame[96 * 1024 / sizeof(std::uintptr_t)];
  for (std::size_t i = 0; i < sizeof frame / sizeof frame[0]; ++i) frame[i] = reinterpret_cast<std::uintptr_t>(&frame[i]);
  return frame[static_cast<std::size_t>(fill)];
}
#endif

OSThread g_thread;

}  // namespace

TEST_CASE("onHostStack calls directly outside a game stack") {
  CHECK_FALSE(onArenaStack());
  CHECK(onHostStack([] { return 7; }) == 7);
  Game g{[] {}};
  auto sdk = boot(g);
  CHECK_FALSE(onArenaStack());
  CHECK(onHostStack([] { return std::string("host"); }) == "host");
  requireHostStack("nothing");
}

TEST_CASE("a host call runs off the arena, in order, and comes back to the same game stack") {
  Log log;
  void* co_back = nullptr;
  static void* s_co_sp = nullptr;
  static void** s_back = nullptr;
  static Log* s_log = nullptr;
  s_back = &co_back;
  s_log = &log;
  const auto call = [](const char* who) {
    CHECK(onArenaStack());
    s_log->add(std::string(who) + ">");
    const bool arena = onHostStack([&] {
      s_log->add(std::string(who) + "!");
      CHECK(onHostStack([] { return !onArenaStack(); }));  // nested: a plain call
      return onArenaStack();
    });
    CHECK_FALSE(arena);
    CHECK(onArenaStack());
    s_log->add(std::string(who) + "<");
  };
  static auto s_call = call;
  Game g{[&] {
    OSCreateThread(
        &g_thread,
        [](void*) -> void* {
          s_call("thread");
          return nullptr;
        },
        nullptr, nullptr, 0, 12, 0);
    OSResumeThread(&g_thread);
    VISetPreRetraceCallback([](u32) { s_call("irq"); });
    auto* stack = static_cast<std::byte*>(OSAllocFromArenaLo(32 * 1024, 32));
    s_co_sp = mpt_gc_coro_make(
        stack, 32 * 1024,
        [](void*) {
          s_call("co");
          mpt_gc_coro_switch(&s_co_sp, *s_back);
        },
        nullptr);
    mpt_gc_coro_switch(&co_back, s_co_sp);
    s_call("main");
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g);
  stepN(*sdk, 2);
  CHECK(log.joined() == "thread> thread! thread< co> co! co< main> main! main< irq> irq! irq<");
}

TEST_CASE("a host call runs with the SDK's MXCSR and leaves the host's and the game's alone") {
  constexpr unsigned kFlush = 0x8040;  // FTZ and DAZ, as an audio library may leave on a host thread
  unsigned in_call = 0, after = 0;
  Game g{[&] {
    in_call = onHostStack([] {
      const unsigned was = _mm_getcsr();
      _mm_setcsr(was | kFlush);
      return was;
    });
    after = _mm_getcsr();
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g);
  const unsigned host = _mm_getcsr();
  _mm_setcsr(host | kFlush);
  CHECK(step(*sdk) == StepStatus::running);
  CHECK((_mm_getcsr() & kFlush) == kFlush);
  _mm_setcsr(host);
  CHECK((in_call & kFlush) == 0);
  CHECK((after & kFlush) == 0);
}

TEST_CASE("no state can be saved from a host call, and a refused save changes nothing") {
  Sdk* live = nullptr;
  std::size_t in_call = 1, in_sink = 1;
  Game g{[&] {
    VIWaitForRetrace();
    in_call = onHostStack([&] { return live->saveState().size(); });
    OSReport("x");
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g);
  live = sdk.get();
  sdk->setReportSink([&](const char*) { in_sink = live->saveState().size(); });
  stepN(*sdk, 2);
  CHECK(in_call == 0);
  CHECK(in_sink == 0);
  CHECK_FALSE(sdk->saveState().empty());
}

TEST_CASE("a game stack switch inside a host call is a fault") {
  Game g{[&] {
    VIWaitForRetrace();
    onHostStack([] { VIWaitForRetrace(); });
    CHECK(false);
  }};
  auto sdk = boot(g);
  CHECK(step(*sdk) == StepStatus::running);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("host call") != std::string::npos);
  CHECK_FALSE(sdk->saveState().empty());
  CHECK(sdk->lastScrub().unresolved == 0);  // the parked stack is in the state, its host frames are not
}

TEST_CASE("an exception that leaves a host call is a fault, not an unwind through game frames") {
  Game g{[&] {
    onHostStack([] { throw std::runtime_error("disc removed"); });
    CHECK(false);
  }};
  auto sdk = boot(g);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault() == "an exception left a host call: disc removed");
}

TEST_CASE("requireHostStack faults on a game stack and names the caller") {
  Game g{[&] {
    onHostStack([] { requireHostStack("fine here"); });
    requireHostStack("the renderer");
    CHECK(false);
  }};
  auto sdk = boot(g);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("the renderer ran on a game stack") != std::string::npos);
}

TEST_CASE("a write below the root stack that skipped the canary is a fault") {
  // What a DLL's frame would do: its stack probe is its own, so only its bytes show.
  Sdk* live = nullptr;
  Game g{[&] {
    VIWaitForRetrace();
    std::byte* stacks = live->arenaBase() + live->arenaSize() - std::size_t{kMaxThreads + 1} * 256 * 1024;
    stacks[-0x1528] = std::byte{1};
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g);
  live = sdk.get();
  CHECK(step(*sdk) == StepStatus::running);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("wrote below its stack") != std::string::npos);
  CHECK_FALSE(sdk->saveState().empty());
  CHECK(sdk->lastScrub().stray == 1);
}

#if defined(_WIN32)
TEST_CASE("no address of the host stack enters a save state") {
  std::uintptr_t deep = 0;
  Game g{[&] {
    for (int i = 0;; ++i) {
      // The result stays on the host's side: returned, it would be the game's own local.
      onHostStack([&] { deep = deepHostFrame(i); });
      VIWaitForRetrace();
    }
  }};
  auto sdk = boot(g);
  stepN(*sdk, 3);
  const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
  ULONG_PTR lo = 0, hi = 0;
  GetCurrentThreadStackLimits(&lo, &hi);
  REQUIRE(reinterpret_cast<ULONG_PTR>(tib->StackBase) == hi);  // the switches restored the thread's own
  const std::vector<std::byte> state = sdk->saveState();
  REQUIRE(state.size() >= sdk->arenaSize());
  const std::byte* arena = state.data() + state.size() - sdk->arenaSize();
  // The root coroutine's argument is the host-side Game object of this test: a real title passes null
  // (its main() takes no host pointer). Everything else that points into the host stack is a leak.
  std::size_t leaks = 0;
  for (std::size_t i = 0; i + 8 <= sdk->arenaSize(); i += 8) {
    std::uint64_t w = 0;
    std::memcpy(&w, arena + i, 8);
    if (w >= lo && w < hi && (w < reinterpret_cast<std::uintptr_t>(&deep) - 4096 ||
                              w > reinterpret_cast<std::uintptr_t>(&g) + 4096)) {
      ++leaks;
      MESSAGE("host stack address at arena offset ", i, " of ", sdk->arenaSize(), ": ", hi - w, " bytes below the stack's base");
    }
  }
  CHECK(leaks == 0);
}
#endif
