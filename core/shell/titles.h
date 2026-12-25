#pragma once

// Titles the shell can run (P1-06 a). The list is generated at configure time from the
// runtime targets that are enabled in this build: each runtime calls
// mpt_register_title(TARGET <lib> FUNCTION <fn>) in CMake, and <fn>(ShellTitles&) adds
// its entry. Core never names a concrete title; only the generated file does.

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "mpt/asset_import/build.h"
#include "mpt/core/dump.h"
#include "mpt/core/result.h"
#include "mpt/core/sha256.h"
#include "mpt/core/title_id.h"
#include "mpt/core/title_registry.h"

namespace mpt::shell {

struct ShellTitle {
  TitleId id{};
  TitleRegistry::RuntimeFactory runtime{};
  TitleRegistry::AdapterFactory adapter{};
  // Test only (--test-unlock-all): builds a runtime that boots with every minigame, board and
  // mode the title can lock behind save progress already unlocked, for hand testing. Such a
  // runtime changes the game's trajectory and no replay records it, so the shell never
  // records a session that uses it and never writes its save media back (ADR 0008 amendment
  // "Test-only unlock-all sessions"). Never reachable from netplay or a ruleset. Null = the
  // title has no such mode.
  TitleRegistry::RuntimeFactory test_unlock_all_runtime{};
  // Builds the title from a verified dump (ADR 0009 §3). Null = this build cannot make
  // one, so --dump fails with a clear message.
  std::function<std::unique_ptr<asset_import::BuildRecipe>()> recipe{};
  // Online play (ADR 0015, amendment for #189, item 3): loads the title's game module for this
  // dump without creating a game, and returns the SHA-256 of the module file this process really
  // loaded, or why it cannot. Called on the main thread before the app hosts or joins; calling it
  // again returns the same hash. The module stays loaded until `shutdown`. Null = the title cannot
  // be played online in this build.
  std::function<std::variant<Sha256Digest, Result>(const VerifiedDump&)> load_module{};
  // Test registrations only (FakeRuntime): the dump used when --dump is not given.
  // Real titles leave it empty; their VerifiedDump comes from asset_import::make_verified.
  std::optional<VerifiedDump> synthetic_dump{};
  // Releases what the title keeps for the life of the process, such as a game module that
  // stays loaded between runtimes (ADR 0008, "Game module kept loaded for the process").
  // Called once, by shutdown_titles(), after every runtime and adapter of the title is
  // destroyed and before the process exits. It must be safe when the title never booted, and
  // must not need SDL (it may run after SDL_Quit). Null = nothing to release.
  std::function<void()> shutdown{};
};

using ShellTitles = std::vector<ShellTitle>;

// Generated (registered_titles.cpp): registers every enabled runtime.
void register_titles(ShellTitles& titles);

// load_module of the title `dump` is for, or a failure that says why it cannot be played online.
// An all-zero hash is refused here: on the wire it means "no module" (item 4).
inline std::variant<Sha256Digest, Result> load_title_module(const ShellTitles& titles, const VerifiedDump& dump) {
  for (const ShellTitle& t : titles) {
    if (t.id != dump.title) continue;
    if (!t.load_module) break;
    std::variant<Sha256Digest, Result> loaded = t.load_module(dump);
    if (const auto* hash = std::get_if<Sha256Digest>(&loaded); hash && *hash == Sha256Digest{})
      return Result::failure("the game module of " + std::string(to_string(dump.title)) + " has no hash");
    return loaded;
  }
  return Result::failure(std::string(to_string(dump.title)) + " cannot be played online in this build");
}

// Calls each title's shutdown, last registered first. Every executable that registers real
// titles (the shell, the dump lane) calls it once before it exits, on every normal exit path
// (a fail-fast exit runs no teardown).
inline void shutdown_titles(const ShellTitles& titles) {
  for (auto it = titles.rbegin(); it != titles.rend(); ++it)
    if (it->shutdown) it->shutdown();
}

}  // namespace mpt::shell
