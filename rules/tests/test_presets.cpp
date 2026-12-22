// P2-41: every built-in preset parses, validates against the built-in title rules and resolves.
#include <set>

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

namespace mpt::rules::test {

// The built-in presets resolve to exactly these bytes (seed 7, MP4 installed). Pinned when the
// resolver moved to ResolvedRuleset v1, so mapping the new fields cannot change an existing preset.
TEST_CASE("the built-in presets resolve to the pinned canonical bytes") {
  const std::pair<const char*, const char*> pinned[] = {
      {"mp4_couch_keys_cup",
       R"({"format":"mpt.resolved_ruleset","minigame_pool":["mp4.minigame.avalanche","mp4.minigame.balloon_of_)"
       R"(doom","mp4.minigame.blame_it_on_the_crane","mp4.minigame.bob_omb_breakers","mp4.minigame.booksquirm")"
       R"(,"mp4.minigame.bowser_wrestling","mp4.minigame.butterfly_blitz","mp4.minigame.candlelight_flight","m)"
       R"(p4.minigame.chain_chomp_fever","mp4.minigame.cheep_cheep_sweep","mp4.minigame.cliffhangers","mp4.min)"
       R"(igame.darts_of_doom","mp4.minigame.domination","mp4.minigame.fish_n_drips","mp4.minigame.fruits_of_d)"
       R"(oom","mp4.minigame.goooooooal","mp4.minigame.hide_and_go_boom","mp4.minigame.hop_or_pop","mp4.miniga)"
       R"(me.makin_waves","mp4.minigame.manta_rings","mp4.minigame.mario_medley","mp4.minigame.money_belts","m)"
       R"(p4.minigame.mr_blizzards_brigade","mp4.minigame.order_up","mp4.minigame.pair_a_sailing","mp4.minigam)"
       R"(e.panels_of_doom","mp4.minigame.paratrooper_plunge","mp4.minigame.paths_of_peril","mp4.minigame.reve)"
       R"(rs_a_bomb","mp4.minigame.reversal_of_fortune","mp4.minigame.right_oar_left","mp4.minigame.rumble_fis)"
       R"(hing","mp4.minigame.slime_time","mp4.minigame.stamp_out","mp4.minigame.take_a_breather","mp4.minigam)"
       R"(e.team_treasure_trek","mp4.minigame.three_throw","mp4.minigame.toads_quick_draw","mp4.minigame.trace)"
       R"(_race","mp4.minigame.tree_stomp"],"seed":"0000000000000007","starting_coins":20,"title":"mp4","turn_)"
       R"(count":15,"version":1})"},
      {"mp4_only",
       R"({"format":"mpt.resolved_ruleset","seed":"0000000000000007","title":"mp4","version":1})"},
      {"mp4_quick_spin",
       R"({"board":"mp4.board.toads_midway_madness","format":"mpt.resolved_ruleset","seed":"0000000000000007","starting_coins":20,"title":"mp4","turn_count":10,"version":1})"},
      {"mp4_star_market",
       R"({"bonus_stars":false,"format":"mpt.resolved_ruleset","seed":"0000000000000007","star_cost":30,"starting_coins":30,"title":"mp4","turn_count":25,"version":1})"},
  };
  const std::vector<TitleId> installed = {TitleId::mp4};
  REQUIRE(builtin_presets().size() == std::size(pinned));
  for (const auto& [id, bytes] : pinned) {
    INFO(id);
    const Preset* preset = nullptr;
    for (const Preset& p : builtin_presets())
      if (p.id == id) preset = &p;
    REQUIRE(preset != nullptr);
    ResolveOutcome out = resolve_ruleset(preset->ruleset, builtin_title_rules(), installed, 7);
    REQUIRE(out.resolution);
    std::variant<std::string, Result> encoded = encode_canonical_ruleset(*out.resolution);
    REQUIRE(std::holds_alternative<std::string>(encoded));
    CHECK(std::get<std::string>(encoded) == bytes);
  }
}

}  // namespace mpt::rules::test
