// resolve_ruleset and validate_ruleset against synthetic title rules.
#include <algorithm>
#include <set>

#include "support.h"

namespace mpt::rules::test {
namespace {

struct Fixture {
  std::vector<TitleRules> titles;
  std::vector<TitleId> installed;
  Fixture(std::vector<TitleRules> t, std::vector<TitleId> i) : titles(std::move(t)), installed(std::move(i)) {}
  explicit Fixture(const std::vector<std::string>& unsupported = {})
      : Fixture({synthetic_title("mp5", "turns", unsupported)}, {TitleId::mp5}) {}

  ResolveOutcome resolve(std::string_view extra, std::string_view list = R"(["mp5"])", std::uint64_t seed = 7) const {
    return resolve_ruleset(parse_ok(ruleset_json(extra, list)), titles, installed, seed);
  }
  ResolvedRuleset ok(std::string_view extra, std::uint64_t seed = 7) const {
    ResolveOutcome out = resolve(extra, R"(["mp5"])", seed);
    INFO(dump(out.diagnostics));
    REQUIRE(out.resolution.has_value());
    CHECK(out.resolution->title == TitleId::mp5);
    return out.resolution->rules;
  }
  Diagnostics fails(std::string_view extra, std::string_view list = R"(["mp5"])") const {
    ResolveOutcome out = resolve(extra, list);
    INFO(dump(out.diagnostics));
    CHECK_FALSE(out.resolution.has_value());
    CHECK(has_errors(out.diagnostics));
    return out.diagnostics;
  }
};

std::vector<std::string> ids(const ResolvedRuleset& r) {
  std::vector<std::string> out;
  for (const MinigameId& m : r.minigame_pool) out.push_back(m.str());
  return out;
}

}  // namespace

TEST_CASE("an empty ruleset resolves to the title's defaults") {
  Fixture f;
  ResolvedRuleset r = f.ok("", 42);
  CHECK(r.seed == 42);
  CHECK_FALSE(r.board);
  CHECK_FALSE(r.turn_count);
  CHECK_FALSE(r.starting_coins);
  CHECK_FALSE(r.bonus_stars);
  CHECK(r.minigame_pool.empty());
}

TEST_CASE("scalar options map onto ResolvedRuleset") {
  Fixture f;
  ResolvedRuleset r = f.ok(R"(,"length":{"turns":15},"coins":{"starting":30},"stars":{"cost":40,"starting":2},
                              "bonus_stars":{"enabled":false},"minigame_time_limit_seconds":90)");
  CHECK(*r.turn_count == 15);
  CHECK(*r.starting_coins == 30);
  CHECK(*r.star_cost == 40);
  CHECK(*r.starting_stars == 2);
  CHECK(*r.bonus_stars == false);
  CHECK(*r.minigame_time_limit_frames == 90u * 60u);
}

TEST_CASE("ranges and steps come from the title rules") {
  Fixture f;
  CHECK(has_code(f.fails(R"(,"length":{"turns":45})"), "out_of_range", "/length/turns"));
  CHECK(has_code(f.fails(R"(,"length":{"turns":12})"), "out_of_range", "/length/turns"));
  CHECK(has_code(f.fails(R"(,"coins":{"starting":501})"), "out_of_range", "/coins/starting"));
  CHECK(has_code(f.fails(R"(,"stars":{"cost":4})"), "out_of_range", "/stars/cost"));
  CHECK(has_code(f.fails(R"(,"stars":{"starting":10})"), "out_of_range", "/stars/starting"));
  CHECK(has_code(f.fails(R"(,"length":{"rounds":10})"), "unsupported", "/length/rounds"));
}

TEST_CASE("an option the title cannot honour is an error, never ignored") {
  struct Case {
    const char* option;
    const char* extra;
    const char* path;
  };
  const Case cases[] = {
      {"board", R"(,"boards":{"pool":["mp5.board.north"],"selection":"fixed"})", "/boards"},
      {"turn_count", R"(,"length":{"turns":10})", "/length/turns"},
      {"starting_coins", R"(,"coins":{"starting":5})", "/coins/starting"},
      {"star_cost", R"(,"stars":{"cost":10})", "/stars/cost"},
      {"starting_stars", R"(,"stars":{"starting":1})", "/stars/starting"},
      {"stars_to_win", R"(,"stars":{"to_win":3})", "/stars/to_win"},
      {"bonus_stars", R"(,"bonus_stars":{"enabled":true})", "/bonus_stars"},
      {"bonus_star_awards", R"(,"bonus_stars":{"enabled":true,"awards":["lucky"]})", "/bonus_stars/awards"},
      {"minigame_pool", R"(,"minigames":{"exclude":{"ids":["mp5.minigame.bravo"]}})", "/minigames"},
      {"minigame_time_limit", R"(,"minigame_time_limit_seconds":30)", "/minigame_time_limit_seconds"},
      {"items", R"(,"items":{"exclude":["mp5.item.x"]})", "/items"},
      {"spaces", R"(,"spaces":{"exclude":["mp5.space.x"]})", "/spaces"},
      {"cpu_difficulty", R"(,"cpu":{"difficulty":"hard"})", "/cpu"},
      {"per_seat_starting_stars", R"(,"handicaps":{"starting_stars":[0,1,0,1]})", "/handicaps/starting_stars"},
      {"per_seat_starting_coins", R"(,"handicaps":{"starting_coins":[0,5,0,5]})", "/handicaps/starting_coins"},
  };
  for (const Case& c : cases) {
    INFO(c.option);
    Fixture f({c.option});
    Diagnostics d = f.fails(c.extra);
    CHECK(has_code(d, "unsupported", c.path));
    bool named = false;
    for (const Diagnostic& x : d) named = named || x.message.find("synthetic reason") != std::string::npos;
    CHECK(named);
  }
}

TEST_CASE("options ResolvedRuleset v0 cannot carry are contract errors even when the title supports them") {
  Fixture f;
  CHECK(has_code(f.fails(R"(,"stars":{"to_win":3})"), "contract", "/stars/to_win"));
  CHECK(has_code(f.fails(R"(,"bonus_stars":{"enabled":true,"awards":["lucky"]})"), "contract", "/bonus_stars/awards"));
  CHECK(has_code(f.fails(R"(,"items":{"exclude":["mp5.item.x"]})"), "contract", "/items"));
  CHECK(has_code(f.fails(R"(,"spaces":{"exclude":["mp5.space.x"]})"), "contract", "/spaces"));
  CHECK(has_code(f.fails(R"(,"cpu":{"difficulty":"hard"})"), "contract", "/cpu"));
  CHECK(has_code(f.fails(R"(,"handicaps":{"starting_stars":[0,1,0,1]})"), "contract", "/handicaps/starting_stars"));
}

TEST_CASE("equal per-seat handicaps are the plain option") {
  Fixture f;
  ResolvedRuleset r = f.ok(R"(,"handicaps":{"starting_stars":[2,2,2,2],"starting_coins":[50,50,50,50]})");
  CHECK(*r.starting_stars == 2);
  CHECK(*r.starting_coins == 50);
  CHECK(has_code(f.fails(R"(,"stars":{"starting":1},"handicaps":{"starting_stars":[2,2,2,2]})"), "conflict"));
  CHECK(has_code(f.fails(R"(,"handicaps":{"starting_stars":[10,10,10,10]})"), "out_of_range", "/handicaps/starting_stars"));
}

TEST_CASE("bonus star awards") {
  Fixture f;
  ResolvedRuleset all = f.ok(R"(,"bonus_stars":{"enabled":true,"awards":["lucky","most_wins","most_coins"]})");
  CHECK(*all.bonus_stars == true);
  CHECK(has_code(f.fails(R"(,"bonus_stars":{"enabled":true,"awards":["shiny"]})"), "unknown_content", "/bonus_stars/awards/0"));
  CHECK(has_code(f.fails(R"(,"bonus_stars":{"enabled":false,"awards":["lucky"]})"), "conflict"));
}

TEST_CASE("boards: fixed, random and checks") {
  Fixture f;
  CHECK(f.ok(R"(,"boards":{"pool":["mp5.board.south"],"selection":"fixed"})").board->str() == "mp5.board.south");
  CHECK(has_code(f.fails(R"(,"boards":{"pool":["mp5.board.south","mp5.board.north"],"selection":"fixed"})"), "board", "/boards/pool"));
  CHECK(has_code(f.fails(R"(,"boards":{"pool":["mp5.board.practice"],"selection":"fixed"})"), "board", "/boards/pool/0"));
  CHECK(has_code(f.fails(R"(,"boards":{"pool":["mp5.board.west"],"selection":"fixed"})"), "unknown_content", "/boards/pool/0"));
  CHECK(has_code(f.fails(R"(,"boards":{"pool":["mp6.board.west"],"selection":"fixed"})"), "wrong_title", "/boards/pool/0"));

  // A random draw depends on the seed only, not on the order of the pool.
  const char* a = R"(,"boards":{"pool":["mp5.board.north","mp5.board.south","mp5.board.east"],"selection":"random"})";
  const char* b = R"(,"boards":{"pool":["mp5.board.east","mp5.board.north","mp5.board.south"],"selection":"random"})";
  std::set<std::string> seen;
  for (std::uint64_t seed = 0; seed < 64; ++seed) {
    const std::string pick = f.ok(a, seed).board->str();
    CHECK(f.ok(b, seed).board->str() == pick);
    CHECK(f.ok(a, seed).board->str() == pick);
    seen.insert(pick);
  }
  CHECK(seen.size() == 3);
}

TEST_CASE("minigame pool filters") {
  Fixture f;
  // Exclude by id.
  CHECK(ids(f.ok(R"(,"minigames":{"exclude":{"ids":["mp5.minigame.bravo"]}})")) ==
        std::vector<std::string>{"mp5.minigame.alpha", "mp5.minigame.charlie", "mp5.minigame.delta", "mp5.minigame.echo",
                                 "mp5.minigame.foxtrot", "mp5.minigame.hotel"});
  // Include by type AND tag, plus ids; the non-excludable one must be kept explicitly.
  CHECK(ids(f.ok(R"(,"minigames":{"include":{"types":["4p","1v3"],"tags":["quick"],"ids":["mp5.minigame.charlie","mp5.minigame.foxtrot"]}})")) ==
        std::vector<std::string>{"mp5.minigame.alpha", "mp5.minigame.charlie", "mp5.minigame.delta", "mp5.minigame.foxtrot"});
  // Exclude by tag (any of the listed tags).
  CHECK(ids(f.ok(R"(,"minigames":{"exclude":{"tags":["mash"],"types":["4p"]}})")).size() == 6);
  // A filter that removes nothing is the title default (an empty pool), so equivalent rulesets hash the same.
  CHECK(f.ok(R"(,"minigames":{"include":{"titles":["mp5"]}})").minigame_pool.empty());
  CHECK(f.ok(R"(,"minigames":{"exclude":{"tags":["solo"]}})").minigame_pool.empty());
}

TEST_CASE("minigame pool errors") {
  Fixture f;
  CHECK(has_code(f.fails(R"(,"minigames":{"exclude":{"ids":["mp5.minigame.foxtrot"]}})"), "not_excludable"));
  CHECK(has_code(f.fails(R"(,"minigames":{"include":{"types":["4p","1v3"]}})"), "not_excludable"));
  CHECK(has_code(f.fails(R"(,"minigames":{"exclude":{"types":["1v3"]}})"), "pool"));
  CHECK(has_code(f.fails(R"(,"minigames":{"include":{"ids":["mp5.minigame.golf"]}})"), "not_eligible", "/minigames/include/ids/0"));
  CHECK(has_code(f.fails(R"(,"minigames":{"exclude":{"ids":["mp5.minigame.zulu"]}})"), "unknown_content", "/minigames/exclude/ids/0"));
  CHECK(has_code(f.fails(R"(,"minigames":{"exclude":{"tags":["mashh"]}})"), "unknown_tag", "/minigames/exclude/tags/0"));
  CHECK(has_code(f.fails(R"(,"minigames":{"exclude":{"titles":["mp6"]}})"), "wrong_title", "/minigames/exclude/titles/0"));
  Diagnostics empty = f.fails(R"(,"minigames":{"include":{"types":["duel"]}})");
  CHECK(has_code(empty, "pool"));
}

TEST_CASE("titles: installed, dropped, cross-title") {
  Fixture two({synthetic_title("mp5"), synthetic_title("mp6")}, {TitleId::mp5});
  // mp6 is not installed: dropped with warnings, along with its content.
  ResolveOutcome out = two.resolve(
      R"(,"boards":{"pool":["mp5.board.north","mp6.board.north"],"selection":"random"},
          "minigames":{"exclude":{"ids":["mp5.minigame.bravo","mp6.minigame.bravo"]}})",
      R"(["mp5","mp6"])");
  INFO(dump(out.diagnostics));
  REQUIRE(out.resolution);
  CHECK(out.resolution->rules.board->str() == "mp5.board.north");
  CHECK(has_code(out.diagnostics, "not_installed", "/titles/1"));
  CHECK(has_code(out.diagnostics, "not_installed", "/boards/pool/1"));
  CHECK(has_code(out.diagnostics, "not_installed", "/minigames/exclude/ids/1"));
  CHECK_FALSE(has_errors(out.diagnostics));

