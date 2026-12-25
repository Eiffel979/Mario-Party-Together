// A load after a fault inside an interrupt handler that ran at a call boundary (the interrupt stack, with
// the interrupted thread parked): nothing of the abandoned step may reach the loaded game. Netplay's
// recovery does exactly this. Synthetic code only.
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "../src/context.h"
#include "harness.h"
#include "mpt/gc/host_call.h"
#include "mpt_gc/os.h"
#include "mpt_gc/vi.h"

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

void (*g_fault)() = nullptr;  // what the handler does wrong; null: nothing
volatile u32* g_fired = nullptr;

void onAlarm(OSAlarm*, OSContext*) {
  *g_fired = *g_fired + 1;
  if (g_fault != nullptr) g_fault();
}

// Every frame waits for an alarm with time queries, so its handler runs at a call boundary.
void alarmGame() {
  auto* alarm = static_cast<OSAlarm*>(OSAllocFromArenaLo(sizeof(OSAlarm), 32));
  auto* fired = static_cast<u32*>(OSAllocFromArenaLo(32, 32));
  g_fired = fired;
  *g_fired = 0;
  OSCreateAlarm(alarm);
  for (;;) {
    const u32 before = *g_fired;
    OSSetAlarm(alarm, OSMillisecondsToTicks(1), &onAlarm);
    while (*g_fired == before) (void)OSGetTime();
    VIWaitForRetrace();
  }
}

void recoversFrom(void (*fault)(), const char* message) {
  g_fault = nullptr;
  Game g{&alarmGame};
  auto sdk = boot(g);
  stepN(*sdk, 3);
  const std::vector<std::byte> good = sdk->saveState();
  std::vector<std::uint64_t> want;
  for (int i = 0; i < 5; ++i) {
    stepN(*sdk, 1);
    want.push_back(sdk->stateHash());
  }
  for (int round = 0; round < 2; ++round) {
    CAPTURE(round);
    REQUIRE(sdk->loadState(good).ok());
    g_fault = fault;
    CHECK(step(*sdk) == StepStatus::faulted);
    g_fault = nullptr;
    CAPTURE(sdk->fault());
    CHECK(sdk->fault().find(message) != std::string::npos);
    // The stack that faulted was the interrupt coroutine's: its slot has the saved pointer.
    CHECK_FALSE(sdk->saveState().empty());
    CHECK(sdk->lastScrub().unresolved == 0);
    REQUIRE(sdk->loadState(good).ok());
    CHECK(detail::mpt_gc_host_sp == nullptr);
    CHECK(sdk->fault().empty());
    for (std::uint64_t h : want) {
      REQUIRE(step(*sdk) == StepStatus::running);
      CHECK(sdk->stateHash() == h);
    }
  }
}

}  // namespace

TEST_CASE("a load recovers from OSPanic in an interrupt handler at a call boundary") {
  recoversFrom([] { OSPanic("handler.c", 7, "in the handler"); }, "in the handler");
}

TEST_CASE("a load recovers from an exception that left a host call in such a handler") {
  recoversFrom([] { onHostStack([] { throw std::runtime_error("disc removed"); }); }, "disc removed");
}

TEST_CASE("a load recovers from an SDK call inside a host call in such a handler") {
  recoversFrom([] { onHostStack([] { VIWaitForRetrace(); }); }, "host call");
}

#if defined(MPT_TEST_STACK_PROBE)
namespace {
const void* volatile g_frame_seen = nullptr;  // keeps the compiler from shrinking the frame
__attribute__((noinline)) void hugeFrame() {
  volatile std::byte frame[300 * 1024];
  frame[0] = std::byte{1};
  g_frame_seen = const_cast<const std::byte*>(&frame[0]);
}
}  // namespace

TEST_CASE("a load recovers from a refused frame in such a handler") {
  recoversFrom(&hugeFrame, "stack overflow on the interrupt stack: a frame of ");
}
#endif
