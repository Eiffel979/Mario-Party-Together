// P2-21: a recipe names one compiler version and refuses every other. Synthetic data only.
#include <doctest/doctest.h>

#include <filesystem>
#include <memory>
#include <string>

#include "mpt/asset_import/build.h"
#include "mpt/asset_import/toolchain_pin.h"

namespace {

namespace fs = std::filesystem;
using namespace mpt;
using namespace mpt::asset_import;

const std::string kRevision = "e9846648fd6183ee6d8cbdb4502213fcf902a211";  // synthetic stand-in
const ToolchainPin kPin{"clang", "22.1.3", "LLVM", kRevision};

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

TEST_CASE("the pinned version passes") {
  CHECK(check_toolchain_pin(kPin, {"clang", "22.1.3", "x86_64-pc-windows-msvc"}).ok());
  CHECK(kPin.install_name() == "LLVM 22.1.3");
}

TEST_CASE("any other version is refused with a message naming the one to install") {
  for (const char* other : {"22.1.4", "22.1.2", "21.1.8", "23.0.0", "22.1", "22.1.30", "22.1.3-rc1", ""}) {
    CAPTURE(other);
    const Result r = check_toolchain_pin(kPin, {"clang", other, "x86_64-pc-windows-msvc"});
    REQUIRE_FALSE(r.ok());
    CHECK(contains(r.error(), "Install LLVM 22.1.3"));
    CHECK(contains(r.error(), "docs/BUILDING.md"));
    if (*other) CHECK(contains(r.error(), std::string("clang ") + other));
  }
}

TEST_CASE("another compiler with the same version is refused") {
  const Result r = check_toolchain_pin(kPin, {"gcc", "22.1.3", "x86_64-linux-gnu"});
  REQUIRE_FALSE(r.ok());
  CHECK(contains(r.error(), "gcc 22.1.3"));
}

TEST_CASE("no identified compiler is refused") {
  const Result r = check_toolchain_pin(kPin, {});
  REQUIRE_FALSE(r.ok());
  CHECK(contains(r.error(), "Install LLVM 22.1.3"));
}

TEST_CASE("a malformed pin is refused") {
  CHECK_FALSE(check_toolchain_pin({"clang", "", "LLVM", ""}, {"clang", "", "t"}).ok());
  CHECK_FALSE(check_toolchain_pin({"", "22.1.3", "LLVM", ""}, {"", "22.1.3", "t"}).ok());
  CHECK_FALSE(check_toolchain_pin({"clang", "22.1.3", "", ""}, {"clang", "22.1.3", "t"}).ok());
  CHECK_FALSE(check_toolchain_pin({"clang", "C:/LLVM/22.1.3", "LLVM", ""}, {"clang", "C:/LLVM/22.1.3", "t"}).ok());
  for (const char* bad : {"e98", "E9846648FD", "not-a-hash", "e9846648fd6183ee6d8cbdb4502213fcf902a2110"}) {
    CAPTURE(bad);
    CHECK_FALSE(check_toolchain_pin({"clang", "22.1.3", "LLVM", bad}, {"clang", "22.1.3", "t"}).ok());
  }
}

TEST_CASE("the revision is compared when the compiler prints one") {
  const std::string target = "x86_64-pc-windows-msvc";
  CHECK(check_toolchain_pin(kPin, {"clang", "22.1.3", target, kRevision}).ok());
  CHECK(check_toolchain_pin(kPin, {"clang", "22.1.3", target, kRevision.substr(0, 12)}).ok());  // short hash
  CHECK(check_toolchain_pin(kPin, {"clang", "22.1.3", target, ""}).ok());  // prints none: version only
  const Result other = check_toolchain_pin(kPin, {"clang", "22.1.3", target, "0123456789abcdef"});
  REQUIRE_FALSE(other.ok());
  CHECK(contains(other.error(), "revision e9846648fd61"));
  CHECK(contains(other.error(), "revision 0123456789ab"));
  CHECK(contains(other.error(), "Install LLVM 22.1.3"));
  CHECK_FALSE(check_toolchain_pin(kPin, {"clang", "22.1.3", target, "XYZ1234"}).ok());
  // A pin without a revision accepts any.
  CHECK(check_toolchain_pin({"clang", "22.1.3", "LLVM", ""}, {"clang", "22.1.3", target, "0123456789abcdef"}).ok());
}

// --- BuildCache enforces the pin ---------------------------------------------

class NoProcesses final : public ProcessRunner {
 public:
  ProcessResult run(const ProcessRequest&) override { return {}; }
};

class WritesOneFile final : public BuildStep {
 public:
  explicit WritesOneFile(int& runs) : runs_(runs) {}
  std::string name() const override { return "Write output"; }
  Result run(BuildContext& context) override {
    ++runs_;
    fs::create_directories(context.output_dir);
    return Result::success();
  }

 private:
  int& runs_;
};

// No sources and no disc, so the cache needs nothing but a dump hash.
class PinnedRecipe final : public BuildRecipe {
 public:
  std::string id() const override { return "pinned"; }
  std::uint32_t version() const override { return 1; }
  std::string runtime_build_version() const override { return "pinned-1"; }
  const SourceLock& sources() const override { return lock_; }
  bool extracts_disc() const override { return false; }
  Result check_toolchain(ProcessRunner&, ToolchainInfo& info) const override {
    ++toolchain_checks;
    info = found;
    return Result::success();
  }
  std::optional<ToolchainPin> toolchain_pin() const override { return pin; }
  std::vector<std::unique_ptr<BuildStep>> steps() const override {
    std::vector<std::unique_ptr<BuildStep>> out;
    out.push_back(std::make_unique<WritesOneFile>(step_runs));
    return out;
  }

