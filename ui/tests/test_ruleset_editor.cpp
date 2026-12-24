// The ruleset editor's model (P2-61): rows from title data, disabled options, and every
// validation message at its field. Synthetic titles, plus the built-in data as it is.

#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/rules/presets.h"
#include "mpt/ui/model/ruleset_editor.h"
#include "mpt/ui/model/ruleset_text.h"
#include "ruleset_fixture.h"

using namespace mpt;
using namespace mpt::ui;
using test::file_text;
using test::made_up_title;
using test::parsed;

namespace {

std::size_t index_of(const std::vector<EditorRow>& rows, std::string_view id) {
  for (std::size_t i = 0; i < rows.size(); ++i)
    if (rows[i].id == id) return i;
  FAIL("no row " << id);
  return 0;
}
const EditorRow& row(const RulesetEditor& e, std::string_view id) { return e.rows()[index_of(e.rows(), id)]; }
bool has_row(const RulesetEditor& e, std::string_view id) {
  return std::any_of(e.rows().begin(), e.rows().end(), [&](const EditorRow& r) { return r.id == id; });
}
void press(RulesetEditor& e, std::string_view id) { e.activate(index_of(e.rows(), id)); }
void turn(RulesetEditor& e, std::string_view id, std::int64_t steps) { e.adjust(index_of(e.rows(), id), steps); }
void press_pool(RulesetEditor& e, std::string_view id) { e.activate_pool(index_of(e.pool_rows(), id)); }

// The words of an editor, for checks on what a player reads.
std::vector<std::string> messages(const RulesetEditor& e) {
  std::vector<std::string> out = e.general();
  for (const EditorRow& r : e.rows()) {
    out.insert(out.end(), r.errors.begin(), r.errors.end());
    out.insert(out.end(), r.warnings.begin(), r.warnings.end());
  }
  return out;
}

}  // namespace

TEST_CASE("a new ruleset has the title's own defaults and ranges and no problems") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  CHECK(e.error_count() == 0);
  CHECK(e.changed());  // not saved yet
  CHECK(e.summary().empty());
  CHECK(row(e, "length.turns").value == "Game default (12)");
  CHECK(row(e, "length.turns").hint == "6 to 30 turns, in steps of 3");
  CHECK(row(e, "stars.cost").value == "Game default (15)");
  CHECK(row(e, "bonus_stars").value == "Game default (off)");
  CHECK(row(e, "minigames").value == "All 4");  // the one that no party can launch is not counted

  turn(e, "length.turns", 1);
  CHECK(e.ruleset().turns == 15);
  turn(e, "length.turns", 100);
  CHECK(e.ruleset().turns == 30);  // stays in the title's range
  turn(e, "length.turns", -100);
  CHECK(e.ruleset().turns == 6);
  press(e, "length.turns");
  CHECK_FALSE(e.ruleset().turns);  // back to the game's own
  press(e, "length.turns");
  CHECK(e.ruleset().turns == 12);
  CHECK(e.error_count() == 0);
}

TEST_CASE("a title that counts in rounds offers rounds, and turns are disabled with the reason") {
  RulesetEditor e({made_up_title("mp5", "rounds")});
  e.open_defaults(TitleId::mp5, "Mine");
  press(e, "unavailable");
  CHECK_FALSE(row(e, "length.rounds").disabled);
  CHECK(row(e, "length.turns").disabled);
  CHECK(row(e, "length.turns").hint == "Mario Party 5 counts a party in rounds.");
}

TEST_CASE("every option the title can't honour is a disabled row with the title data's reason") {
  std::vector<std::string> all;
  for (std::string_view option : rules::kRuleOptions) all.emplace_back(option);
  RulesetEditor e({made_up_title("mp5", "turns", all)});
  e.open_defaults(TitleId::mp5, "Mine");
  press(e, "unavailable");
  for (const std::string& option : all) {
    const std::string reason = "The made-up reason for " + option + ".";
    const auto it = std::find_if(e.rows().begin(), e.rows().end(), [&](const EditorRow& r) { return r.hint == reason; });
    INFO(option);
    REQUIRE(it != e.rows().end());
    CHECK(it->disabled);
    CHECK_FALSE(it->set);
    CHECK_FALSE(it->activate);
    CHECK_FALSE(it->adjust);
  }
  CHECK(e.pool_rows().empty());
  CHECK(e.error_count() == 0);
}

