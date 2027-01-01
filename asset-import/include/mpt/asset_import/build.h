#pragma once

// Build orchestration (Phase 1 work item P1-10, ADR 0009 §3).
//
// Runtime owners describe how a title is built with a BuildRecipe: its sources (a
// lock), whether it needs the disc extracted, a toolchain check and a list of
// steps. BuildCache runs a recipe for one verified dump and keeps the result in the
// user's local cache:
//
//   <cache_root>/
//     sources/<source name>/<commit>/        fetched, verified game-source checkouts
//     builds/<recipe id>/<key>/              one finished build
//       manifest.json                         what went into it (written last)
//       disc/                                 the extracted disc, if the recipe asks
//       ...                                   whatever the steps produce
//     builds/<recipe id>/.tmp-<key>/          a build in progress (renamed into place
//                                             when complete, removed if interrupted)
//     builds/<recipe id>/.old-<key>/          the previous build while a new one replaces it
//                                             (put back if that fails or is interrupted)
//     builds/<recipe id>/.lock                held while a build of that recipe runs
//
// <key> is the first 32 hex characters (to keep paths short) of a SHA-256 over the
// dump's SHA-256, the recipe ID and version, the runtime build version, the
// toolchain (compiler ID, full version, target triple) and every source pin (or, for
// an unpinned override, a fingerprint of what was found). The
// manifest holds the full key. Changing any input gives a new key, so a dump is
// built once and rebuilt only when one of them changes. A build directory without a
// complete manifest carrying the full matching key is never used.
//
// Nothing here uploads, shares or copies the output anywhere else: build output is
// the user's own and stays on their machine (ADR 0001).

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

#include "mpt/asset_import/importer.h"
#include "mpt/asset_import/process.h"
#include "mpt/asset_import/source_lock.h"
#include "mpt/asset_import/sources.h"
#include "mpt/asset_import/toolchain_pin.h"
#include "mpt/core/dump.h"
#include "mpt/core/result.h"

namespace mpt::asset_import {

struct BuildProgress {
  std::string stage;            // "Checking sources", "Extracting disc", a step's name, "Finishing"
  std::size_t stage_index = 0;  // 0-based
  std::size_t stage_count = 0;
  double fraction = 0.0;        // progress within the stage, 0..1
  std::string detail;           // optional extra text for the UI
};
using ProgressCallback = std::function<void(const BuildProgress&)>;

// What a step sees. Paths are inside the temporary build directory, which becomes
// the build directory when every step has succeeded.
struct BuildContext {
  std::filesystem::path output_dir;  // write build output here
  std::filesystem::path disc_dir;    // extracted disc (sys/, files/), empty if the recipe needs none
  std::map<std::string, ResolvedSource> sources;
  std::string dump_sha256;
  std::string game_version;          // e.g. "GMPE01_00", as given in the request
  bool unpinned = false;             // true if any source is an unpinned override
  ProcessRunner* runner = nullptr;   // for steps that run tools
  // Reports progress within the current step (0..1).
  std::function<void(double fraction, std::string_view detail)> report;
  // True once the user has asked to cancel. Long steps should check it and stop.
  std::function<bool()> cancelled;
};

class BuildStep {
 public:
  virtual ~BuildStep() = default;
  virtual std::string name() const = 0;  // shown in progress, e.g. "Compiling game module"
  virtual Result run(BuildContext& context) = 0;
};

// The compiler that builds this recipe's output. Part of the build key (ADR 0009,
// amendment after P1-10): numerics are a function of the compiler (ADR 0008), so a
// toolchain upgrade must give a new build. Never put a path in any field.
//
// `revision` is the upstream source revision the compiler prints, if any (clang prints
// "(https://github.com/llvm/llvm-project <hash>)"): lowercase hex, 7 to 40 characters, or
// empty. It is checked against a ToolchainPin and recorded in the manifest, but it is not
// part of the build key (the version is).
struct ToolchainInfo {
  // A constructor rather than an aggregate, so the existing {compiler, version, target}
  // initialisations stay valid without a missing-initialiser warning.
  ToolchainInfo(std::string compiler_id = {}, std::string version_string = {}, std::string target_triple = {},
                std::string source_revision = {})
      : compiler(std::move(compiler_id)),
        version(std::move(version_string)),
        target(std::move(target_triple)),
        revision(std::move(source_revision)) {}

  std::string compiler;  // compiler ID, e.g. "clang"
  std::string version;   // its full version string, e.g. "22.1.3"
  std::string target;    // target triple, e.g. "x86_64-pc-windows-msvc"
  std::string revision;  // upstream revision, e.g. "e9846648fd6183ee6d8cbdb4502213fcf902a211", or empty

