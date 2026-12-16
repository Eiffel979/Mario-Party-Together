// parse_ruleset: JSON syntax, the v1 schema and the checks the schema cannot express; to_json.
#include <fstream>
#include <sstream>

#include "support.h"

namespace mpt::rules::test {
namespace {

std::string read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  REQUIRE(in.good());
  std::ostringstream s;
  s << in.rdbuf();
  return s.str();
}

constexpr std::string_view kFull = R"({"format":"mpt.ruleset","version":1,"name":"Everything","description":"All options",
  "titles":["mp5"],
  "boards":{"pool":["mp5.board.north","mp5.board.south"],"selection":"random"},
  "minigames":{"include":{"types":["4p","1v3"],"tags":["quick"],"titles":["mp5"],"ids":["mp5.minigame.echo"]},
               "exclude":{"ids":["mp5.minigame.alpha"]}},
  "length":{"turns":25},
  "minigame_time_limit_seconds":60,
  "coins":{"starting":15},
  "stars":{"cost":25,"to_win":5},
  "bonus_stars":{"enabled":true,"awards":["lucky"]},
  "items":{"exclude":["mp5.item.cursed_mushroom"]},
  "spaces":{"exclude":["mp5.space.chance"]},
  "handicaps":{"starting_stars":[0,1,2,3]},
  "cpu":{"difficulty":["easy","normal","hard","very_hard"]}})";

}  // namespace

TEST_CASE("the embedded schema is the committed file") {
  CHECK(ruleset_schema_v1() == read_file(std::string(MPT_RULES_DIR) + "/schema/ruleset.v1.schema.json"));
}

TEST_CASE("a minimal ruleset parses") {
  Ruleset r = parse_ok(ruleset_json());
  CHECK(r.name == "Test");
  REQUIRE(r.titles.size() == 1);
  CHECK(r.titles[0] == TitleId::mp5);
  CHECK_FALSE(r.boards);
  CHECK_FALSE(r.turns);
}

TEST_CASE("every option parses and survives to_json") {
  Ruleset r = parse_ok(kFull);
  CHECK(r.boards->selection == BoardSelection::random);
  CHECK(r.minigames_include->types.size() == 2);
  CHECK(r.minigames_exclude->ids.size() == 1);
  CHECK(*r.turns == 25);
  CHECK(*r.minigame_time_limit_seconds == 60);
  CHECK(*r.stars_to_win == 5);
  CHECK(r.bonus_stars->awards->size() == 1);
  CHECK((*r.handicap_starting_stars)[3] == 3);
  CHECK(r.cpu->per_seat);
  CHECK(r.cpu->difficulty[3] == CpuLevel::very_hard);

  const std::string once = to_json(r);
  Ruleset again = parse_ok(once);
  CHECK(to_json(again) == once);
  CHECK(once.find('\n') == std::string::npos);
  CHECK(once.rfind(R"({"boards":)", 0) == 0);  // keys sorted
}

TEST_CASE("to_json is compact with sorted keys") {
  Ruleset r = parse_ok(R"({"version":1,"titles":["mp5"],"name":"N","format":"mpt.ruleset","cpu":{"difficulty":"hard"}})");
  CHECK(to_json(r) == R"({"cpu":{"difficulty":"hard"},"format":"mpt.ruleset","name":"N","titles":["mp5"],"version":1})");
}

TEST_CASE("schema errors are reported with a path, never ignored") {
  struct Case {
    std::string json;
    const char* path;
  };
  const Case cases[] = {
      {ruleset_json(R"(,"unknown_option":1)"), ""},
      {R"({"format":"mpt.ruleset","version":2,"name":"T","titles":["mp5"]})", "/version"},
      {R"({"format":"mpt.ruleset","version":1,"name":"","titles":["mp5"]})", "/name"},
      {R"({"format":"mpt.ruleset","version":1,"name":"T","titles":[]})", "/titles"},
      {R"({"format":"mpt.ruleset","version":1,"name":"T","titles":["smp"]})", "/titles/0"},
      {R"({"format":"mpt.ruleset","version":1,"name":"T","titles":["mp5","mp5"]})", "/titles"},
      {ruleset_json(R"(,"boards":{"pool":["mp5.minigame.alpha"],"selection":"fixed"})"), "/boards/pool/0"},
      {ruleset_json(R"(,"boards":{"pool":["mp5.board.north"],"selection":"host"})"), "/boards/selection"},
      {ruleset_json(R"(,"minigames":{})"), "/minigames"},
      {ruleset_json(R"(,"minigames":{"exclude":{"types":["3v1"]}})"), "/minigames/exclude/types/0"},
      {ruleset_json(R"(,"length":{"turns":0})"), "/length"},
      {ruleset_json(R"(,"length":{"turns":10,"rounds":10})"), "/length"},
      {ruleset_json(R"(,"coins":{"starting":1000})"), "/coins/starting"},
      {ruleset_json(R"(,"stars":{"cost":1.5})"), "/stars/cost"},
      {ruleset_json(R"(,"minigame_time_limit_seconds":4)"), "/minigame_time_limit_seconds"},
      {ruleset_json(R"(,"handicaps":{"starting_stars":[1,2,3]})"), "/handicaps/starting_stars"},
      {ruleset_json(R"(,"cpu":{"difficulty":"impossible"})"), "/cpu/difficulty"},
      {ruleset_json(R"(,"bonus_stars":{"awards":["lucky"]})"), "/bonus_stars"},
  };
  for (const Case& c : cases) {
    INFO(c.json);
    ParseOutcome out = parse_ruleset(c.json);
    CHECK_FALSE(out.ruleset);
    CHECK(has_code(out.diagnostics, "schema"));
    bool path_seen = false;
    for (const Diagnostic& d : out.diagnostics) path_seen = path_seen || d.path == c.path;
    INFO(dump(out.diagnostics));
    CHECK(path_seen);
  }
}