TEST_CASE("an option no title can receive yet is disabled even when the title could do it") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  press(e, "unavailable");
  for (const char* id : {"stars.to_win", "bonus_stars.awards", "items", "spaces", "cpu"}) {
    INFO(id);
    CHECK(row(e, id).disabled);
    CHECK(row(e, id).hint == "This version of Mario Party Together can't apply this yet.");
  }
}

TEST_CASE("an unsupported option that a file sets shows its reason at its row and can be removed") {
  RulesetEditor e({made_up_title("mp5", "turns", {"minigame_time_limit", "per_seat_starting_coins"})});
  e.open(parsed(file_text("Shared", R"(,"minigame_time_limit_seconds":30,"handicaps":{"starting_coins":[1,2,3,4]})")), "file:x");
  CHECK(e.error_count() == 2);
  const EditorRow& limit = row(e, "time_limit");
  CHECK(limit.disabled);
  CHECK(limit.value == "30 seconds");
  REQUIRE(limit.errors.size() == 1);
  CHECK(limit.errors[0] == "The made-up reason for minigame_time_limit.");
  REQUIRE(row(e, "coins.starting.per_seat").errors.size() == 1);
  press(e, "time_limit");
  press(e, "coins.starting.per_seat");
  CHECK(e.error_count() == 0);
  CHECK_FALSE(e.ruleset().minigame_time_limit_seconds);
  CHECK_FALSE(e.ruleset().handicap_starting_coins);
}

TEST_CASE("unavailable options are one folded group at the end, but one that is set stays in its place") {
  RulesetEditor e({made_up_title("mp5", "turns", {"minigame_time_limit", "per_seat_starting_coins"})});
  e.open(parsed(file_text("Shared", R"(,"minigame_time_limit_seconds":30)")), "file:x");
  // length.rounds, per-player coins, stars to win, awards, items, spaces, cpu
  CHECK(e.rows().back().id == "unavailable");
  CHECK(e.rows().back().label == "Show 7 options");
  CHECK(e.rows()[e.rows().size() - 2].label == "Not available in Mario Party 5");
  CHECK_FALSE(has_row(e, "coins.starting.per_seat"));
  const std::size_t limit = index_of(e.rows(), "time_limit");
  CHECK(limit < index_of(e.rows(), "stars.cost"));
  CHECK(e.rows()[limit].errors.size() == 1);
  for (std::size_t i = 0; i < e.rows().size(); ++i)
    if (i != limit) CHECK_FALSE(e.rows()[i].disabled);

  press(e, "unavailable");
  CHECK_FALSE(e.changed());  // looking is not editing
  CHECK(row(e, "coins.starting.per_seat").disabled);
  CHECK(index_of(e.rows(), "coins.starting.per_seat") > index_of(e.rows(), "unavailable"));
  CHECK(e.rows()[limit].id == "time_limit");
  press(e, "time_limit");  // removed: it joins the others
  CHECK(index_of(e.rows(), "time_limit") > index_of(e.rows(), "unavailable"));
  CHECK(e.error_count() == 0);
  press(e, "unavailable");
  CHECK(e.rows().back().label == "Show 8 options");
  press(e, "unavailable");
  e.open_defaults(TitleId::mp5, "Next");
  CHECK(e.rows().back().id == "unavailable");  // folded again
}

