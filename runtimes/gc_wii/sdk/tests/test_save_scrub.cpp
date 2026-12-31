// ADR 0014 rules 2 and 3 on synthetic games: the save-state scrub of dead stack (written copy only)
// and the switch check. No game code, no game data.
#include <cstdlib>
#include <cstring>

#include "../src/context.h"
#include "harness.h"
#include "mpt_gc/coro.h"
#include "mpt_gc/os.h"
#include "mpt_gc/vi.h"

using namespace mpt;
using namespace mpt::gc;
using namespace mpt::gc::test;

namespace {

// The arena's bytes in a state with no registered regions: the arena is its last part.
std::span<const std::byte> arenaIn(const std::vector<std::byte>& state, const Sdk& sdk) {
  return std::span<const std::byte>(state).subspan(state.size() - sdk.arenaSize(), sdk.arenaSize());
}

std::vector<std::byte> liveArena(const Sdk& sdk) {
  return std::vector<std::byte>(sdk.arenaBase(), sdk.arenaBase() + sdk.arenaSize());
}

OSThread g_worker;
void* g_worker_stack_mark = nullptr;

// A deep call that returns: it leaves a dead frame below the worker's suspended one.
__attribute__((noinline)) void dirtyBelow() {
  volatile std::byte deep[8192];
  for (std::size_t i = 0; i < sizeof deep; ++i) deep[i] = std::byte{0x3C};
  g_worker_stack_mark = const_cast<std::byte*>(&deep[0]);
}

void* workerMain(void*) {
  for (;;) {
    dirtyBelow();
    VIWaitForRetrace();
  }
}

struct TitleCo {
  std::byte* stack = nullptr;
  std::size_t size = 0;
  void* sp = nullptr;
  void* back = nullptr;
  int runs = 0;
};
TitleCo* g_co = nullptr;

void coBody(void*) {
  for (;;) {
    dirtyBelow();
    ++g_co->runs;
    mpt_gc_coro_switch(&g_co->sp, g_co->back);
  }
}

void scrubGameMain(void*) {
  OSCreateThread(&g_worker, &workerMain, nullptr, nullptr, 0, 12, 0);
  OSResumeThread(&g_worker);
  // A title coroutine on an arena stack (as MP4's HuPrc processes are), entered once per frame.
  auto* co = static_cast<TitleCo*>(OSAllocFromArenaLo(sizeof(TitleCo), 32));
  co->size = 32 * 1024;
  co->stack = static_cast<std::byte*>(OSAllocFromArenaLo(co->size, 32));
  std::memset(co->stack, 0x11, co->size);
  co->sp = mpt_gc_coro_make(co->stack, co->size, &coBody, nullptr);
  co->back = nullptr;
  co->runs = 0;
  g_co = co;
  for (;;) {
    mpt_gc_coro_switch(&co->back, co->sp);
    VIWaitForRetrace();
  }
}

std::unique_ptr<Sdk> bootScrubGame() {
  std::unique_ptr<Sdk> sdk;
  REQUIRE(Sdk::create(SdkConfig{}, &scrubGameMain, nullptr, sdk).ok());
  return sdk;
}

Sdk::TitleStacks titleStacks() {
  Sdk::TitleStacks t;
  t.stacks.push_back({g_co->stack, g_co->stack + g_co->size});
  t.saved_sps.push_back(g_co->sp);
  return t;
}

}  // namespace

