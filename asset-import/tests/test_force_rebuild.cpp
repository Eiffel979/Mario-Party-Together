#include <doctest/doctest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "mpt/asset_import/build.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// "Rebuild from scratch" (P2-23): BuildRequest::force_rebuild and a build that is in use. A stub
// recipe writes a made-up "module"; no dump, no compiler, no sources. What a forced rebuild does with
// cached sources is tested next to the fake git, in tests/unit/test_build.cpp.

using namespace mpt;
using namespace mpt::asset_import;
namespace fs = std::filesystem;

namespace {

void write_text(const fs::path& path, std::string_view text) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary).write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string read_text(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

// A junction on Windows (needs no rights), a symbolic link elsewhere.
bool make_folder_link(const fs::path& link, const fs::path& target) {
#ifdef _WIN32
  SystemProcessRunner runner;
  ProcessRequest request;
  request.argv = {"cmd", "/c", "mklink", "/J", fs::path(link).make_preferred().string(),
                  fs::path(target).make_preferred().string()};
  return runner.run(request).ok();
#else
  std::error_code ec;
  fs::create_directory_symlink(target, link, ec);
  return !ec;
#endif
}

class NoProcesses final : public ProcessRunner {
 public:
  ProcessResult run(const ProcessRequest&) override { return {}; }
};

using Hook = std::function<Result(BuildContext&)>;

class StubStep final : public BuildStep {
 public:
  explicit StubStep(Hook hook) : hook_(std::move(hook)) {}
  std::string name() const override { return "Writing the module"; }
  Result run(BuildContext& context) override { return hook_(context); }

 private:
  Hook hook_;
};

class StubRecipe final : public BuildRecipe {
 public:
  std::string id() const override { return "stub"; }
  std::uint32_t version() const override { return 1; }
  std::string runtime_build_version() const override { return "stub-1"; }
  const SourceLock& sources() const override { return lock_; }
  bool extracts_disc() const override { return false; }
  Result check_toolchain(ProcessRunner&, ToolchainInfo&) const override { return Result::success(); }
  Result check_before_build(const BuildContext&) const override { return before_build; }
  std::vector<std::unique_ptr<BuildStep>> steps() const override {
    std::vector<std::unique_ptr<BuildStep>> out;
    out.push_back(std::make_unique<StubStep>([this](BuildContext& context) {
      ++runs;
      // Objects of an earlier build here would mean it was not from scratch.
      found_in_output = !fs::is_empty(context.output_dir);
      write_text(context.output_dir / "module" / "stub_game.dll", module_bytes);
      return hook ? hook(context) : Result::success();
    }));
    return out;
  }

  std::string module_bytes = "first";
  Hook hook;  // after the module is written
  Result before_build = Result::success();
  mutable int runs = 0;
  mutable bool found_in_output = false;

 private:
  SourceLock lock_;
};

struct Fixture {
  fs::path root;
  NoProcesses runner;
  StubRecipe recipe;
  BuildRequest request;
  BuildError error;

  explicit Fixture(const std::string& name) : root(fs::path(MPT_ASSET_IMPORT_TEST_TMP) / ("force_" + name)) {
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    request.dump.sha256 = std::string(64, 'a');  // synthetic
    request.dump.game_version = "SYNTH01_00";
  }
  ~Fixture() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
  std::optional<BuildOutcome> build() {
    error = {};
    BuildCache cache(root / "cache", runner);
    return cache.build(recipe, request, error);
  }
  // Builds "first" and then asks for a forced rebuild that would write "second".
  BuildOutcome first_build() {
    const auto outcome = build();
    REQUIRE_MESSAGE(outcome.has_value(), error.message);
    recipe.module_bytes = "second";
    request.force_rebuild = true;
    return *outcome;
  }
  fs::path recipe_dir() const { return root / "cache" / "builds" / "stub"; }
  std::string module_in(const BuildOutcome& outcome) const {
    return read_text(outcome.build_dir / "module" / "stub_game.dll");
  }
  // The first build is complete and is what an ordinary build returns.
  void check_first_build_kept(const BuildOutcome& first) {
    request.force_rebuild = false;
    recipe.hook = nullptr;
    const int before = recipe.runs;
    const auto again = build();
    REQUIRE_MESSAGE(again.has_value(), error.message);
    CHECK(again->reused);
    CHECK(again->build_dir == first.build_dir);
    CHECK(recipe.runs == before);
    CHECK(module_in(*again) == "first");
  }
  int leftovers() const {
    int n = 0;
    for (const auto& e : fs::directory_iterator(recipe_dir())) n += e.path().filename().string().starts_with(".") ? 1 : 0;
    return n - 1;  // .lock stays
  }
};

#ifdef _WIN32
// Another process that holds `file` open like the module loader.
class Holder {
 public:
  Holder(const fs::path& file, const fs::path& work, bool exclusive = false) : ready_(work / "ready"), stop_(work / "stop") {
    fs::remove(ready_);
    fs::remove(stop_);
    std::wstring command = L"\"" + fs::path(MPT_HOLD_FILE_EXE).wstring() + L"\" \"" + file.wstring() + L"\" \"" +
                           ready_.wstring() + L"\" \"" + stop_.wstring() + L"\"" + (exclusive ? L" exclusive" : L"");
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    started_ = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                              &startup, &process_) != 0;
    for (int i = 0; started_ && i < 1000 && !fs::exists(ready_); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  Holder(const Holder&) = delete;
  Holder& operator=(const Holder&) = delete;
  ~Holder() { stop(); }
  bool holds() const { return started_ && fs::exists(ready_); }
  void stop() {
    if (!started_) return;
    write_text(stop_, "stop");
    WaitForSingleObject(process_.hProcess, 10000);
    CloseHandle(process_.hThread);
    CloseHandle(process_.hProcess);
    started_ = false;
  }

 private:
  fs::path ready_, stop_;
  PROCESS_INFORMATION process_{};
  bool started_ = false;
};
#endif

}  // namespace

TEST_CASE("a forced rebuild builds into an empty folder and replaces the cached build") {
  Fixture f("replaces");
  const BuildOutcome first = f.first_build();
  write_text(f.recipe_dir() / (".tmp-" + first.build_dir.filename().string()) / "old.obj", "stale object");

  const auto second = f.build();
  REQUIRE_MESSAGE(second.has_value(), f.error.message);
  CHECK_FALSE(second->reused);
  CHECK_FALSE(f.recipe.found_in_output);
  CHECK(second->build_dir == first.build_dir);
  CHECK(f.module_in(*second) == "second");
  CHECK(f.leftovers() == 0);

  f.request.force_rebuild = false;
  CHECK(f.build()->reused);
}

TEST_CASE("a forced rebuild that fails or is cancelled leaves the cached build in place") {
  Fixture f("fails");
  const BuildOutcome first = f.first_build();

  SUBCASE("fails") {
    f.recipe.hook = [](BuildContext&) { return Result::failure("synthetic compiler error"); };
    CHECK_FALSE(f.build().has_value());
    CHECK(f.error.code == BuildErrorCode::failed);
    CHECK(f.error.message == "Writing the module failed: synthetic compiler error");
  }
  SUBCASE("cancelled") {
    bool cancel = false;
    f.request.cancelled = [&cancel] { return cancel; };
    f.recipe.hook = [&cancel](BuildContext&) {
      cancel = true;
      return Result::success();
    };
    CHECK_FALSE(f.build().has_value());
    CHECK(f.error.code == BuildErrorCode::cancelled);
    f.request.cancelled = nullptr;
  }
  SUBCASE("another build is running") {
    BuildErrorCode inner = BuildErrorCode::failed;
    f.recipe.hook = [&](BuildContext&) {
      BuildCache other(f.root / "cache", f.runner);
      BuildError inner_error;
      CHECK_FALSE(other.build(f.recipe, f.request, inner_error).has_value());
      inner = inner_error.code;
      return Result::failure("done");
    };
    CHECK_FALSE(f.build().has_value());
    CHECK(inner == BuildErrorCode::already_running);
  }
  CHECK(f.leftovers() == 0);
  f.check_first_build_kept(first);
}

TEST_CASE("a build set aside by a process that died is put back") {
  Fixture f("set_aside");
  const BuildOutcome first = f.first_build();
  fs::rename(first.build_dir, f.recipe_dir() / (".old-" + first.build_dir.filename().string()));
  SUBCASE("by an ordinary build") {}
  SUBCASE("by a forced rebuild, also when that fails") {
    f.recipe.hook = [](BuildContext&) { return Result::failure("synthetic compiler error"); };
    CHECK_FALSE(f.build().has_value());
  }
  f.check_first_build_kept(first);
}

TEST_CASE("a build set aside is put back whatever is built next") {
  Fixture f("set_aside_other");
  const BuildOutcome first = f.first_build();
  const std::string name = first.build_dir.filename().string();
  fs::rename(first.build_dir, f.recipe_dir() / (".old-" + name));

  SUBCASE("a build with another key") {
    f.request.force_rebuild = false;
    f.request.dump.sha256 = std::string(64, 'b');
    REQUIRE_MESSAGE(f.build().has_value(), f.error.message);
    CHECK(f.module_in(first) == "first");
    f.request.dump.sha256 = std::string(64, 'a');
  }
  SUBCASE("a folder without a manifest is in its place") {
    write_text(first.build_dir / "module" / "stub_game.dll", "incomplete");
  }
  CHECK_MESSAGE(f.build().has_value(), f.error.message);  // what was put back also survives the cleaning
  f.request.force_rebuild = false;
  CHECK(f.build()->reused);
  CHECK(f.leftovers() == 0);
}

TEST_CASE("a build set aside is used instead of an incomplete one in its place") {
  Fixture f("set_aside_incomplete");
  const BuildOutcome first = f.first_build();
  fs::rename(first.build_dir, f.recipe_dir() / (".old-" + first.build_dir.filename().string()));
  write_text(first.build_dir / "module" / "stub_game.dll", "incomplete");
  f.check_first_build_kept(first);
}

TEST_CASE("leftovers that are of no use are deleted") {
  Fixture f("leftovers");
  const BuildOutcome first = f.first_build();
  write_text(f.recipe_dir() / ".old-0123456789abcdef0123456789abcdef" / "half.o", "no manifest");
  write_text(f.recipe_dir() / ".old-" / "manifest.json", "{}");
  write_text(f.recipe_dir() / ".tmp-0123456789abcdef0123456789abcdef" / "half.o", "x");
  fs::copy(first.build_dir, f.recipe_dir() / (".old-" + first.build_dir.filename().string()),
           fs::copy_options::recursive);  // a second copy of a build that is in its place
  // Fails, so that only the cleaning can have removed them.
  f.recipe.hook = [](BuildContext&) { return Result::failure("synthetic compiler error"); };
  CHECK_FALSE(f.build().has_value());
  CHECK(f.leftovers() == 0);
  f.check_first_build_kept(first);
}

TEST_CASE("nothing behind a link or junction in the cache is deleted") {
  Fixture f("links");
  const BuildOutcome first = f.first_build();
  const std::string name = first.build_dir.filename().string();
  const fs::path outside = f.root / "outside";

  SUBCASE("a leftover .tmp- folder") {
    write_text(outside / "manifest.json", "someone's file");
    write_text(outside / "module" / "other.txt", "someone's file");
    REQUIRE(make_folder_link(f.recipe_dir() / (".tmp-" + name), outside));
  }
  SUBCASE("a leftover .old- folder") {
    write_text(outside / "manifest.json", "someone's file");
    write_text(outside / "module" / "other.txt", "someone's file");
    REQUIRE(make_folder_link(f.recipe_dir() / (".old-" + name), outside));
  }
  SUBCASE("the build folder itself") {
    fs::rename(first.build_dir, outside);
    write_text(outside / "module" / "other.txt", "someone's file");
    REQUIRE(make_folder_link(first.build_dir, outside));
  }
  const std::string manifest = read_text(outside / "manifest.json");
  const auto second = f.build();
  REQUIRE_MESSAGE(second.has_value(), f.error.message);
  CHECK(f.module_in(*second) == "second");
  CHECK(fs::symlink_status(second->build_dir).type() == fs::file_type::directory);
  CHECK(f.leftovers() == 0);
  CHECK_FALSE(manifest.empty());
  CHECK(read_text(outside / "manifest.json") == manifest);
  CHECK(read_text(outside / "module" / "other.txt") == "someone's file");
  if (fs::exists(outside / "module" / "stub_game.dll")) CHECK(read_text(outside / "module" / "stub_game.dll") == "first");
}

TEST_CASE("a lock file that cannot be opened is not reported as another build") {
  Fixture f("lock");
  fs::create_directories(f.recipe_dir() / ".lock");  // a folder where the lock file belongs
  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.code == BuildErrorCode::failed);
  CHECK(f.error.message.starts_with("Could not lock "));
  CHECK_FALSE(f.error.message.ends_with(": "));  // the system's reason follows
}

