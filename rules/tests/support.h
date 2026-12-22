// Synthetic title rules and helpers for the rules/ tests. The content IDs here are made up
// ("mp5.minigame.alpha"); no test reads game data.
#pragma once

#include <doctest/doctest.h>

#include <ostream>

#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/ruleset.h"
#include "mpt/rules/diagnostic.h"
#include "mpt/rules/resolve.h"
#include "mpt/rules/ruleset.h"
#include "mpt/rules/title_rules.h"

namespace mpt::rules::test {

// A made-up title: four boards (one not for parties), eight minigames, three title options (one of
// each type), every option supported except the ones `unsupported` names.
inline std::string synthetic_title_json(std::string_view title = "mp5", std::string_view unit = "turns",
                                        const std::vector<std::string>& unsupported = {}) {
  std::string caps;
  for (std::string_view option : kRuleOptions) {
    bool off = false;
    for (const std::string& u : unsupported) off = off || u == option;
    if (!caps.empty()) caps += ",";
    caps += "\"" + std::string(option) + "\":" +
            (off ? R"({"status":"unsupported","reason":"synthetic reason"})" : R"({"status":"supported","hook":"synthetic hook"})");
  }
  const std::string t(title);
  return R"({"format":"mpt.title_rules","version":1,"title":")" + t + R"(","frame_rate":60,
    "length":{"unit":")" + std::string(unit) + R"(","min":5,"max":40,"step":5,"default":20},
    "defaults":{"starting_coins":10,"star_cost":20,"starting_stars":0,"bonus_stars":true},
    "limits":{"starting_coins":{"min":0,"max":500},"star_cost":{"min":5,"max":100},"starting_stars":{"min":0,"max":9}},
    "bonus_star_awards":["most_coins","most_wins","lucky"],
    "pool_required_types":["4p","1v3"],
    "capabilities":{)" + caps + R"(},
    "boards":[{"id":")" + t + R"(.board.north","name":"North Board","party":true},{"id":")" + t + R"(.board.south","name":"South Board","party":true},
              {"id":")" + t + R"(.board.east","name":"East Board","party":true,"unlock_required":true},{"id":")" + t + R"(.board.practice","name":"Practice Board","party":false}],
    "minigames":[
      {"id":")" + t + R"(.minigame.alpha","name":"Alpha Game","type":"4p","party_eligible":true,"tags":["quick"]},
      {"id":")" + t + R"(.minigame.bravo","name":"Bravo Game","type":"4p","party_eligible":true,"tags":["mash"]},
      {"id":")" + t + R"(.minigame.charlie","name":"Charlie Game","type":"1v3","party_eligible":true,"tags":[]},
      {"id":")" + t + R"(.minigame.delta","name":"Delta Game","type":"1v3","party_eligible":true,"tags":["mash","quick"]},
      {"id":")" + t + R"(.minigame.echo","name":"Echo Game","type":"2v2","party_eligible":true,"tags":[]},
      {"id":")" + t + R"(.minigame.foxtrot","name":"Foxtrot Game","type":"special","party_eligible":true,"tags":[],"excludable":false},
      {"id":")" + t + R"(.minigame.golf","name":"Golf Game","type":"special","party_eligible":false,"tags":["solo"]},
      {"id":")" + t + R"(.minigame.hotel","name":"Hotel Game","type":"battle","party_eligible":true,"tags":[]}
    ],
    "options":[
      {"key":")" + t + R"(.option.turbo","name":"Turbo","type":"bool","hook":"synthetic hook"},
      {"key":")" + t + R"(.option.offset","name":"Offset","type":"int","min":-999999999999999999,"max":999999999999999999,"hook":"synthetic hook"},
      {"key":")" + t + R"(.option.dice","name":"Dice","type":"int","min":-3,"max":3,"hook":"synthetic hook"},
      {"key":")" + t + R"(.option.camera","name":"Camera","type":"string","values":["near","far.v2"],"hook":"synthetic hook"}
    ]})";
}

inline TitleRules synthetic_title(std::string_view title = "mp5", std::string_view unit = "turns",
                                  const std::vector<std::string>& unsupported = {}) {
  auto parsed = parse_title_rules(synthetic_title_json(title, unit, unsupported));
  if (auto* bad = std::get_if<Result>(&parsed)) FAIL(bad->error());
  return std::get<TitleRules>(parsed);
}

inline Ruleset parse_ok(std::string_view json) {
  ParseOutcome out = parse_ruleset(json);
  for (const Diagnostic& d : out.diagnostics) INFO(to_string(d));
  REQUIRE(out.ruleset.has_value());
  return *out.ruleset;
}

// A minimal valid ruleset file for `title` with `extra` members appended (",\"x\":1").
inline std::string ruleset_json(std::string_view extra = "", std::string_view titles = R"(["mp5"])") {
  return R"({"format":"mpt.ruleset","version":1,"name":"Test","titles":)" + std::string(titles) + std::string(extra) + "}";
}

inline bool has_code(const Diagnostics& d, std::string_view code, std::string_view path = {}) {
  for (const Diagnostic& x : d)
    if (x.code == code && (path.empty() || x.path == path)) return true;
  return false;
}

inline bool same(const TitledRuleset& a, const TitledRuleset& b) {
  return a == b;
}

// ADR 0016 ruling D-1: every resolver output encodes, and decoding gives back the same value.
inline void check_round_trip(const TitledRuleset& r) {
  std::variant<std::string, Result> bytes = encode_canonical_ruleset(r);
  if (const Result* bad = std::get_if<Result>(&bytes)) FAIL("encode refused a resolver output: " << bad->error());
  std::variant<TitledRuleset, Result> back = decode_canonical_ruleset(std::get<std::string>(bytes));
  if (const Result* bad = std::get_if<Result>(&back)) FAIL("decode refused an encoding: " << bad->error());
  CHECK(same(std::get<TitledRuleset>(back), r));
}

inline std::string dump(const Diagnostics& d) {
  std::string s;
  for (const Diagnostic& x : d) s += to_string(x) + "\n";
  return s;
}

}  // namespace mpt::rules::test