TEST_CASE("saveState scrubs dead stack in the written copy and never in the live arena") {
  auto sdk = bootScrubGame();
  stepN(*sdk, 5);
  const std::vector<std::byte> before = liveArena(*sdk);
  const std::uint64_t hash = sdk->stateHash();
  const std::vector<std::byte> state = sdk->saveState(titleStacks());
  CHECK(liveArena(*sdk) == before);  // rule 2: the live arena is never changed
  CHECK(sdk->stateHash() == hash);

  const Sdk::ScrubReport& r = sdk->lastScrub();
  CHECK(r.unresolved == 0);
  CHECK(r.stacks == 4);  // the root thread, the interrupt coroutine, the worker and the title coroutine
  CHECK(r.whole == kMaxThreads - 2);  // every other SDK thread slot is free
#if defined(_WIN32)
  CHECK(r.home_areas + r.fresh == r.stacks);  // Win64: every suspended switch call has a home area
#else
  CHECK(r.home_areas == 0);  // SysV has no home area
#endif
  CHECK(r.bytes > 0);

  // Every byte the scrub changed is paint in the copy, and the dead frames are gone.
  const std::span<const std::byte> copy = arenaIn(state, *sdk);
  std::uint64_t changed = 0;
  for (std::size_t i = 0; i < before.size(); ++i) {
    if (copy[i] == before[i]) continue;
    ++changed;
    REQUIRE(copy[i] == Sdk::kStackScrubPaint);
  }
  CHECK(changed > 4096);
  REQUIRE(g_worker_stack_mark != nullptr);
  const std::size_t mark = static_cast<std::size_t>(static_cast<std::byte*>(g_worker_stack_mark) - sdk->arenaBase());
  CHECK(before[mark] == std::byte{0x3C});
  CHECK(copy[mark] == Sdk::kStackScrubPaint);
  // The title coroutine's stack below its saved stack pointer, and nothing in its saved frame.
  const std::size_t co_lo = static_cast<std::size_t>(g_co->stack - sdk->arenaBase());
  const std::size_t co_sp = static_cast<std::size_t>(static_cast<std::byte*>(g_co->sp) - sdk->arenaBase());
  for (std::size_t i = co_lo; i < co_sp; ++i) REQUIRE(copy[i] == Sdk::kStackScrubPaint);
#if defined(_WIN32)
  constexpr std::size_t kSavedFrame = 272;  // the Win64 switch frame, return address included
#else
  constexpr std::size_t kSavedFrame = 64;  // the SysV switch frame
#endif
  for (std::size_t i = co_sp; i < co_sp + kSavedFrame; ++i) REQUIRE(copy[i] == before[i]);
#if defined(_WIN32)
  // The home area the switch's caller reserved above the frame is dead: painted.
  bool home_had_data = false;
  for (std::size_t i = co_sp + kSavedFrame; i < co_sp + kSavedFrame + 32; ++i) {
    REQUIRE(copy[i] == Sdk::kStackScrubPaint);
    home_had_data = home_had_data || before[i] != Sdk::kStackScrubPaint;
  }
  CHECK(home_had_data);  // so the paint shows
#endif
}

TEST_CASE("a scrubbed state loads and runs on to the same hashes as the run that saved it") {
  auto sdk = bootScrubGame();
  stepN(*sdk, 7);
  const std::vector<std::byte> state = sdk->saveState(titleStacks());
  std::vector<std::uint64_t> first;
  for (int i = 0; i < 20; ++i) {
    REQUIRE(step(*sdk) == StepStatus::running);
    first.push_back(sdk->stateHash());
  }
  const int runs = g_co->runs;
  REQUIRE(sdk->loadState(state).ok());
  std::vector<std::uint64_t> second;
  for (int i = 0; i < 20; ++i) {
    REQUIRE(step(*sdk) == StepStatus::running);
    second.push_back(sdk->stateHash());
  }
  CHECK(first == second);
  CHECK(g_co->runs == runs);  // the coroutine resumed from its scrubbed stack
}

TEST_CASE("a stack with no saved stack pointer in it is left as it is and reported") {
  auto sdk = bootScrubGame();
  stepN(*sdk, 3);
  Sdk::TitleStacks t = titleStacks();
  t.saved_sps.clear();
  (void)sdk->saveState(t);
  CHECK(sdk->lastScrub().unresolved == 1);
  CHECK(sdk->lastScrub().stacks == 3);
}

#if defined(_WIN32) && defined(_M_X64)
namespace {
int g_compares = 0;
int compareAndWait(const void* a, const void* b) {
  ++g_compares;
  VIWaitForRetrace();  // an SDK call boundary that leaves the stack, under the CRT's qsort
  return *static_cast<const int*>(a) - *static_cast<const int*>(b);
}

void qsortGameMain(void*) {
  int values[4] = {3, 1, 2, 0};
  VIWaitForRetrace();
  std::qsort(values, 4, sizeof values[0], &compareAndWait);
  for (;;) VIWaitForRetrace();
}

}  // namespace
#endif

namespace {
struct SwitchCheckOn {
  bool was = switchCheck();
  SwitchCheckOn() { setSwitchCheck(true); }
  ~SwitchCheckOn() { setSwitchCheck(was); }
};
}  // namespace