#ifdef _WIN32
TEST_CASE("a leftover that cannot be deleted whole loses its manifest first") {
  Fixture f("manifest_first");
  const BuildOutcome first = f.first_build();
  const fs::path aside = f.recipe_dir() / (".old-" + first.build_dir.filename().string());
  fs::copy(first.build_dir, aside, fs::copy_options::recursive);
  write_text(aside / "a_held.txt", "listed before the manifest");
  const std::ifstream hold(aside / "a_held.txt");  // the C runtime does not share deletion
  REQUIRE(hold.is_open());
  f.recipe.hook = [](BuildContext&) { return Result::failure("synthetic compiler error"); };
  CHECK_FALSE(f.build().has_value());
  CHECK(fs::exists(aside / "a_held.txt"));
  CHECK_FALSE(fs::exists(aside / "manifest.json"));
  f.check_first_build_kept(first);
}

TEST_CASE("a good build whose manifest cannot be read now is not taken apart") {
  Fixture f("manifest_held");
  const BuildOutcome first = f.first_build();
  write_text(first.build_dir / "disc" / "data.bin", "disc");  // deleted before the manifest, by name
  const fs::path aside = f.recipe_dir() / (".old-" + first.build_dir.filename().string());
  fs::copy(first.build_dir, aside, fs::copy_options::recursive);
  write_text(aside / "module" / "stub_game.dll", "older");
  Holder holder(first.build_dir / "manifest.json", f.root, /*exclusive=*/true);
  REQUIRE(holder.holds());

  f.request.force_rebuild = false;
  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.message.find("put the previous build back") != std::string::npos);
  CHECK(f.error.message.find("Close programs that use") != std::string::npos);
  CHECK(f.module_in(first) == "first");
  CHECK(read_text(first.build_dir / "disc" / "data.bin") == "disc");
  holder.stop();
  f.check_first_build_kept(first);
}

