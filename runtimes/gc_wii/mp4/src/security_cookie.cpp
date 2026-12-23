// The module's /GS cookie as a build constant (ADR 0014 rule 1). Host-side file, not game code.
//
// The MSVC CRT defines __security_cookie in gs_cookie.obj, which the linker pulls from the CRT library
// only when no object defines the symbol; this object does, with the complement next to it. The value is
// neither 0 nor the CRT default, so neither __security_init_cookie nor the Windows loader replaces it:
// every process that loads this build has the same cookie, and a /GS frame carried in a save state
// passes its check after a load in a fresh process. The host checks the value at boot() through the
// load config directory (mp4_runtime.cpp). abi.cpp checks that it lies outside the game data ranges.
#if defined(_WIN32)
#include <cstdint>

#include "mpt/mp4/stack_guard.h"

#ifndef MPT_MP4_BUILD_ID
#error "MPT_MP4_BUILD_ID must be defined by runtimes/gc_wii/mp4/CMakeLists.txt"
#endif

namespace {
constexpr std::uint64_t kGuard = mpt::mp4::stack_guard_constant(MPT_MP4_BUILD_ID);
}

extern "C" {
constinit std::uintptr_t __security_cookie = kGuard;
constinit std::uintptr_t __security_cookie_complement = ~kGuard;
}
#endif
