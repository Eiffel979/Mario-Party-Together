// P2-41: every built-in preset parses, validates against the built-in title rules and resolves.
#include <set>

#include "mpt/rules/canonical.h"
#include "mpt/rules/presets.h"
#include "support.h"

namespace mpt::rules::test {

TEST_CASE("every built-in preset validates") {
  const std::vector<Preset>& presets = builtin_presets();
  REQUIRE(presets.size() >= 3);
  std::set<std::string> names;
  for (const Preset& p : presets) {
    INFO(p.id);
    const Diagnostics d = validate_ruleset(p.ruleset, builtin_title_rules());
    INFO(dump(d));
    CHECK(d.empty());  // no errors and no warnings
    CHECK(names.insert(p.ruleset.name).second);
    // Presets round-trip through the compact form sent to peers.
    ParseOutcome again = parse_ruleset(to_json(p.ruleset));
    REQUIRE(again.ruleset);
    CHECK(to_json(*again.ruleset) == to_json(p.ruleset));
  }
}

TEST_CASE("Mario Party 4 Only is the title's defaults") {
  const std::vector<Preset>& presets = builtin_presets();
  const Preset* only = nullptr;
  for (const Preset& p : presets)
    if (p.id == "mp4_only") only = &p;
  REQUIRE(only != nullptr);
  CHECK(only->ruleset.name == "Mario Party 4 Only");
  const std::vector<TitleId> installed = {TitleId::mp4};
  ResolveOutcome out = resolve_ruleset(only->ruleset, builtin_title_rules(), installed, 5);
  REQUIRE(out.resolution);
  check_round_trip(*out.resolution);
  Resolution defaults;
  defaults.title = TitleId::mp4;
  defaults.rules.seed = 5;
  CHECK(std::get<std::string>(encode_canonical_ruleset(*out.resolution)) == std::get<std::string>(encode_canonical_ruleset(defaults)));
}

TEST_CASE("the custom MP4 presets change at least three options from the title defaults") {
  const std::vector<TitleId> installed = {TitleId::mp4};
  for (const Preset& p : builtin_presets()) {
    if (p.id == "mp4_only") continue;
    INFO(p.id);
    ResolveOutcome out = resolve_ruleset(p.ruleset, builtin_title_rules(), installed, 1);
    INFO(dump(out.diagnostics));
    REQUIRE(out.resolution);
    // Options that differ from the title's defaults (rules/titles/mp4.json); an option set to its
    // default value does not count. MP4 has no default board (players choose it in the game).
    const ResolvedRuleset& r = out.resolution->rules;
    const TitleRules& t = builtin_title_rules().at(0);
    REQUIRE(t.title == TitleId::mp4);
    auto differs = [](const auto& v, const auto& def) { return v.has_value() && *v != def; };
    const int changed = int(r.board.has_value()) + int(differs(r.turn_count, t.length.default_value)) +
                        int(differs(r.starting_coins, t.default_starting_coins)) + int(differs(r.star_cost, t.default_star_cost)) +
                        int(differs(r.starting_stars, t.default_starting_stars)) +
                        int(differs(r.bonus_stars, t.default_bonus_stars)) + int(!r.minigame_pool.empty());
    CHECK(changed >= 3);  // O1 needs a custom ruleset with three non-default options
    check_round_trip(*out.resolution);
  }
}

TEST_CASE("a preset for a title that is not installed resolves to nothing, with a reason") {
  const std::vector<TitleId> installed = {};
  for (const Preset& p : builtin_presets()) {
    ResolveOutcome out = resolve_ruleset(p.ruleset, builtin_title_rules(), installed, 1);
    CHECK_FALSE(out.resolution);
    CHECK(has_code(out.diagnostics, "no_title"));
  }
}

}  // namespace mpt::rules::test
