// asset-import's build recipe for MP4 (P1-10 interface, P1-15 build step, ADR 0009 section 3).
//
// Host side: built with the tree's compiler and linked into the shell. For a verified GMPE01_00 dump
// it extracts the disc (sys/ and files/, read by the game module at run time) and compiles the game
// module with Clang from the pinned sources in runtimes/gc_wii/mp4/decomp.lock:
//
//   <build>/disc/...                the extracted disc
//   <build>/module/mp4_game.dll     (mp4_game.so elsewhere) the game module, C ABI only
//
// The module is built by configuring runtimes/gc_wii as its own Clang project with
// MPT_BUILD_MP4_GAME_MODULE=ON and the resolved source checkouts. Nothing is extracted from the dump
// into the build: the game sources hold only code, and the module reads its data from the disc.
#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mpt/asset_import/build.h"

namespace mpt::mp4 {

#if defined(_WIN32)
inline constexpr const char* kModuleFileName = "mp4_game.dll";
#else
inline constexpr const char* kModuleFileName = "mp4_game.so";
#endif

// Phase 1 supports one revision (plan D3).
inline constexpr const char* kGameVersion = "GMPE01_00";

struct RecipeConfig {
  // runtimes/gc_wii of this build's source tree (its CMake project, SDK, GX, MusyX and mp4 code).
  std::filesystem::path gc_wii_source_dir;
  // core/include of the same tree.
  std::filesystem::path core_include_dir;
  // Programs; empty means found on PATH (clang-cl on Windows, clang/clang++ elsewhere; cmake; ninja).
  std::filesystem::path clang_c;
  std::filesystem::path clang_cxx;
  std::filesystem::path cmake;
  std::filesystem::path ninja;
  // Extra -D arguments for the module's configure: the GX backend, the Dawn prefix, CMAKE_PREFIX_PATH
  // for the GX layer's packages. Never a path into the user's dump.
  std::vector<std::string> cmake_args;
  // Reported by runtime_build_version(); a change rebuilds every cached module. The host build sets it
  // to the module's build ID (runtimes/gc_wii/mp4/build_id.cmake), and the install step checks that a
  // pinned build produced exactly that id.
  std::string runtime_build_version = "mp4-module-1";
  // CMAKE_BUILD_TYPE of the module build; part of the build ID (MPT_MP4_RECIPE_BUILD_TYPE).
  std::string build_type = "Release";
  // Environment for the tools above, added to the inherited one. On Windows the host build bakes in the
  // developer environment it was configured in (INCLUDE, LIB, LIBPATH, PATH), so the module builds when
  // the shell is started outside a developer prompt. Empty: inherit as is.
  std::map<std::string, std::string> env;
  // The build ID of the MP4 game module this process has loaded, or empty (the host's module loader;
  // unset: none). The module stays loaded for the process and its file is in use (ADR 0008, "Game
  // module kept loaded for the process", point 2), so while one is loaded the recipe refuses:
  //  - in check_toolchain, before the cache lookup, any build of another build ID, which this process
  //    could never load;
  //  - in its first step, any build of the module at all (a cache miss or a forced rebuild of the loaded
  //    ID), before the module build writes anything.
  // A cache hit of the loaded build is not a build and goes through.
  std::function<std::string()> module_in_use;
};

// The environment every tool the recipe runs gets: `configured` (RecipeConfig::env) with the variables
// that change compiler or linker flags outside the build ID set to empty (CFLAGS, CXXFLAGS, LDFLAGS,
// RCFLAGS, CL, _CL_, LINK, _LINK_, CCC_OVERRIDE_OPTIONS; issue #124).
std::map<std::string, std::string> tool_environment(const std::map<std::string, std::string>& configured);

// Fails if the source tree has no runtimes/gc_wii/mp4/decomp.lock.
std::unique_ptr<asset_import::BuildRecipe> make_recipe(const RecipeConfig& config, std::string& error);

// Parses `clang --version` output ("clang version 22.1.3 ...", "Target: x86_64-pc-windows-msvc").
bool parse_clang_version(const std::string& output, asset_import::ToolchainInfo& info);

}  // namespace mpt::mp4
