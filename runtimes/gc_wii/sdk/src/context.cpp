// See context.h. Our own minimal switch instead of libco or minicoro: neither is
// available through vcpkg, both would need a new fetch path, and the switch is
// about 40 instructions per ABI. ADR 0008 §1's requirements (caller-provided
// stack memory, identical behaviour on Windows and Linux) are what matter, and
// this meets them. Recorded as an open question for architect.
#include "context.h"

#include "mpt_gc/coro.h"

#include <cstring>

// AddressSanitizer builds (issue #111's sweep; Windows only so far) annotate every stack switch.
#if defined(_WIN32) && defined(__has_feature)
#if __has_feature(address_sanitizer)
#define MPT_GC_ASAN_FIBERS 1
#include <sanitizer/common_interface_defs.h>
#endif
#endif
#ifndef MPT_GC_ASAN_FIBERS
#define MPT_GC_ASAN_FIBERS 0
#endif

#if !defined(__clang__)
#error "The GameCube SDK layer must be built with Clang (ADR 0008 §4)"
#endif
#if !defined(__x86_64__) && !defined(_M_X64)
#error "Context switching is implemented for x86-64 only"
#endif

namespace mpt::gc::detail {

extern "C" void mpt_gc_context_trampoline();

extern "C" {
void* mpt_gc_host_sp = nullptr;
std::uint64_t mpt_gc_overflow_frame = 0;
std::uint64_t mpt_gc_overflow_sp = 0;
const void* mpt_gc_arena_lo = nullptr;
const void* mpt_gc_arena_hi = nullptr;
}

// The stack probe below replaces the CRT's. Not in ASan builds: they have their own stack checks, and
// a jump to the host context would bypass the fiber annotations.
#if defined(_WIN32) && !MPT_GC_ASAN_FIBERS
#define MPT_GC_STACK_PROBE 1
#else
#define MPT_GC_STACK_PROBE 0
#endif

#if defined(_WIN32)

#if MPT_GC_ASAN_FIBERS
// Under AddressSanitizer (issue #111) the naked switch is mpt_gc_switch_context_raw, and
// mpt_gc_switch_context (below) tells ASan about each stack change.
#define MPT_GC_SWITCH_NAKED mpt_gc_switch_context_raw
extern "C" void mpt_gc_switch_context_raw(void** save_sp, void* load_sp);
#else
#define MPT_GC_SWITCH_NAKED mpt_gc_switch_context
#endif

// Win64 frame, from the saved stack pointer upwards (272 bytes):
//   0..159   xmm6..xmm15
//   160      MXCSR (4) + x87 control word (2) + pad
//   168      TIB StackBase        gs:[0x08]
//   176      TIB StackLimit       gs:[0x10]
//   184      TIB DeallocationStack gs:[0x1478]
//   192      TIB GuaranteedStackBytes gs:[0x1748]
//   200..256 r15 r14 r13 r12 rsi rdi rbx rbp
//   264      return address
extern "C" __attribute__((naked)) void MPT_GC_SWITCH_NAKED(void** /*save_sp*/, void* /*load_sp*/) {
  __asm__(
      "pushq %rbp\n\t"
      "pushq %rbx\n\t"
      "pushq %rdi\n\t"
      "pushq %rsi\n\t"
      "pushq %r12\n\t"
      "pushq %r13\n\t"
      "pushq %r14\n\t"
      "pushq %r15\n\t"
      "subq $200, %rsp\n\t"
      "movups %xmm6, 0(%rsp)\n\t"
      "movups %xmm7, 16(%rsp)\n\t"
      "movups %xmm8, 32(%rsp)\n\t"
      "movups %xmm9, 48(%rsp)\n\t"
      "movups %xmm10, 64(%rsp)\n\t"
      "movups %xmm11, 80(%rsp)\n\t"
      "movups %xmm12, 96(%rsp)\n\t"
      "movups %xmm13, 112(%rsp)\n\t"
      "movups %xmm14, 128(%rsp)\n\t"
      "movups %xmm15, 144(%rsp)\n\t"
      "stmxcsr 160(%rsp)\n\t"
      "fnstcw 164(%rsp)\n\t"
      "movq %gs:0x08, %rax\n\t"
      "movq %rax, 168(%rsp)\n\t"
      "movq %gs:0x10, %rax\n\t"
      "movq %rax, 176(%rsp)\n\t"
      "movq %gs:0x1478, %rax\n\t"
      "movq %rax, 184(%rsp)\n\t"
      "movq %gs:0x1748, %rax\n\t"
      "movq %rax, 192(%rsp)\n\t"
      "movq %rsp, (%rcx)\n\t"
#if MPT_GC_STACK_PROBE
      ".globl mpt_gc_load_context\n"  // __chkstk below enters here: load rdx, save nothing
      "mpt_gc_load_context:\n\t"
#endif
      "movq %rdx, %rsp\n\t"
      "movups 0(%rsp), %xmm6\n\t"
      "movups 16(%rsp), %xmm7\n\t"
      "movups 32(%rsp), %xmm8\n\t"
      "movups 48(%rsp), %xmm9\n\t"
      "movups 64(%rsp), %xmm10\n\t"
      "movups 80(%rsp), %xmm11\n\t"
      "movups 96(%rsp), %xmm12\n\t"
      "movups 112(%rsp), %xmm13\n\t"
      "movups 128(%rsp), %xmm14\n\t"
      "movups 144(%rsp), %xmm15\n\t"
      "ldmxcsr 160(%rsp)\n\t"
      "fldcw 164(%rsp)\n\t"
      "movq 168(%rsp), %rax\n\t"
      "movq %rax, %gs:0x08\n\t"
      "movq 176(%rsp), %rax\n\t"
      "movq %rax, %gs:0x10\n\t"
      "movq 184(%rsp), %rax\n\t"
      "movq %rax, %gs:0x1478\n\t"
      "movq 192(%rsp), %rax\n\t"
      "movq %rax, %gs:0x1748\n\t"
      "addq $200, %rsp\n\t"
      "popq %r15\n\t"
      "popq %r14\n\t"
      "popq %r13\n\t"
      "popq %r12\n\t"
      "popq %rsi\n\t"
      "popq %rdi\n\t"
      "popq %rbx\n\t"
      "popq %rbp\n\t"
      "retq\n\t");
}

#if MPT_GC_STACK_PROBE
// __chkstk for every image that links the SDK (issue #188). The compiler calls it before it allocates a
// frame of 4 KiB or more, with the size in rax, and it must keep every register but the flags. The CRT's
// version only touches the pages below the TIB's StackLimit, so that a thread's stack can grow. On one
// of our contexts there is nothing to grow into: below StackLimit lies other game memory, and a large
// frame steps over the canary unseen. A stack pointer in the live SDK's arena tells the two apart. The TIB
// does not: StackLimit equals DeallocationStack on every context here, but also on a host thread whose
// whole stack is committed (CreateThread with a size and no STACK_SIZE_PARAM_IS_A_RESERVATION), and such
// a thread must never leave for the stepping thread's host context.
// - any stack outside the arena: touch the pages one by one, as the CRT does;
// - one in the arena: the frame does not fit. Nothing has been written yet. Record the frame and leave
//   for the host context without saving this one; resumeSlot turns it into a fault, and the thread never
//   runs again.
// It has unwind data, because on a thread's stack the touch can raise a stack overflow exception.
extern "C" __attribute__((naked, noinline, used)) void __chkstk() {
  __asm__(
    ".seh_proc __chkstk\n\t"
    "subq $16, %rsp\n\t"
    ".seh_stackalloc 16\n\t"
    ".seh_endprologue\n\t"
    "movq %r10, 0(%rsp)\n\t"
    "movq %r11, 8(%rsp)\n\t"
    "xorl %r11d, %r11d\n\t"
    "leaq 24(%rsp), %r10\n\t"  // the caller's stack pointer
    "subq %rax, %r10\n\t"
    "cmovbq %r11, %r10\n\t"    // larger than the address: the new bottom is 0
    "movq %gs:0x10, %r11\n\t"  // StackLimit
    "cmpq %r11, %r10\n\t"
    "jb 2f\n"
    "1:\n\t"
    "movq 0(%rsp), %r10\n\t"
    "movq 8(%rsp), %r11\n\t"
    "addq $16, %rsp\n\t"
    "retq\n"
    "2:\n\t"
    "cmpq mpt_gc_arena_lo(%rip), %rsp\n\t"
    "jb 6f\n\t"
    "cmpq mpt_gc_arena_hi(%rip), %rsp\n\t"
    "jb 4f\n"
    "6:\n\t"
    "andq $-4096, %r10\n"
    "3:\n\t"
    "subq $4096, %r11\n\t"
    "testb $0, (%r11)\n\t"
    "cmpq %r10, %r11\n\t"
    "ja 3b\n\t"
    "jmp 1b\n"
    "4:\n\t"
    "movq mpt_gc_host_sp(%rip), %rdx\n\t"
    "testq %rdx, %rdx\n\t"
    "je 5f\n\t"
    "movq %rax, mpt_gc_overflow_frame(%rip)\n\t"
    "leaq 24(%rsp), %r10\n\t"
    "movq %r10, mpt_gc_overflow_sp(%rip)\n\t"
    "jmp mpt_gc_load_context\n"
    "5:\n\t"
    "ud2\n\t"  // an arena stack outside a frame step: no context to leave for
    ".seh_endproc\n\t");
}
#endif

// Entered by `ret` with rsp 16-byte aligned, rbx = entry, r12 = arg. Under ASan, rbx is the shim below
// and r13 the real entry, passed as its second argument.
extern "C" __attribute__((naked)) void mpt_gc_context_trampoline() {
  __asm__(
      "subq $32, %rsp\n\t"
      "movq %r12, %rcx\n\t"
#if MPT_GC_ASAN_FIBERS
      "movq %r13, %rdx\n\t"
#endif
      "callq *%rbx\n\t"
      "ud2\n\t");
}

namespace {
constexpr std::size_t kFrameBytes = 272;
constexpr std::uint16_t kX87ControlWord = 0x027F;  // Windows x64 default
}  // namespace

#if MPT_GC_ASAN_FIBERS
namespace {
// A context's first entry: the switch that started it ends here, not after a call to
// mpt_gc_switch_context, so the fiber switch is finished here.
void asan_first_entry(void* arg, ContextEntry entry) {
  __sanitizer_finish_switch_fiber(nullptr, nullptr, nullptr);
  entry(arg);
}
}  // namespace

// The target's stack bounds are in its saved frame: TIB StackBase at +168, StackLimit at +176.
extern "C" void mpt_gc_switch_context(void** save_sp, void* load_sp) {
  std::uint64_t base = 0, limit = 0;
  std::memcpy(&base, static_cast<unsigned char*>(load_sp) + 168, 8);
  std::memcpy(&limit, static_cast<unsigned char*>(load_sp) + 176, 8);
  void* fake_stack = nullptr;
  __sanitizer_start_switch_fiber(&fake_stack, reinterpret_cast<void*>(limit), static_cast<std::size_t>(base - limit));
  mpt_gc_switch_context_raw(save_sp, load_sp);
  __sanitizer_finish_switch_fiber(fake_stack, nullptr, nullptr);
}
#endif

void* make_context(void* stack_lo, std::size_t stack_size, ContextEntry entry, void* arg) {
  auto lo = reinterpret_cast<std::uintptr_t>(stack_lo);
  std::uintptr_t top = (lo + stack_size) & ~std::uintptr_t{15};
  std::uintptr_t after_ret = top - 16;  // rsp once the trampoline is entered: 16-byte aligned
  std::uintptr_t sp = after_ret - kFrameBytes;
  auto* frame = reinterpret_cast<unsigned char*>(sp);
  std::memset(frame, 0, kFrameBytes);
  const std::uint32_t mxcsr = kDeterministicMxcsr;
  std::memcpy(frame + 160, &mxcsr, 4);
  std::memcpy(frame + 164, &kX87ControlWord, 2);
  const std::uint64_t stack_base = top, stack_limit = lo, dealloc = lo, guaranteed = 0;
  std::memcpy(frame + 168, &stack_base, 8);
  std::memcpy(frame + 176, &stack_limit, 8);
  std::memcpy(frame + 184, &dealloc, 8);
  std::memcpy(frame + 192, &guaranteed, 8);
  const std::uint64_t r12 = reinterpret_cast<std::uintptr_t>(arg);
#if MPT_GC_ASAN_FIBERS
  const std::uint64_t r13 = reinterpret_cast<std::uintptr_t>(entry);
  const std::uint64_t rbx = reinterpret_cast<std::uintptr_t>(&asan_first_entry);
  std::memcpy(frame + 216, &r13, 8);
#else
  const std::uint64_t rbx = reinterpret_cast<std::uintptr_t>(entry);
#endif
  const std::uint64_t ret = reinterpret_cast<std::uintptr_t>(&mpt_gc_context_trampoline);
  std::memcpy(frame + 224, &r12, 8);
  std::memcpy(frame + 248, &rbx, 8);
  std::memcpy(frame + 264, &ret, 8);
  return frame;
}

#else  // SysV x86-64

// SysV frame, from the saved stack pointer upwards (64 bytes):
//   0   MXCSR (4) + x87 control word (2) + pad
//   8..48  r15 r14 r13 r12 rbx rbp
//   56  return address
extern "C" __attribute__((naked)) void mpt_gc_switch_context(void** /*save_sp*/, void* /*load_sp*/) {
  __asm__(
      "pushq %rbp\n\t"
      "pushq %rbx\n\t"
      "pushq %r12\n\t"
      "pushq %r13\n\t"
      "pushq %r14\n\t"
      "pushq %r15\n\t"
      "subq $8, %rsp\n\t"
      "stmxcsr 0(%rsp)\n\t"
      "fnstcw 4(%rsp)\n\t"
      "movq %rsp, (%rdi)\n\t"
      "movq %rsi, %rsp\n\t"
      "ldmxcsr 0(%rsp)\n\t"
      "fldcw 4(%rsp)\n\t"
      "addq $8, %rsp\n\t"
      "popq %r15\n\t"
      "popq %r14\n\t"
      "popq %r13\n\t"
      "popq %r12\n\t"
      "popq %rbx\n\t"
      "popq %rbp\n\t"
      "retq\n\t");
}

extern "C" __attribute__((naked)) void mpt_gc_context_trampoline() {
  __asm__(
      "movq %r12, %rdi\n\t"
      "callq *%rbx\n\t"
      "ud2\n\t");
}

namespace {
constexpr std::size_t kFrameBytes = 64;
constexpr std::uint16_t kX87ControlWord = 0x037F;  // SysV default
}  // namespace

void* make_context(void* stack_lo, std::size_t stack_size, ContextEntry entry, void* arg) {
  auto lo = reinterpret_cast<std::uintptr_t>(stack_lo);
  std::uintptr_t top = (lo + stack_size) & ~std::uintptr_t{15};
  std::uintptr_t after_ret = top - 16;
  std::uintptr_t sp = after_ret - kFrameBytes;
  auto* frame = reinterpret_cast<unsigned char*>(sp);
  std::memset(frame, 0, kFrameBytes);
  const std::uint32_t mxcsr = kDeterministicMxcsr;
  std::memcpy(frame + 0, &mxcsr, 4);
  std::memcpy(frame + 4, &kX87ControlWord, 2);
  const std::uint64_t r12 = reinterpret_cast<std::uintptr_t>(arg);
  const std::uint64_t rbx = reinterpret_cast<std::uintptr_t>(entry);
  const std::uint64_t ret = reinterpret_cast<std::uintptr_t>(&mpt_gc_context_trampoline);
  std::memcpy(frame + 32, &r12, 8);
  std::memcpy(frame + 40, &rbx, 8);
  std::memcpy(frame + 56, &ret, 8);
  return frame;
}

#endif

std::size_t context_frame_bytes() { return kFrameBytes; }

std::size_t context_home_area_bytes() {
#if defined(_WIN32)
  return 32;
#else
  return 0;
#endif
}

bool context_is_fresh(const void* sp) {
  std::uint64_t ret = 0;
  std::memcpy(&ret, static_cast<const unsigned char*>(sp) + kFrameBytes - 8, 8);
  return ret == reinterpret_cast<std::uintptr_t>(&mpt_gc_context_trampoline);
}

bool is_context_trampoline_return(std::uintptr_t pc) {
  // The trampoline is a few instructions: its only call returns to the ud2 right after it.
  const auto t = reinterpret_cast<std::uintptr_t>(&mpt_gc_context_trampoline);
  return pc > t && pc < t + 32;
}

}  // namespace mpt::gc::detail

// ---- The C API for game-side coroutines (mpt_gc/coro.h) ----------------------------------------------

extern "C" void* mpt_gc_coro_make(void* stack_lo, std::size_t stack_size, void (*entry)(void*), void* arg) {
  return mpt::gc::detail::make_context(stack_lo, stack_size, entry, arg);
}

extern "C" void mpt_gc_coro_switch(void** save, void* load) { mpt::gc::detail::mpt_gc_switch_context(save, load); }