TEST_CASE("a leftover whose manifest cannot be deleted stays whole") {
  Fixture f("leftover_manifest_held");
  const BuildOutcome first = f.first_build();
  write_text(first.build_dir / "disc" / "data.bin", "disc");  // deleted before the manifest, by name
  const fs::path aside = f.recipe_dir() / (".old-" + first.build_dir.filename().string());
  fs::copy(first.build_dir, aside, fs::copy_options::recursive);
  Holder holder(aside / "manifest.json", f.root);
  REQUIRE(holder.holds());
  f.recipe.hook = [](BuildContext&) { return Result::failure("synthetic compiler error"); };
  CHECK_FALSE(f.build().has_value());
  CHECK(fs::exists(aside / "manifest.json"));
  CHECK(read_text(aside / "module" / "stub_game.dll") == "first");
  CHECK(read_text(aside / "disc" / "data.bin") == "disc");
  holder.stop();
  CHECK_FALSE(f.build().has_value());  // the next build's cleaning takes it
  CHECK(f.leftovers() == 0);
  f.check_first_build_kept(first);
}

TEST_CASE("a build set aside that cannot be put back now is kept for later") {
  Fixture f("set_aside_held");
  const BuildOutcome first = f.first_build();
  const fs::path aside = f.recipe_dir() / (".old-" + first.build_dir.filename().string());
  fs::rename(first.build_dir, aside);
  Holder holder(aside / "module" / "stub_game.dll", f.root);
  REQUIRE(holder.holds());
  f.request.dump.sha256 = std::string(64, 'b');  // another key, so the build itself goes ahead
  CHECK_MESSAGE(f.build().has_value(), f.error.message);
  CHECK(fs::exists(aside / "manifest.json"));
  CHECK(read_text(aside / "module" / "stub_game.dll") == "first");
  holder.stop();
  f.request.dump.sha256 = std::string(64, 'a');
  f.check_first_build_kept(first);
}

