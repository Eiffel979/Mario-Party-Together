#include "mpt/asset_import/sources.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <utility>
#include <vector>

#include "mpt/asset_import/byte_source.h"
#include "mpt/asset_import/fs_retry.h"
#include "mpt/asset_import/gclient_deps.h"
#include "mpt/asset_import/git_tree.h"

namespace mpt::asset_import {
namespace {

namespace fs = std::filesystem;

std::string trim(std::string text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
  return text;
}

TreeHashOptions tree_options(const SourcePin& pin) {
  TreeHashOptions options;
  options.modes = pin.modes;
  for (const SubmodulePin& sub : pin.submodules) options.gitlinks[sub.path] = sub.gitlink;
  return options;
}

std::string git_failure(const ProcessResult& result, std::string_view what) {
  if (!result.started) return "Git was not found. Install Git, make sure it is on PATH, and try again.";
  std::string output = trim(result.output);
  if (output.size() > 400) output = output.substr(0, 400) + "...";
  return std::string(what) + " failed (git exit code " + std::to_string(result.exit_code) + "): " + output;
}

// Settings that change what git writes into a checkout, or what it does next to it, fixed for every git
// call on a fetched source: players with other git settings must get the same bytes, because the build
// ID does not show the difference (P2-23). "-c" beats the system, user and repository configuration and
// changes none of them. The user's other settings stay, such as a proxy or certificates.
// The line endings are what git uses by default on each platform.
std::vector<std::string> pinned_settings() {
#ifdef _WIN32
  return {"core.autocrlf=false", "core.eol=crlf", "core.symlinks=false",
#else
  return {"core.autocrlf=false", "core.eol=lf", "core.symlinks=true",
#endif
          // Deep dependency trees (Dawn's third_party) pass Windows' 260-character limit.
          "core.longpaths=true",
          "core.attributesFile=",       // the user's own attributes, for example "*.c eol=lf"
          "attr.tree=",                 // attributes from another commit
          "core.hooksPath=/dev/null",   // a global post-checkout hook may write files
          "core.sparseCheckout=false",  // would leave files out
          "submodule.recurse=false",
          "core.fsmonitor=false"};      // starts a process that keeps the folder open
}

// A checkout's own attributes, which beat every other attributes file: filters such as Git LFS run only
// where the user has set them up, so they run nowhere. (None of our sources uses one.)
bool write_checkout_attributes(const fs::path& dir) {
  const fs::path info = dir / ".git" / "info";
  std::error_code ec;
  if (!is_real_directory(info)) fs::remove(info, ec);  // a link: never write through it
  fs::create_directories(info, ec);
  fs::remove(info / "attributes", ec);
  std::ofstream file(info / "attributes", std::ios::binary | std::ios::trunc);
  file << "* -filter\n";
  file.close();
  return static_cast<bool>(file);
}

bool same_content(const fs::path& a, const fs::path& b) {
  std::ifstream left(a, std::ios::binary);
  std::ifstream right(b, std::ios::binary);
  std::vector<char> left_chunk(1 << 16);
  std::vector<char> right_chunk(left_chunk.size());
  while (left && right) {
    left.read(left_chunk.data(), static_cast<std::streamsize>(left_chunk.size()));
    right.read(right_chunk.data(), static_cast<std::streamsize>(right_chunk.size()));
    if (left.gcount() != right.gcount() ||
        !std::equal(left_chunk.begin(), left_chunk.begin() + left.gcount(), right_chunk.begin())) {
      return false;
    }
  }
  return left.eof() && right.eof();
}

// The files and links below `dir` except a top-level .git. Empty folders do not count, as in git.
bool list_files(const fs::path& dir, std::set<fs::path>& out) {
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    if (it.depth() == 0 && it->path().filename() == ".git") {
      it.disable_recursion_pending();
      continue;
    }
    const fs::file_status status = it->symlink_status(ec);
    if (ec) return false;
    if (fs::is_directory(status)) continue;
    it.disable_recursion_pending();  // a junction is not a folder of this checkout
    out.insert(it->path().lexically_relative(dir));
  }
  return !ec;
}

// Whether two folders hold the same files with the same bytes (and links with the same target).
bool same_files(const fs::path& a, const fs::path& b) {
  std::set<fs::path> left;
  std::set<fs::path> right;
  if (!list_files(a, left) || !list_files(b, right) || left != right) return false;
  return std::all_of(left.begin(), left.end(), [&](const fs::path& file) {
    std::error_code ec;
    const bool link = fs::is_symlink(fs::symlink_status(a / file, ec));
    if (link != fs::is_symlink(fs::symlink_status(b / file, ec))) return false;
    if (link) return fs::read_symlink(a / file, ec) == fs::read_symlink(b / file, ec) && !ec;
    return same_content(a / file, b / file);
  });
}

}  // namespace

std::string_view to_string(SourceOrigin origin) {
  switch (origin) {
    case SourceOrigin::fetched: return "fetched";
    case SourceOrigin::archive: return "archive";
    case SourceOrigin::override_dir: return "override";
  }
  return "unknown";
}

ProcessResult SourceResolver::git(const fs::path& cwd, std::vector<std::string> args,
                                  std::map<std::string, std::string> env) {
  ProcessRequest request;
  request.argv.push_back("git");
  for (std::string& arg : args) request.argv.push_back(std::move(arg));
  request.cwd = cwd;
  // Never wait on a credential prompt: the pins are public repositories.
  env["GIT_TERMINAL_PROMPT"] = "0";
  env["GCM_INTERACTIVE"] = "never";
  // "git replace" can put other content behind a commit's hash.
  env["GIT_NO_REPLACE_OBJECTS"] = "1";
  // Traces can go to stderr, which we read with the output. 0 also beats trace2 settings in the
  // user's configuration, which "-c" does not.
  env["GIT_TRACE2"] = "0";
  env["GIT_TRACE2_EVENT"] = "0";
  env["GIT_TRACE2_PERF"] = "0";
  request.env = std::move(env);
  // Set when we were started from a git hook or alias, for example: they point git at another
  // repository, or at other attributes.
  request.unset_env = {"GIT_DIR", "GIT_WORK_TREE", "GIT_COMMON_DIR", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
                       "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_NAMESPACE", "GIT_PREFIX", "GIT_GRAFT_FILE",
                       "GIT_REPLACE_REF_BASE", "GIT_ATTR_SOURCE", "GIT_TRACE*", "GIT_CURL_VERBOSE"};
  return runner_.run(request);
}

ProcessResult SourceResolver::pinned_git(const fs::path& cwd, std::vector<std::string> args,
                                         std::map<std::string, std::string> env) {
  std::vector<std::string> all;
  for (std::string& setting : pinned_settings()) {
    all.push_back("-c");
    all.push_back(std::move(setting));
  }
  all.insert(all.end(), std::make_move_iterator(args.begin()), std::make_move_iterator(args.end()));
  env["GIT_ATTR_NOSYSTEM"] = "1";  // the system's attributes file; there is no setting for it
  return git(cwd, std::move(all), std::move(env));
}

std::optional<ResolvedSource> SourceResolver::resolve(const SourceLock& lock, std::string_view name,
                                                      const SourceInput& input, std::string& error) {
  const SourcePin* pin = lock.find(name);
  if (!pin) {
    error = "The lock has no source named '" + std::string(name) + "'.";
    return std::nullopt;
  }
  std::optional<ResolvedSource> resolved;
  switch (input.origin) {
    case SourceOrigin::fetched: resolved = fetch(*pin, error); break;
    case SourceOrigin::archive: resolved = from_archive(*pin, input.path, error); break;
    case SourceOrigin::override_dir: resolved = from_override(*pin, input.path, error); break;
  }
  if (!resolved) return std::nullopt;
  // An unpinned override is not the locked commit, so its DEPS says nothing about the lock.
  if (resolved->pinned && (!pin->deps.empty() || !pin->skipped_deps.empty()) &&
      !check_deps(lock, *pin, resolved->dir, error)) {
    return std::nullopt;
  }
  return resolved;
}

std::optional<std::map<std::string, ResolvedSource>> SourceResolver::resolve_all(
    const SourceLock& lock, const std::map<std::string, SourceInput>& inputs, std::string& error) {
  for (const auto& [name, input] : inputs) {
    if (!lock.find(name)) {
      error = "The lock has no source named '" + name + "'.";
      return std::nullopt;
    }
  }
  std::map<std::string, ResolvedSource> out;
  for (const SourcePin& pin : lock.pins()) {
    const auto input = inputs.find(pin.name);
    auto source = resolve(lock, pin.name, input != inputs.end() ? input->second : SourceInput{}, error);
    if (!source) return std::nullopt;
    out.emplace(pin.name, std::move(*source));
  }
  return out;
}

bool SourceResolver::check_deps(const SourceLock& lock, const SourcePin& pin, const fs::path& dir,
                                std::string& error) {
  std::ifstream file(dir / "DEPS", std::ios::binary);
  if (!file) {
    error = pin.name + " has no DEPS file, but the lock lists dependencies for it.";
    return false;
  }
  std::ostringstream text;
  text << file.rdbuf();
  std::string parse_error;
  const auto deps = parse_gclient_deps(text.str(), parse_error);
  if (!deps) {
    error = "Could not read " + pin.name + "'s DEPS: " + parse_error;
    return false;
  }
  const std::string where = "The lock for " + pin.name + " does not match its DEPS: ";
  std::map<std::string, const DepPin*> pinned;
  std::map<std::string, const SkippedDep*> skipped;
  for (const DepPin& dep : pin.deps) pinned[dep.path] = &dep;
  for (const SkippedDep& dep : pin.skipped_deps) skipped[dep.path] = &dep;

  for (const auto& [path, dep] : *deps) {
    if (const auto it = pinned.find(path); it != pinned.end()) {
      const SourcePin* source = lock.find(it->second->source);
      if (dep.cipd) {
        error = where + "'" + path + "' is a CIPD package, not a git repository; list it in skipped_deps.";
        return false;
      }
      if (dep.commit.empty()) {
        error = where + "DEPS does not pin '" + path + "' by commit hash.";
        return false;
      }
      if (source->commit != dep.commit) {
        error = where + "DEPS pins '" + path + "' at " + dep.commit + ", the lock's '" + source->name + "' at " +
                source->commit + ".";
        return false;
      }
    } else if (!skipped.contains(path)) {
      error = where + "DEPS lists '" + path + "', which the lock neither pins in deps nor names in skipped_deps.";
      return false;
    }
  }
  for (const auto& [path, dep] : pinned) {
    if (!deps->contains(path)) {
      error = where + "deps lists '" + path + "', which DEPS no longer has.";
      return false;
    }
  }
  for (const auto& [path, dep] : skipped) {
    if (!deps->contains(path)) {
      error = where + "skipped_deps lists '" + path + "', which DEPS no longer has.";
      return false;
    }
  }
  return true;
}

bool SourceResolver::check_checkout(const SourcePin& pin, const fs::path& dir, std::string& error) {
  const ProcessResult head = pinned_git(dir, {"rev-parse", "HEAD"});
  if (!head.ok()) {
    error = git_failure(head, "Reading the checked-out commit of " + pin.name);
    return false;
  }
  if (trim(head.output) != pin.commit) {
    error = "The checkout of " + pin.name + " is at " + trim(head.output) + ", not the locked commit " + pin.commit + ".";
    return false;
  }
  if (!pin.tree.empty()) {
    const ProcessResult tree = pinned_git(dir, {"rev-parse", "HEAD^{tree}"});
    if (!tree.ok() || trim(tree.output) != pin.tree) {
      error = "The locked commit of " + pin.name + " does not have the tree the lock records. The lock is wrong.";
      return false;
    }
  }
  for (const SubmodulePin& sub : pin.submodules) {
    const ProcessResult entry = pinned_git(dir, {"ls-tree", "HEAD", "--", sub.path});
    // "160000 commit <sha>\t<path>"
    const std::string line = trim(entry.output);
    if (!entry.ok() || !line.starts_with("160000 commit ") || line.substr(14, 40) != sub.gitlink) {
      error = "The locked commit of " + pin.name + " does not record submodule '" + sub.path + "' at " + sub.gitlink +
              ". The lock is wrong.";
      return false;
    }
  }
  return true;
}

std::optional<ResolvedSource> SourceResolver::fetch(const SourcePin& pin, std::string& error) {
  const fs::path target = cache_dir_ / pin.name / pin.commit;
  std::error_code ec;
  ResolvedSource out{pin.name, target, SourceOrigin::fetched, true, pin.commit, pin.commit};

  // What an interrupted download() left: a half-made clone, and the checkout it was about to replace.
  const fs::path tmp = target.parent_path() / (".tmp-" + pin.commit);
  const fs::path old = target.parent_path() / (".old-" + pin.commit);
  auto is_checkout = [&](const fs::path& dir) {
    std::string ignored;
    return fs::exists(dir / ".git", ec) && check_checkout(pin, dir, ignored);
  };
  bool found = is_checkout(target);
  if (!found && is_checkout(old)) {
    remove_all_long_paths(target, ec);
    rename_with_retry(old, target, ec);
    found = !ec;
  }
  if (found) {
    remove_all_long_paths(tmp, ec);
    remove_all_long_paths(old, ec);
    return out;
  }
  // Anything else under the target is a leftover from an interrupted fetch.
  if (!download(pin, target, error)) return std::nullopt;
  return out;
}

bool SourceResolver::refresh(const SourceLock& lock, std::string_view name, std::string& error) {
  const SourcePin* pin = lock.find(name);
  if (!pin) {
    error = "The lock has no source named '" + std::string(name) + "'.";
    return false;
  }
  const fs::path target = cache_dir_ / pin->name / pin->commit;
  return is_unmodified(*pin, target) || download(*pin, target, error);
}

bool SourceResolver::is_unmodified(const SourcePin& pin, const fs::path& dir) {
  // We write below .git, so a checkout that is a link to another folder is replaced instead.
  if (!is_real_directory(dir) || !is_real_directory(dir / ".git")) return false;
  std::string ignored;
  if (!check_checkout(pin, dir, ignored)) return false;
  // Git writes the locked commit's files a second time, from its own objects and with the same settings
  // as a new checkout, and we compare bytes. `git status` would not do: it calls a file unchanged if
  // only its line endings differ, and it may trust a file's old size and time. Nor would our tree hash:
  // converted line endings are right here. Submodule folders are empty in both.
  const fs::path expected = dir / ".git" / "mpt-expected";
  const fs::path index_file = dir / ".git" / "mpt-expected-index";
  auto clean = [&] {
    std::error_code ec;
    remove_all_long_paths(expected, ec);
    fs::remove(index_file, ec);
  };
  clean();
  const std::map<std::string, std::string> index = {{"GIT_INDEX_FILE", ".git/mpt-expected-index"}};
  const bool same = write_checkout_attributes(dir) && pinned_git(dir, {"read-tree", "HEAD"}, index).ok() &&
                    pinned_git(dir, {"checkout-index", "--all", "--prefix=.git/mpt-expected/"}, index).ok() &&
                    same_files(extended_length_path(dir), extended_length_path(expected));
  clean();
  return same;
}

bool SourceResolver::download(const SourcePin& pin, const fs::path& target, std::string& error) {
  const fs::path parent = target.parent_path();
  const fs::path tmp = parent / (".tmp-" + pin.commit);
  const fs::path old = parent / (".old-" + pin.commit);
  std::error_code ec;
  remove_all_long_paths(tmp, ec);
  fs::create_directories(parent, ec);
  if (ec) {
    error = "Could not create " + path_for_message(parent) + ": " + ec.message();
    return false;
  }
  auto cleanup = [&tmp] {
    std::error_code ignored;
    remove_all_long_paths(tmp, ignored);
  };

  const std::u8string tmp_utf8 = tmp.u8string();
  // No template: the user's may bring attributes and hooks.
  std::vector<std::string> clone_args = {"clone", "--filter=blob:none", "--no-checkout", "--template="};
  for (std::string& setting : pinned_settings()) {  // also for whoever else runs git in this checkout
    clone_args.push_back("-c");
    clone_args.push_back(std::move(setting));
  }
  clone_args.insert(clone_args.end(),
                    {"--", pin.repo, std::string(reinterpret_cast<const char*>(tmp_utf8.data()), tmp_utf8.size())});
  const ProcessResult clone = pinned_git({}, std::move(clone_args));
  if (!clone.ok()) {
    cleanup();
    error = git_failure(clone, "Downloading " + pin.name + " from " + pin.repo);
    return false;
  }
  if (!write_checkout_attributes(tmp)) {
    cleanup();
    error = "Could not write to " + path_for_message(tmp) + ".";
    return false;
  }
  const ProcessResult checkout = pinned_git(tmp, {"-c", "advice.detachedHead=false", "checkout", "--detach", pin.commit});
  if (!checkout.ok()) {
    cleanup();
    error = git_failure(checkout, "Checking out the locked commit " + pin.commit + " of " + pin.name);
    return false;
  }
  if (!check_checkout(pin, tmp, error)) {
    cleanup();
    return false;
  }
  const bool replacing = fs::exists(fs::symlink_status(target, ec));
  if (replacing) {
    remove_all_long_paths(old, ec);
    rename_with_retry(target, old, ec);
    if (ec) {
      cleanup();
      error = "Could not replace the checkout of " + pin.name + ": " + ec.message();
      return false;
    }
  }
  // A scanner may still hold a file git just wrote; the retry keeps this a single atomic rename.
  rename_with_retry(tmp, target, ec);
  if (ec) {
    error = "Could not move the checkout of " + pin.name + " into place: " + ec.message();
    if (replacing) rename_with_retry(old, target, ec);
    cleanup();
    return false;
  }
  remove_all_long_paths(old, ec);
  return true;
}

std::optional<ResolvedSource> SourceResolver::from_archive(const SourcePin& pin, const fs::path& dir,
                                                           std::string& error) {
  if (pin.tree.empty()) {
    error = "The lock does not record a tree hash for " + pin.name +
            ", so an archive cannot be verified. Use a git checkout instead.";
    return std::nullopt;
  }
  const TreeHashOptions options = tree_options(pin);
  auto matches = [&](const fs::path& candidate) -> std::optional<bool> {
    const auto tree = git_tree_id(candidate, options, error);
    if (!tree) return std::nullopt;
    return *tree == pin.tree;
  };

  auto result = matches(dir);
  if (!result) return std::nullopt;
  fs::path root = dir;
  if (!*result) {
    // GitHub archives wrap everything in one "<repo>-<commit>" folder; look inside it.
    std::error_code ec;
    fs::path only_child;
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      ++count;
      only_child = entry.path();
    }
    if (!ec && count == 1 && fs::is_directory(only_child, ec)) {
      result = matches(only_child);
      if (!result) return std::nullopt;
      root = only_child;
    }
  }
  if (!*result) {
    error = "The archive for " + pin.name + " does not match the locked commit " + pin.commit +
            " (its files differ, for example in content, line endings or executable bits). "
            "Use a git checkout of that commit instead.";
    return std::nullopt;
  }
  return ResolvedSource{pin.name, root, SourceOrigin::archive, true, pin.commit, "tree:" + pin.tree};
}

