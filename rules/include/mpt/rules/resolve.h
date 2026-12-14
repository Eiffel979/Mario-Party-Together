// Validating a ruleset against title rules, and resolving it for one session into the core
// ResolvedRuleset that adapters consume (core/include/mpt/core/ruleset.h).
#pragma once

#include <cstdint>
#include <optional>
#include <span>

#include "mpt/core/ruleset.h"
#include "mpt/core/title_id.h"
#include "mpt/rules/canonical.h"
#include "mpt/rules/diagnostic.h"
#include "mpt/rules/ruleset.h"
#include "mpt/rules/title_rules.h"

namespace mpt::rules {

// The title and the core ResolvedRuleset for one session (the type ADR 0016 moves into core).
using Resolution = TitledRuleset;

struct ResolveOutcome {
  std::optional<Resolution> resolution{};  // set when diagnostics has no error
  Diagnostics diagnostics{};               // errors, and warnings for dropped content
};

// Resolves `ruleset` for a session on the host:
// - titles not in `installed` are dropped with a warning, and so is content that names them;
// - every option the remaining title cannot honour (its capability row, its ranges, or a field
//   ResolvedRuleset v0 does not have) is an error, never ignored;
// - more than one remaining title is an error until cross-title parties exist (Phase 5);
// - a random board is drawn with DeterministicRng from `seed`, which also becomes rules.seed.
// The result is a pure function of the arguments.
ResolveOutcome resolve_ruleset(const Ruleset& ruleset, std::span<const TitleRules> titles,
                               std::span<const TitleId> installed, std::uint64_t seed);

// resolve_ruleset as if every title in `titles` were installed, for the editor and preset checks.
Diagnostics validate_ruleset(const Ruleset& ruleset, std::span<const TitleRules> titles);

}  // namespace mpt::rules