TEST_CASE("a build that another process has in use is refused before anything is built") {
  Fixture f("in_use");
  const BuildOutcome first = f.first_build();
  Holder holder(first.build_dir / "module" / "stub_game.dll", f.root);
  REQUIRE(holder.holds());

  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.code == BuildErrorCode::in_use);
  CHECK(f.error.message.find("stub_game.dll") != std::string::npos);
  CHECK(f.error.message.find("Close every running Mario Party Together") != std::string::npos);
  CHECK(f.recipe.runs == 1);  // only the first build's
  CHECK(f.leftovers() == 0);

  // The recipe's own refusal (this process has the module) keeps its words and gets the code.
  f.recipe.before_build = Result::failure("loaded in this process");
  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.code == BuildErrorCode::in_use);
  CHECK(f.error.message == "loaded in this process");
  f.recipe.before_build = Result::success();

  // An ordinary build replaces nothing, so it is not refused.
  f.request.force_rebuild = false;
  const auto cached = f.build();
  REQUIRE_MESSAGE(cached.has_value(), f.error.message);
  CHECK(cached->reused);

  holder.stop();
  f.request.force_rebuild = true;
  const auto second = f.build();
  REQUIRE_MESSAGE(second.has_value(), f.error.message);
  CHECK(f.module_in(*second) == "second");
}