  std::string description() const;  // "clang 22.1.3 (x86_64-pc-windows-msvc)"
};

class BuildRecipe {
 public:
  virtual ~BuildRecipe() = default;
  // Lowercase [a-z0-9_], e.g. "mp4". Names the recipe's folder in the cache.
  virtual std::string id() const = 0;
  // Bump whenever a change to the recipe changes its output.
  virtual std::uint32_t version() const = 0;
  // The version of the runtime this build is for; a new value forces a rebuild.
  virtual std::string runtime_build_version() const = 0;
  // Pinned game sources. Every entry is resolved before the steps run.
  virtual const SourceLock& sources() const = 0;
  // Whether the disc is extracted into <build>/disc before the steps run.
  virtual bool extracts_disc() const = 0;
  // Checks the tools the steps need and identifies the compiler. Fails with a message
  // such as "clang-cl was not found. Install LLVM 22 and try again." Called on every
  // build, including cache hits, because the toolchain is part of the build key. A
  // recipe that compiles nothing leaves `info` empty.
  virtual Result check_toolchain(ProcessRunner& runner, ToolchainInfo& info) const = 0;
  // The one compiler version this recipe accepts (P2-21, toolchain_pin.h), or none. With a pin,
  // BuildCache::build refuses any other version right after check_toolchain, on every call
  // including cache hits, with a message naming the version to install. The default pins nothing.
  virtual std::optional<ToolchainPin> toolchain_pin() const { return std::nullopt; }
  // Refusals that need nothing built, such as a game version the recipe cannot build or a module of
  // this recipe in use by the process. Called on a cache miss only, after the toolchain check and
  // before the disc is extracted or any build folder is created (issue #116), so a refusal costs
  // no extraction and leaves nothing behind. `context` has the sources, dump SHA-256, game version,
  // unpinned flag and runner; its output_dir and disc_dir are empty, and report and cancelled are
  // unset. A cache hit never calls it. The default refuses nothing.
  virtual Result check_before_build(const BuildContext& context) const {
    (void)context;
    return Result::success();
  }
  virtual std::vector<std::unique_ptr<BuildStep>> steps() const = 0;
};

struct DumpForBuild {
  std::string sha256;           // the verified dump's SHA-256 (from the importer)
  std::uint64_t size = 0;
  std::filesystem::path path;   // the user's dump file, read only
  std::string game_version;     // e.g. "GMPE01_00"
};

struct BuildRequest {
  DumpForBuild dump;
  // Per source name; sources not listed are fetched by commit.
  std::map<std::string, SourceInput> source_inputs;
  ProgressCallback progress;
  std::function<bool()> cancelled;
  // Rebuild from scratch (P2-23): build even if the cache has this build, into an empty folder from a
  // newly extracted disc. Every fetched source checkout is compared with the lock file by file, and
  // downloaded again if anything in it differs. The cached build stays in place, complete and usable,
  // until the new one has succeeded. Run it in a process that has not loaded the build's module.
  bool force_rebuild = false;
};

enum class BuildErrorCode {
  failed,           // anything else; the message says what
  cancelled,        // BuildRequest::cancelled returned true
  in_use,           // a running program, usually another Mario Party Together, has the build open that
                    // this one would replace: close it and try again
  already_running,  // another build of the same recipe is running
};

struct BuildError {
  BuildErrorCode code = BuildErrorCode::failed;
  std::string message;  // for the user, never empty after a failed build
};

struct ManifestSource {
  std::string name;
  std::string commit;  // the lock's pin
  std::string origin;  // "fetched", "archive" or "override"
  bool pinned = true;
  std::string actual;  // what was found, see ResolvedSource::actual
};

struct BuildManifest {
  std::string key;  // full 64-hex build key
  std::string recipe;
  std::uint32_t recipe_version = 0;
  std::string runtime_build_version;
  std::string dump_sha256;
  std::string game_version;
  std::vector<ManifestSource> sources;
  bool unpinned = false;  // never produces golden trails or exit evidence, never joins netplay
  ToolchainInfo toolchain;

  std::string to_json() const;
  static std::optional<BuildManifest> parse(std::string_view json_text, std::string& error);
};

struct BuildOutcome {
  std::filesystem::path build_dir;
  BuildManifest manifest;
  bool reused = false;  // true if the cache already had this build
};

// The build key for these inputs: SHA-256 over a canonical description of them.
std::string build_key(const BuildRecipe& recipe, std::string_view dump_sha256,
                      const std::vector<ManifestSource>& sources, const ToolchainInfo& toolchain);

// The build input for a dump the importer matched. Fails if the report has no match.
std::optional<DumpForBuild> dump_for_build(const IdentifyReport& report, const std::filesystem::path& dump_path,
                                           std::string& error);

// The only way to make a VerifiedDump (ADR 0009, amendment after P1-10): from the
// importer's report for a known dump and a successful build of that same dump. Its
// build_dir is the build's folder. The shell and UI call this and never assemble a
// VerifiedDump themselves.
std::optional<VerifiedDump> make_verified(const IdentifyReport& report, const BuildOutcome& outcome,
                                          std::string& error);

class BuildCache {
 public:
  BuildCache(std::filesystem::path cache_root, ProcessRunner& runner)
      : root_(std::move(cache_root)), runner_(runner) {}

  // Returns the cached build for these inputs, or builds it. On failure `error` says what went wrong,
  // no unfinished build is left behind, and a build that was there before is still there.
  //
  // A build that would replace an existing one is refused with `in_use` before anything is downloaded
  // again, extracted or compiled, if a program has a file of the existing one open (Windows; in_use.h).
  // A program that opens one later makes the last step fail, after about 4 s of retries, also with
  // `in_use` and with the existing build unchanged.
  std::optional<BuildOutcome> build(const BuildRecipe& recipe, const BuildRequest& request, BuildError& error);
  // The same, with the message only.
  std::optional<BuildOutcome> build(const BuildRecipe& recipe, const BuildRequest& request, std::string& error);

  const std::filesystem::path& root() const { return root_; }

 private:
  std::filesystem::path root_;
  ProcessRunner& runner_;
};

}  // namespace mpt::asset_import
