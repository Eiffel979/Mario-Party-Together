// The MP4 recipe with a fake process runner: no compiler, no sources and no dump are needed.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "mpt/asset_import/toolchain_pin.h"
#include "mpt/mp4/recipe.h"

namespace fs = std::filesystem;
using namespace mpt::asset_import;

namespace {

struct FakeRunner final : ProcessRunner {
  std::vector<std::vector<std::string>> calls;
  std::vector<std::map<std::string, std::string>> envs;  // each call's environment overrides
  // Synthetic, in the shape of the pinned compiler's output (P2-21).
  std::string version_output =
      "clang version 22.1.3 (https://github.com/llvm/llvm-project e9846648fd6183ee6d8cbdb4502213fcf902a211)\n"
      "Target: x86_64-pc-windows-msvc\nThread model: posix\n";
  std::string module_id = "mp4-test";  // the build ID the fake module build reports
  ProcessResult run(const ProcessRequest& request) override {
    calls.push_back(request.argv);
    envs.push_back(request.env);
    ProcessResult r;
    r.started = true;
    r.exit_code = 0;
    if (request.argv.size() > 1 && request.argv[1] == "--version") r.output = version_output;
    if (request.argv.size() > 2 && request.argv[1] == "--build") {
      const fs::path dir = fs::path(request.argv[2]) / "mp4";
      fs::create_directories(dir);
      std::ofstream(dir / mpt::mp4::kModuleFileName) << "synthetic module";
      std::ofstream(dir / "mp4_game_build_id.txt") << "build_id " << module_id << "\ngroup tree 0\n";
    }
    return r;
  }
};

mpt::mp4::RecipeConfig config() {
  mpt::mp4::RecipeConfig c;
  c.gc_wii_source_dir = MPT_GC_WII_SOURCE_DIR;
  c.core_include_dir = "core-include";
  c.clang_c = "fake-clang";
  c.clang_cxx = "fake-clang++";
  c.cmake = "fake-cmake";
  c.ninja = "fake-ninja";
  c.cmake_args = {"-DMPT_GX_BACKEND=null"};
  c.runtime_build_version = "mp4-test";
  return c;
}

bool has(const std::vector<std::string>& argv, const std::string& arg) {
  for (const auto& a : argv)
    if (a == arg) return true;
  return false;
}

}  // namespace

TEST_CASE("clang --version output gives the toolchain") {
  ToolchainInfo info;
  CHECK(mpt::mp4::parse_clang_version("clang version 22.1.3 (https://github.com/llvm/llvm-project)\nTarget: x86_64-unknown-linux-gnu\n", info));
  CHECK(info.compiler == "clang");
  CHECK(info.version == "22.1.3");
  CHECK(info.target == "x86_64-unknown-linux-gnu");
  CHECK_FALSE(mpt::mp4::parse_clang_version("gcc (GCC) 14.2.0\n", info));
}

TEST_CASE("clang --version output gives the upstream revision when there is one (P2-21)") {
  ToolchainInfo with;
  REQUIRE(mpt::mp4::parse_clang_version(
      "clang version 22.1.3 (https://github.com/llvm/llvm-project e9846648fd6183ee6d8cbdb4502213fcf902a211)\n"
      "Target: x86_64-pc-windows-msvc\n",
      with));
  CHECK(with.revision == "e9846648fd6183ee6d8cbdb4502213fcf902a211");
  ToolchainInfo short_hash;
  REQUIRE(mpt::mp4::parse_clang_version(
      "clang version 22.1.3 (https://github.com/llvm/llvm-project e9846648)\nTarget: x86_64-pc-windows-msvc\n", short_hash));
  CHECK(short_hash.revision == "e9846648");
  ToolchainInfo dot_git;
  REQUIRE(mpt::mp4::parse_clang_version(
      "clang version 22.1.3 (https://github.com/llvm/llvm-project.git e9846648fd6183ee6d8cbdb4502213fcf902a211)\n"
      "Target: x86_64-unknown-linux-gnu\n",
      dot_git));
  CHECK(dot_git.revision == "e9846648fd6183ee6d8cbdb4502213fcf902a211");
  ToolchainInfo too_short;
  REQUIRE(mpt::mp4::parse_clang_version(
      "clang version 22.1.3 (https://github.com/llvm/llvm-project e98466)\nTarget: x86_64-pc-windows-msvc\n", too_short));
  CHECK(too_short.revision.empty());
  ToolchainInfo without;
  REQUIRE(mpt::mp4::parse_clang_version("clang version 22.1.3\nTarget: x86_64-pc-windows-msvc\n", without));
  CHECK(without.revision.empty());
  ToolchainInfo no_hash;
  REQUIRE(mpt::mp4::parse_clang_version(
      "clang version 22.1.3 (https://github.com/llvm/llvm-project)\nTarget: x86_64-unknown-linux-gnu\n", no_hash));
  CHECK(no_hash.revision.empty());
}

