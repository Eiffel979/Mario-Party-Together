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
    check_round_trip(*out.resolution);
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

TEST_CASE("options ResolvedRuleset v1 cannot carry are contract errors even when the title supports them") {
  Fixture f;
  CHECK(has_code(f.fails(R"(,"stars":{"to_win":3})"), "contract", "/stars/to_win"));
  CHECK(has_code(f.fails(R"(,"bonus_stars":{"enabled":true,"awards":["lucky"]})"), "contract", "/bonus_stars/awards"));
  CHECK(has_code(f.fails(R"(,"items":{"exclude":["mp5.item.x"]})"), "contract", "/items"));
  CHECK(has_code(f.fails(R"(,"spaces":{"exclude":["mp5.space.x"]})"), "contract", "/spaces"));
  CHECK(has_code(f.fails(R"(,"cpu":{"difficulty":"hard"})"), "contract", "/cpu"));
  for (const Diagnostic& d : f.fails(R"(,"stars":{"to_win":3})"))
    if (d.code == "contract") CHECK(d.message.find("v0") == std::string::npos);
}

TEST_CASE("unequal per-seat handicaps map onto the per-seat fields") {
  Fixture f;
  ResolvedRuleset r = f.ok(R"(,"handicaps":{"starting_stars":[0,1,0,2],"starting_coins":[10,0,500,10]})");
  REQUIRE(r.starting_stars_per_seat);
  CHECK(*r.starting_stars_per_seat == PerSeat{0, 1, 0, 2});
  REQUIRE(r.starting_coins_per_seat);
  CHECK(*r.starting_coins_per_seat == PerSeat{10, 0, 500, 10});
  // Never both: the scalar stays unset.
  CHECK_FALSE(r.starting_stars);
  CHECK_FALSE(r.starting_coins);
  // Each seat is checked against the title's range, by seat.
  CHECK(has_code(f.fails(R"(,"handicaps":{"starting_stars":[0,10,0,1]})"), "out_of_range", "/handicaps/starting_stars/1"));
  CHECK(has_code(f.fails(R"(,"handicaps":{"starting_coins":[0,0,0,501]})"), "out_of_range", "/handicaps/starting_coins/3"));
  CHECK(has_code(f.fails(R"(,"stars":{"starting":1},"handicaps":{"starting_stars":[0,1,0,1]})"), "conflict"));
  // The per-seat capability is needed only when the seats differ.
  Fixture no_per_seat({"per_seat_starting_stars", "per_seat_starting_coins"});
  CHECK(has_code(no_per_seat.fails(R"(,"handicaps":{"starting_stars":[0,1,0,1]})"), "unsupported", "/handicaps/starting_stars"));
  ResolvedRuleset equal = no_per_seat.ok(R"(,"handicaps":{"starting_stars":[3,3,3,3],"starting_coins":[7,7,7,7]})");
  CHECK(*equal.starting_stars == 3);
  CHECK(*equal.starting_coins == 7);
  CHECK_FALSE(equal.starting_stars_per_seat);
  CHECK_FALSE(equal.starting_coins_per_seat);
  // Four equal seats need the plain option's capability.
  Fixture no_plain({"starting_stars"});
  CHECK(has_code(no_plain.fails(R"(,"handicaps":{"starting_stars":[3,3,3,3]})"), "unsupported", "/handicaps/starting_stars"));
  CHECK(no_plain.ok(R"(,"handicaps":{"starting_stars":[3,0,3,3]})").starting_stars_per_seat.has_value());
}

TEST_CASE("per-seat values built in code are checked like a file's") {
  Fixture f;
  Ruleset r = parse_ok(ruleset_json());
  r.handicap_starting_stars = PerSeat{0, 100, 0, 0};
  ResolveOutcome out = resolve_ruleset(r, f.titles, f.installed, 1);
  CHECK_FALSE(out.resolution);
  CHECK(has_code(out.diagnostics, "schema", "/handicaps/starting_stars/1"));
}