TEST_CASE("no heading is left without options") {
  std::vector<std::string> all;
  for (std::string_view option : rules::kRuleOptions) all.emplace_back(option);
  RulesetEditor e({made_up_title("mp5", "turns", all)});
  e.open_defaults(TitleId::mp5, "Mine");
  for (std::size_t i = 0; i < e.rows().size(); ++i) {
    INFO(e.rows()[i].label);
    if (e.rows()[i].section) CHECK((i + 1 < e.rows().size() && !e.rows()[i + 1].section));
  }
}

TEST_CASE("players can start with different numbers of stars") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  CHECK_FALSE(has_row(e, "stars.starting.seat0"));
  press(e, "stars.starting.per_seat");
  REQUIRE(e.ruleset().handicap_starting_stars);
  CHECK(*e.ruleset().handicap_starting_stars == PerSeat{1, 1, 1, 1});  // the title's default
  CHECK(row(e, "stars.starting.seat2").value == "1 star");
  turn(e, "stars.starting.seat2", 2);
  turn(e, "stars.starting.seat3", -5);
  CHECK(*e.ruleset().handicap_starting_stars == PerSeat{1, 1, 3, 0});
  turn(e, "stars.starting.seat2", 50);
  CHECK((*e.ruleset().handicap_starting_stars)[2] == 4);  // the title's limit
  CHECK_FALSE(e.ruleset().starting_stars);                 // never both
  CHECK(e.error_count() == 0);
  CHECK(row(e, "stars.starting").value == "Set per player");
  press(e, "stars.starting");
  CHECK(e.ruleset().starting_stars == 1);
  CHECK_FALSE(e.ruleset().handicap_starting_stars);
}

TEST_CASE("a message about one player's stars is at that player") {
  RulesetEditor e({made_up_title()});
  e.open(parsed(file_text("Shared", R"(,"handicaps":{"starting_stars":[0,0,9,0]})")), "file:x");
  REQUIRE(e.error_count() == 1);
  CHECK(row(e, "stars.starting.seat2").errors == std::vector<std::string>{"Choose a number from 0 to 4."});
  CHECK(row(e, "stars.starting.per_seat").errors.empty());
}

TEST_CASE("boards: the game's choice, one, or a random draw") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  press(e, "boards");
  REQUIRE(e.ruleset().boards);
  CHECK(e.ruleset().boards->pool == std::vector<std::string>{"mp5.board.north_pier"});
  CHECK(row(e, "board").value == "North Pier");
  turn(e, "board", -1);
  CHECK(row(e, "board").value == "Sailor's South Pier");  // wraps, and skips the board no party can use
  CHECK(row(e, "board").hint.find("unlocked") != std::string::npos);
  press(e, "boards");
  CHECK(e.ruleset().boards->pool.size() == 2);
  press(e, "board:mp5.board.north_pier");
  CHECK(e.ruleset().boards->pool.size() == 1);
  press(e, "board:mp5.board.south_pier");  // the last one stays
  CHECK(e.ruleset().boards->pool.size() == 1);
  CHECK_FALSE(e.note().empty());
  CHECK(e.error_count() == 0);
  press(e, "boards");
  CHECK_FALSE(e.ruleset().boards);
}

TEST_CASE("a board the title doesn't have is named at its own row and can be removed") {
  RulesetEditor e({made_up_title()});
  e.open(parsed(file_text("Shared", R"(,"boards":{"selection":"random","pool":["mp5.board.north_pier","mp5.board.atlantis"]})")),
         "file:x");
  REQUIRE(e.error_count() == 1);
  CHECK(row(e, "board:mp5.board.atlantis").errors == std::vector<std::string>{"Mario Party 5 has no board called Atlantis."});
  CHECK(row(e, "board:mp5.board.north_pier").errors.empty());
  press(e, "board:mp5.board.atlantis");
  CHECK(e.error_count() == 0);
}

