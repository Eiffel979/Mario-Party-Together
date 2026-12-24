// ADR 0014 rule 3: no switch under code we do not build.
//
// A context switch away from a game stack (an SDK call boundary that leaves for the host, the
// interrupt coroutine, or a title's coroutine switch) suspends every frame on that stack, and a save
// state carries them. A frame of the CRT, a system DLL or the host executable on it would come back
// in another process with that process's code at other addresses. The check walks the frames of the
// switching stack with the unwinder (return addresses only, never a word scan: mp4.md section 27
// showed a scan gives false alarms) from here down to the trampoline that starts every context, and
// faults the runtime if a return address lies outside the image that holds this code (the game
// module, or a test executable that links the SDK).
//
// On in Debug builds and with MPT_GC_SWITCH_CHECK=ON (the dump lane's option, ADR 0014 rule 3); off
// otherwise. Tests switch it with setSwitchCheck. It reads only and changes no game state; a
// violation is a port bug and faults the runtime like any other SDK fatal error.
#include <cstdio>
#include <string>

#include "context.h"
#include "mpt/gc/sdk.h"
#include "mpt_gc/coro.h"
#include "sdk_internal.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(MPT_GC_SWITCH_CHECK) || !defined(NDEBUG)
#define MPT_GC_SWITCH_CHECK_DEFAULT true
#else
#define MPT_GC_SWITCH_CHECK_DEFAULT false
#endif

namespace mpt::gc {
namespace detail {

bool g_switch_check = MPT_GC_SWITCH_CHECK_DEFAULT;

#if defined(_WIN32) && defined(_M_X64)
namespace {

struct Image {
  std::uintptr_t lo = 0, hi = 0;
};

Image imageOf(const void* inside) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          static_cast<LPCWSTR>(inside), &module) ||
      module == nullptr)
    return {};
  const auto base = reinterpret_cast<std::uintptr_t>(module);
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + static_cast<std::uintptr_t>(dos->e_lfanew));
  return {base, base + nt->OptionalHeader.SizeOfImage};
}

std::string describe(std::uintptr_t pc, int depth) {
  char where[MAX_PATH + 64] = "an address outside every module";
  HMODULE module = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(pc), &module) &&
      module != nullptr) {
    char path[MAX_PATH] = "";
    GetModuleFileNameA(module, path, MAX_PATH);
    const char* name = path;
    for (const char* p = path; *p != 0; ++p)
      if (*p == '\\' || *p == '/') name = p + 1;
    std::snprintf(where, sizeof where, "%s+0x%llx", name,
                  static_cast<unsigned long long>(pc - reinterpret_cast<std::uintptr_t>(module)));
  }
  return "frame " + std::to_string(depth) + " returns into " + where;
}

}  // namespace

__attribute__((noinline)) std::string foreignFrameOnStack() {
  static const Image self = imageOf(reinterpret_cast<const void*>(&foreignFrameOnStack));
  if (self.lo == 0) return "cannot find the image that holds the SDK";
  CONTEXT ctx{};
  RtlCaptureContext(&ctx);
  const auto top = reinterpret_cast<std::uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
  for (int depth = 0; depth < 512; ++depth) {
    const std::uintptr_t pc = ctx.Rip;
    // A zero program counter is not the end of a context: every game context ends in the trampoline
    // (above). It means the unwind lost its way, so the walk is incomplete and cannot prove the rule.
    if (pc == 0) return "the frame walk reached a zero return address at frame " + std::to_string(depth) +
                        " before the context's first frame (incomplete walk)";
    if (is_context_trampoline_return(pc)) return {};  // the context's first frame: the walk is done
    if (pc < self.lo || pc >= self.hi) return describe(pc, depth);
    DWORD64 image_base = 0;
    PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &image_base, nullptr);
    if (fn == nullptr) {
      // A leaf function (or a naked one): the return address is at the stack pointer.
      ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
      ctx.Rsp += 8;
    } else {
      void* handler_data = nullptr;
      DWORD64 establisher = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, pc, fn, &ctx, &handler_data, &establisher, nullptr);
    }
    if (ctx.Rsp >= top) return "the frame walk left the stack without reaching its first frame";
  }
  return "the frame walk did not end within 512 frames";
}
#else
// Linux gets the same rule on its own track (ADR 0014 rule 11); until then there is no check here.
std::string foreignFrameOnStack() { return {}; }
#endif

void checkSwitch(const char* where) {
  if (!g_switch_check || !active()) return;
  auto& s = st();
  if (s.faulted || s.current < 0) return;
  const std::string bad = foreignFrameOnStack();
  if (!bad.empty())
    fatal(std::string("switch check (ADR 0014 rule 3): ") + where + " ran under code outside the game module: " + bad);
}

}  // namespace detail

void setSwitchCheck(bool on) { detail::g_switch_check = on; }
bool switchCheck() { return detail::g_switch_check; }

}  // namespace mpt::gc

extern "C" void mpt_gc_coro_check_switch(void) { mpt::gc::detail::checkSwitch("a title coroutine switch"); }