std::optional<ResolvedSource> SourceResolver::from_override(const SourcePin& pin, const fs::path& dir,
                                                            std::string& error) {
  std::error_code ec;
  if (!fs::is_directory(dir, ec)) {
    error = "The override folder for " + pin.name + " (" + path_for_message(dir) + ") does not exist.";
    return std::nullopt;
  }
  ResolvedSource out{pin.name, dir, SourceOrigin::override_dir, false, pin.commit, {}};

  if (fs::exists(dir / ".git", ec)) {
    const ProcessResult head = git(dir, {"rev-parse", "HEAD"});
    const ProcessResult status = git(dir, {"status", "--porcelain"});
    if (head.ok() && status.ok()) {
      const std::string commit = trim(head.output);
      const bool clean = trim(status.output).empty();
      if (clean && commit == pin.commit) {
        out.pinned = true;
        out.actual = commit;
        return out;
      }
      if (clean) {
        out.actual = commit;  // a different commit, clean: the commit identifies it
        return out;
      }
      // Dirty: fingerprint the working tree too, so edits change the build key.
      const auto tree = git_tree_id(dir, tree_options(pin), error);
      if (!tree) return std::nullopt;
      out.actual = commit + "-dirty:tree:" + *tree;
      return out;
    }
    // Not usable as a git checkout (or git is missing): fall back to the tree hash.
  }
  const auto tree = git_tree_id(dir, tree_options(pin), error);
  if (!tree) return std::nullopt;
  out.pinned = !pin.tree.empty() && *tree == pin.tree;
  out.actual = out.pinned ? pin.commit : "tree:" + *tree;
  return out;
}

}  // namespace mpt::asset_import