TEST_CASE("title options: each type, from the title's declaration") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  const std::string turbo = "option:mp5.option.turbo_dice";
  const std::string wind = "option:mp5.option.wind";
  const std::string camera = "option:mp5.option.camera";
  CHECK(row(e, turbo).label == "Turbo-Dice");
  press(e, turbo);
  turn(e, wind, -2);
  press(e, camera);
  press(e, camera);
  REQUIRE(e.ruleset().title_options.size() == 3);
  CHECK(e.ruleset().title_options[0].key == "mp5.option.camera");  // sorted
  CHECK(std::get<std::string>(e.ruleset().title_options[0].value) == "far");
  CHECK(std::get<bool>(e.ruleset().title_options[1].value));
  CHECK(std::get<std::int64_t>(e.ruleset().title_options[2].value) == -2);
  turn(e, wind, -50);
  CHECK(std::get<std::int64_t>(e.ruleset().title_options[2].value) == -3);
  CHECK(e.error_count() == 0);
  press(e, camera);
  press(e, wind);
  turn(e, turbo, -1);
  CHECK(e.ruleset().title_options.empty());
}

TEST_CASE("title options from a file: undeclared, of the wrong type and out of range") {
  RulesetEditor e({made_up_title()});
  e.open(parsed(file_text(
             "Shared", R"(,"title_options":{"mp5.option.unknown":1,"mp5.option.turbo_dice":3,"mp5.option.wind":8,"mp5.option.camera":"up"})")),
         "file:x");
  CHECK(e.error_count() == 4);
  CHECK(row(e, "option:mp5.option.unknown").errors == std::vector<std::string>{"Mario Party 5 has no such option."});
  CHECK(row(e, "option:mp5.option.turbo_dice").errors == std::vector<std::string>{"This can only be on or off."});
  CHECK(row(e, "option:mp5.option.wind").errors == std::vector<std::string>{"Choose a number from -3 to 3."});
  CHECK(row(e, "option:mp5.option.camera").errors == std::vector<std::string>{"Choose one of: Near, Far."});
  for (const char* id : {"option:mp5.option.unknown", "option:mp5.option.turbo_dice", "option:mp5.option.wind", "option:mp5.option.camera"})
    press(e, id);
  CHECK(e.error_count() == 0);
  CHECK(e.ruleset().title_options.empty());
}

TEST_CASE("the minigame pool: games, groups, the locked one, and a pool the title can't play") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  press_pool(e, "mp5.minigame.alpha");
  CHECK(row(e, "minigames").value == "3 of 4 in");
  CHECK(e.error_count() == 0);
  press_pool(e, "pool.type:4p");  // half in: leaves the rest out too
  REQUIRE(e.error_count() == 1);  // the title needs a 4-player game: a draft
  CHECK(row(e, "minigames").errors == std::vector<std::string>{"The pool has no 4-player minigame, and Mario Party 5 needs at least one."});
  press_pool(e, "pool.type:4p");
  CHECK(e.error_count() == 0);
  CHECK_FALSE(e.ruleset().minigames_exclude);
  press_pool(e, "mp5.minigame.delta");  // a board event starts it
  CHECK_FALSE(e.ruleset().minigames_exclude);
  press_pool(e, "pool.tag:mash");
  CHECK(e.ruleset().minigames_exclude->ids == std::vector<std::string>{"mp5.minigame.bravo", "mp5.minigame.charlie"});
  press_pool(e, "pool.all");
  CHECK(row(e, "minigames").value == "1 of 4 in");
  press_pool(e, "pool.all");
  CHECK_FALSE(e.ruleset().minigames_exclude);
}

