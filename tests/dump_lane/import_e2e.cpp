// mpt_import_e2e: the dump-gated end-to-end import test for Phase 1 exit criterion E11
// (docs/phases/phase-1.md). Manual and local only, like the rest of the dump lane (ADR 0006, D4):
// it exits 77 (CTest SKIP_RETURN_CODE) when MPT_DUMP_DIR is unset, when this build has no MP4
// recipe, or when MPT_DUMP_DIR holds no supported MP4 dump.
//
// On the user's own MP4 dump, through the same asset-import calls the shell makes (identify,
// dump_for_build, BuildCache::build, make_verified), it checks that:
//   1. the dump is identified by hash as the supported entry;
//   2. a fresh user folder's cache builds the game module locally (a cache miss);
//   3. importing again reuses that build: same folder, the module file untouched, no steps run;
//   4. a deliberate cache invalidation (the recipe version bumped, one of the build key's inputs)
//      builds again into a new folder, and that build is then reused in its turn;
//   5. a corrupted copy of the dump (one byte flipped) is refused with a clear message and never
//      reaches the build cache.
// It also checks that MPT_DUMP_DIR is unchanged afterwards: nothing is ever written there.
//
// Everything it writes (the user folder with its cache, the corrupted copy) goes into one new
// folder under MPT_IMPORT_E2E_TMP, else the system temp folder, and that folder is deleted at the
// end whether the test passed or not. It must lie outside the repository and outside MPT_DUMP_DIR,
// must not exist yet (the test only ever deletes a folder it made), and on Windows its path may be at
// most kMaxRunDirChars characters, because the build below it must stay under MAX_PATH.
// MPT_SOURCE_CACHE, as for the dump lane (real_titles.h), names pinned source checkouts to use
// instead of fetching them.

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "mpt/asset_import/build.h"
#include "mpt/asset_import/fs_retry.h"
#include "mpt/asset_import/importer.h"
#include "mpt/asset_import/known_dumps.h"
#include "mpt/asset_import/process.h"
#include "path_guard.h"
#include "real_titles.h"
#include "user_dirs.h"

#ifndef MPT_REPO_ROOT
#error "MPT_REPO_ROOT must point at the repository root"
#endif
#ifndef MPT_KNOWN_DUMPS_JSON
#error "MPT_KNOWN_DUMPS_JSON must point at asset-import/known_dumps.json"
#endif

namespace {

namespace fs = std::filesystem;
namespace ai = mpt::asset_import;
using Clock = std::chrono::steady_clock;  // harness timing only; nothing here is game logic

constexpr int kSkip = 77;
#if defined(_WIN32)
constexpr std::size_t kMaxRunDirChars = 64;  // leaves room for the module build's deepest paths
#endif

std::string environment(const char* name) {
#if defined(_WIN32)
  char* value = nullptr;
  std::size_t size = 0;
  if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) return {};
  std::string out(value);
  std::free(value);
  return out;
#else
  const char* value = std::getenv(name);
  return value ? value : "";
#endif
}

double seconds_since(Clock::time_point start) {
  return std::chrono::duration<double>(Clock::now() - start).count();
}

int failures = 0;
void check(bool ok, const std::string& what) {
  std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) ++failures;
}

// Every entry under `dir`: its size and, with `times`, its write time. For the dump folder, which this
// test never opens for writing, write times are compared too. For the cache they are not: NTFS may
// update a file's or folder's write time late, after the handles of a just-finished build close.
using Snapshot = std::map<std::string, std::pair<std::uintmax_t, fs::file_time_type>>;
// nullopt if any entry cannot be listed or read, so a comparison can never pass on a partial listing.
std::optional<Snapshot> snapshot(const fs::path& dir, bool times) {
  Snapshot out;
  std::error_code ec;
  auto it = fs::recursive_directory_iterator(dir, ec);
  for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
    std::error_code e;
    const std::uintmax_t size = it->is_regular_file(e) ? it->file_size(e) : 0;
    const fs::file_time_type time = (!e && times) ? it->last_write_time(e) : fs::file_time_type{};
    if (e) return std::nullopt;
    out[mpt::dump_lane::path_text(it->path().lexically_relative(dir))] = {size, time};
  }
  if (ec) return std::nullopt;
  return out;
}

