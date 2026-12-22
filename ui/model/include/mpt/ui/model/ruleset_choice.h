#pragma once

// The ruleset the player picked for a room. This is all the room and lobby screens (P2-60)
// need from the ruleset picker: read chosen() when the room is made, and open
// Screen::rulesets to let the player change it.

#include <optional>
#include <string>

#include "mpt/rules/ruleset.h"

namespace mpt::ui {

struct ChosenRuleset {
  std::string id;  // stable while the ruleset exists: "preset:<id>" or "file:<name>"
  rules::Ruleset ruleset;
};

class RulesetChoice {
 public:
  virtual ~RulesetChoice() = default;
  // Empty when nothing is picked, and also when the picked ruleset has since been deleted,
  // been saved with errors, or lost its game: a ruleset given here always resolves with the
  // titles the player has.
  virtual std::optional<ChosenRuleset> chosen() const = 0;
};

}  // namespace mpt::ui