TEST_CASE("the recipe pins LLVM 22.1.3 and refuses any other clang (P2-21)") {
  std::string error;
  auto recipe = mpt::mp4::make_recipe(config(), error);
  REQUIRE_MESSAGE(recipe != nullptr, error);
  const std::optional<mpt::asset_import::ToolchainPin> pin = recipe->toolchain_pin();
  REQUIRE(pin.has_value());
  CHECK(pin->compiler == "clang");
  CHECK(pin->version == "22.1.3");
  CHECK(pin->product == "LLVM");
  CHECK(pin->revision == "e9846648fd6183ee6d8cbdb4502213fcf902a211");

  FakeRunner runner;
  ToolchainInfo info;
  REQUIRE(recipe->check_toolchain(runner, info).ok());
  CHECK(info.revision == pin->revision);
  CHECK(mpt::asset_import::check_toolchain_pin(*pin, info).ok());

  runner.version_output = "clang version 22.1.4 (https://github.com/llvm/llvm-project 0123456789abcdef)\n"
                          "Target: x86_64-pc-windows-msvc\n";
  ToolchainInfo newer;
  REQUIRE(recipe->check_toolchain(runner, newer).ok());
  const mpt::Result refused = mpt::asset_import::check_toolchain_pin(*pin, newer);
  REQUIRE_FALSE(refused.ok());
  CHECK(refused.error().find("LLVM 22.1.3") != std::string::npos);
}

TEST_CASE("the recipe pins the lock's sources and extracts the disc") {
  std::string error;
  auto recipe = mpt::mp4::make_recipe(config(), error);
  REQUIRE_MESSAGE(recipe != nullptr, error);
  CHECK(recipe->id() == "mp4");
  CHECK(recipe->extracts_disc());
  for (const char* name : {"partyboard", "musyx", "aurora", "dawn_abseil_cpp"}) CHECK(recipe->sources().find(name) != nullptr);
  FakeRunner runner;
  ToolchainInfo info;
  CHECK(recipe->check_toolchain(runner, info).ok());
  CHECK(info.description() == "clang 22.1.3 (x86_64-pc-windows-msvc)");
}

// A build context with every source resolved: all pinned, or musyx as an unpinned override.
BuildContext context_for(const fs::path& out, FakeRunner& runner, bool pinned) {
  fs::remove_all(out);
  fs::create_directories(out);
  BuildContext ctx;
  ctx.output_dir = out;
  ctx.game_version = mpt::mp4::kGameVersion;
  ctx.runner = &runner;
  ctx.report = [](double, std::string_view) {};
  ctx.cancelled = [] { return false; };
  ctx.unpinned = !pinned;
  for (const char* name : {"partyboard", "musyx", "aurora", "dawn_abseil_cpp"}) {
    ResolvedSource s;
    s.name = name;
    s.dir = fs::path("sources") / name;
    s.pinned = pinned || std::string(name) != "musyx";
    s.actual = s.pinned ? "pinned-commit" : "tree:abc";
    ctx.sources[name] = s;
  }
  return ctx;
}