TEST_CASE("a process that loads the module during the rebuild keeps the old build") {
  Fixture f("gap");
  const BuildOutcome first = f.first_build();
  std::unique_ptr<Holder> holder;
  f.recipe.hook = [&](BuildContext&) {
    holder = std::make_unique<Holder>(first.build_dir / "module" / "stub_game.dll", f.root);
    return holder->holds() ? Result::success() : Result::failure("the helper did not start");
  };
  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.code == BuildErrorCode::in_use);
  CHECK(f.recipe.runs == 2);
  CHECK(f.leftovers() == 0);
  f.check_first_build_kept(first);  // also while the other process still runs

  holder->stop();
  f.request.force_rebuild = true;
  const auto second = f.build();
  REQUIRE_MESSAGE(second.has_value(), f.error.message);
  CHECK(f.module_in(*second) == "second");
}

TEST_CASE("the old build comes back when the new one cannot be moved into place") {
  Fixture f("move_fails");
  const BuildOutcome first = f.first_build();
  std::unique_ptr<Holder> holder;
  f.recipe.hook = [&](BuildContext& context) {
    holder = std::make_unique<Holder>(context.output_dir / "module" / "stub_game.dll", f.root);
    return holder->holds() ? Result::success() : Result::failure("the helper did not start");
  };
  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.code == BuildErrorCode::failed);
  CHECK(f.error.message.find("into place") != std::string::npos);
  CHECK(f.module_in(first) == "first");  // back at once, not only at the next build call
  f.check_first_build_kept(first);

  // What the held file kept of the failed build is never built on.
  f.request.force_rebuild = true;
  CHECK_FALSE(f.build().has_value());
  CHECK(f.error.message.find("interrupted build") != std::string::npos);
  CHECK(f.recipe.runs == 2);

  holder->stop();
  const auto second = f.build();
  REQUIRE_MESSAGE(second.has_value(), f.error.message);
  CHECK_FALSE(f.recipe.found_in_output);
  CHECK(f.module_in(*second) == "second");
  CHECK(f.leftovers() == 0);
}
#endif
