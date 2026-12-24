#include "mpt/ui/model/ruleset_store.h"

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <span>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "mpt/rules/resolve.h"
#include "mpt/ui/model/path_text.h"
#include "mpt/ui/model/ruleset_text.h"
#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

namespace fs = std::filesystem;
using State = RulesetEntry::State;

std::string lower(std::string_view text) {
  std::string out(text);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

std::string in_quotes(std::string_view name) { return "\"" + std::string(name) + "\""; }

// At most one byte more than parse_ruleset accepts, so a huge file is refused, not loaded.
std::optional<std::string> read_file(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) return std::nullopt;
  std::string text(rules::kMaxRulesetBytes + 1, '\0');
  in.read(text.data(), static_cast<std::streamsize>(text.size()));
  if (in.bad()) return std::nullopt;
  text.resize(static_cast<std::size_t>(in.gcount()));
  return text;
}

Sha256Digest digest(std::string_view text) {
  return Sha256::of(std::as_bytes(std::span<const char>(text.data(), text.size())));
}

bool is_there(const fs::path& file) {
  std::error_code ec;
  return fs::symlink_status(file, ec).type() != fs::file_type::not_found;
}

// What the file holds when that is not `expected`. One that can't be opened now counts as
// changed, unless it could not be opened before either; one that is gone does not.
std::optional<FileVersion> changed_outside(const fs::path& file, const FileVersion& expected) {
  if (!is_there(file)) return std::nullopt;
  const std::optional<std::string> text = read_file(file);
  const FileVersion now = text ? FileVersion(digest(*text)) : FileVersion();
  if (now == expected) return std::nullopt;
  return now;
}

std::string file_label(const fs::path& file) {
  std::string label = one_line(to_utf8(file.filename()), 100);
  return label.empty() ? "a file without a readable name" : label;
}

// A file name made from the ruleset's name: a-z, 0-9 and '_' only, never a device name.
std::string file_stem(std::string_view name) {
  std::string stem;
  for (char c : lower(name)) {
    const bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    if (keep) {
      stem += c;
    } else if (!stem.empty() && stem.back() != '_') {
      stem += '_';
    }
    if (stem.size() == 40) break;
  }
  while (!stem.empty() && stem.back() == '_') stem.pop_back();
  static constexpr std::array<std::string_view, 4> kDevices = {"con", "prn", "aux", "nul"};
  const bool numbered = stem.size() == 4 && (stem.starts_with("com") || stem.starts_with("lpt"));
  if (stem.empty()) return "ruleset";
  if (numbered || std::find(kDevices.begin(), kDevices.end(), stem) != kDevices.end()) return "ruleset_" + stem;
  return stem;
}

bool is_json(const fs::path& file) { return lower(to_utf8(file.extension())) == ".json"; }

}  // namespace

std::string RulesetEntry::name() const {
  std::string shown = ruleset ? one_line(ruleset->name, kMaxRulesetName) : std::string();
  return shown.empty() ? file_label(file) : shown;
}

RulesetStore::RulesetStore(fs::path folder, fs::path choice_file, std::vector<rules::TitleRules> titles,
                           std::vector<rules::Preset> presets, Writer writer)
    : folder_(std::move(folder)),
      titles_(std::move(titles)),
      presets_(std::move(presets)),
      writer_(std::move(writer)),
      choice_file_(std::move(choice_file)) {
  reload();
  load_choice();
}

void RulesetStore::set_installed(std::vector<TitleId> installed) {
  if (installed == installed_) return;
  installed_ = std::move(installed);
  for (RulesetEntry& e : entries_) judge(e);
}

void RulesetStore::reload() {
  entries_.clear();
  left_out_.clear();
  for (const rules::Preset& p : presets_) entries_.push_back(make_entry("preset:" + p.id, true, {}, p.ruleset));
  std::vector<std::pair<std::string, fs::path>> files;
  std::error_code ec;
  for (fs::directory_iterator it(folder_, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code type;
    std::optional<std::string> name = path_text(it->path().filename());
    if (name && is_json(it->path()) && it->is_regular_file(type)) files.emplace_back(std::move(*name), it->path());
  }
  std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (i < kMaxRulesetFiles) {
      entries_.push_back(read_entry(files[i].second));
    } else {
      left_out_.push_back("file:" + files[i].first);
    }
  }
  sort();
}

bool RulesetStore::is_left_out(std::string_view id) const { return std::find(left_out_.begin(), left_out_.end(), id) != left_out_.end(); }

const RulesetEntry* RulesetStore::find(std::string_view id) const {
  const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const RulesetEntry& e) { return e.id == id; });
  return it == entries_.end() ? nullptr : &*it;
}