TEST_CASE("the switch check passes switches under game code only") {
  const SwitchCheckOn on;
  auto sdk = bootScrubGame();
  stepN(*sdk, 30);
  CHECK(sdk->fault().empty());
}

#if defined(_WIN32) && defined(_M_X64)
TEST_CASE("the switch check faults a switch under the CRT") {
  const SwitchCheckOn on;
  std::unique_ptr<Sdk> sdk;
  REQUIRE(Sdk::create(SdkConfig{}, &qsortGameMain, nullptr, sdk).ok());
  REQUIRE(step(*sdk) == StepStatus::running);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(g_compares == 1);
  CHECK(sdk->fault().find("switch check (ADR 0014 rule 3)") != std::string::npos);
  MESSAGE(sdk->fault());
}

// Calls fn from a frame whose return address, as its unwind data describes it, is 0: what a walk meets
// when it has lost its way. The real return address is above the two zeros. The nop keeps the unwinder
// from taking "addq, retq" for an epilogue it should follow by hand.
extern "C" __attribute__((naked, noinline, used)) void mpt_test_call_over_zero_return(void (*)()) {
  __asm__(
      ".seh_proc mpt_test_call_over_zero_return\n\t"
      "pushq $0\n\t"
      "pushq $0\n\t"
      "subq $40, %rsp\n\t"
      ".seh_stackalloc 40\n\t"
      ".seh_endprologue\n\t"
      "callq *%rcx\n\t"
      "nop\n\t"
      "addq $56, %rsp\n\t"
      "retq\n\t"
      ".seh_endproc\n\t");
}

namespace {
int g_zero_waits = 0;
__attribute__((noinline)) void waitOnce() {
  VIWaitForRetrace();
  ++g_zero_waits;
}

void zeroReturnGameMain(void*) {
  VIWaitForRetrace();
  mpt_test_call_over_zero_return(&waitOnce);
  for (;;) VIWaitForRetrace();
}
}  // namespace

// #186: a walk that ends at 0 has not seen the frames above it, so it cannot pass a switch.
TEST_CASE("the switch check faults a walk that ends at a zero return address") {
  std::unique_ptr<Sdk> sdk;
  {
    const SwitchCheckOn on;
    REQUIRE(Sdk::create(SdkConfig{}, &zeroReturnGameMain, nullptr, sdk).ok());
    REQUIRE(step(*sdk) == StepStatus::running);
    CHECK(step(*sdk) == StepStatus::faulted);
    CHECK(sdk->fault().find("reached a zero return address") != std::string::npos);
    CHECK(g_zero_waits == 0);
  }
  // Without the check the same call runs and returns, so nothing but the check stopped it.
  const bool was = switchCheck();
  setSwitchCheck(false);
  sdk.reset();
  REQUIRE(Sdk::create(SdkConfig{}, &zeroReturnGameMain, nullptr, sdk).ok());
  for (int i = 0; i < 4; ++i) CHECK(step(*sdk) == StepStatus::running);
  CHECK(g_zero_waits == 1);
  setSwitchCheck(was);
}

TEST_CASE("with the switch check off, the same switch runs") {
  setSwitchCheck(false);
  g_compares = 0;
  std::unique_ptr<Sdk> sdk;
  REQUIRE(Sdk::create(SdkConfig{}, &qsortGameMain, nullptr, sdk).ok());
  for (int i = 0; i < 12; ++i) REQUIRE(step(*sdk) == StepStatus::running);
  CHECK(g_compares > 1);
}
#endif

// A2 (qa, PR #181): a thread that ran and exited leaves a free slot, painted whole; a thread created
// but never resumed and a title coroutine made but never entered are fresh contexts, scrubbed but
// for their saved frame.
namespace {
OSThread g_exiter;
OSThread g_never_run;
void* g_exiter_mark = nullptr;
TitleCo* g_fresh = nullptr;

__attribute__((noinline)) void markExiter() {
  volatile std::byte deep[4096];
  for (std::size_t i = 0; i < sizeof deep; ++i) deep[i] = std::byte{0x5A};
  g_exiter_mark = const_cast<std::byte*>(&deep[2048]);
}

void* exiterMain(void*) {
  markExiter();
  return nullptr;
}

void* neverRunMain(void*) { return nullptr; }

void freshGameMain(void*) {
  OSCreateThread(&g_exiter, &exiterMain, nullptr, nullptr, 0, 12, 0);
  OSResumeThread(&g_exiter);
  OSCreateThread(&g_never_run, &neverRunMain, nullptr, nullptr, 0, 13, 0);
  auto* co = static_cast<TitleCo*>(OSAllocFromArenaLo(sizeof(TitleCo), 32));
  co->size = 16 * 1024;
  co->stack = static_cast<std::byte*>(OSAllocFromArenaLo(co->size, 32));
  std::memset(co->stack, 0x11, co->size);
  co->sp = mpt_gc_coro_make(co->stack, co->size, &coBody, nullptr);
  g_fresh = co;
  for (;;) VIWaitForRetrace();
}
}  // namespace

