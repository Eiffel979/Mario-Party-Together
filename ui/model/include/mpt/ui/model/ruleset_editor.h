#pragma once

// The ruleset editor (P2-61): one ruleset as a list of rows a player can change with a
// controller. The rows are built from the title's rules::TitleRules (ranges, defaults,
// boards, minigames, title options, capabilities), so a new title needs no change here.
// Every message of validate_ruleset sits at the row its JSON pointer names.
//
// Options the title cannot honour are disabled rows with the title data's reason, in one
// folded group at the end. One that the ruleset sets all the same stays in its usual place,
// with its problem, until it is removed.
//
// Plain C++: no RmlUi, no SDL.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/rules/resolve.h"
#include "mpt/rules/ruleset.h"
#include "mpt/rules/title_rules.h"

namespace mpt::ui {

struct EditorRow {
  std::string id{};     // stable name: "stars.cost", "board:mp5.board.north"
  std::string label{};
  std::string value{};
  std::string hint{};   // what may be chosen, or why the row is disabled
  bool section = false;   // a heading: cannot take focus
  bool disabled = false;  // cannot be set here; one that a file did set can only be removed
  bool set = false;       // the ruleset sets this option
  bool start = false;     // where the focus starts, on a screen that marks a row
  bool summary = false;   // named in the short summary when set
  std::vector<std::string> pointers{};  // the JSON pointers whose messages belong here
  std::vector<std::string> errors{};
  std::vector<std::string> warnings{};
  std::function<void()> activate{};                // confirm; empty: nothing happens
  std::function<void(std::int64_t)> adjust{};  // left and right, in steps; empty: not adjustable
};

class RulesetEditor {
 public:
  explicit RulesetEditor(std::vector<rules::TitleRules> titles);
  // The rows' actions point back here.
  RulesetEditor(const RulesetEditor&) = delete;
  RulesetEditor& operator=(const RulesetEditor&) = delete;

  // Edits `ruleset`. `saved_id` is the saved ruleset it came from; empty for a new one (a
  // copy of a preset, or a title's defaults), which counts as changed until it is saved.
  void open(rules::Ruleset ruleset, std::string saved_id = {});
  // An empty ruleset: every option keeps the title's own behaviour.
  void open_defaults(TitleId title, std::string name);

  const rules::Ruleset& ruleset() const { return ruleset_; }
  const std::string& saved_id() const { return saved_id_; }
  bool changed() const;
  void set_name(std::string name);
  void set_description(std::string description);

  const std::vector<EditorRow>& rows() const { return rows_; }
  // The minigame pool: the groups, "Every minigame" last, then one row per minigame that a
  // party can play. The first of those is the start, so that one press can't empty the pool.
  const std::vector<EditorRow>& pool_rows() const { return pool_rows_; }
  // Messages that belong to no row.
  const std::vector<std::string>& general() const { return general_; }
  std::size_t error_count() const { return errors_; }
  std::size_t warning_count() const { return warnings_; }
  // Says that changing the pool replaces the ruleset's filter (by type, tag, ...) with a plain
  // list. Empty when the pool is such a list already. Nothing else changes the filter.
  std::string pool_note() const;
  // Why the last action changed nothing, or empty.
  const std::string& note() const { return note_; }

  void activate(std::size_t row) { run(rows_, row, std::nullopt); }
  void adjust(std::size_t row, std::int64_t steps) { run(rows_, row, steps); }
  void activate_pool(std::size_t row) { run(pool_rows_, row, std::nullopt); }

  // The options the ruleset sets: "Star cost: 30". For the picker, and for a lobby (P2-60).
  std::vector<std::string> summary() const;

 private:
  struct Number {
    std::string id, label, pointer, unit;
    std::int64_t min = 0;
    std::int64_t max = 0;
    std::int64_t step = 1;
    std::optional<std::int64_t> title_default{};  // shown when known
    std::int64_t start = 0;                       // the first value when there is no default
  };
  struct Choice {
    std::string id, label, pointer;
    std::vector<std::string> values;  // values[0] is "the game's own"
    std::size_t at = 0;
  };

  void run(const std::vector<EditorRow>& rows, std::size_t row, std::optional<std::int64_t> steps);
  void rebuild();
  void build_rows();
  void build_boards();
  void build_length();
  void build_seated(std::string_view what, const std::string& id, const std::string& pointer, const std::string& per_seat_pointer,
                    std::string_view option, std::string_view per_seat_option, rules::IntRange range, std::int32_t title_default,
                    std::optional<std::int32_t> rules::Ruleset::*plain, std::optional<PerSeat> rules::Ruleset::*seats);
  void build_bonus_stars();
  void build_minigames();
  void build_lists();
  void build_title_options();
  void build_pool();
  void build_unavailable();
  void place_messages();

  EditorRow& add(EditorRow row);
  void add_section(std::string label);
  void add_number(const Number& number, std::optional<std::int64_t> value, std::function<void(std::optional<std::int64_t>)> set);
  void add_choice(const Choice& choice, std::function<void(std::size_t)> set);
  // An option that cannot be set: a row here when a file set it (to `value`), else one of the
  // folded group.
  void add_blocked(std::string id, std::string label, std::string pointer, std::string reason, std::optional<std::string> value,
                   std::function<void()> remove);

  // Why the title cannot take `option`, or nullopt when it can.
  std::optional<std::string> blocked(std::string_view option) const;
  // The same for options this contract version carries for no title yet (ADR 0016 E-2).
  std::string not_yet(std::string_view option) const;

  std::set<std::string, std::less<>> pool_out() const;  // eligible minigames the filters leave out
  void set_pool_out(const std::set<std::string, std::less<>>& out);
  void set_title_option(const std::string& key, std::optional<decltype(TitleOption::value)> value);

  const std::vector<rules::TitleRules> titles_;
  const rules::TitleRules* title_ = nullptr;  // the title being edited, null when none has rules
  rules::Ruleset ruleset_;
  std::string saved_id_;
  std::string original_;  // to_json of the ruleset as opened or saved
  std::vector<EditorRow> rows_;
  std::vector<EditorRow> pool_rows_;
  std::vector<EditorRow> unavailable_;
  bool unfolded_ = false;
  std::vector<std::string> general_;
  std::size_t errors_ = 0;
  std::size_t warnings_ = 0;
  std::string note_;
};

}  // namespace mpt::ui
