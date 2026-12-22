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
  "cpu":{"difficulty":["easy","normal","hard","very_hard"]},
  "title_options":{"mp5.option.turbo":true,"mp5.option.dice":-2,"mp5.option.camera":"far.v2"}})";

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
  REQUIRE(r.title_options.size() == 3);  // in key order, whatever the file's order
  CHECK(r.title_options[0] == TitleOption{"mp5.option.camera", std::string("far.v2")});
  CHECK(r.title_options[1] == TitleOption{"mp5.option.dice", std::int64_t{-2}});
  CHECK(r.title_options[2] == TitleOption{"mp5.option.turbo", true});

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

TEST_CASE("title options follow the ADR 0016 grammar") {
  // Accepted: each value form at its limits, and the longest key.
  const std::string long_key = "mp5.option." + std::string(117, 'a');  // 128 characters
  for (const std::string& ok : {
           std::string(R"({"mp5.option.a":true,"mp10.option.b_2":false})"),
           std::string(R"({"mp5.option.n":999999999999999999,"mp5.option.m":-999999999999999999,"mp5.option.z":0})"),
           std::string(R"({"mp5.option.s":"a","mp5.option.t":")") + std::string(64, 'z') + R"(","mp5.option.u":"v1.2_x"})",
           R"({")" + long_key + R"(":true})",
       }) {
    INFO(ok);
    ParseOutcome out = parse_ruleset(ruleset_json(",\"title_options\":" + ok));
    INFO(dump(out.diagnostics));
    CHECK(out.ruleset);
  }
  // Refused, by the schema or by the exact integer check.
  for (const std::string& bad : {
           std::string("{}"),
           std::string(R"({"mp5.option.n":1000000000000000000})"),
           std::string(R"({"mp5.option.n":-1000000000000000000})"),
           std::string(R"({"mp5.option.n":18446744073709551615})"),
           std::string(R"({"mp5.option.n":1.5})"),
           std::string(R"({"mp5.option.n":1e3})"),
           std::string(R"({"mp5.option.n":null})"),
           std::string(R"({"mp5.option.n":[1]})"),
           std::string(R"({"mp5.option.n":{"a":1}})"),
           std::string(R"({"mp5.option.s":""})"),
           std::string(R"({"mp5.option.s":"Upper"})"),
           std::string(R"({"mp5.option.s":"a b"})"),
           std::string(R"({"mp5.option.s":"a-b"})"),
           std::string(R"({"mp5.option.s":")") + std::string(65, 'z') + R"("})",
           std::string(R"({"mp5.minigame.alpha":true})"),
           std::string(R"({"mp11.option.a":true})"),
           std::string(R"({"smp.option.a":true})"),
           std::string(R"({"mp5.option.Turbo":true})"),
           std::string(R"({"mp5.option.a__b":true})"),
           std::string(R"({"mp5.option.a_":true})"),
           std::string(R"({"mp5.option._a":true})"),
           std::string(R"({"mp5.option.1a":true})"),
           std::string(R"({"mp5.option":true})"),
           R"({")" + long_key + R"(a":true})",
           std::string(R"("mp5.option.a")"),
       }) {
    INFO(bad);
    ParseOutcome out = parse_ruleset(ruleset_json(",\"title_options\":" + bad));
    INFO(dump(out.diagnostics));
    CHECK_FALSE(out.ruleset);
    CHECK(has_code(out.diagnostics, "schema"));
  }
}

namespace {

// Refused with a "schema" error whose path starts with `path`, whatever the regex engine.
void refused_at(const std::string& json, std::string_view path) {
  INFO(json);
  ParseOutcome out = parse_ruleset(json);
  INFO(dump(out.diagnostics));
  CHECK_FALSE(out.ruleset);
  bool seen = false;
  for (const Diagnostic& d : out.diagnostics) seen = seen || (d.code == "schema" && d.path.rfind(path, 0) == 0);
  CHECK(seen);
}

// A valid string with a line break around it: trailing, valid line then junk, junk then valid line.
std::vector<std::string> broken_lines(const std::string& valid) {
  return {valid + R"(\n)", valid + R"(\nEVIL)", R"(EVIL\n)" + valid, valid + R"(\r\nx)", R"(x\r\n)" + valid};
}

}  // namespace

TEST_CASE("pattern strings are matched on the whole string (qa B1, A3)") {
  // Title-option strings, including one past the 64 limit.
  for (const std::string& v : {std::string(R"(near\n)"), std::string(R"(near\nEVIL)"), std::string(R"(EVIL\nnear)"),
                               std::string(R"(near\n)") + std::string(1000, 'X')})
    refused_at(ruleset_json(R"(,"title_options":{"mp5.option.camera":")" + v + R"("})"), "/title_options");
  // Title-option keys.
  for (const std::string& k : {std::string(R"(mp5.option.turbo\n)"), std::string(R"(mp5.option.turbo\nX)"),
                               std::string(R"(X\nmp5.option.turbo)")})
    refused_at(ruleset_json(R"(,"title_options":{")" + k + R"(":true})"), "/title_options");
  // Every other pattern in the schema.
  struct Case {
    std::string valid, before, after, path;
  };
  const Case cases[] = {
      {"mp5.board.north", R"(,"boards":{"pool":[")", R"("],"selection":"fixed"})", "/boards/pool"},
      {"mp5.minigame.alpha", R"(,"minigames":{"exclude":{"ids":[")", R"("]}})", "/minigames/exclude/ids"},
      {"mp5.minigame.alpha", R"(,"minigames":{"include":{"ids":[")", R"("]}})", "/minigames/include/ids"},
      {"quick", R"(,"minigames":{"include":{"tags":[")", R"("]}})", "/minigames/include/tags"},
      {"quick", R"(,"minigames":{"exclude":{"tags":[")", R"("]}})", "/minigames/exclude/tags"},
      {"lucky", R"(,"bonus_stars":{"enabled":true,"awards":[")", R"("]})", "/bonus_stars/awards"},
      {"mp5.item.x", R"(,"items":{"exclude":[")", R"("]})", "/items/exclude"},
      {"mp5.space.x", R"(,"spaces":{"exclude":[")", R"("]})", "/spaces/exclude"},
      {"mp5.option.turbo", R"(,"title_options":{")", R"(":true})", "/title_options"},
      {"near", R"(,"title_options":{"mp5.option.camera":")", R"("})", "/title_options"},
  };
  for (const Case& c : cases) {
    INFO(c.path);
    CHECK(parse_ruleset(ruleset_json(c.before + c.valid + c.after)).ruleset);  // the valid string passes
    for (const std::string& v : broken_lines(c.valid)) refused_at(ruleset_json(c.before + v + c.after), c.path);
  }
}

TEST_CASE("an unsigned title-option integer above the int64 range is refused (qa A2)") {
  // The validator reads it as int64, where it wraps to -1.
  refused_at(ruleset_json(R"(,"title_options":{"mp5.option.dice":18446744073709551615})"), "/title_options/mp5.option.dice");
  refused_at(ruleset_json(R"(,"title_options":{"mp5.option.dice":9223372036854775808})"), "/title_options");
}

TEST_CASE("with duplicate JSON keys the last one wins") {
  Ruleset r = parse_ok(ruleset_json(R"(,"title_options":{"mp5.option.turbo":true,"mp5.option.turbo":false})"));
  REQUIRE(r.title_options.size() == 1);
  CHECK(r.title_options[0] == TitleOption{"mp5.option.turbo", false});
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
