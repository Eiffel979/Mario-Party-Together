// See mpt/mp4/recipe.h.
#include "mpt/mp4/recipe.h"

#include <fstream>
#include <optional>
#include <regex>
#include <string_view>
#include <system_error>
#include <utility>

#include "mpt/asset_import/source_lock.h"

namespace mpt::mp4 {
namespace fs = std::filesystem;
using asset_import::BuildContext;
using asset_import::BuildStep;
using asset_import::ProcessRequest;
using asset_import::ProcessResult;
using asset_import::ProcessRunner;
using asset_import::SourceLock;
using asset_import::ToolchainInfo;

namespace {

// dawn_abseil_cpp: abseil for the module, from dawn.lock's pin (ADR 0009, P2-21 amendment item 8).
constexpr const char* kSourceNames[] = {"partyboard", "musyx", "aurora", "dawn_abseil_cpp"};

std::string program(const fs::path& configured, const char* name) {
  if (!configured.empty()) return configured.string();
  if (auto found = asset_import::find_program(name)) return found->string();
  return {};
}

// The pinned LLVM (P2-21; docs/BUILDING.md, "The pinned LLVM"). The CMake side warns at configure time
// when the configured clang is another version (runtimes/gc_wii/cmake/MptClangPin.cmake).
constexpr std::string_view kPinProduct = "LLVM";
constexpr std::string_view kPinVersion = "22.1.3";
constexpr std::string_view kPinRevision = "e9846648fd6183ee6d8cbdb4502213fcf902a211";

#if defined(_WIN32)
constexpr const char* kClangC = "clang-cl";
constexpr const char* kClangCxx = "clang-cl";
#else
constexpr const char* kClangC = "clang";
constexpr const char* kClangCxx = "clang++";
#endif

struct Tools {
  std::string c, cxx, cmake, ninja;
};

Result findTools(const RecipeConfig& config, Tools& tools) {
  tools.c = program(config.clang_c, kClangC);
  tools.cxx = program(config.clang_cxx, kClangCxx);
  tools.cmake = program(config.cmake, "cmake");
  tools.ninja = program(config.ninja, "ninja");
  if (tools.c.empty() || tools.cxx.empty())
    return Result::failure(std::string(kClangC) + " was not found. Install " + std::string(kPinProduct) + " " +
                           std::string(kPinVersion) + " and try again (docs/BUILDING.md, \"The pinned LLVM\").");
  if (tools.cmake.empty()) return Result::failure("cmake was not found. Install CMake 3.25 or later and try again.");
  if (tools.ninja.empty()) return Result::failure("ninja was not found. Install Ninja and try again.");
  return Result::success();
}

// Environment variables that change how the module is compiled or linked without changing its build
// ID (issue #124): CMake takes CFLAGS, CXXFLAGS, ASMFLAGS, LDFLAGS and RCFLAGS into a new build's flags,
// CMAKE_TOOLCHAIN_FILE as the toolchain and the CMAKE_<LANG>_COMPILER_LAUNCHER and _LINKER_LAUNCHER
// variables as wrappers around every compile and link; clang-cl reads CL and _CL_, lld-link reads LINK
// and _LINK_, and the clang driver reads CCC_OVERRIDE_OPTIONS. Every tool the recipe runs gets them
// empty, and the configure step also passes an empty CMAKE_TOOLCHAIN_FILE, so the build ID
// (build_id.cmake) covers every flag. A test-only sanitizer build passes its flags as an argument
// instead (MPT_MP4_RECIPE_SANITIZE), and the arguments are in the ID.
constexpr const char* kClearedEnv[] = {"CFLAGS",
                                       "CXXFLAGS",
                                       "ASMFLAGS",
                                       "LDFLAGS",
                                       "RCFLAGS",
                                       "CMAKE_TOOLCHAIN_FILE",
                                       "CMAKE_C_COMPILER_LAUNCHER",
                                       "CMAKE_CXX_COMPILER_LAUNCHER",
                                       "CMAKE_C_LINKER_LAUNCHER",
                                       "CMAKE_CXX_LINKER_LAUNCHER",
                                       "CL",
                                       "_CL_",
                                       "LINK",
                                       "_LINK_",
                                       "CCC_OVERRIDE_OPTIONS"};

}  // namespace

std::map<std::string, std::string> tool_environment(const std::map<std::string, std::string>& configured) {
  std::map<std::string, std::string> env = configured;
  for (const char* name : kClearedEnv) env[name] = "";
  return env;
}

namespace {

std::string tail(const std::string& output) {
  constexpr std::size_t kMax = 2000;
  return output.size() <= kMax ? output : "..." + output.substr(output.size() - kMax);
}

Result runTool(BuildContext& context, ProcessRequest request, const char* what) {
  if (context.runner == nullptr) return Result::failure(std::string(what) + ": no process runner");
  const ProcessResult r = context.runner->run(request);
  if (!r.started) return Result::failure(std::string(what) + ": could not run " + request.argv.front());
  if (r.exit_code != 0) return Result::failure(std::string(what) + " failed:\n" + tail(r.output));
  return Result::success();
}

fs::path moduleBuildDir(const BuildContext& context) { return context.output_dir / "module-build"; }

// What the resolver found for each pin, for the module's build ID (build_id.cmake): "pinned", or
// "unpinned:" and its fingerprint. A CMake list.
std::string source_states(const BuildContext& context) {
  std::string out;
  for (const char* name : kSourceNames) {
    const auto it = context.sources.find(name);
    if (it == context.sources.end()) continue;
    if (!out.empty()) out += ';';
    out += std::string(name) + "=" + (it->second.pinned ? std::string("pinned") : "unpinned:" + it->second.actual);
  }
  return out;
}

constexpr const char* kBuildIdFile = "mp4_game_build_id.txt";  // the module build's id manifest

// The refusals that need nothing built: a module of this recipe loaded in this process stays loaded
// (RecipeConfig::module_in_use), so building it again would replace a file in use under a running
// process; and only kGameVersion is supported. Asked by Mp4Recipe::check_before_build before asset-import
// extracts the disc (issue #116), and again by ConfigureStep before anything is written.
Result refuse_build(const RecipeConfig& config, const std::string& game_version) {
  if (const std::string loaded = config.module_in_use ? config.module_in_use() : std::string(); !loaded.empty())
    return Result::failure("MP4 game module " + loaded + " is loaded in this process, so MP4 cannot be built "
                           "again now. Restart Mario Party Together and try again.");
  if (game_version != kGameVersion)
    return Result::failure("this build supports " + std::string(kGameVersion) + " only, not " + game_version);
  return Result::success();
}

class ConfigureStep final : public BuildStep {
 public:
  explicit ConfigureStep(RecipeConfig config) : config_(std::move(config)) {}
  std::string name() const override { return "Configuring the game module"; }
  Result run(BuildContext& context) override {
    if (Result r = refuse_build(config_, context.game_version); !r) return r;  // before anything is written
    Tools tools;
    if (Result r = findTools(config_, tools); !r) return r;
    std::vector<std::string> argv = {
        tools.cmake, "-S", config_.gc_wii_source_dir.string(), "-B", moduleBuildDir(context).string(), "-G", "Ninja",
        "-DCMAKE_MAKE_PROGRAM=" + tools.ninja, "-DCMAKE_TOOLCHAIN_FILE=", "-DCMAKE_C_COMPILER=" + tools.c, "-DCMAKE_CXX_COMPILER=" + tools.cxx,
        "-DCMAKE_BUILD_TYPE=" + config_.build_type, "-DMPT_CORE_INCLUDE_DIR=" + config_.core_include_dir.string(),
        "-DMPT_BUILD_TESTS=OFF", "-DMPT_REQUIRE_GC_WII=ON", "-DMPT_BUILD_MP4_GAME_MODULE=ON"};
    const std::pair<const char*, const char*> dirs[] = {
        {"partyboard", "-DMPT_MP4_PARTYBOARD_DIR="}, {"musyx", "-DMPT_MUSYX_DIR="}, {"aurora", "-DMPT_AURORA_DIR="},
        {"dawn_abseil_cpp", "-DMPT_ABSEIL_DIR="}};
    for (const auto& [source, arg] : dirs) {
      const auto it = context.sources.find(source);
      if (it == context.sources.end()) return Result::failure(std::string("source ") + source + " was not resolved");
      argv.push_back(arg + it->second.dir.string());
    }
    for (const std::string& a : config_.cmake_args) argv.push_back(a);
    argv.push_back("-DMPT_MP4_SOURCE_STATES=" + source_states(context));
    context.report(0.0, "cmake");
    return runTool(context, {argv, {}, tool_environment(config_.env)}, "Configuring the game module");
  }

