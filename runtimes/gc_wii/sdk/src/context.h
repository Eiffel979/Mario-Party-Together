// Cooperative context switching for SDK threads and game processes (ADR 0008 §1).
//
// A context is just a saved stack pointer. The callee-saved registers, MXCSR,
// the x87 control word and (on Windows) the TIB stack bounds are pushed onto the
// stack being left, so a context lives entirely in memory the caller provides.
// SDK stacks come from the arena, which puts every suspended context inside the
// save state.
//
// Implemented for x86-64 Windows (Win64 ABI) and x86-64 SysV (Linux) with Clang,
// all in context.cpp with the frame layouts documented there. Other targets are an
// #error. ARM64 is not supported yet; libco is the named fallback (ADR 0008 §1).
//
// Rules for code running on these contexts:
// - No C++ exception, longjmp or SEH unwind may cross a switch: a coroutine's
//   first frame (the trampoline) has no unwind information, and the host's frames
//   are on another stack. Game code uses neither; SDK code reports errors by
//   faulting the runtime instead.
// - The process must not use CET user shadow stacks (Sdk::create checks).
#pragma once

#include <cstddef>
#include <cstdint>

namespace mpt::gc::detail {

using ContextEntry = void (*)(void* arg);

// The MXCSR every new context starts with: round to nearest, all exceptions
// masked, no flush-to-zero, no denormals-are-zero.
inline constexpr std::uint32_t kDeterministicMxcsr = 0x1F80;

// Prepares a fresh context on [stack_lo, stack_lo + stack_size). The first switch
// into it calls entry(arg), which must never return. Returns the context's
// initial stack pointer.
void* make_context(void* stack_lo, std::size_t stack_size, ContextEntry entry, void* arg);

// Saves the current context into *save_sp and resumes the context at load_sp.
// Returns when something switches back to the saved context.
extern "C" void mpt_gc_switch_context(void** save_sp, void* load_sp);

// The host context that is waiting for a game context to come back, while one runs (sdk.cpp's resumeSlot);
// null otherwise. A global, because __chkstk (context.cpp, Windows) reads it: a frame that does not fit
// on the running context's stack goes there instead, before anything is written, and leaves the frame's
// size and the stack pointer it was wanted at in the two variables below it (size 0: no overflow).
extern "C" void* mpt_gc_host_sp;
extern "C" std::uint64_t mpt_gc_overflow_frame;
extern "C" std::uint64_t mpt_gc_overflow_sp;
// The live SDK's arena, null without one: how __chkstk tells a game stack from any other.
extern "C" const void* mpt_gc_arena_lo;
extern "C" const void* mpt_gc_arena_hi;

// The saved frame's size from the saved stack pointer up to and including the return address
// (272 bytes on Win64, 64 on SysV), and the size of the home area the caller of the switch reserved
// just above it (32 bytes on Win64, none on SysV). For the save-state scrub (ADR 0014 rule 2).
std::size_t context_frame_bytes();
std::size_t context_home_area_bytes();
// True for a context that make_context prepared and nothing has switched into yet: its return
// address is the trampoline, and nothing above its frame is live.
bool context_is_fresh(const void* sp);
// True for a return address inside the trampoline that starts every context: the bottom of a
// context's frame chain (the switch check, ADR 0014 rule 3).
bool is_context_trampoline_return(std::uintptr_t pc);

}  // namespace mpt::gc::detail