// Whether two snapshots agree; prints up to 10 entries that differ.
bool same(const std::optional<Snapshot>& before_listing, const std::optional<Snapshot>& after_listing) {
  if (!before_listing || !after_listing) {
    std::puts("     a folder could not be listed");
    return false;
  }
  const Snapshot& before = *before_listing;
  const Snapshot& after = *after_listing;
  int shown = 0;
  auto note = [&shown](const char* what, const std::string& name) {
    if (shown++ < 10) std::printf("     %s: %s\n", what, name.c_str());
  };
  for (const auto& [name, value] : before) {
    const auto it = after.find(name);
    if (it == after.end()) note("gone", name);
    else if (it->second.first != value.first) note("size changed", name);
    else if (it->second.second != value.second) note("write time changed", name);
  }
  for (const auto& [name, value] : after)
    if (!before.contains(name)) note("new", name);
  return shown == 0;
}

// The recipe with its version raised: a new build key, as a recipe change would give. Everything else
// (sources, toolchain, steps, refusals) is the real recipe's.
class BumpedRecipe final : public ai::BuildRecipe {
 public:
  explicit BumpedRecipe(const ai::BuildRecipe& inner) : inner_(inner) {}
  std::string id() const override { return inner_.id(); }
  std::uint32_t version() const override { return inner_.version() + 1000; }
  std::string runtime_build_version() const override { return inner_.runtime_build_version(); }
  const ai::SourceLock& sources() const override { return inner_.sources(); }
  bool extracts_disc() const override { return inner_.extracts_disc(); }
  mpt::Result check_toolchain(ai::ProcessRunner& runner, ai::ToolchainInfo& info) const override {
    return inner_.check_toolchain(runner, info);
  }
  mpt::Result check_before_build(const ai::BuildContext& context) const override {
    return inner_.check_before_build(context);
  }
  std::vector<std::unique_ptr<ai::BuildStep>> steps() const override { return inner_.steps(); }

 private:
  const ai::BuildRecipe& inner_;
};

