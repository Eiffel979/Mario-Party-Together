#pragma once

// The ruleset the player picked for a room. This is all the room and lobby screens (P2-60)
// need from the ruleset picker: read chosen() when the room is made, and open
// Screen::rulesets to let the player change it. The choice is kept across restarts.

#include <optional>
#include <string>

#include "mpt/rules/ruleset.h"

namespace mpt::ui {

struct ChosenRuleset {
  std::string id;  // stable while the ruleset exists: "preset:<id>" or "file:<name>"
  rules::Ruleset ruleset;  // show its name and description through one_line() (text_entry.h) and plain_text()
};

class RulesetChoice {
 public:
  virtual ~RulesetChoice() = default;
  // Empty when nothing is picked, and also when the picked ruleset has since been deleted,
  // been saved with errors, or lost its game: a ruleset given here always resolves with the
  // titles the player has.
  virtual std::optional<ChosenRuleset> chosen() const = 0;
  // Why chosen() is empty although a ruleset was picked, as a sentence for the player. Empty
  // when nothing was picked, or when chosen() has it. It may hold text from a file: show it
  // through plain_text().
  virtual std::string problem() const = 0;
};

}  // namespace mpt::ui