RulesetEntry RulesetStore::make_entry(std::string id, bool builtin, fs::path file, rules::Ruleset ruleset) const {
  RulesetEntry e;
  e.id = std::move(id);
  e.builtin = builtin;
  e.file = std::move(file);
  e.ruleset = std::move(ruleset);
  judge(e);
  return e;
}

RulesetEntry RulesetStore::read_entry(const fs::path& file) const {
  std::string id = "file:" + to_utf8(file.filename());
  std::optional<Sha256Digest> bytes;
  std::string problem = "This file could not be opened.";
  if (const std::optional<std::string> text = read_file(file)) {
    bytes = digest(*text);
    rules::ParseOutcome parsed = rules::parse_ruleset(*text);
    if (parsed.ruleset) {
      RulesetEntry e = make_entry(std::move(id), false, file, std::move(*parsed.ruleset));
      e.bytes = bytes;
      return e;
    }
    problem = explain_bad_file(parsed.diagnostics);
  }
  RulesetEntry e;
  e.id = std::move(id);
  e.file = file;
  e.problem = std::move(problem);
  e.bytes = bytes;
  e.status = "Can't be read";
  return e;
}

void RulesetStore::judge(RulesetEntry& e) const {
  if (!e.ruleset) return;
  e.diagnostics = rules::validate_ruleset(*e.ruleset, titles_);
  if (rules::has_errors(e.diagnostics)) {
    const auto errors = std::count_if(e.diagnostics.begin(), e.diagnostics.end(),
                                      [](const rules::Diagnostic& d) { return d.severity == rules::Severity::error; });
    e.state = State::draft;
    e.status = "Draft: " + std::to_string(errors) + (errors == 1 ? " problem" : " problems") + " to fix";
    return;
  }
  // The seed only draws a random board; whether the ruleset resolves does not depend on it.
  if (rules::resolve_ruleset(*e.ruleset, titles_, installed_, 0).resolution) {
    e.state = State::ready;
    e.status = "Works with your games";
    return;
  }
  std::string names;
  for (TitleId t : e.ruleset->titles) {
    if (std::find(installed_.begin(), installed_.end(), t) != installed_.end()) continue;
    names += (names.empty() ? "" : ", ") + title_name(t);
  }
  e.state = State::needs_game;
  e.status = "Needs " + names + ", which is not in your library";
}

void RulesetStore::sort() {
  std::stable_sort(entries_.begin(), entries_.end(), [](const RulesetEntry& a, const RulesetEntry& b) {
    const auto group = [](const RulesetEntry& e) { return e.builtin ? 0 : (e.ruleset ? 1 : 2); };
    if (group(a) != group(b)) return group(a) < group(b);
    if (a.builtin) return false;  // the presets' own order
    const std::string x = lower(a.name());
    const std::string y = lower(b.name());
    return x != y ? x < y : a.id < b.id;
  });
}

std::string RulesetStore::name_problem(std::string_view name, std::string_view except) const {
  const std::string clean = trimmed(name);
  const std::string seen = one_line(clean, kMaxRulesetName);
  if (seen.empty()) return "Enter a name.";  // also when it holds only what can't be seen
  if (utf8_length(clean) > kMaxRulesetName) return "Use at most " + std::to_string(kMaxRulesetName) + " characters.";
  for (const RulesetEntry& e : entries_) {
    if (e.ruleset && e.id != except && lower(e.name()) == lower(seen))
      return "There is already a ruleset called " + in_quotes(e.name()) + ". Choose another name.";
  }
  return {};
}

std::string RulesetStore::free_name(std::string_view name) const {
  const std::string base = trimmed(utf8_prefix(one_line(name, name.size()), kMaxRulesetName));
  std::string candidate = base.empty() ? "My ruleset" : base;
  const std::string stem = candidate;
  for (int n = 2; !name_problem(candidate).empty(); ++n) {
    const std::string suffix = " " + std::to_string(n);
    candidate = trimmed(utf8_prefix(stem, kMaxRulesetName - suffix.size())) + suffix;
  }
  return candidate;
}

std::optional<fs::path> RulesetStore::free_file(std::string_view name) const {
  const std::string stem = file_stem(name);
  fs::path file = folder_ / (stem + ".json");
  for (int n = 2; is_there(file); ++n) {
    if (n > 10000) return std::nullopt;  // a folder that can't be looked into
    file = folder_ / (stem + "_" + std::to_string(n) + ".json");
  }
  return file;
}