TEST_CASE("the steps configure, compile and install the module") {
  std::string error;
  auto recipe = mpt::mp4::make_recipe(config(), error);
  REQUIRE(recipe != nullptr);
  const fs::path out = fs::path(MPT_RECIPE_TEST_TMP) / "build";
  FakeRunner runner;
  BuildContext ctx = context_for(out, runner, true);
  for (auto& step : recipe->steps()) REQUIRE_MESSAGE(step->run(ctx).ok(), step->name());
  REQUIRE(runner.calls.size() == 2);
  const auto& configure = runner.calls[0];
  CHECK(has(configure, "-DMPT_BUILD_MP4_GAME_MODULE=ON"));
  CHECK(has(configure, "-DMPT_MP4_PARTYBOARD_DIR=" + (fs::path("sources") / "partyboard").string()));
  CHECK(has(configure, "-DMPT_ABSEIL_DIR=" + (fs::path("sources") / "dawn_abseil_cpp").string()));
  CHECK(has(configure, "-DMPT_GX_BACKEND=null"));
  CHECK(has(configure, "-DCMAKE_BUILD_TYPE=Release"));
  CHECK(has(configure, "-DMPT_MP4_SOURCE_STATES=partyboard=pinned;musyx=pinned;aurora=pinned;dawn_abseil_cpp=pinned"));
  CHECK(has(runner.calls[1], "mp4_game"));
  CHECK(fs::exists(out / "module" / mpt::mp4::kModuleFileName));
  CHECK(fs::exists(out / "module" / "mp4_game_build_id.txt"));
  CHECK_FALSE(fs::exists(out / "module-build"));
}

TEST_CASE("a pinned build must produce the recipe's build ID") {
  std::string error;
  auto recipe = mpt::mp4::make_recipe(config(), error);
  REQUIRE(recipe != nullptr);
  FakeRunner runner;
  runner.module_id = "mp4-other";
  BuildContext ctx = context_for(fs::path(MPT_RECIPE_TEST_TMP) / "mismatch", runner, true);
  auto steps = recipe->steps();
  REQUIRE(steps.size() == 3);
  REQUIRE(steps[0]->run(ctx).ok());
  REQUIRE(steps[1]->run(ctx).ok());
  const mpt::Result install = steps[2]->run(ctx);
  CHECK_FALSE(install.ok());
  CHECK(install.error().find("mp4-other") != std::string::npos);
}

TEST_CASE("an unpinned build reports its sources and keeps its own build ID") {
  std::string error;
  auto recipe = mpt::mp4::make_recipe(config(), error);
  REQUIRE(recipe != nullptr);
  FakeRunner runner;
  runner.module_id = "mp4-unpinned";
  BuildContext ctx = context_for(fs::path(MPT_RECIPE_TEST_TMP) / "unpinned", runner, false);
  for (auto& step : recipe->steps()) REQUIRE_MESSAGE(step->run(ctx).ok(), step->name());
  CHECK(has(runner.calls[0], "-DMPT_MP4_SOURCE_STATES=partyboard=pinned;musyx=unpinned:tree:abc;aurora=pinned;dawn_abseil_cpp=pinned"));
}

TEST_CASE("other revisions are refused") {
  std::string error;
  auto recipe = mpt::mp4::make_recipe(config(), error);
  REQUIRE(recipe != nullptr);
  FakeRunner runner;
  BuildContext ctx;
  ctx.output_dir = fs::path(MPT_RECIPE_TEST_TMP) / "other";
  ctx.game_version = "GMPE01_01";
  ctx.runner = &runner;
  ctx.report = [](double, std::string_view) {};
  CHECK_FALSE(recipe->steps().front()->run(ctx).ok());
  CHECK(runner.calls.empty());
  // asset-import asks before it extracts the disc on a cache miss (issue #116).
  const mpt::Result before = recipe->check_before_build(ctx);
  CHECK_FALSE(before.ok());
  CHECK(before.error().find("GMPE01_01") != std::string::npos);
  CHECK(runner.calls.empty());
  ctx.game_version = mpt::mp4::kGameVersion;
  CHECK(recipe->check_before_build(ctx).ok());
}

