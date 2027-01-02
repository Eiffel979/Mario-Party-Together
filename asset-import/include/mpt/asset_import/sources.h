#pragma once

// Getting each pinned game source onto the user's machine and proving it is the
// pinned one (ADR 0009 §1):
// - fetch:    git clone by URL and check out the locked commit into the cache, then
//             check HEAD, its tree and each submodule gitlink against the lock. The user's
//             git settings do not change the files: CRLF on Windows and LF elsewhere
//             wherever the source leaves line endings to the platform.
// - archive:  a user-supplied, already extracted archive (for example a GitHub zip).
//             Accepted only if its computed git tree hash equals the lock's tree,
//             with submodule paths treated as the locked gitlinks. Otherwise refused
//             with a request for a git checkout.
// - override: a developer's own folder (development only). Used as it is; marked
//             `unpinned` unless it is a clean checkout of the locked commit or its
//             tree hash matches the lock.

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "mpt/asset_import/process.h"
#include "mpt/asset_import/source_lock.h"

namespace mpt::asset_import {

enum class SourceOrigin { fetched, archive, override_dir };
std::string_view to_string(SourceOrigin origin);

struct SourceInput {
  SourceOrigin origin = SourceOrigin::fetched;
  std::filesystem::path path;  // archive or override folder; unused for fetched
};

struct ResolvedSource {
  std::string name;
  std::filesystem::path dir;  // where the recipe reads the source from
  SourceOrigin origin = SourceOrigin::fetched;
  bool pinned = false;        // false only for overrides that do not match the lock
  std::string commit;         // the lock's commit
  std::string actual;         // what was found: "<commit>", "<commit>-dirty" or "tree:<tree id>"
};

class SourceResolver {
 public:
  // Fetched sources live under `cache_dir`/<name>/<commit>.
  SourceResolver(std::filesystem::path cache_dir, ProcessRunner& runner)
      : cache_dir_(std::move(cache_dir)), runner_(runner) {}

  // Resolves the lock entry `name`. If the entry has deps or skipped_deps (lock
  // version 2) and resolves as pinned, its DEPS file is cross-checked: every DEPS
  // entry must be pinned in `deps` at the same commit or named in `skipped_deps`, and
  // every listed path must still be in DEPS. The dependencies themselves are separate
  // lock entries, resolved by their own calls.
  std::optional<ResolvedSource> resolve(const SourceLock& lock, std::string_view name, const SourceInput& input,
                                        std::string& error);

  // For a rebuild from scratch. resolve() trusts a cached checkout that is at the locked commit; git
  // does not say there whether its files were edited or damaged since, or were written under other git
  // settings. This compares every byte of the fetched checkout of `name` with what a new checkout would
  // hold, and fetches the source again if a file differs (also only in its line endings), is missing or
  // is extra. The cached checkout is replaced only once the new one is complete.
  bool refresh(const SourceLock& lock, std::string_view name, std::string& error);

  // Resolves every entry of a lock, for example a host dependency's lock such as
  // runtimes/gc_wii/gx/dawn.lock, which is not part of any title's build. Entries
  // without an input are fetched.
  std::optional<std::map<std::string, ResolvedSource>> resolve_all(
      const SourceLock& lock, const std::map<std::string, SourceInput>& inputs, std::string& error);

 private:
  bool check_deps(const SourceLock& lock, const SourcePin& pin, const std::filesystem::path& dir, std::string& error);
  std::optional<ResolvedSource> fetch(const SourcePin& pin, std::string& error);
  bool download(const SourcePin& pin, const std::filesystem::path& target, std::string& error);
  std::optional<ResolvedSource> from_archive(const SourcePin& pin, const std::filesystem::path& dir,
                                             std::string& error);
  std::optional<ResolvedSource> from_override(const SourcePin& pin, const std::filesystem::path& dir,
                                              std::string& error);
  ProcessResult git(const std::filesystem::path& cwd, std::vector<std::string> args,
                    std::map<std::string, std::string> env = {});
  // git with the settings that decide a checkout's bytes fixed. For fetched sources only: an override
  // is the developer's own checkout, with their settings.
  ProcessResult pinned_git(const std::filesystem::path& cwd, std::vector<std::string> args,
                           std::map<std::string, std::string> env = {});
  bool is_unmodified(const SourcePin& pin, const std::filesystem::path& dir);
  bool check_checkout(const SourcePin& pin, const std::filesystem::path& dir, std::string& error);

  std::filesystem::path cache_dir_;
  ProcessRunner& runner_;
};

}  // namespace mpt::asset_import