TEST_CASE("the pool shown is the pool the resolver makes, for filters of every kind") {
  const std::vector<rules::TitleRules> titles = {made_up_title()};
  const std::vector<TitleId> installed = {TitleId::mp5};
  for (const char* extra : {
           R"(,"minigames":{"exclude":{"tags":["quick"]}})",
           R"(,"minigames":{"exclude":{"types":["4p"],"tags":["mash"]}})",
           R"(,"minigames":{"include":{"titles":["mp5"]},"exclude":{"ids":["mp5.minigame.alpha"]}})",
       }) {
    INFO(extra);
    const rules::Ruleset r = parsed(file_text("Shared", extra));
    RulesetEditor e(titles);
    e.open(r, "file:x");
    const auto resolved = rules::resolve_ruleset(r, titles, installed, 0);
    REQUIRE(resolved.resolution);
    std::vector<std::string> want;
    for (const MinigameId& id : resolved.resolution->rules.minigame_pool) want.push_back(id.str());
    std::vector<std::string> have;
    for (const EditorRow& r2 : e.pool_rows())
      if (r2.id.starts_with("mp5.") && r2.value == "In") have.push_back(r2.id);
    std::sort(have.begin(), have.end());
    CHECK(have == want);
    // Taking a game out and putting it back writes the pool as a list, and keeps its meaning.
    press_pool(e, "mp5.minigame.charlie");
    press_pool(e, "mp5.minigame.charlie");
    const auto again = rules::resolve_ruleset(e.ruleset(), titles, installed, 0);
    REQUIRE(again.resolution);
    CHECK(again.resolution->rules.minigame_pool == resolved.resolution->rules.minigame_pool);
  }
}

TEST_CASE("a filter by type or tag is kept exactly until the pool itself is changed, and a note says so first") {
  RulesetEditor e({made_up_title()});
  for (const char* extra : {
           R"(,"minigames":{"exclude":{"tags":["quick"]}})",
           R"(,"minigames":{"exclude":{"types":["duel"],"ids":["mp5.minigame.alpha"]}})",
           R"(,"minigames":{"include":{"titles":["mp5"]}})",
       }) {
    INFO(extra);
    rules::Ruleset r = parsed(file_text("Shared", extra));
    e.open(r, "file:x");
    CHECK_FALSE(e.pool_note().empty());
    turn(e, "stars.cost", 1);
    press(e, "unavailable");
    e.set_name("Renamed");
    r.star_cost = 16;
    r.name = "Renamed";
    CHECK(rules::to_json(e.ruleset()) == rules::to_json(r));
    press_pool(e, "mp5.minigame.bravo");
    CHECK_FALSE(e.ruleset().minigames_include);
    REQUIRE(e.ruleset().minigames_exclude);
    CHECK(e.ruleset().minigames_exclude->types.empty());
    CHECK(e.ruleset().minigames_exclude->tags.empty());
    CHECK(e.pool_note().empty());  // it is a plain list now
  }
  e.open(parsed(file_text("Shared", R"(,"minigames":{"exclude":{"ids":["mp5.minigame.alpha"]}})")), "file:x");
  CHECK(e.pool_note().empty());
  e.open_defaults(TitleId::mp5, "Mine");
  CHECK(e.pool_note().empty());
}

TEST_CASE("names come from the title data, and from the ID for what it does not name") {
  const rules::TitleRules title = made_up_title();
  CHECK(content_name("mp5.board.south_pier", &title) == "Sailor's South Pier");
  CHECK(content_name("mp5.minigame.alpha", &title) == "Alpha!");
  CHECK(content_name("mp5.option.turbo_dice", &title) == "Turbo-Dice");
  CHECK(content_name("mp5.board.atlantis_deep", &title) == "Atlantis Deep");
  CHECK(content_name("mp5.board.south_pier", nullptr) == "South Pier");
  CHECK(content_name("rapid_press", &title) == "Rapid Press");
  CHECK(title_name(TitleId::mp5) == rules::title_name(TitleId::mp5));
  RulesetEditor e({title});
  e.open(parsed(file_text("Shared", R"(,"minigames":{"include":{"ids":["mp5.minigame.alpha"]}})")), "file:x");
  CHECK(e.pool_rows()[index_of(e.pool_rows(), "mp5.minigame.alpha")].label == "Alpha!");
}

