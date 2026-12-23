#include "mpt/ui/model/ruleset_store.h"

#include <algorithm>
#include <array>
#include <exception>
#include <fstream>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#include "mpt/rules/resolve.h"
#include "mpt/ui/model/ruleset_text.h"
#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

namespace fs = std::filesystem;
using State = RulesetEntry::State;

std::string utf8(const fs::path& path) {
  const std::u8string text = path.u8string();
  return std::string(text.begin(), text.end());
}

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

bool is_json(const fs::path& file) { return lower(utf8(file.extension())) == ".json"; }

}  // namespace

std::string RulesetEntry::name() const { return ruleset ? ruleset->name : utf8(file.filename()); }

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
  for (const rules::Preset& p : presets_) entries_.push_back(make_entry("preset:" + p.id, true, {}, p.ruleset));
  std::error_code ec;
  for (fs::directory_iterator it(folder_, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code type;
    if (is_json(it->path()) && it->is_regular_file(type)) entries_.push_back(read_entry(it->path()));
  }
  sort();
}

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
  std::string id = "file:" + utf8(file.filename());
  std::string problem = "This file could not be opened.";
  if (const std::optional<std::string> text = read_file(file)) {
    rules::ParseOutcome parsed = rules::parse_ruleset(*text);
    if (parsed.ruleset) return make_entry(std::move(id), false, file, std::move(*parsed.ruleset));
    problem = explain_bad_file(parsed.diagnostics);
  }
  RulesetEntry e;
  e.id = std::move(id);
  e.file = file;
  e.problem = std::move(problem);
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
  if (clean.empty()) return "Enter a name.";
  if (utf8_length(clean) > kMaxRulesetName) return "Use at most " + std::to_string(kMaxRulesetName) + " characters.";
  for (const RulesetEntry& e : entries_) {
    if (e.ruleset && e.id != except && lower(e.name()) == lower(clean))
      return "There is already a ruleset called " + in_quotes(e.name()) + ". Choose another name.";
  }
  return {};
}

std::string RulesetStore::free_name(std::string_view name) const {
  const std::string base = trimmed(utf8_prefix(trimmed(name), kMaxRulesetName));
  std::string candidate = base.empty() ? "My ruleset" : base;
  const std::string stem = candidate;
  for (int n = 2; !name_problem(candidate).empty(); ++n) {
    const std::string suffix = " " + std::to_string(n);
    candidate = trimmed(utf8_prefix(stem, kMaxRulesetName - suffix.size())) + suffix;
  }
  return candidate;
}

fs::path RulesetStore::free_file(std::string_view name) const {
  const std::string stem = file_stem(name);
  fs::path file = folder_ / (stem + ".json");
  std::error_code ec;
  for (int n = 2; fs::exists(file, ec); ++n) file = folder_ / (stem + "_" + std::to_string(n) + ".json");
  return file;
}

Result RulesetStore::write(const fs::path& file, const rules::Ruleset& ruleset) const {
  std::string text;
  try {
    text = rules::to_json(ruleset);
  } catch (const std::exception&) {  // text that is not UTF-8
    return Result::failure(in_quotes(ruleset.name) + " could not be saved: it holds text that can't be written.");
  }
  // What is written must be readable again: a draft may break a title's rules, never the format.
  const rules::ParseOutcome back = rules::parse_ruleset(text);
  if (!back.ruleset) return Result::failure(in_quotes(ruleset.name) + " could not be saved. " + explain_bad_file(back.diagnostics));
  if (!writer_(file, text))
    return Result::failure(in_quotes(ruleset.name) + " could not be saved: writing the file failed. Nothing already saved was changed.");
  return Result::success();
}

Result RulesetStore::create(const rules::Ruleset& ruleset, std::string& id) {
  rules::Ruleset named = ruleset;
  named.name = trimmed(named.name);
  if (std::string problem = name_problem(named.name); !problem.empty()) return Result::failure(std::move(problem));
  const fs::path file = free_file(named.name);
  if (Result written = write(file, named); !written) return written;
  id = "file:" + utf8(file.filename());
  if (id == chosen_) clear_choice();  // that was another ruleset, whose file is gone
  entries_.push_back(make_entry(id, false, file, std::move(named)));
  sort();
  return Result::success();
}

Result RulesetStore::save(std::string_view id, const rules::Ruleset& ruleset) {
  const RulesetEntry* e = find(id);
  if (!e || e->builtin || !e->ruleset) return Result::failure("This ruleset can't be changed. Make a copy instead.");
  rules::Ruleset named = ruleset;
  named.name = trimmed(named.name);
  // A name kept as it was is fine, even when a shared file brought the same name twice.
  if (named.name != e->ruleset->name) {
    if (std::string problem = name_problem(named.name, id); !problem.empty()) return Result::failure(std::move(problem));
  }
  if (Result written = write(e->file, named); !written) return written;
  if (chosen_ == id && chosen_name_ != named.name) {
    chosen_name_ = named.name;
    keep_choice();
  }
  entries_[static_cast<std::size_t>(e - entries_.data())] = make_entry(e->id, false, e->file, std::move(named));
  sort();
  return Result::success();
}

Result RulesetStore::rename(std::string_view id, std::string_view name) {
  const RulesetEntry* e = find(id);
  if (!e || !e->ruleset) return Result::failure("This ruleset can't be renamed.");
  rules::Ruleset renamed = *e->ruleset;
  renamed.name = std::string(name);
  return save(id, renamed);
}

Result RulesetStore::remove(std::string_view id) {
  const RulesetEntry* e = find(id);
  if (!e || e->builtin) return Result::failure("A built-in ruleset can't be deleted.");
  std::error_code ec;
  fs::remove(e->file, ec);
  if (ec) return Result::failure(in_quotes(e->name()) + " could not be deleted. Another program may be using the file.");
  if (chosen_ == id) clear_choice();  // a later ruleset may get the same file name
  entries_.erase(entries_.begin() + (e - entries_.data()));
  return Result::success();
}

Result RulesetStore::import_file(const fs::path& file, std::string& id) {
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
  chosen_name_ = field("name");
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
#ifdef _WIN32
  // Explorer takes a path as it is. The separator at the end makes it a folder and nothing else.
  full.make_preferred();
  return utf8(full) + "\\";
#else
  std::string url = "file://";
  for (const char c : utf8(full)) {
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
