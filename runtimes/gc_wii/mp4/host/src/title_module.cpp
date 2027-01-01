// See title_module.h.
#include "title_module.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>

#include "module_loader.h"
#include "state_load.h"

#ifndef MPT_MP4_MODULE_BASE
#error "MPT_MP4_MODULE_BASE comes from runtimes/gc_wii/mp4/layout.cmake"
#endif

namespace mpt::mp4 {
namespace {

#if defined(_WIN32)
constexpr const char* kModuleFile = "mp4_game.dll";
#else
constexpr const char* kModuleFile = "mp4_game.so";
#endif

// The build ID the recipe installed next to the module (mp4_game_build_id.txt, first line
// "build_id <id>"), or empty when there is none.
std::string installed_build_id(const std::filesystem::path& module_dir) {
  std::ifstream manifest(module_dir / "mp4_game_build_id.txt");
  std::string first;
  if (!manifest || !std::getline(manifest, first) || first.rfind("build_id ", 0) != 0) return {};
  while (!first.empty() && (first.back() == '\r' || first.back() == ' ')) first.pop_back();
  return first.substr(9);
}

// ADR 0014 rule 1: the loaded module's /GS cookie is the fixed constant of its build ID
// (stack_guard.h), so /GS frames a save state carries pass their checks in this process too.
Result check_stack_guard([[maybe_unused]] const MptMp4Api* api) {
#if defined(_WIN32)
  return check_module_cookie(api->build_id != nullptr ? api->build_id : "", loaded_module_cookie());
#else
  return Result::success();
#endif
}

}  // namespace

const MptMp4Api* load_dump_module(const VerifiedDump& dump, std::string& error) {
  if (dump.title != TitleId::mp4) {
    error = "the dump is not Mario Party 4";
    return nullptr;
  }
  const std::filesystem::path dir = dump.build_dir / "module";
  const MptMp4Api* api =
      load_module(dir / kModuleFile, static_cast<std::uintptr_t>(MPT_MP4_MODULE_BASE), error, installed_build_id(dir));
  if (api == nullptr) return nullptr;
  if (Result guard = check_stack_guard(api); !guard) {
    release_module();  // this call's hold only
    error = guard.error();
    return nullptr;
  }
  return api;
}

std::variant<Sha256Digest, Result> load_title_module(const VerifiedDump& dump) {
  std::string error;
  if (load_dump_module(dump, error) == nullptr) return Result::failure("mp4: " + error);
  release_module();  // kept loaded without a hold (module_loader.h), so shutdown_module can unload it
  const std::optional<Sha256Digest> digest = loaded_module_sha256();
  if (!digest) return Result::failure("mp4: the loaded game module has no hash");
  return *digest;
}

}  // namespace mpt::mp4