TEST_CASE("text and syntax errors") {
  ParseOutcome bad_json = parse_ruleset("{\"format\":");
  CHECK(has_code(bad_json.diagnostics, "json"));
  CHECK_FALSE(bad_json.ruleset);

  ParseOutcome control = parse_ruleset(R"({"format":"mpt.ruleset","version":1,"name":"Tab\there","titles":["mp5"]})");
  CHECK(has_code(control.diagnostics, "text", "/name"));
  CHECK_FALSE(control.ruleset);

  ParseOutcome too_long = parse_ruleset(R"({"format":"mpt.ruleset","version":1,"name":")" + std::string(49, 'x') +
                                        R"(","titles":["mp5"]})");
  CHECK(has_code(too_long.diagnostics, "schema"));
}

TEST_CASE("library error text is echoed at most 64 characters long") {
  // nlohmann quotes the input near a syntax error; a long bad token must not come back whole.
  ParseOutcome out = parse_ruleset(R"({"format":")" + std::string(900, 'x') + "\x01");
  REQUIRE_FALSE(out.diagnostics.empty());
  const std::string& m = out.diagnostics[0].message;
  CHECK(m.rfind("not valid JSON: ", 0) == 0);
  CHECK(m.size() <= std::string("not valid JSON: ").size() + 64 + 3);
  CHECK(m.find(std::string(65, 'x')) == std::string::npos);
}

TEST_CASE("hostile input is refused, never a crash (qa B-1)") {
  const std::string head = R"({"format":"mpt.ruleset","version":1,"name":"T","titles":["mp4"])";
  struct Case {
    const char* what;
    std::string json;
  };
  const Case cases[] = {
      {"number overflow at the top", R"({"x":1e400})"},
      {"number overflow in an option", head + R"(,"length":{"turns":1e400}})"},
      {"huge integer", head + R"(,"length":{"turns":123456789012345678901234567890}})"},
      {"10000 levels deep", head + R"(,"description":)" + std::string(10000, '[') + std::string(10000, ']') + "}"},
      {"17 levels deep", head + R"(,"description":)" + std::string(16, '[') + std::string(16, ']') + "}"},
      {"too large", head + R"(,"description":")" + std::string(kMaxRulesetBytes, 'a') + R"("})"},
      {"long string", head + R"(,"boards":{"pool":["mp4.board.)" + std::string(60000, 'a') + R"("],"selection":"fixed"}})"},
      {"long key", head + R"(,")" + std::string(5000, 'k') + R"(":1})"},
  };
  for (const Case& c : cases) {
    INFO(c.what);
    ParseOutcome out;
    CHECK_NOTHROW(out = parse_ruleset(c.json));
    CHECK_FALSE(out.ruleset);
    CHECK(has_errors(out.diagnostics));
  }
  // Nesting a legitimate file needs (root, minigames, include, ids) is far below the limit.
  CHECK(parse_ruleset(head + R"(,"minigames":{"include":{"ids":["mp4.minigame.manta_rings"]}}})").ruleset.has_value());
  ParseOutcome deep = parse_ruleset(head + R"(,"description":)" + std::string(10000, '[') + std::string(10000, ']') + "}");
  CHECK(deep.diagnostics.at(0).message.find("nested deeper") != std::string::npos);
  ParseOutcome large = parse_ruleset(std::string(kMaxRulesetBytes + 1, ' '));
  CHECK(large.diagnostics.at(0).message.find("too large") != std::string::npos);
}

}  // namespace mpt::rules::test