 private:
  RecipeConfig config_;
};

class CompileStep final : public BuildStep {
 public:
  explicit CompileStep(RecipeConfig config) : config_(std::move(config)) {}
  std::string name() const override { return "Compiling the game module"; }
  Result run(BuildContext& context) override {
    Tools tools;
    if (Result r = findTools(config_, tools); !r) return r;
    context.report(0.0, "mp4_game");
    return runTool(context, {{tools.cmake, "--build", moduleBuildDir(context).string(), "--target", "mp4_game"}, {}, tool_environment(config_.env)},
                   "Compiling the game module");
  }

 private:
  RecipeConfig config_;
};

class InstallStep final : public BuildStep {
 public:
  explicit InstallStep(RecipeConfig config) : config_(std::move(config)) {}
  std::string name() const override { return "Installing the game module"; }
  Result run(BuildContext& context) override {
    // The module's build ID must be the recipe's runtime version (ADR 0009 amendment after P1-16):
    // both come from build_id.cmake over the same inputs. Only an unpinned build may differ, because
    // its sources' fingerprints are in the module's id and in the cache key, but not in the host's.
    std::string module_id;
    {
      std::ifstream manifest{moduleBuildDir(context) / "mp4" / kBuildIdFile};
      std::string first;
      if (!manifest || !std::getline(manifest, first) || first.rfind("build_id ", 0) != 0)
        return Result::failure("the module build wrote no build ID manifest");
      module_id = first.substr(9);
    }
    if (!context.unpinned && module_id != config_.runtime_build_version)
      return Result::failure("the game module's build ID " + module_id + " is not the recipe's " +
                             config_.runtime_build_version + ": reconfigure the host build and try again");
    const fs::path built = moduleBuildDir(context) / "mp4" / kModuleFileName;
    const fs::path dest_dir = context.output_dir / "module";
    std::error_code ec;
    fs::create_directories(dest_dir, ec);
    if (ec) return Result::failure("cannot create " + dest_dir.string() + ": " + ec.message());
    fs::copy_file(built, dest_dir / kModuleFileName, fs::copy_options::overwrite_existing, ec);
    if (ec) return Result::failure("the build produced no " + std::string(kModuleFileName) + ": " + ec.message());
    // Every component of the id with its hash, and the tree's commit and dirty flag.
    fs::copy_file(moduleBuildDir(context) / "mp4" / kBuildIdFile, dest_dir / kBuildIdFile,
                  fs::copy_options::overwrite_existing, ec);
    if (ec) return Result::failure("cannot install " + std::string(kBuildIdFile) + ": " + ec.message());
    // Shared libraries the module links (webgpu_dawn with the Dawn backend) go next to it: the loader
    // resolves them from the module's directory. The module build lists them (Windows only; empty
    // with the null backend).
    if (std::ifstream deps{moduleBuildDir(context) / "mp4" / "mp4_game_runtime_deps.txt"}) {
      for (std::string line; std::getline(deps, line);) {
        if (line.empty()) continue;
        const fs::path dep = line;
        fs::copy_file(dep, dest_dir / dep.filename(), fs::copy_options::overwrite_existing, ec);
        if (ec) return Result::failure("cannot install " + dep.filename().string() + ": " + ec.message());
      }
    }
    // The intermediates hold nothing the runtime needs; keep the cache small.
    fs::remove_all(moduleBuildDir(context), ec);
    return Result::success();
  }