TEST_CASE("exited threads are painted whole and fresh contexts are recognised") {
  g_exiter_mark = nullptr;
  std::unique_ptr<Sdk> sdk;
  REQUIRE(Sdk::create(SdkConfig{}, &freshGameMain, nullptr, sdk).ok());
  stepN(*sdk, 6);
  REQUIRE(g_exiter_mark != nullptr);
  REQUIRE(g_fresh != nullptr);
  REQUIRE(detail::context_is_fresh(g_fresh->sp));
  Sdk::TitleStacks t;
  t.stacks.push_back({g_fresh->stack, g_fresh->stack + g_fresh->size});
  t.saved_sps.push_back(g_fresh->sp);
  const std::vector<std::byte> before = liveArena(*sdk);
  const std::vector<std::byte> state = sdk->saveState(t);
  const Sdk::ScrubReport& r = sdk->lastScrub();
  CHECK(r.unresolved == 0);
  CHECK(r.stacks == 4);                 // the root, the interrupt coroutine, the unrun thread, the title coroutine
  CHECK(r.fresh == 2);                  // the unrun thread and the title coroutine
  CHECK(r.whole == kMaxThreads - 2);    // the exited thread's slot is among them
  const std::span<const std::byte> copy = arenaIn(state, *sdk);
  const std::size_t mark = static_cast<std::size_t>(static_cast<std::byte*>(g_exiter_mark) - sdk->arenaBase());
  CHECK(before[mark] == std::byte{0x5A});
  CHECK(copy[mark] == Sdk::kStackScrubPaint);
  // The fresh coroutine: below its frame and above it (the 16 bytes make_context leaves) painted,
  // the frame kept.
  const std::size_t lo = static_cast<std::size_t>(g_fresh->stack - sdk->arenaBase());
  const std::size_t hi = lo + g_fresh->size;
  const std::size_t sp = static_cast<std::size_t>(static_cast<std::byte*>(g_fresh->sp) - sdk->arenaBase());
  const std::size_t frame = detail::context_frame_bytes();
  REQUIRE(sp + frame < hi);
  for (std::size_t i = lo; i < sp; ++i) REQUIRE(copy[i] == Sdk::kStackScrubPaint);
  for (std::size_t i = sp; i < sp + frame; ++i) REQUIRE(copy[i] == before[i]);
  for (std::size_t i = sp + frame; i < hi; ++i) REQUIRE(copy[i] == Sdk::kStackScrubPaint);
}

namespace {
std::uintptr_t g_entry_return = 0;
void* g_tramp_back = nullptr;
void* g_tramp_sp = nullptr;

__attribute__((noinline)) void trampolineEntry(void*) {
  g_entry_return = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0));
  for (;;) mpt_gc_coro_switch(&g_tramp_sp, g_tramp_back);
}
}  // namespace

TEST_CASE("the context trampoline is recognised as a context's first frame") {
  std::vector<std::byte> stack(16 * 1024);
  g_tramp_sp = mpt_gc_coro_make(stack.data(), stack.size(), &trampolineEntry, nullptr);
  CHECK(detail::context_is_fresh(g_tramp_sp));
  mpt_gc_coro_switch(&g_tramp_back, g_tramp_sp);
  CHECK_FALSE(detail::context_is_fresh(g_tramp_sp));  // it has run and switched away
  REQUIRE(g_entry_return != 0);
  CHECK(detail::is_context_trampoline_return(g_entry_return));  // the entry returns into the trampoline
  CHECK_FALSE(detail::is_context_trampoline_return(g_entry_return + 64));
  CHECK_FALSE(detail::is_context_trampoline_return(reinterpret_cast<std::uintptr_t>(&trampolineEntry)));
}
