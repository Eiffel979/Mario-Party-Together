// Text players can see (the ruleset editor shows it): title, board, minigame and option names,
// the reasons an option is unsupported, and every diagnostic message. None of it may name internal
// work: tasks, phases, ADRs, rulings, hooks or core types.
#include <algorithm>
#include <cctype>
#include <set>

#include "support.h"

namespace mpt::rules::test {
namespace {

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// Empty when `text` is fine for players, else the internal reference it contains.
std::string internal_reference(const std::string& text) {
  static const char* const kWords[] = {"p2-", "p3-", "r2-", "adr", "phase", "ruling", "hook", "resolvedruleset",
                                       "titledruleset", "capability", "kruleoptions", "todo"};
  const std::string l = lower(text);
  for (const char* w : kWords)
    if (l.find(w) != std::string::npos) return w;
  return {};
}

void check_player_text(const std::string& text, const std::string& where) {
  INFO(where << ": " << text);
  CHECK(internal_reference(text).empty());
  CHECK_FALSE(text.empty());
}

}  // namespace

TEST_CASE("the reference check finds internal words") {
  CHECK(internal_reference("no hook yet (P2-12)") == "p2-");
  CHECK(internal_reference("deferred to Phase 3") == "phase");
  CHECK(internal_reference("see ADR 0016") == "adr");
  CHECK(internal_reference("no field in ResolvedRuleset v1") == "resolvedruleset");
  CHECK(internal_reference("Mario Party 4 can't limit minigame time yet.").empty());
}

TEST_CASE("names and reasons in every title's rules are player text") {
  for (TitleId t : {TitleId::mp1, TitleId::mp2, TitleId::mp3, TitleId::mp4, TitleId::mp5, TitleId::mp6, TitleId::mp7,
                    TitleId::mp8, TitleId::mp9, TitleId::mp10})
    check_player_text(std::string(title_name(t)), std::string(to_string(t)));
  std::vector<TitleRules> all = builtin_title_rules();
  all.push_back(synthetic_title());
  for (const TitleRules& t : all) {
    for (const auto& [option, c] : t.capabilities)
      if (!c.supported) check_player_text(c.reason, std::string(to_string(t.title)) + " " + option);
    for (const BoardRule& b : t.boards) check_player_text(b.name, b.id.str());
    for (const MinigameRule& m : t.minigames) check_player_text(m.name, m.id.str());
    for (const TitleOptionRule& o : t.options) check_player_text(o.name, o.key);
  }
}

TEST_CASE("MP4 names keep their punctuation") {
  const TitleRules* mp4 = nullptr;
  for (const TitleRules& t : builtin_title_rules())
    if (t.title == TitleId::mp4) mp4 = &t;
  REQUIRE(mp4 != nullptr);
  CHECK(mp4->board("mp4.board.toads_midway_madness")->name == "Toad's Midway Madness");
  CHECK(mp4->minigame("mp4.minigame.mr_blizzards_brigade")->name == "Mr. Blizzard's Brigade");
  CHECK(mp4->minigame("mp4.minigame.bob_omb_breakers")->name == "Bob-omb Breakers");
  std::set<std::string> names;
  for (const BoardRule& b : mp4->boards) CHECK(names.insert(b.name).second);
  for (const MinigameRule& m : mp4->minigames) CHECK(names.insert(m.name).second);
}

TEST_CASE("every diagnostic message is player text") {
  Diagnostics all;
  auto add = [&](const Diagnostics& d) { all.insert(all.end(), d.begin(), d.end()); };

  // parse_ruleset: syntax, limits, schema and text checks.
  for (const std::string& text : {
           std::string("{"), std::string(70 * 1024, ' '), std::string(40, '[') + std::string(40, ']'),
           R"({"s":")" + std::string(2000, 'a') + R"("})", std::string(R"({"x":1e400})"),
           ruleset_json(R"(,"length":{"turns":0})"), ruleset_json(R"(,"boards":{"pool":["mp5.board.north\n"],"selection":"fixed"})"),
           ruleset_json(R"(,"title_options":{"mp5.option.dice":18446744073709551615})"),
           std::string(R"({"format":"mpt.ruleset","version":1,"name":"a\u0001","titles":["mp5"]})"),
       })
    add(parse_ruleset(text).diagnostics);

  // resolve_ruleset against a title that supports everything.
  const std::vector<TitleRules> one = {synthetic_title("mp5")};
  const std::vector<TitleId> mp5 = {TitleId::mp5};
  auto resolve = [&](std::string_view extra, const std::vector<TitleRules>& titles, const std::vector<TitleId>& installed,
                     std::string_view list = R"(["mp5"])") {
    add(resolve_ruleset(parse_ok(ruleset_json(extra, list)), titles, installed, 3).diagnostics);
  };
  for (std::string_view extra : {
           R"(,"boards":{"pool":["mp5.board.practice"],"selection":"fixed"})",
           R"(,"boards":{"pool":["mp5.board.north","mp5.board.south"],"selection":"fixed"})",
           R"(,"boards":{"pool":["mp5.board.nowhere"],"selection":"fixed"})",
           R"(,"boards":{"pool":["mp6.board.north"],"selection":"fixed"})",
           R"(,"length":{"turns":7})", R"(,"length":{"rounds":10})", R"(,"coins":{"starting":999})",
           R"(,"stars":{"cost":1,"starting":20,"to_win":3})", R"(,"stars":{"starting":1},"handicaps":{"starting_stars":[1,1,1,1]})",
           R"(,"handicaps":{"starting_stars":[0,50,0,0]})",
           R"(,"bonus_stars":{"enabled":false,"awards":["lucky"]})", R"(,"bonus_stars":{"enabled":true,"awards":["nope"]})",
           R"(,"bonus_stars":{"enabled":true,"awards":["lucky"]})",
           R"(,"items":{"exclude":["mp5.item.x"]})", R"(,"spaces":{"exclude":["mp5.space.x"]})", R"(,"cpu":{"difficulty":"hard"})",
           R"(,"minigames":{"include":{"ids":["mp5.minigame.golf","mp5.minigame.nowhere"]}})",
           R"(,"minigames":{"include":{"tags":["nope"],"titles":["mp6"]}})",
           R"(,"minigames":{"exclude":{"types":["duel"]}})", R"(,"minigames":{"exclude":{"types":["4p"]}})",
           R"(,"minigames":{"exclude":{"ids":["mp5.minigame.foxtrot"]}})",
           R"(,"minigames":{"include":{"ids":["mp5.minigame.golf"]}})",
           R"(,"minigames":{"include":{"ids":["mp5.minigame.alpha"]}})",
           R"(,"title_options":{"mp5.option.nitro":true,"mp5.option.turbo":1,"mp5.option.dice":9,"mp5.option.camera":"wide"})",
           R"(,"title_options":{"mp5.option.dice":true,"mp5.option.camera":true,"mp6.option.turbo":true})",
       })
    resolve(extra, one, mp5);
  // A title that supports nothing: every capability reason.
  std::vector<std::string> none(kRuleOptions.begin(), kRuleOptions.end());
  const std::vector<TitleRules> unsupported = {synthetic_title("mp5", "turns", none)};
  resolve(R"(,"boards":{"pool":["mp5.board.north"],"selection":"fixed"},"length":{"turns":10},"coins":{"starting":5},
             "stars":{"cost":10,"starting":1,"to_win":2},"bonus_stars":{"enabled":true},"minigame_time_limit_seconds":30,
             "minigames":{"exclude":{"ids":["mp5.minigame.bravo"]}},"items":{"exclude":["mp5.item.x"]},
             "spaces":{"exclude":["mp5.space.x"]},"cpu":{"difficulty":"hard"},
             "handicaps":{"starting_coins":[0,5,0,5]})",
          unsupported, mp5);
  // Titles: not installed, none installed, no rules, several.
  const std::vector<TitleRules> two = {synthetic_title("mp5"), synthetic_title("mp6")};
  resolve(R"(,"boards":{"pool":["mp6.board.north","mp5.board.north"],"selection":"random"})", two, mp5, R"(["mp5","mp6"])");
  resolve("", two, {TitleId::mp7}, R"(["mp5","mp6"])");
  resolve("", one, {TitleId::mp6}, R"(["mp6"])");
  resolve("", two, {TitleId::mp5, TitleId::mp6}, R"(["mp5","mp6"])");
  add(validate_ruleset(parse_ok(ruleset_json("", R"(["mp5","mp7"])")), one));
  // The built-in titles' own reasons, as the resolver reports them.
  for (const TitleRules& t : builtin_title_rules()) {
    const std::string id(to_string(t.title));
    add(resolve_ruleset(parse_ok(ruleset_json(R"(,"length":{"rounds":10},"stars":{"to_win":2},"minigame_time_limit_seconds":30,
        "bonus_stars":{"enabled":true,"awards":[")" + t.bonus_star_awards.at(0) + R"("]},"items":{"exclude":[")" + id +
                                              R"(.item.x"]},"spaces":{"exclude":[")" + id + R"(.space.x"]},"cpu":{"difficulty":"hard"},
        "handicaps":{"starting_coins":[0,5,0,5]})", "[\"" + id + "\"]")),
                        builtin_title_rules(), std::vector<TitleId>{t.title}, 1)
            .diagnostics);
  }

  std::set<std::string> codes;
  for (const Diagnostic& d : all) {
    codes.insert(d.code);
    check_player_text(d.message, d.code + " " + d.path);
  }
  // Every code the README lists was produced at least once, so no message is left unchecked.
  for (const char* code : {"json", "schema", "text", "not_installed", "no_title", "no_title_rules", "cross_title", "unsupported",
                           "contract", "out_of_range", "unknown_content", "wrong_title", "not_eligible", "not_excludable",
                           "unknown_tag", "no_such_type", "pool", "board", "conflict", "option_type"}) {
    INFO(code);
    CHECK(codes.count(code) == 1);
  }
}

}  // namespace mpt::rules::test
