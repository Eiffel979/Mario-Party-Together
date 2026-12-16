// Built-in presets: data files in rules/presets/, compiled into the library.
#pragma once

#include <string>
#include <vector>

#include "mpt/rules/ruleset.h"

namespace mpt::rules {

struct Preset {
  std::string id;  // the file name without ".json": "mp4_only"
  Ruleset ruleset;
};

// Every built-in preset, sorted by id. Aborts if one does not parse: the unit tests check that each
// parses and validates against the built-in title rules.
const std::vector<Preset>& builtin_presets();

}  // namespace mpt::rules
