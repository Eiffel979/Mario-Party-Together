// A ruleset file (rules/schema/ruleset.v1.schema.json) as a typed value. Absent options keep the
// title's own behaviour. See rules/README.md for every option and the adapter capability it needs.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/title_id.h"
#include "mpt/rules/diagnostic.h"

namespace mpt::rules {

inline constexpr std::int32_t kRulesetFormatVersion = 1;
// parse_ruleset refuses larger files, deeper nesting and longer strings before reading them.
inline constexpr std::size_t kMaxRulesetBytes = 64 * 1024;
inline constexpr int kMaxRulesetDepth = 16;
inline constexpr std::size_t kMaxRulesetStringBytes = 1024;

enum class MinigameType : unsigned char { four_player, one_vs_three, two_vs_two, battle, duel, bowser, special };
std::string_view to_string(MinigameType type);  // the schema's names: "4p", "1v3", ...
std::optional<MinigameType> parse_minigame_type(std::string_view text);

enum class BoardSelection : unsigned char { fixed, random };
enum class CpuLevel : unsigned char { easy, normal, hard, very_hard };

// Matches a minigame that matches every field present (titles AND types AND tags), or that is
// listed in ids.
struct MinigameFilter {
  std::vector<TitleId> titles{};
  std::vector<MinigameType> types{};
  std::vector<std::string> tags{};
  std::vector<std::string> ids{};
};

struct BoardRules {
  std::vector<std::string> pool{};
  BoardSelection selection = BoardSelection::fixed;
};

struct BonusStarRules {
  bool enabled = true;
  std::optional<std::vector<std::string>> awards{};  // nullopt = all of the title's awards
};

using mpt::PerSeat;  // core's, so a handicap moves into ResolvedRuleset unchanged

struct CpuRules {
  bool per_seat = false;  // false: one level for every seat (all four entries equal)
  std::array<CpuLevel, kMaxPlayers> difficulty{};
};

// ADR 0016 ruling D-2: the bound on a title-option integer (at most 18 digits).
inline constexpr std::int64_t kMaxTitleOptionInt = 999'999'999'999'999'999;
inline constexpr std::size_t kMaxTitleOptionKeyChars = 128;
inline constexpr std::size_t kMaxTitleOptionStringChars = 64;

// Whether `value` has a form ADR 0016 ruling D-2 allows (the key is checked separately).
bool title_option_value_ok(const decltype(TitleOption::value)& value);

struct Ruleset {
  std::string name{};
  std::string description{};
  std::vector<TitleId> titles{};
  std::optional<BoardRules> boards{};
  std::optional<MinigameFilter> minigames_include{};
  std::optional<MinigameFilter> minigames_exclude{};
  std::optional<std::int32_t> turns{};
  std::optional<std::int32_t> rounds{};
  std::optional<std::int32_t> minigame_time_limit_seconds{};
  std::optional<std::int32_t> starting_coins{};
  std::optional<std::int32_t> star_cost{};
  std::optional<std::int32_t> starting_stars{};
  std::optional<std::int32_t> stars_to_win{};
  std::optional<BonusStarRules> bonus_stars{};
  std::vector<std::string> excluded_items{};
  std::vector<std::string> excluded_spaces{};
  std::optional<PerSeat> handicap_starting_stars{};
  std::optional<PerSeat> handicap_starting_coins{};
  std::optional<CpuRules> cpu{};
  std::vector<TitleOption> title_options{};  // sorted by key, unique (a JSON object's keys)
};

struct ParseOutcome {
  std::optional<Ruleset> ruleset{};  // set when diagnostics has no error
  Diagnostics diagnostics{};
};

// Parses a ruleset file: JSON syntax, then the v1 schema, then the checks the schema cannot express.
// Titles, content and ranges are checked later, by validate_ruleset/resolve_ruleset (resolve.h).
ParseOutcome parse_ruleset(std::string_view json_text);

// The ruleset as compact JSON (sorted keys, no whitespace), for sending to peers and saving.
// parse_ruleset(to_json(r)) gives back r.
std::string to_json(const Ruleset& ruleset);

// The embedded schema text (rules/schema/ruleset.v1.schema.json).
std::string_view ruleset_schema_v1();

}  // namespace mpt::rules
