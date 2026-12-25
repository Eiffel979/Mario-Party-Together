// The SDK's own __chkstk (context.cpp, issue #188): registers, page touching on host threads, and which
// stacks it takes over. Windows only, and not in ASan builds, which keep the compiler's stack checks.
#if defined(_WIN32)
#define MPT_TEST_STACK_PROBE 1
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#undef MPT_TEST_STACK_PROBE
#endif
#endif
#endif

#if defined(MPT_TEST_STACK_PROBE)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>
#include <string>

#include "harness.h"
#include "mpt/gc/host_call.h"
#include "mpt_gc/vi.h"

using namespace mpt;
using namespace mpt::gc;
using namespace mpt::gc::test;

namespace {

// The registers a probe must keep, before and after the call: rax rcx rdx r8 r9 r10 r11, and rsp.
struct ProbeRegs {
  std::uint64_t before[8];
  std::uint64_t after[8];
};

}  // namespace

// rcx = the frame size, rdx = out. Calls __chkstk as a function prologue does.
extern "C" __attribute__((naked, noinline)) void mpt_test_call_chkstk(std::uint64_t, ProbeRegs*) {
  __asm__(
      ".seh_proc mpt_test_call_chkstk\n\t"
      "pushq %rbx\n\t"
      ".seh_pushreg %rbx\n\t"
      ".seh_endprologue\n\t"
      "movq %rdx, %rbx\n\t"
      "movq %rcx, %rax\n\t"
      "movabsq $0x1111111111111111, %rcx\n\t"
      "movabsq $0x2222222222222222, %rdx\n\t"
      "movabsq $0x3333333333333333, %r8\n\t"
      "movabsq $0x4444444444444444, %r9\n\t"
      "movabsq $0x5555555555555555, %r10\n\t"
      "movabsq $0x6666666666666666, %r11\n\t"
      "movq %rax, 0(%rbx)\n\t" "movq %rcx, 8(%rbx)\n\t" "movq %rdx, 16(%rbx)\n\t" "movq %r8, 24(%rbx)\n\t"
      "movq %r9, 32(%rbx)\n\t" "movq %r10, 40(%rbx)\n\t" "movq %r11, 48(%rbx)\n\t" "movq %rsp, 56(%rbx)\n\t"
      "callq __chkstk\n\t"
      "movq %rax, 64(%rbx)\n\t" "movq %rcx, 72(%rbx)\n\t" "movq %rdx, 80(%rbx)\n\t" "movq %r8, 88(%rbx)\n\t"
      "movq %r9, 96(%rbx)\n\t" "movq %r10, 104(%rbx)\n\t" "movq %r11, 112(%rbx)\n\t" "movq %rsp, 120(%rbx)\n\t"
      "popq %rbx\n\t"
      "retq\n\t"
      ".seh_endproc\n\t");
}

namespace {

struct ThreadProbe {
  std::uint64_t frame = 0;    // the size to probe; 0: 8 KiB past the end of the stack
  bool committed = false;     // make StackLimit equal DeallocationStack first
  ProbeRegs regs{};
  std::uint64_t limit_before = 0, limit_after = 0, dealloc = 0;
  unsigned long code = 0;     // the exception the probe raised, 0: it returned
  bool done = false;
};

unsigned long guardedProbe(ThreadProbe* p) {
  __try {
    mpt_test_call_chkstk(p->frame, &p->regs);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return GetExceptionCode();
  }
  return 0;
}

DWORD WINAPI probeThread(void* arg) {
  auto* p = static_cast<ThreadProbe*>(arg);
  auto* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
  p->dealloc = __readgsqword(0x1478);
  void* const limit = tib->StackLimit;
  if (p->committed) tib->StackLimit = reinterpret_cast<void*>(p->dealloc);
  p->limit_before = reinterpret_cast<std::uint64_t>(tib->StackLimit);
  if (p->frame == 0) p->frame = reinterpret_cast<std::uint64_t>(__builtin_frame_address(0)) - p->dealloc + 8192;
  p->code = guardedProbe(p);
  p->limit_after = reinterpret_cast<std::uint64_t>(tib->StackLimit);
  if (p->committed) tib->StackLimit = limit;
  p->done = true;
  return 0;
}

void runProbeThread(ThreadProbe& p, std::size_t stack, DWORD flags) {
  const HANDLE t = CreateThread(nullptr, stack, &probeThread, &p, flags, nullptr);
  if (t == nullptr) return;
  WaitForSingleObject(t, 30'000);
  CloseHandle(t);
}

void checkRegs(const ProbeRegs& r) {
  for (int i = 0; i < 8; ++i) {
    CAPTURE(i);
    CHECK(r.after[i] == r.before[i]);
  }
}

}  // namespace

TEST_CASE("the stack probe keeps every register on a host thread, with and without growing its stack") {
  ThreadProbe small;
  small.frame = 4096;
  runProbeThread(small, 256 * 1024, 0);  // 256 KiB committed: nothing to touch
  REQUIRE(small.done);
  CHECK(small.code == 0);
  CHECK(small.limit_after == small.limit_before);
  checkRegs(small.regs);

  ThreadProbe grow;
  grow.frame = 400 * 1024;
  runProbeThread(grow, 1024 * 1024, STACK_SIZE_PARAM_IS_A_RESERVATION);
  REQUIRE(grow.done);
  CHECK(grow.code == 0);
  CHECK(grow.limit_after + 300 * 1024 < grow.limit_before);  // it touched the pages, so the stack grew
  checkRegs(grow.regs);
}

TEST_CASE("a frame larger than the address raises the host thread's own stack overflow") {
  ThreadProbe p;
  p.frame = ~std::uint64_t{0} >> 1;
  runProbeThread(p, 256 * 1024, STACK_SIZE_PARAM_IS_A_RESERVATION);
  REQUIRE(p.done);
  CHECK(p.code == EXCEPTION_STACK_OVERFLOW);
}

TEST_CASE("a fully committed host thread that overflows during a step stays on its own stack") {
  // StackLimit equals DeallocationStack there, as on a game stack. The step must go on untouched.
  ThreadProbe p;
  p.committed = true;
  bool after = false;
  Game g{[&] {
    onHostStack([&] { runProbeThread(p, 1024 * 1024, 0); });
    after = true;
    for (;;) VIWaitForRetrace();
  }};
  auto sdk = boot(g);
  CHECK(step(*sdk) == StepStatus::running);
  CHECK(after);
  CHECK(p.done);  // it came back, or raised its own exception
  CHECK(p.limit_before == p.dealloc);
  CHECK(step(*sdk) == StepStatus::running);
}

TEST_CASE("a game frame larger than the address is refused like any other") {
  static ProbeRegs regs;
  Game g{[&] {
    mpt_test_call_chkstk(~std::uint64_t{0} >> 1, &regs);
    CHECK(false);
  }};
  auto sdk = boot(g);
  CHECK(step(*sdk) == StepStatus::faulted);
  CHECK(sdk->fault().find("a frame of 9223372036854775807 bytes does not fit") != std::string::npos);
}
#endif
