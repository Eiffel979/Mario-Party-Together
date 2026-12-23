#pragma once

// Ruleset wording for players: names for titles and content, what a validation message
// means, and why an option is not available. Everything about a title comes from its
// rules::TitleRules, never from a list in ui/.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/title_id.h"
#include "mpt/rules/diagnostic.h"
#include "mpt/rules/ruleset.h"
#include "mpt/rules/title_rules.h"

namespace mpt::ui {

// Titles that do not apply rulesets yet: their adapters refuse every ruleset that sets
// anything. The rulesets screens then say so. This one list is what P2-12 (the rule hooks)
// changes: remove the title from kNoRuleHooks in ruleset_text.cpp when its hooks land.
bool applies_rulesets(TitleId title);
// "Mario Party 4 does not apply custom rules yet. ...", or empty when every title does.
std::string not_applied_notice(const std::vector<TitleId>& titles);

std::string title_name(TitleId title);
// The player's name for a board, minigame, title option, tag or option value of `title` (null
// when unknown). The only place that names content: the title data's display name, or, for what
// has none (tags, values, content the title does not know), one made from the ID: "Example
// Board" for "mp5.board.example_board".
std::string content_name(std::string_view id, const rules::TitleRules* title);
std::string type_name(rules::MinigameType type);  // "4-player", "1 vs 3", ...

// Text of unknown origin on one line: control and direction characters and broken UTF-8 become
// spaces, and after `max_chars` characters it ends in "...".
std::string one_line(std::string_view text, std::size_t max_chars);

// First letter up, full stop at the end.
std::string sentence(std::string_view text);

// The player's name for the field a JSON pointer is in: "Star cost" for "/stars/cost".
std::string field_name(std::string_view pointer, const rules::TitleRules* title);

// One validation message in plain words. `ruleset` and `title` may be null when unknown.
std::string explain(const rules::Diagnostic& diagnostic, const rules::Ruleset* ruleset, const rules::TitleRules* title);

// Why a file could not be read as a ruleset (the diagnostics parse_ruleset gave).
std::string explain_bad_file(const rules::Diagnostics& diagnostics);

}  // namespace mpt::ui