 private:
  RecipeConfig config_;
};

class Mp4Recipe final : public asset_import::BuildRecipe {
 public:
  Mp4Recipe(RecipeConfig config, SourceLock lock) : config_(std::move(config)), lock_(std::move(lock)) {}
  std::string id() const override { return "mp4"; }
  std::uint32_t version() const override { return 1; }
  std::string runtime_build_version() const override { return config_.runtime_build_version; }
  const SourceLock& sources() const override { return lock_; }
  bool extracts_disc() const override { return true; }
  Result check_toolchain(ProcessRunner& runner, ToolchainInfo& info) const override {
    if (const std::string loaded = config_.module_in_use ? config_.module_in_use() : std::string();
        !loaded.empty() && loaded != config_.runtime_build_version)
      return Result::failure("this process has MP4 game module " + loaded + " loaded, so it cannot use build " +
                             config_.runtime_build_version + ". Restart Mario Party Together and try again.");
    Tools tools;
    if (Result r = findTools(config_, tools); !r) return r;
    const ProcessResult r = runner.run({{tools.c, "--version"}, {}, tool_environment(config_.env)});
    if (!r.ok())
      return Result::failure(std::string(kClangC) + " --version failed. Install " + std::string(kPinProduct) + " " +
                             std::string(kPinVersion) + " and try again (docs/BUILDING.md, \"The pinned LLVM\").");
    if (!parse_clang_version(r.output, info))
      return Result::failure(std::string(kClangC) + " did not report a Clang version and target.");
    return Result::success();
  }
  // P2-21: the one LLVM every MP4 module is built with (ADR 0009, amendment "exact toolchain pin").
  // Peers can only join each other with modules built by the same compiler (phase 2 plan, section 3.3).
  std::optional<asset_import::ToolchainPin> toolchain_pin() const override {
    return asset_import::ToolchainPin{"clang", std::string(kPinVersion), std::string(kPinProduct),
                                      std::string(kPinRevision)};
  }
  // On a cache miss, before asset-import extracts the disc (issue #116).
  Result check_before_build(const BuildContext& context) const override {
    return refuse_build(config_, context.game_version);
  }
  std::vector<std::unique_ptr<BuildStep>> steps() const override {
    std::vector<std::unique_ptr<BuildStep>> out;
    out.push_back(std::make_unique<ConfigureStep>(config_));
    out.push_back(std::make_unique<CompileStep>(config_));
    out.push_back(std::make_unique<InstallStep>(config_));
    return out;
  }