  // Both installed: a mixed party needs Phase 5.
  Fixture both({synthetic_title("mp5"), synthetic_title("mp6")}, {TitleId::mp5, TitleId::mp6});
  CHECK(has_code(both.fails("", R"(["mp5","mp6"])"), "cross_title", "/titles"));
  // Nothing installed.
  Fixture none({synthetic_title("mp5")}, {});
  CHECK(has_code(none.fails(""), "no_title", "/titles"));
  // Installed, but this version has no rules for it.
  Fixture norules({synthetic_title("mp5")}, {TitleId::mp5, TitleId::mp7});
  CHECK(has_code(norules.fails("", R"(["mp7"])"), "no_title_rules", "/titles/0"));
  // Only the boards of a missing title: an error, not a silent default.
  CHECK(has_code(two.fails(R"(,"boards":{"pool":["mp6.board.north"],"selection":"fixed"})", R"(["mp5","mp6"])"), "board", "/boards/pool"));
}

TEST_CASE("validate_ruleset treats a title without rules as an error") {
  std::vector<TitleRules> titles = {synthetic_title("mp5")};
  CHECK_FALSE(has_errors(validate_ruleset(parse_ok(ruleset_json()), titles)));
  Diagnostics d = validate_ruleset(parse_ok(ruleset_json("", R"(["mp5","mp8"])")), titles);
  CHECK(has_code(d, "no_title_rules", "/titles/1"));
}

}  // namespace mpt::rules::test