TEST_CASE("a build is refused while this process has an MP4 module loaded") {
  // ADR 0008, "Game module kept loaded for the process", point 2: the loaded module stays loaded.
  std::string error;
  mpt::mp4::RecipeConfig c = config();
  std::string loaded = "mp4-test";
  c.module_in_use = [&loaded] { return loaded; };
  auto recipe = mpt::mp4::make_recipe(c, error);
  REQUIRE(recipe != nullptr);
  FakeRunner runner;
  ToolchainInfo info;
  // The loaded build: the toolchain check passes, so a cache hit can still use it...
  CHECK(recipe->check_toolchain(runner, info).ok());
  // ...but building it again is refused in the first step, before any tool runs or any file is written.
  const fs::path out = fs::path(MPT_RECIPE_TEST_TMP) / "pinned";
  BuildContext ctx = context_for(out, runner, true);
  runner.calls.clear();
  const mpt::Result configure = recipe->steps().front()->run(ctx);
  CHECK_FALSE(configure.ok());
  CHECK(configure.error().find("Restart") != std::string::npos);
  CHECK(runner.calls.empty());
  CHECK_FALSE(fs::exists(out / "module"));
  // asset-import's check before extraction refuses it too (issue #116).
  const mpt::Result before = recipe->check_before_build(ctx);
  CHECK_FALSE(before.ok());
  CHECK(before.error().find("Restart") != std::string::npos);
  CHECK(runner.calls.empty());
  // Another build ID is refused before the cache lookup, in check_toolchain.
  loaded = "mp4-other";
  const mpt::Result other = recipe->check_toolchain(runner, info);
  CHECK_FALSE(other.ok());
  CHECK(other.error().find("mp4-other") != std::string::npos);
  // Nothing loaded: both pass.
  loaded.clear();
  CHECK(recipe->check_toolchain(runner, info).ok());
  CHECK(recipe->steps().front()->run(ctx).ok());
}

TEST_CASE("every tool runs with the flag variables outside the build ID cleared") {
  // Issue #124: ambient CFLAGS/CXXFLAGS/LDFLAGS (and the compiler's and linker's own variables) would
  // change the module without changing its build ID.
  const char* cleared[] = {"CFLAGS",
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
  std::string error;
  mpt::mp4::RecipeConfig c = config();
  c.env = {{"PATH", "synthetic-path"}, {"CFLAGS", "-ffast-math"}, {"CMAKE_CXX_COMPILER_LAUNCHER", "synthetic-wrapper"},
           {"CMAKE_TOOLCHAIN_FILE", "synthetic-toolchain.cmake"}};
  auto recipe = mpt::mp4::make_recipe(c, error);
  REQUIRE(recipe != nullptr);
  FakeRunner runner;
  ToolchainInfo info;
  REQUIRE(recipe->check_toolchain(runner, info).ok());
  BuildContext ctx = context_for(fs::path(MPT_RECIPE_TEST_TMP) / "env", runner, true);
  for (auto& step : recipe->steps()) REQUIRE_MESSAGE(step->run(ctx).ok(), step->name());
  REQUIRE(runner.envs.size() == 3);  // --version, configure, build
  for (const auto& env : runner.envs) {
    for (const char* name : cleared) {
      const auto it = env.find(name);
      REQUIRE_MESSAGE(it != env.end(), name);
      CHECK_MESSAGE(it->second.empty(), name);
    }
    // The configured environment is kept otherwise.
    CHECK(env.at("PATH") == "synthetic-path");
  }
  CHECK(mpt::mp4::tool_environment({}).size() == std::size(cleared));
  // The configure step also names an empty toolchain file, so neither the environment nor a cached value
  // brings one in.
  bool configured = false;
  for (const auto& argv : runner.calls) {
    if (argv.size() > 1 && argv[1] == "-S") {
      configured = true;
      CHECK(std::find(argv.begin(), argv.end(), "-DCMAKE_TOOLCHAIN_FILE=") != argv.end());
    }
  }
  CHECK(configured);
}
