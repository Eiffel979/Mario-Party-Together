// Loading MP4's game module for a verified dump: the module file the recipe installed, its build ID and
// its stack guard. Mp4Runtime::boot and the shell's load_module hook (register.cpp) share it, so both
// refuse the same modules.
#pragma once

#include <string>
#include <variant>

#include "mpt/core/dump.h"
#include "mpt/core/result.h"
#include "mpt/core/sha256.h"
#include "mpt/mp4/game_abi.h"

namespace mpt::mp4 {

// load_module (module_loader.h) on the dump's module, with the build ID installed next to it, then the
// guard check of ADR 0014 rule 1. On success the caller holds the module (release_module). On failure
// returns nullptr with `error` set and takes no hold; a module that failed only the guard check stays
// mapped until shutdown_module, as after a failed boot.
const MptMp4Api* load_dump_module(const VerifiedDump& dump, std::string& error);

// ShellTitle::load_module (core/shell/titles.h; ADR 0015, amendment for #189, item 3): loads the module
// without creating a game and returns the SHA-256 of the file this process loaded, or why it cannot.
// Again: the same hash. The module stays loaded until shutdown_module, with no hold left behind.
std::variant<Sha256Digest, Result> load_title_module(const VerifiedDump& dump);

}  // namespace mpt::mp4