TEST_CASE("developer notes and hooks are never in the editor's text") {
  std::vector<std::string> all;
  for (std::string_view option : rules::kRuleOptions) all.emplace_back(option);
  for (const std::vector<std::string>& unsupported : {all, std::vector<std::string>{}}) {
    RulesetEditor e({made_up_title("mp5", "turns", unsupported)});
    e.open(parsed(file_text("A", R"(,"boards":{"selection":"fixed","pool":["mp5.board.north_pier"]},"length":{"turns":7},
        "coins":{"starting":400},"stars":{"cost":1,"starting":90,"to_win":5},"bonus_stars":{"enabled":true,"awards":["lucky"]},
        "items":{"exclude":["mp5.item.key"]},"spaces":{"exclude":["mp5.space.blue"]},"cpu":{"difficulty":"hard"},
        "minigames":{"exclude":{"types":["4p"]}},"minigame_time_limit_seconds":30,"title_options":{"mp5.option.wind":9})")),
           "file:x");
    for (int round = 0; round < 2; ++round) {  // as the file sets it, then with nothing set
      if (has_row(e, "unavailable")) press(e, "unavailable");
      std::vector<std::string> text = messages(e);
      for (const std::vector<EditorRow>* rows : {&e.rows(), &e.pool_rows()})
        for (const EditorRow& r : *rows) text.insert(text.end(), {r.label, r.value, r.hint});
      for (const std::string& line : text) {
        INFO(line);
        CHECK(line.find("DEVNOTE") == std::string::npos);
        CHECK(line.find("EVNOTE") == std::string::npos);
      }
      e.open_defaults(TitleId::mp5, "Mine");
    }
  }
}

TEST_CASE("the pool starts at the first single minigame, right below \"Every minigame\"") {
  RulesetEditor e({made_up_title()});
  e.open_defaults(TitleId::mp5, "Mine");
  const std::size_t start = index_of(e.pool_rows(), "mp5.minigame.alpha");
  for (std::size_t i = 0; i < e.pool_rows().size(); ++i) CHECK(e.pool_rows()[i].start == (i == start));
  CHECK(e.pool_rows()[start - 1].section);
  CHECK(e.pool_rows()[start - 2].id == "pool.all");
}

TEST_CASE("text of unknown origin becomes one short line") {
  CHECK(one_line("plain text", 160) == "plain text");
  CHECK(one_line(std::string_view("\x1b[31mred\r\n\t\0x", 13), 160) == "[31mred x");
  CHECK(one_line("a\xE2\x80\xAE" "b\xC2\x85" "c\xEF\xBB\xBF", 160) == "a b c");
  CHECK(one_line("a\xFF\xC3", 160) == "a");
  CHECK(one_line("\xC3\xA9t\xC3\xA9 \xF0\x9F\x8E\xB2", 160) == "\xC3\xA9t\xC3\xA9 \xF0\x9F\x8E\xB2");
  CHECK(one_line("\xC3\xA9\xC3\xA9\xC3\xA9\xC3\xA9", 3) == "\xC3\xA9\xC3\xA9\xC3\xA9...");
  CHECK(one_line("abc", 3) == "abc");

  rules::Diagnostic d;
  d.severity = rules::Severity::error;
  d.code = "schema";
  d.path = "/stars/cost";
  d.message = "bad value \n\x07" + std::string(1000, 'x');
  const std::string shown = explain_bad_file({d});
  CHECK(shown.size() < 260);
  CHECK(std::none_of(shown.begin(), shown.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; }));
  CHECK(shown.find("Details: Bad value xxx") != std::string::npos);
}

TEST_CASE("errors and warnings are apart") {
  RulesetEditor e({made_up_title()});
  e.open(parsed(file_text("Shared", R"(,"stars":{"cost":99},"minigames":{"exclude":{"types":["duel"]}})")), "file:x");
  CHECK(e.error_count() == 1);
  CHECK(e.warning_count() == 1);
  CHECK(row(e, "stars.cost").errors == std::vector<std::string>{"Choose a number from 5 to 40."});
  CHECK(row(e, "stars.cost").warnings.empty());
  CHECK(row(e, "minigames").errors.empty());
  CHECK(row(e, "minigames").warnings.size() == 1);
}