TEST_CASE("title options resolve when the title declares them") {
  Fixture f;
  ResolvedRuleset r = f.ok(
      R"(,"title_options":{"mp5.option.camera":"far.v2","mp5.option.dice":-3,"mp5.option.offset":-999999999999999999,"mp5.option.turbo":false})");
  REQUIRE(r.title_options.size() == 4);
  CHECK(r.title_options[0] == TitleOption{"mp5.option.camera", std::string("far.v2")});
  CHECK(r.title_options[1] == TitleOption{"mp5.option.dice", std::int64_t{-3}});
  CHECK(r.title_options[2] == TitleOption{"mp5.option.offset", std::int64_t{-999'999'999'999'999'999}});
  CHECK(r.title_options[3] == TitleOption{"mp5.option.turbo", false});
  CHECK(f.ok(R"(,"title_options":{"mp5.option.offset":999999999999999999})").title_options.size() == 1);
  CHECK(f.ok("").title_options.empty());
}

TEST_CASE("title options the title does not declare, or of the wrong type or range, are errors") {
  Fixture f;
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.nitro":true})"), "unsupported", "/title_options/mp5.option.nitro"));
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.turbo":1})"), "option_type", "/title_options/mp5.option.turbo"));
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.dice":true})"), "option_type", "/title_options/mp5.option.dice"));
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.camera":3})"), "option_type", "/title_options/mp5.option.camera"));
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.dice":4})"), "out_of_range", "/title_options/mp5.option.dice"));
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.dice":-4})"), "out_of_range", "/title_options/mp5.option.dice"));
  CHECK(has_code(f.fails(R"(,"title_options":{"mp5.option.camera":"wide"})"), "out_of_range", "/title_options/mp5.option.camera"));
  // A key of a title the ruleset does not list.
  CHECK(has_code(f.fails(R"(,"title_options":{"mp6.option.turbo":true})"), "wrong_title", "/title_options/mp6.option.turbo"));
}

TEST_CASE("a title option of a title that is not installed is left out with a warning") {
  Fixture f({synthetic_title("mp5"), synthetic_title("mp6")}, {TitleId::mp5});
  ResolveOutcome out = f.resolve(R"(,"title_options":{"mp5.option.turbo":true,"mp6.option.turbo":true})", R"(["mp5","mp6"])");
  INFO(dump(out.diagnostics));
  REQUIRE(out.resolution);
  check_round_trip(*out.resolution);
  CHECK(has_code(out.diagnostics, "not_installed", "/title_options/mp6.option.turbo"));
  REQUIRE(out.resolution->rules.title_options.size() == 1);
  CHECK(out.resolution->rules.title_options[0].key == "mp5.option.turbo");
}

TEST_CASE("title options built in code are checked like a file's") {
  Fixture f;
  auto refused = [&](std::vector<TitleOption> options, std::string_view path) {
    INFO(path);
    Ruleset r = parse_ok(ruleset_json());
    r.title_options = std::move(options);
    ResolveOutcome out = resolve_ruleset(r, f.titles, f.installed, 1);
    CHECK_FALSE(out.resolution);
    CHECK(has_code(out.diagnostics, "schema", path));
  };
  refused({{"mp5.option.turbo", true}, {"mp5.option.dice", std::int64_t{1}}}, "/title_options/mp5.option.dice");
  refused({{"mp5.option.turbo", true}, {"mp5.option.turbo", true}}, "/title_options/mp5.option.turbo");
  refused({{"mp5.minigame.alpha", true}}, "/title_options/mp5.minigame.alpha");
  refused({{"mp5.option.Turbo", true}}, "/title_options/mp5.option.Turbo");
  refused({{"mp5.option.offset", std::int64_t{1'000'000'000'000'000'000}}}, "/title_options/mp5.option.offset");
  refused({{"mp5.option.camera", std::string("Far")}}, "/title_options/mp5.option.camera");
  refused({{"mp5.option.camera", std::string()}}, "/title_options/mp5.option.camera");
  refused({{"mp5.option.camera", std::string(65, 'a')}}, "/title_options/mp5.option.camera");
}

