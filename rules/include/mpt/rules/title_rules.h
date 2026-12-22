// What rules/ knows about one title (rules/titles/<id>.json): its defaults and ranges, its content
// with minigame types and tags, and which ruleset options its adapter can honour.
//
// The capability table stands in for adapter capability flags until ADR 0016 decides where they live.
// Every option in kRuleOptions must be listed, so a new option cannot be missing for a title.
#pragma once

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "mpt/core/content_id.h"
#include "mpt/core/result.h"
#include "mpt/core/title_id.h"
#include "mpt/rules/ruleset.h"

namespace mpt::rules {

// Every option a ruleset can set, by the name the capability tables and rules/README.md use.
inline constexpr std::array<std::string_view, 16> kRuleOptions = {
    "board",          "turn_count",       "rounds",          "starting_coins",          "star_cost",
    "starting_stars", "per_seat_starting_stars", "per_seat_starting_coins", "stars_to_win",
    "bonus_stars",    "bonus_star_awards", "minigame_pool",  "minigame_time_limit",     "items",
    "spaces",         "cpu_difficulty",
};

// Text a player may see: Capability::reason, the display names below and title_name(). It never
// names tasks, phases, ADRs or hooks; a test checks that. Developer notes go in Capability::note.
struct Capability {
  bool supported = false;
  std::string reason{};  // unsupported only: why, in plain words, for players
  std::string note{};    // for developers, never shown: the hook when supported, an optional note when not
};

// A title's name as players know it ("Mario Party 4").
std::string_view title_name(TitleId title);

struct IntRange {
  std::int32_t min = 0;
  std::int32_t max = 0;
};

struct LengthRule {
  std::string unit{};  // "turns" or "rounds"
  std::int32_t min = 1;
  std::int32_t max = 1;
  std::int32_t step = 1;
  std::int32_t default_value = 1;
};

struct BoardRule {
  BoardId id;
  std::string name{};            // display name, with the title's punctuation
  bool party = true;             // can host a regular party
  bool unlock_required = false;  // locked on a fresh save in the game itself
};

struct MinigameRule {
  MinigameId id;
  std::string name{};  // display name, with the title's punctuation
  MinigameType type = MinigameType::four_player;
  bool party_eligible = false;  // a regular party can launch it
  std::vector<std::string> tags{};
  bool excludable = true;  // false: a board event launches it by name, so a pool cannot leave it out
};

// An option only this title has (ADR 0016 option 2): a ruleset's title_options may set it, and the
// adapter applies it through `hook`. A key the title does not declare is an error.
struct TitleOptionRule {
  enum class Kind { boolean, integer, string };
  std::string key{};   // "<title>.option.<snake_name>"
  std::string name{};  // display name
  Kind kind = Kind::boolean;
  std::int64_t min = 0;              // integer only
  std::int64_t max = 0;              // integer only
  std::vector<std::string> values{};  // string only: the values the title accepts
  std::string hook{};                 // for developers, never shown: what the adapter does with it
};

struct TitleRules {
  TitleId title = TitleId::mp1;
  std::int32_t frame_rate = 60;
  // Values not yet confirmed against the game by the title's runtime owner: top-level members of the
  // file ("length", "limits", ...) or per-entry members ("excludable", "unlock_required"). They are
  // used as they are; a wrong value is corrected in the file. Empty when everything is confirmed.
  std::vector<std::string> unconfirmed{};
  std::string unconfirmed_owner{};
  LengthRule length{};
  std::int32_t default_starting_coins = 0;
  std::int32_t default_star_cost = 0;
  std::int32_t default_starting_stars = 0;
  bool default_bonus_stars = true;
  IntRange starting_coins{};
  IntRange star_cost{};
  IntRange starting_stars{};
  std::vector<std::string> bonus_star_awards{};
  std::vector<MinigameType> pool_required_types{};  // a pool must keep one of each
  std::map<std::string, Capability, std::less<>> capabilities{};
  std::vector<BoardRule> boards{};
  std::vector<MinigameRule> minigames{};
  std::vector<TitleOptionRule> options{};  // sorted by key

  const Capability& capability(std::string_view option) const;  // option must be in kRuleOptions
  const BoardRule* board(std::string_view id) const;
  const MinigameRule* minigame(std::string_view id) const;
  const TitleOptionRule* option(std::string_view key) const;
};

// Strict: unknown keys, missing capability rows and malformed content IDs are errors.
std::variant<TitleRules, Result> parse_title_rules(std::string_view json_text);

// The title rules compiled into this build (rules/titles/*.json), parsed once. Aborts if one does
// not parse: the unit tests keep them valid.
const std::vector<TitleRules>& builtin_title_rules();

}  // namespace mpt::rules