TEST_CASE("every message of a badly wrong file is shown somewhere, in words for players") {
  const std::vector<std::string> files = {
      file_text("A", R"(,"boards":{"selection":"fixed","pool":["mp5.board.north_pier","mp5.board.practice"]},"length":{"turns":7},
        "coins":{"starting":400},"stars":{"cost":1,"starting":90,"to_win":5},"bonus_stars":{"enabled":false,"awards":["lucky"]},
        "items":{"exclude":["mp5.item.key"]},"spaces":{"exclude":["mp5.space.blue"]},"cpu":{"difficulty":"hard"},
        "minigames":{"exclude":{"tags":["nope"],"ids":["mp5.minigame.nope","mp6.minigame.nope"]}},"minigame_time_limit_seconds":30)"),
      file_text("B", R"(,"length":{"rounds":10},"coins":{"starting":1},"handicaps":{"starting_coins":[1,2,3,4]},
        "bonus_stars":{"enabled":true,"awards":["shiny"]},"minigames":{"include":{"ids":["mp5.minigame.golf"]}},
        "title_options":{"mp6.option.x":true})"),
      file_text("C", R"(,"minigames":{"exclude":{"types":["special","4p"]}})"),
      file_text("D", "", R"(["mp5","mp6"])"),
      file_text("E", "", R"(["mp9"])"),
  };
  for (const std::string& text : files) {
    RulesetEditor e({made_up_title(), made_up_title("mp6")});
    e.open(parsed(text), "file:x");
    INFO(text);
    CHECK(e.error_count() > 0);
    CHECK(e.general().empty());  // each has a row
    const std::vector<std::string> shown = messages(e);
    CHECK_FALSE(shown.empty());
    for (const std::string& m : shown) {
      INFO(m);
      CHECK(m.back() == '.');
      for (const char* jargon : {"mp5", "mp6", "ResolvedRuleset", "ADR", "/", "schema", "capability", "content ID"})
        CHECK(m.find(jargon) == std::string::npos);
    }
  }
}

TEST_CASE("a ruleset for a title without rules can be moved to one that has them") {
  RulesetEditor e({made_up_title()});
  e.open(parsed(file_text("Shared", "", R"(["mp9"])")), "file:x");
  REQUIRE_FALSE(row(e, "titles").errors.empty());
  CHECK(row(e, "titles").errors[0] == "This version has no rules for Mario Party 9, so it can't be played yet.");
  press(e, "titles");
  CHECK(e.ruleset().titles == std::vector<TitleId>{TitleId::mp5});
  CHECK(e.error_count() == 0);
  CHECK(has_row(e, "stars.cost"));
}

TEST_CASE("changed() follows the content, not the visits") {
  RulesetEditor e({made_up_title()});
  e.open(parsed(file_text("Shared", R"(,"stars":{"cost":20})")), "file:x");
  CHECK_FALSE(e.changed());
  turn(e, "stars.cost", 1);
  CHECK(e.changed());
  turn(e, "stars.cost", -1);
  CHECK_FALSE(e.changed());
  e.activate(100000);  // no such row
  CHECK_FALSE(e.changed());
}

TEST_CASE("the built-in presets open without problems and say what they set") {
  RulesetEditor e(rules::builtin_title_rules());
  for (const rules::Preset& p : rules::builtin_presets()) {
    INFO(p.id);
    e.open(p.ruleset);
    CHECK(e.error_count() == 0);
    CHECK(e.warning_count() == 0);
    CHECK(e.ruleset().titles == p.ruleset.titles);
  }
}

TEST_CASE("the notice about titles without rule hooks names them, and only them") {
  // P2-12: when mp4's hooks land, kNoRuleHooks empties and this case checks for no notice.
  CHECK(not_applied_notice({TitleId::mp4}).starts_with("Mario Party 4 does not apply custom rules yet."));
  CHECK(not_applied_notice({TitleId::mp5}).empty());
  CHECK(not_applied_notice({}).empty());
}
