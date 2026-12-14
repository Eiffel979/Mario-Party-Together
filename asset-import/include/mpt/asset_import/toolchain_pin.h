#pragma once

// The exact toolchain a recipe accepts (Phase 2 work item P2-21, ADR 0009 proposed
// amendment "exact toolchain pin").
//
// ADR 0009 already puts the compiler's version into the build key and the module's
// build_id, so two machines with different compilers get different builds. That
// keeps caches honest, but it means two players with different LLVM versions can
// never join each other (phase 2 plan §3.3). A recipe therefore names one version
// and refuses every other, with a message saying which one to install. The user
// installs it themselves: nothing here downloads or bundles a compiler (ruling R-6).
//
// The pin is checked by BuildCache::build on every call, cache hits included, right
// after BuildRecipe::check_toolchain. Never put a path in any field.

#include <string>

#include "mpt/core/result.h"

namespace mpt::asset_import {

struct ToolchainInfo;

struct ToolchainPin {
  std::string compiler;  // compiler ID as check_toolchain reports it, e.g. "clang"
  std::string version;   // the one accepted version, exact, e.g. "22.1.3"
  std::string product;   // what the user installs, e.g. "LLVM"

  // "LLVM 22.1.3"
  std::string install_name() const;
};

// Fails unless `found` names exactly the pinned compiler and version. The message
// names the compiler that was found and the one to install, and points at
// docs/BUILDING.md, e.g.:
//   "This build needs LLVM 22.1.3, but the compiler found is clang 22.1.4. Install
//    LLVM 22.1.3 and try again (docs/BUILDING.md, "The pinned LLVM")."
// A malformed pin (an empty field, or a path) fails too, naming the problem.
Result check_toolchain_pin(const ToolchainPin& pin, const ToolchainInfo& found);

}  // namespace mpt::asset_import
