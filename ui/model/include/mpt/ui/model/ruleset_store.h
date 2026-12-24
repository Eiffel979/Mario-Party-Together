#pragma once

// The built-in presets and the player's own rulesets (P2-61). Saved rulesets are ruleset v1
// files in <user data>/rulesets/, one per ruleset, so they can be shared as they are. They
// may come from other people: every file goes through rules::parse_ruleset, and one that it
// refuses is listed with the reason instead of being skipped.

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/result.h"
#include "mpt/core/sha256.h"
#include "mpt/core/title_id.h"
#include "mpt/rules/presets.h"
#include "mpt/rules/ruleset.h"
#include "mpt/rules/title_rules.h"
#include "mpt/ui/model/ruleset_choice.h"

namespace mpt::ui {

inline constexpr std::size_t kMaxRulesetName = 48;  // characters, as the ruleset schema says
inline constexpr std::size_t kMaxRulesetDescription = 240;
inline constexpr std::size_t kMaxRulesetFiles = 200;  // read from the folder

// The content of a ruleset file at one moment. No hash: it could not be opened.
using FileVersion = std::optional<Sha256Digest>;

struct RulesetEntry {
  enum class State {
    ready,       // works with the player's titles
    needs_game,  // fine, but a title it needs is not in the library
    draft,       // has errors: kept and editable, not for a room
    unreadable,  // the file is not a usable ruleset
  };
  std::string id{};
  bool builtin = false;
  std::filesystem::path file{};  // saved rulesets only
  std::optional<rules::Ruleset> ruleset{};  // empty when unreadable
  rules::Diagnostics diagnostics{};         // validate_ruleset's
  State state = State::unreadable;
  std::string status{};   // one line for the player
  std::string problem{};  // why an unreadable file is unreadable
  FileVersion bytes{};    // of the file as last read or written

  // Fit to be shown (one_line). The file's name when it is unreadable, or when nothing of the
  // ruleset's own name can be seen.
  std::string name() const;
};

class RulesetStore final : public RulesetChoice {
 public:
  // Replaces a whole file or fails and leaves the old one (the launcher passes the shell's
  // write_file_atomic, which keeps this model free of the shell and SDL).
  using Writer = std::function<Result(const std::filesystem::path&, std::string_view)>;

  // `choice_file` keeps the choice for the next room; it is not in `folder`.
  RulesetStore(std::filesystem::path folder, std::filesystem::path choice_file, std::vector<rules::TitleRules> titles, std::vector<rules::Preset> presets,
               Writer writer);

  // The titles in the player's library.
  void set_installed(std::vector<TitleId> installed);
  // Reads the folder again: the first kMaxRulesetFiles files by file name. A file whose name is
  // not valid Unicode is skipped.
  void reload();
  std::size_t left_out() const { return left_out_.size(); }  // files over that limit
  bool is_left_out(std::string_view id) const;               // as of the last reload

  const std::vector<RulesetEntry>& entries() const { return entries_; }  // built-in, own, unreadable
  const RulesetEntry* find(std::string_view id) const;
  const std::vector<rules::TitleRules>& titles() const { return titles_; }
  const std::filesystem::path& folder() const { return folder_; }

  // Why `name` can't be the name of a ruleset, or empty. `except` is the ruleset being renamed.
  std::string name_problem(std::string_view name, std::string_view except = {}) const;
  // `name`, or "name 2", "name 3" when it is taken.
  std::string free_name(std::string_view name) const;

  // Every change below writes first and changes the list only when the write worked. A
  // failure's error() is a sentence for the player. On success `id` names the ruleset.
  //
  // Other programs may change the files at any time. save() and remove() look at the file's
  // bytes right before they act: when those are not the ones last read or written here, they
  // do nothing, fail and set `changed` to what they found, so that the player can be asked.
  Result create(const rules::Ruleset& ruleset, std::string& id);  // never over an existing file
  // `over`: the found version that the player agreed to replace. A file that is gone is written
  // again.
  Result save(std::string_view id, const rules::Ruleset& ruleset, std::optional<FileVersion>* changed = nullptr,
              const std::optional<FileVersion>& over = std::nullopt);
  // Renames what the file holds now. When it is gone or can't be read, fails and reloads.
  Result rename(std::string_view id, std::string_view name);
  Result remove(std::string_view id, std::optional<FileVersion>* changed = nullptr);
  // Adds a copy of a ruleset file from anywhere.
  Result import_file(const std::filesystem::path& file, std::string& id);

  // Picks the ruleset for the next room. Fails with the reason unless it is ready.
  Result choose(std::string_view id);
  void clear_choice();
  std::optional<ChosenRuleset> chosen() const override;
  std::string problem() const override;
  // False when the choice counts only until the launcher closes: its file was not written.
  bool choice_kept() const { return choice_kept_; }

 private:
  RulesetEntry make_entry(std::string id, bool builtin, std::filesystem::path file, rules::Ruleset ruleset) const;
  RulesetEntry read_entry(const std::filesystem::path& file) const;
  void judge(RulesetEntry& entry) const;
  void sort();
  void load_choice();
  void keep_choice();
  // Writes `ruleset`; `expected`: only over this version, or where no file is. `bytes` is then
  // what the file holds.
  Result write(const std::filesystem::path& file, const rules::Ruleset& ruleset, FileVersion& bytes,
               const std::optional<FileVersion>& expected = std::nullopt, std::optional<FileVersion>* changed = nullptr) const;
  std::optional<std::filesystem::path> free_file(std::string_view name) const;

  std::filesystem::path folder_;
  std::vector<rules::TitleRules> titles_;
  std::vector<rules::Preset> presets_;
  Writer writer_;
  std::vector<TitleId> installed_;
  std::vector<RulesetEntry> entries_;
  std::vector<std::string> left_out_;  // IDs
  std::filesystem::path choice_file_;
  std::string chosen_;
  std::string chosen_name_;  // to name it when it is gone
  bool choice_kept_ = true;
  bool choice_damaged_ = false;
};

// What to hand the operating system to open `folder` in its file manager. Empty when its path
// is not valid Unicode.
std::string folder_target(const std::filesystem::path& folder);

}  // namespace mpt::ui
