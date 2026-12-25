// Host libraries never run on a game stack (issue #188, ADR 0014 rule 3).
//
// SDK threads, the interrupt coroutine and a title's own coroutines run on stacks inside the arena:
// small, saved with the state, with game memory right below them. A host library (Dawn, the GPU driver,
// SQLite, the CRT's file I/O, a callback into the host program) has unknown stack use, and its frames
// hold host addresses. So game-side code calls it through onHostStack: the game stack is parked, the call
// runs on the stack of the host thread that called Sdk::stepFrame, and the game stack continues right
// after it. The call stays synchronous, on the same host thread, in the same order and at the same
// virtual time. Nothing else runs in between.
//
// - Off a game stack (host code, a worker thread, a nested call) the function is simply called.
// - The call runs with the SDK's MXCSR, as on a game stack; the host's comes back afterwards.
// - The function must not make SDK calls that can switch or block (every OS*/VI*/DVD* entry point that
//   is a call boundary). That faults the runtime, as does an exception that leaves the function.
// - A fault raised inside the call (one of those, or requireHostStack's) leaves it by a C++ exception. The
//   extern "C" SDK functions count as functions that do not throw (/EHsc), so a frame that called one may
//   be left without running its destructors. So hold no lock and own nothing that must be released across
//   an SDK call in there. On a game stack requireHostStack never returns after a fault: call it before
//   taking a lock.
// - No state can be saved during the call: Sdk::saveState refuses inside a frame step.
#pragma once

#include <optional>
#include <type_traits>
#include <utility>

namespace mpt::gc {

// True while the calling code's stack lies in the live SDK's arena.
bool onArenaStack();

void callOnHostStack(void (*fn)(void*), void* arg);

// Calls f() on the host stack and returns its result.
template <typename F>
auto onHostStack(F&& f) -> std::invoke_result_t<F&> {
  using R = std::invoke_result_t<F&>;
  using Fn = std::remove_reference_t<F>;
  if constexpr (std::is_void_v<R>) {
    callOnHostStack([](void* p) { (*static_cast<Fn*>(p))(); }, const_cast<void*>(static_cast<const void*>(&f)));
  } else {
    struct Call {
      Fn* f;
      std::optional<R> result;
    } call{&f, std::nullopt};
    callOnHostStack(
        [](void* p) {
          auto* c = static_cast<Call*>(p);
          c->result.emplace((*c->f)());
        },
        &call);
    return std::move(*call.result);
  }
}

// For the entry points of code that must be reached through onHostStack: faults the runtime if the
// caller is on a game stack. Costs two compares.
void requireHostStack(const char* what);

}  // namespace mpt::gc