TEST_CASE("per-seat values and title options survive the canonical encoding") {
  Fixture f;
  ResolveOutcome out = f.resolve(R"(,"handicaps":{"starting_stars":[0,1,0,2],"starting_coins":[9,9,9,9]},
      "title_options":{"mp5.option.camera":"near","mp5.option.dice":-1,"mp5.option.turbo":true})");
  INFO(dump(out.diagnostics));
  REQUIRE(out.resolution);
  check_round_trip(*out.resolution);
  std::variant<std::string, Result> bytes = encode_canonical_ruleset(*out.resolution);
  REQUIRE(std::holds_alternative<std::string>(bytes));
  CHECK(std::get<std::string>(bytes) ==
        R"({"format":"mpt.resolved_ruleset","seed":"0000000000000007","starting_coins":9,"starting_stars_per_seat":[0,1,0,2],)"
        R"("title":"mp5","title_options":{"mp5.option.camera":"near","mp5.option.dice":-1,"mp5.option.turbo":true},"version":1})");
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

  // Pinned draws: a change to DeterministicRng, the stream constant or the sorting fails here.
  const std::pair<std::uint64_t, const char*> golden[] = {
      {0, "mp5.board.east"}, {3, "mp5.board.north"}, {4, "mp5.board.south"}, {42, "mp5.board.east"},
      {0xffffffffffffffffull, "mp5.board.south"}};  // checked against a Python SplitMix64
  for (const auto& [seed, board] : golden) {
    INFO(seed);
    CHECK(f.ok(a, seed).board->str() == board);
  }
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

TEST_CASE("excluding a type the title does not have is a warning") {
  Fixture f;
  ResolveOutcome out = f.resolve(R"(,"minigames":{"exclude":{"types":["duel"],"ids":["mp5.minigame.bravo"]}})");
  INFO(dump(out.diagnostics));
  REQUIRE(out.resolution);
  CHECK(has_code(out.diagnostics, "no_such_type", "/minigames/exclude/types/0"));
  CHECK(out.diagnostics.size() == 1);
}

TEST_CASE("the resolver re-checks what the schema checks, for structs built in code") {
  Fixture f;
  auto refused = [&](auto change, const char* path) {
    Ruleset r = parse_ok(ruleset_json());
    change(r);
    ResolveOutcome out = resolve_ruleset(r, f.titles, f.installed, 1);
    INFO(path << "\n" << dump(out.diagnostics));
    CHECK_FALSE(out.resolution);
    CHECK(has_code(out.diagnostics, "schema", path));
  };
  refused([](Ruleset& r) { r.name.clear(); }, "/name");
  refused([](Ruleset& r) { r.titles.clear(); }, "/titles");
  refused([](Ruleset& r) { r.titles.push_back(TitleId::mp5); }, "/titles/1");
  refused([](Ruleset& r) { r.minigame_time_limit_seconds = 0; }, "/minigame_time_limit_seconds");
  refused([](Ruleset& r) { r.turns = 0; }, "/length/turns");
  refused([](Ruleset& r) { r.turns = 10; r.rounds = 10; }, "/length");
  refused([](Ruleset& r) { r.star_cost = -5; }, "/stars/cost");
  refused([](Ruleset& r) { r.starting_coins = -1; }, "/coins/starting");
  refused([](Ruleset& r) { r.bonus_stars = BonusStarRules{true, std::vector<std::string>{"lucky", "lucky"}}; }, "/bonus_stars/awards/1");
  refused([](Ruleset& r) { r.bonus_stars = BonusStarRules{true, std::vector<std::string>{}}; }, "/bonus_stars/awards");
  refused([](Ruleset& r) { r.bonus_stars = BonusStarRules{true, std::vector<std::string>{"Lucky"}}; }, "/bonus_stars/awards/0");
  refused([](Ruleset& r) { r.boards = BoardRules{{}, BoardSelection::fixed}; }, "/boards/pool");
  refused([](Ruleset& r) { r.minigames_exclude = MinigameFilter{}; }, "/minigames/exclude");
  refused([](Ruleset& r) { r.handicap_starting_stars = PerSeat{0, 0, -1, 0}; }, "/handicaps/starting_stars/2");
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

TEST_CASE("resolving the same ruleset with the same seed gives the same bytes") {
  std::vector<TitleRules> titles = {synthetic_title()};
  std::vector<TitleId> installed = {TitleId::mp5};
  const Ruleset r = parse_ok(ruleset_json(
      R"(,"boards":{"pool":["mp5.board.north","mp5.board.south"],"selection":"random"},"length":{"turns":30},
          "minigames":{"exclude":{"tags":["mash"]}})"));
  ResolveOutcome a = resolve_ruleset(r, titles, installed, 99);
  ResolveOutcome b = resolve_ruleset(parse_ok(to_json(r)), titles, installed, 99);
  REQUIRE(a.resolution);
  REQUIRE(b.resolution);
  CHECK(std::get<std::string>(encode_canonical_ruleset(*a.resolution)) == std::get<std::string>(encode_canonical_ruleset(*b.resolution)));
  check_round_trip(*a.resolution);
}

}  // namespace mpt::rules::test