// The temp folder for this run, removed with everything in it when the run ends.
struct RunDir {
  fs::path path;
  ~RunDir() {
    if (path.empty()) return;
    std::error_code ec;
    for (int attempt = 0; attempt < 10; ++attempt) {  // a scanner may briefly hold a file just written
      ai::remove_all_long_paths(path, ec);  // the build may leave paths past MAX_PATH
      if (!ec && !fs::exists(path)) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::printf("import e2e: removed the run folder%s\n", fs::exists(path) ? " (FAILED, remove it by hand)" : "");
  }
};

// Copies `from` to `to` with the byte at `offset` inverted. Only reads `from`.
bool write_corrupted_copy(const fs::path& from, const fs::path& to, std::uint64_t offset) {
  std::ifstream in(from, std::ios::binary);
  std::ofstream out(to, std::ios::binary | std::ios::trunc);
  if (!in || !out) return false;
  std::vector<char> chunk(1 << 20);
  std::uint64_t position = 0;
  while (in) {
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const auto got = static_cast<std::uint64_t>(in.gcount());
    if (got == 0) break;
    if (offset >= position && offset < position + got) chunk[offset - position] = static_cast<char>(~chunk[offset - position]);
    out.write(chunk.data(), static_cast<std::streamsize>(got));
    position += got;
  }
  out.close();
  return static_cast<bool>(out) && position > offset;
}

int run() {
  const std::string dump_dir_env = environment("MPT_DUMP_DIR");
  if (dump_dir_env.empty()) {
    std::puts("import e2e: MPT_DUMP_DIR is not set, skipping (manual local lane, ADR 0006)");
    return kSkip;
  }
  const fs::path dump_dir = dump_dir_env;
  if (!fs::is_directory(dump_dir)) {
    std::printf("import e2e: MPT_DUMP_DIR is not a directory: %s\n", mpt::dump_lane::path_text(dump_dir).c_str());
    return 1;
  }
  if (mpt::dump_lane::is_inside(dump_dir, MPT_REPO_ROOT)) {
    std::puts("import e2e: MPT_DUMP_DIR is inside the repository; dumps must live outside it (ADR 0006)");
    return 1;
  }
  const fs::path source_cache = environment("MPT_SOURCE_CACHE");

  const mpt::shell::ShellTitle* mp4 = nullptr;
  for (const mpt::shell::ShellTitle& t : mpt::dump_lane::shell_titles())
    if (t.id == mpt::TitleId::mp4 && !t.synthetic_dump && t.recipe) mp4 = &t;
  if (mp4 == nullptr) {
    std::puts("import e2e: this build has no MP4 recipe, skipping");
    return kSkip;
  }

  std::string error;
  auto known = ai::KnownDumps::load(MPT_KNOWN_DUMPS_JSON, error);
  if (!known) {
    std::printf("import e2e: %s\n", error.c_str());
    return 1;
  }
  // Only files that can be the supported MP4 dump are read: its size and disc ID (as build_dump does).
  std::vector<std::pair<std::uint64_t, std::string>> candidates;
  for (const ai::KnownDump& k : known->entries())
    if (k.title == mpt::TitleId::mp4 && k.supported && k.size != 0) candidates.emplace_back(k.size, k.disc_id);
  std::optional<fs::path> dump_path;
  std::error_code ec;
  for (const auto& file : fs::directory_iterator(dump_dir, ec)) {
    if (!file.is_regular_file(ec)) continue;
    const std::uint64_t size = file.file_size(ec);
    for (const auto& [want_size, disc_id] : candidates) {
      if (ec || size != want_size) continue;
      std::ifstream in(file.path(), std::ios::binary);
      std::string head(disc_id.size(), '\0');
      if (in.read(head.data(), static_cast<std::streamsize>(head.size())) && head == disc_id) dump_path = file.path();
    }
    if (dump_path) break;
  }
  if (!dump_path) {
    std::puts("import e2e: no file in MPT_DUMP_DIR can be the supported MP4 dump, skipping");
    return kSkip;
  }

  // The run folder: a fresh user folder (so the first build is a cache miss) and the corrupted copy.
  const std::string tmp_env = environment("MPT_IMPORT_E2E_TMP");
  const fs::path tmp_root = tmp_env.empty() ? fs::temp_directory_path(ec) : fs::path(tmp_env);
  std::random_device entropy;  // a unique folder name only
  RunDir run_dir;
  char name[32];
  std::snprintf(name, sizeof name, "mpt-e11-%08x", static_cast<unsigned>(entropy()));
  const fs::path dir = fs::absolute(tmp_root / name, ec);
#if defined(_WIN32)
  // The module build nests deep under the run folder (the cache's key folder, the CMake build tree), and
  // rc.exe and other tools fail past MAX_PATH (260 characters) whatever the process allows.
  if (dir.native().size() > kMaxRunDirChars) {
    std::printf("import e2e: the run folder %s is %zu characters long; the build under it would pass Windows' "
                "260-character path limit. Set MPT_IMPORT_E2E_TMP to a short folder (the run folder may be at "
                "most %zu characters), for example C:\\mpt-tmp\n",
                mpt::dump_lane::path_text(dir).c_str(), dir.native().size(), kMaxRunDirChars);
    return 1;
  }
#endif
  const std::array<mpt::dump_lane::GuardedPath, 2> written = {{{"the run folder", dir}, {"MPT_SOURCE_CACHE", source_cache}}};
  if (const std::string refused = mpt::dump_lane::refuse_inside(written, MPT_REPO_ROOT); !refused.empty()) {
    std::printf("import e2e: %s\n", refused.c_str());
    return 1;
  }
  if (mpt::dump_lane::is_inside(dir, dump_dir)) {
    std::puts("import e2e: the run folder is inside MPT_DUMP_DIR, which holds dumps only; set MPT_IMPORT_E2E_TMP");
    return 1;
  }
  fs::create_directories(tmp_root, ec);  // the parent may be new; it is never removed
  // A new folder only: RunDir removes what it holds, so it must never be a folder this run did not make.
  if (!fs::create_directory(dir, ec) || ec) {
    std::printf("import e2e: cannot create the run folder %s: %s\n", mpt::dump_lane::path_text(dir).c_str(),
                ec ? ec.message().c_str() : "it already exists");
    return 1;
  }
  run_dir.path = dir;
  const auto user = mpt::shell::user_dirs(dir / "user", error);
  if (!user) {
    std::printf("import e2e: %s\n", error.c_str());
    return 1;
  }
  std::printf("import e2e: run folder %s\n", mpt::dump_lane::path_text(dir).c_str());
  const std::optional<Snapshot> dump_dir_before = snapshot(dump_dir, true);
  const std::string dump_name = mpt::dump_lane::path_text(dump_path->filename());
  if (!dump_dir_before || !dump_dir_before->contains(dump_name)) {
    std::puts("import e2e: cannot list MPT_DUMP_DIR, so the check that nothing is written there cannot run");
    return 1;
  }

  const ai::Importer importer(std::move(*known));
  ai::SystemProcessRunner runner;
  ai::BuildCache cache(user->cache, runner);
  std::unique_ptr<ai::BuildRecipe> recipe = mp4->recipe();
  if (!recipe) {
    std::puts("import e2e: the MP4 recipe could not be created (no decomp.lock?)");
    return 1;
  }

  // One import: identify by hash, then build or reuse. Returns the outcome and the VerifiedDump's build dir.
  struct Import {
    std::optional<ai::BuildOutcome> outcome;
    std::size_t steps_run = 0;
    double identify_s = 0, build_s = 0;
    std::string last_stage;
  };
  auto import = [&](const ai::BuildRecipe& r, const char* label) {
    Import out;
    std::printf("import e2e: --- %s\n", label);
    auto t = Clock::now();
    const ai::IdentifyReport report = importer.identify(*dump_path);
    out.identify_s = seconds_since(t);
    check(report.match.has_value() && report.match->title == mpt::TitleId::mp4,
          std::string("identified by hash as a supported MP4 dump") +
              (report.match ? " (" + report.match->region + ", " + report.match->revision + ", " +
                                  report.match->game_version + ")"
                            : ": " + report.message));
    if (!report.match) return out;
    check(report.sha256 == report.match->sha256 && report.sha1 == report.match->sha1,
          "SHA-256 and SHA-1 both match the known_dumps.json entry");
    std::string e;
    auto dump = ai::dump_for_build(report, *dump_path, e);
    check(dump.has_value(), "dump_for_build accepts it" + (dump ? std::string() : ": " + e));
    if (!dump) return out;
    ai::BuildRequest request;
    request.dump = std::move(*dump);
    if (!source_cache.empty())
      for (const auto& pin : r.sources().pins())
        request.source_inputs[pin.name] = {ai::SourceOrigin::override_dir, source_cache / pin.name / pin.commit};
    request.progress = [&out](const ai::BuildProgress& p) {
      if (p.stage == out.last_stage) return;
      out.last_stage = p.stage;
      if (p.stage != "Checking sources" && p.stage != "Finishing") ++out.steps_run;
      std::printf("build: [%zu/%zu] %s\n", p.stage_index + 1, p.stage_count, p.stage.c_str());
    };
    t = Clock::now();
    out.outcome = cache.build(r, request, e);
    out.build_s = seconds_since(t);
    check(out.outcome.has_value(), "BuildCache::build succeeded" + (out.outcome ? std::string() : ": " + e));
    if (!out.outcome) return out;
    check(!out.outcome->manifest.unpinned, "the build is pinned (every source matches the lock)");
    auto verified = ai::make_verified(report, *out.outcome, e);
    check(verified.has_value() && verified->build_dir == out.outcome->build_dir && verified->title == mpt::TitleId::mp4,
          "make_verified gives the VerifiedDump for this build" + (verified ? std::string() : ": " + e));
    std::printf("import e2e: %s: identify %.1f s, build %.1f s, %s\n", label, out.identify_s, out.build_s,
                out.outcome->reused ? "reused" : "built");
    return out;
  };
  const auto module_of = [](const ai::BuildOutcome& o) { return o.build_dir / "module" / "mp4_game.dll"; };
  const auto module_time = [&](const ai::BuildOutcome& o) {
    std::error_code e;
    return fs::last_write_time(module_of(o), e);
  };

  // 1-2. First import into an empty cache: a local build.
  const Import first = import(*recipe, "first import (empty cache)");
  if (!first.outcome) return 1;
  check(!first.outcome->reused, "the first import built the game (cache miss)");
#if defined(_WIN32)
  check(fs::is_regular_file(module_of(*first.outcome)), "the game module is in the build folder");
#endif
  check(fs::is_directory(first.outcome->build_dir / "disc" / "files"), "the extracted disc is in the build folder");
  check(mpt::dump_lane::is_inside(first.outcome->build_dir, user->cache), "the build is in the user's cache");
  const auto first_module_time = module_time(*first.outcome);

  // 3. Import again: the cache is reused, nothing is rebuilt.
  const Import again = import(*recipe, "second import (same inputs)");
  if (!again.outcome) return 1;
  check(again.outcome->reused, "the second import reused the cache");
  check(again.outcome->build_dir == first.outcome->build_dir, "same build folder");
  check(again.outcome->manifest.key == first.outcome->manifest.key, "same build key");
  check(again.steps_run == 0, "no extraction or build step ran");
  check(module_time(*again.outcome) == first_module_time, "the game module was not rewritten");

  // 4. A deliberate invalidation: the recipe version is part of the build key.
  const BumpedRecipe bumped(*recipe);
  const Import rebuilt = import(bumped, "import after a recipe version change");
  if (!rebuilt.outcome) return 1;
  check(!rebuilt.outcome->reused, "the changed recipe version rebuilt the game");
  check(rebuilt.outcome->manifest.key != first.outcome->manifest.key, "a new build key");
  check(rebuilt.outcome->build_dir != first.outcome->build_dir, "a new build folder");
  check(rebuilt.outcome->manifest.recipe_version == recipe->version() + 1000, "the manifest records the new version");
  check(fs::exists(first.outcome->build_dir / "manifest.json"), "the earlier build is still in the cache");
  const Import rebuilt_again = import(bumped, "import again after the change");
  if (!rebuilt_again.outcome) return 1;
  check(rebuilt_again.outcome->reused && rebuilt_again.outcome->build_dir == rebuilt.outcome->build_dir,
        "the new build is reused in its turn");

  // 5. A corrupted copy (one byte flipped in the middle) is refused and never reaches the cache.
  std::printf("import e2e: --- corrupted copy\n");
  const std::optional<Snapshot> cache_before = snapshot(user->cache, false);
  const fs::path copy = dir / "corrupted.iso";
  const std::uint64_t dump_size = fs::file_size(*dump_path, ec);
  auto t = Clock::now();
  check(write_corrupted_copy(*dump_path, copy, dump_size / 2), "wrote a corrupted copy in the run folder");
  const double copy_s = seconds_since(t);
  t = Clock::now();
  const ai::IdentifyReport bad = importer.identify(copy);
  const double bad_s = seconds_since(t);
  check(!bad.match.has_value(), "the corrupted copy is not accepted");
  check(bad.message.find("does not match the verified dump") != std::string::npos,
        "it is refused with a clear message: \"" + bad.message + "\"");
  std::string e;
  const bool refused = !ai::dump_for_build(bad, copy, e).has_value();
  check(refused, "dump_for_build refuses it: \"" + e + "\"");
  check(same(cache_before, snapshot(user->cache, false)), "the cache is unchanged (no entry added, removed or resized)");
  fs::remove(copy, ec);
  check(!fs::exists(copy), "the corrupted copy is deleted");
  std::printf("import e2e: corrupted copy: write %.1f s, identify %.1f s\n", copy_s, bad_s);

  check(same(dump_dir_before, snapshot(dump_dir, true)), "MPT_DUMP_DIR is unchanged (nothing was written there)");

  std::printf("import e2e: timings: first build %.1f s, cache hit %.1f s, rebuild %.1f s, second hit %.1f s "
              "(identify about %.1f s each)\n",
              first.build_s, again.build_s, rebuilt.build_s, rebuilt_again.build_s, first.identify_s);
  std::printf("import e2e: %s (%d failed)\n", failures == 0 ? "PASS" : "FAIL", failures);
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main() {
  int code = 1;
  try {
    code = run();
  } catch (const std::exception& e) {
    std::printf("import e2e: unexpected error: %s\n", e.what());
  }
  mpt::shell::shutdown_titles(mpt::dump_lane::shell_titles());
  return code;
}
