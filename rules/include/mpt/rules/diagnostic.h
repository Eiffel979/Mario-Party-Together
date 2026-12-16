// Validation and resolution messages. Nothing in rules/ drops an option quietly: every option that
// cannot be honoured produces an error here, and every piece of content that is dropped because its
// title is not installed produces a warning.
#pragma once

#include <string>
#include <vector>

namespace mpt::rules {

enum class Severity { error, warning };

struct Diagnostic {
  Severity severity = Severity::error;
  // Stable, for UI and tests: json, schema, text, unknown_title, not_installed, no_title,
  // cross_title, no_title_rules, unsupported, contract, out_of_range, unknown_content,
  // wrong_title, not_eligible, not_excludable, unknown_tag, no_such_type (warning), pool, board,
  // conflict.
  std::string code;
  std::string path;  // JSON pointer into the ruleset file ("" = the whole file)
  std::string message;
};

using Diagnostics = std::vector<Diagnostic>;

bool has_errors(const Diagnostics& diagnostics);
// "error [unsupported] /stars/to_win: ..." on one line.
std::string to_string(const Diagnostic& diagnostic);

}  // namespace mpt::rules