Result RulesetStore::write(const fs::path& file, const rules::Ruleset& ruleset, FileVersion& bytes,
                           const std::optional<FileVersion>& expected, std::optional<FileVersion>* changed) const {
  std::string shown = one_line(ruleset.name, kMaxRulesetName);
  if (shown.empty()) shown = file_label(file);
  std::string text;
  try {
    text = rules::to_json(ruleset);
  } catch (const std::exception&) {  // text that is not UTF-8
    return Result::failure(in_quotes(shown) + " could not be saved: it holds text that can't be written.");
  }
  // What is written must be readable again: a draft may break a title's rules, never the format.
  const rules::ParseOutcome back = rules::parse_ruleset(text);
  if (!back.ruleset) return Result::failure(in_quotes(shown) + " could not be saved. " + explain_bad_file(back.diagnostics));
  if (std::optional<FileVersion> found = expected ? changed_outside(file, *expected) : std::nullopt) {
    if (changed) *changed = found;
    return Result::failure(in_quotes(shown) + " was not saved: its file was changed outside the game.");
  }
  if (!writer_(file, text))
    return Result::failure(in_quotes(shown) + " could not be saved: writing the file failed. Nothing already saved was changed.");
  bytes = digest(text);
  return Result::success();
}

Result RulesetStore::create(const rules::Ruleset& ruleset, std::string& id) {
  rules::Ruleset named = ruleset;
  named.name = trimmed(named.name);
  if (std::string problem = name_problem(named.name); !problem.empty()) return Result::failure(std::move(problem));
  const std::optional<fs::path> file = free_file(named.name);
  if (!file) return Result::failure(in_quotes(named.name) + " could not be saved: the rulesets folder can't be used.");
  std::optional<Sha256Digest> bytes;
  if (Result written = write(*file, named, bytes); !written) return written;
  id = "file:" + to_utf8(file->filename());
  if (id == chosen_) clear_choice();  // that was another ruleset, whose file is gone
  std::erase_if(entries_, [&](const RulesetEntry& e) { return e.id == id; });  // the same
  entries_.push_back(make_entry(id, false, *file, std::move(named)));
  entries_.back().bytes = bytes;
  sort();
  return Result::success();
}

Result RulesetStore::save(std::string_view id, const rules::Ruleset& ruleset, std::optional<FileVersion>* changed,
                          const std::optional<FileVersion>& over) {
  if (changed) changed->reset();
  const RulesetEntry* e = find(id);
  if (!e || e->builtin || !e->ruleset) return Result::failure("This ruleset can't be changed. Make a copy instead.");
  rules::Ruleset named = ruleset;
  named.name = trimmed(named.name);
  // A name kept as it was is fine, even when a shared file brought the same name twice.
  if (named.name != e->ruleset->name) {
    if (std::string problem = name_problem(named.name, id); !problem.empty()) return Result::failure(std::move(problem));
  }
  std::optional<Sha256Digest> bytes;
  if (Result written = write(e->file, named, bytes, over ? *over : e->bytes, changed); !written) return written;
  if (chosen_ == id && chosen_name_ != one_line(named.name, kMaxRulesetName)) {
    chosen_name_ = one_line(named.name, kMaxRulesetName);
    keep_choice();
  }
  RulesetEntry saved = make_entry(e->id, false, e->file, std::move(named));
  saved.bytes = bytes;
  entries_[static_cast<std::size_t>(e - entries_.data())] = std::move(saved);
  sort();
  return Result::success();
}

Result RulesetStore::rename(std::string_view id, std::string_view name) {
  const RulesetEntry* e = find(id);
  if (!e || e->builtin) return Result::failure("This ruleset can't be renamed.");
  if (std::string problem = name_problem(name, id); !problem.empty()) return Result::failure(std::move(problem));
  // The file may have changed since it was read: its content of now gets the name.
  const std::string old = in_quotes(e->name());
  if (!is_there(e->file)) {
    reload();
    return Result::failure(old + " can't be renamed: its file is gone.");
  }
  RulesetEntry now = read_entry(e->file);
  if (!now.ruleset) {
    reload();
    return Result::failure(old + " can't be renamed: its file can't be read any more.");
  }
  rules::Ruleset renamed = *now.ruleset;
  renamed.name = std::string(name);
  const std::string key(id);  // sorting moves the entry `id` may point into
  entries_[static_cast<std::size_t>(e - entries_.data())] = std::move(now);
  sort();
  return save(key, renamed);
}

Result RulesetStore::remove(std::string_view id, std::optional<FileVersion>* changed) {
  if (changed) changed->reset();
  const RulesetEntry* e = find(id);
  if (!e || e->builtin) return Result::failure("A built-in ruleset can't be deleted.");
  if (std::optional<FileVersion> found = changed_outside(e->file, e->bytes)) {
    if (changed) *changed = found;
    return Result::failure(in_quotes(e->name()) + " was not deleted: its file was changed outside the game.");
  }
  std::error_code ec;
  fs::remove(e->file, ec);
  if (ec) return Result::failure(in_quotes(e->name()) + " could not be deleted. Another program may be using the file.");
  if (chosen_ == id) clear_choice();  // a later ruleset may get the same file name
  entries_.erase(entries_.begin() + (e - entries_.data()));
  return Result::success();
}

