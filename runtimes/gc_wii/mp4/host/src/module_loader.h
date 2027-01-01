// Loading the MP4 game module (ADR 0008 section 11). The module is linked at a fixed image base; a
// module that lands anywhere else is refused, because function pointers in save states would be wrong.
//
// Once loaded, the module stays loaded until the process shuts down (ADR 0008, "Game module kept loaded
// for the process"). A reload would give it a new /GS cookie, and a saved game frame that holds the old
// one fails fast when it returns, so an in-process save-state round trip (E5) needs the same load for
// the whole process. Each Mp4Runtime holds the module from its first boot until it is destroyed, but
// dropping the last hold does not unload it. The module resets its game state at every create, so a
// fresh runtime on the kept module starts as it would on a freshly loaded one.
//
// The shell unloads it at exit, through ShellTitle::shutdown (register.cpp calls shutdown_module), and
// not through static teardown at process exit: the module's teardown (aurora, Dawn's threads) fails
// once the other threads are gone.
//
// The loader also hashes the module file (ADR 0015, amendment for #189): online play and save states
// compare the SHA-256 of the bytes this process really loaded. On Windows it opens the file before the
// load without sharing writes or deletes, hashes it through that handle and keeps the handle until the
// module is unloaded, so nobody can change, replace or rename the file between the hash and the load or
// afterwards. Linux has no such lock: the file is hashed right before the load, and the rule for a file
// that changes comes with the Linux track.
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "mpt/core/sha256.h"
#include "mpt/mp4/game_abi.h"

namespace mpt::mp4 {

// The module's API table, or nullptr with `error` set. `expected_build_id` (empty: any) must equal the
// module's build_id. While a module is loaded (pinned), loading it again returns the same table
// without loading it again; a different path, a different expected build ID, or a module file that
// changed on disk since the load is refused with an error that asks for a restart.
const MptMp4Api* load_module(const std::filesystem::path& path, std::uintptr_t expected_base, std::string& error,
                             const std::string& expected_build_id = {});
// Drops one hold taken by a successful load_module. The module stays loaded (see above).
void release_module();
// At process shutdown, after every runtime is destroyed: unloads the module. Nothing loaded: does
// nothing and returns true. A hold still taken: returns false with `error` set and leaves the module
// loaded, since its code may still be running. A load after a successful shutdown loads it again.
bool shutdown_module(std::string& error);
// The loaded module's build ID, or empty when none is loaded.
std::string loaded_module_build_id();
// SHA-256 of the whole file of the loaded module, read when it was loaded and the same until it is
// unloaded. nullopt when none is loaded. Never taken from the build manifest or a cache.
std::optional<Sha256Digest> loaded_module_sha256();
// The loaded module's /GS cookie, read with a volatile read through its load config directory
// (SecurityCookie is the cookie's address; ADR 0014 rule 1). nullopt when no module is loaded, the image
// has no load config or no cookie, or the platform has no /GS cookie (Linux, rule 11).
std::optional<std::uint64_t> loaded_module_cookie();

}  // namespace mpt::mp4