  ToolchainInfo found{"clang", "22.1.3", "x86_64-synthetic-none"};
  std::optional<ToolchainPin> pin = kPin;
  mutable int toolchain_checks = 0;
  mutable int step_runs = 0;

 private:
  SourceLock lock_;  // no sources
};

struct CacheFixture {
  fs::path root;
  NoProcesses runner;
  PinnedRecipe recipe;
  BuildRequest request;

  explicit CacheFixture(const std::string& name) : root(fs::path(MPT_ASSET_IMPORT_TEST_TMP) / name) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    request.dump.sha256 = std::string(64, 'a');  // synthetic
    request.dump.game_version = "SYNTH01_00";
  }
  ~CacheFixture() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  std::optional<BuildOutcome> build(std::string& error) {
    BuildCache cache(root / "cache", runner);
    return cache.build(recipe, request, error);
  }
  bool builds_folder_is_empty() const {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(root / "cache" / "builds" / "pinned", ec)) {
      if (e.path().filename() != ".lock") return false;
    }
    return true;
  }
};

TEST_CASE("BuildCache builds with the pinned compiler") {
  CacheFixture f("pin_ok");
  std::string error;
  const auto outcome = f.build(error);
  REQUIRE_MESSAGE(outcome.has_value(), error);
  CHECK(outcome->manifest.toolchain.version == "22.1.3");
  CHECK(f.recipe.step_runs == 1);
}

TEST_CASE("BuildCache refuses another compiler version before building anything") {
  CacheFixture f("pin_refused");
  f.recipe.found.version = "22.1.4";
  std::string error;
  CHECK_FALSE(f.build(error).has_value());
  CHECK(contains(error, "needs LLVM 22.1.3"));
  CHECK(contains(error, "clang 22.1.4"));
  CHECK(f.recipe.step_runs == 0);
  CHECK(f.builds_folder_is_empty());
}

TEST_CASE("BuildCache refuses another compiler version on a cache hit too") {
  CacheFixture f("pin_cache_hit");
  std::string error;
  REQUIRE_MESSAGE(f.build(error).has_value(), error);
  // The same build would be found again, but the compiler is now another version. The key
  // differs anyway; the pin must refuse before the lookup, not build a second copy.
  f.recipe.found.version = "22.1.4";
  CHECK_FALSE(f.build(error).has_value());
  CHECK(contains(error, "Install LLVM 22.1.3"));
  CHECK(f.recipe.step_runs == 1);
  // Back on the pinned compiler, the first build is reused.
  f.recipe.found.version = "22.1.3";
  const auto again = f.build(error);
  REQUIRE_MESSAGE(again.has_value(), error);
  CHECK(again->reused);
  CHECK(f.recipe.toolchain_checks == 3);
}

TEST_CASE("BuildCache refuses another revision of the pinned version and records the revision") {
  CacheFixture f("pin_revision");
  f.recipe.found.revision = "0123456789abcdef";
  std::string error;
  CHECK_FALSE(f.build(error).has_value());
  CHECK(contains(error, "revision"));
  f.recipe.found.revision = kRevision;
  const auto outcome = f.build(error);
  REQUIRE_MESSAGE(outcome.has_value(), error);
  CHECK(outcome->manifest.toolchain.revision == kRevision);
  const auto parsed = BuildManifest::parse(outcome->manifest.to_json(), error);
  REQUIRE_MESSAGE(parsed.has_value(), error);
  CHECK(parsed->toolchain.revision == kRevision);
}

TEST_CASE("a version-2 manifest without a toolchain revision loads with an empty revision") {
  BuildManifest m;
  m.key = std::string(64, 'c');
  m.recipe = "pinned";
  m.recipe_version = 1;
  m.runtime_build_version = "pinned-1";
  m.dump_sha256 = std::string(64, 'a');
  m.game_version = "SYNTH01_00";
  m.toolchain = {"clang", "22.1.3", "x86_64-synthetic-none", kRevision};
  std::string json = m.to_json();
  // Drop the revision field, as a manifest written before it existed has none.
  const std::string field = "\"revision\": \"" + kRevision + "\"";
  const std::size_t at = json.find(field);
  REQUIRE(at != std::string::npos);
  const std::size_t comma = json.rfind(',', at);
  REQUIRE(comma != std::string::npos);
  json.erase(comma, at + field.size() - comma);
  REQUIRE(json.find("revision") == std::string::npos);
  REQUIRE(contains(json, "\"manifest_version\": 2"));
  std::string error;
  const auto parsed = BuildManifest::parse(json, error);
  REQUIRE_MESSAGE(parsed.has_value(), error);
  CHECK(parsed->toolchain.revision.empty());
  CHECK(parsed->toolchain.version == "22.1.3");
}

TEST_CASE("a recipe without a pin accepts any version") {
  CacheFixture f("no_pin");
  f.recipe.pin.reset();
  f.recipe.found.version = "99.0.0";
  std::string error;
  CHECK_MESSAGE(f.build(error).has_value(), error);
}

}  // namespace