Result RulesetStore::import_file(const fs::path& file, std::string& id) {
  if (!path_text(file))
    return Result::failure(in_quotes(file_label(file)) +
                           " was not added. The name of the file or of its folder holds characters that can't be used. Rename it and try again.");
  RulesetEntry read = read_entry(file);
  if (!read.ruleset) return Result::failure(in_quotes(read.name()) + " was not added. " + read.problem);
  read.ruleset->name = free_name(read.ruleset->name);
  return create(*read.ruleset, id);
}

Result RulesetStore::choose(std::string_view id) {
  const RulesetEntry* e = find(id);
  if (!e) return Result::failure("This ruleset no longer exists.");
  switch (e->state) {
    case State::ready:
      chosen_ = e->id;
      chosen_name_ = e->name();
      choice_damaged_ = false;
      keep_choice();
      return Result::success();
    case State::needs_game: return Result::failure(e->status + ".");
    case State::draft: return Result::failure("This ruleset is a draft. Fix its problems before using it in a room.");
    case State::unreadable: break;
  }
  return Result::failure(e->problem);
}

std::optional<ChosenRuleset> RulesetStore::chosen() const {
  const RulesetEntry* e = find(chosen_);
  if (!e || e->state != State::ready) return std::nullopt;
  return ChosenRuleset{e->id, *e->ruleset};
}

std::string RulesetStore::problem() const {
  if (choice_damaged_) return "The ruleset chosen for your next room could not be read back. No ruleset is chosen.";
  if (chosen_.empty()) return {};
  const RulesetEntry* e = find(chosen_);
  if (e && e->state == State::ready) return {};
  std::string why = "its file is gone";
  if (!e && chosen_.starts_with("preset:")) why = "this version does not have it";
  if (!e && is_left_out(chosen_)) why = "there are too many files in your rulesets folder";
  if (e && e->state == State::unreadable) why = "its file can't be read any more";
  if (e && e->state == State::draft) why = "it now has problems to fix";
  if (e && e->state == State::needs_game) why = "it needs a game that is not in your library";
  return in_quotes(chosen_name_) + " was chosen for your next room, but " + why + ". No ruleset is chosen.";
}

// ---- The choice for the next room, kept in its own small file ------------------------

void RulesetStore::load_choice() {
  std::error_code ec;
  if (!fs::exists(choice_file_, ec)) return;
  choice_damaged_ = true;
  const std::optional<std::string> text = read_file(choice_file_);
  if (!text || text->size() > 4096) return;
  const nlohmann::json j = nlohmann::json::parse(*text, nullptr, /*allow_exceptions=*/false);
  if (!j.is_object()) return;
  const auto field = [&](const char* key) {
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
  };
  if (field("format") != "mpt.ruleset_choice" || field("id").empty()) return;
  chosen_ = field("id");  // only ever compared with the IDs in the list, never used as a path
  chosen_name_ = one_line(field("name"), kMaxRulesetName);
  choice_damaged_ = false;
}

void RulesetStore::keep_choice() {
  const nlohmann::json j = {{"format", "mpt.ruleset_choice"}, {"version", 1}, {"id", chosen_}, {"name", chosen_name_}};
  choice_kept_ = writer_(choice_file_, j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n").ok();
}

void RulesetStore::clear_choice() {
  chosen_.clear();
  chosen_name_.clear();
  choice_damaged_ = false;
  std::error_code ec;
  fs::remove(choice_file_, ec);  // if it stays, the next start says that the ruleset is gone
}

std::string folder_target(const fs::path& folder) {
  std::error_code ec;
  fs::path full = fs::absolute(folder, ec);
  if (ec) full = folder;
  if (!path_text(full)) return {};
#ifdef _WIN32
  // Explorer takes a path as it is. The separator at the end makes it a folder and nothing else.
  full.make_preferred();
  return to_utf8(full) + "\\";
#else
  std::string url = "file://";
  for (const char c : to_utf8(full)) {
    const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                       std::string_view("/-_.~").find(c) != std::string_view::npos;
    if (plain) {
      url += c;
      continue;
    }
    constexpr const char* kHex = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned char>(c);
    url += {'%', kHex[byte >> 4], kHex[byte & 15]};
  }
  return url + "/";
#endif
}

}  // namespace mpt::ui