 private:
  RecipeConfig config_;
  SourceLock lock_;
};

}  // namespace

bool parse_clang_version(const std::string& output, ToolchainInfo& info) {
  std::smatch m;
  static const std::regex version(R"(clang version ([0-9]+\.[0-9]+\.[0-9]+))");
  static const std::regex target(R"(Target: ([A-Za-z0-9_.-]+))");
  if (!std::regex_search(output, m, version)) return false;
  info.compiler = "clang";
  info.version = m[1].str();
  // "clang version 22.1.3 (https://github.com/llvm/llvm-project[.git] <hash>)": the upstream revision, when
  // the compiler prints one. Checked against the pin (P2-21); not part of the build key.
  static const std::regex revision(R"(clang version [0-9.]+[^\n]*llvm-project(?:\.git)? ([0-9a-f]{7,40})\b)");
  std::smatch rm;
  info.revision = std::regex_search(output, rm, revision) ? rm[1].str() : std::string();
  if (!std::regex_search(output, m, target)) return false;
  info.target = m[1].str();
  return true;
}

std::unique_ptr<asset_import::BuildRecipe> make_recipe(const RecipeConfig& config, std::string& error) {
  const fs::path lock_path = config.gc_wii_source_dir / "mp4" / "decomp.lock";
  std::optional<SourceLock> lock = SourceLock::load(lock_path, error);
  if (!lock) {
    error = lock_path.string() + ": " + error;
    return nullptr;
  }
  for (const char* name : kSourceNames) {
    if (lock->find(name) == nullptr) {
      error = lock_path.string() + ": no pin for " + name;
      return nullptr;
    }
  }
  return std::make_unique<Mp4Recipe>(config, std::move(*lock));
}

}  // namespace mpt::mp4
