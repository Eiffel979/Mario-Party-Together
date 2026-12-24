#pragma once

// A made-up title for the ruleset tests, so nothing in them depends on a real one: other
// ranges, a party counted in rounds when asked, title options of each type, and options it
// cannot honour with a reason of its own.

#include <doctest/doctest.h>

#include <algorithm>
#include <ostream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "mpt/rules/title_rules.h"

namespace mpt::ui::test {

inline rules::TitleRules made_up_title(std::string_view title = "mp5", std::string_view unit = "turns",
                                       const std::vector<std::string>& unsupported = {}) {
  std::string caps;
  for (std::string_view option : rules::kRuleOptions) {
    const bool off = std::find(unsupported.begin(), unsupported.end(), option) != unsupported.end();
    caps += (caps.empty() ? "\"" : ",\"") + std::string(option) + "\":" +
            (off ? R"({"status":"unsupported","reason":"The made-up reason for )" + std::string(option) + R"(.","note":"DEVNOTE )" + std::string(option) + "\"}"
                 : std::string(R"({"status":"supported","hook":"DEVNOTE hook"})"));
  }
  const std::string t(title);
  const std::string json = R"({"format":"mpt.title_rules","version":1,"title":")" + t + R"(","frame_rate":60,
    "length":{"unit":")" + std::string(unit) + R"(","min":6,"max":30,"step":3,"default":12},
    "defaults":{"starting_coins":7,"star_cost":15,"starting_stars":1,"bonus_stars":false},
    "limits":{"starting_coins":{"min":0,"max":50},"star_cost":{"min":5,"max":40},"starting_stars":{"min":0,"max":4}},
    "bonus_star_awards":["most_coins","lucky"],
    "pool_required_types":["4p","1v3"],
    "capabilities":{)" + caps + R"(},
    "boards":[{"id":")" + t + R"(.board.north_pier","name":"North Pier","party":true},{"id":")" + t + R"(.board.south_pier","name":"Sailor's South Pier","party":true,"unlock_required":true},
              {"id":")" + t + R"(.board.practice","name":"Practice","party":false}],
    "minigames":[
      {"id":")" + t + R"(.minigame.alpha","name":"Alpha!","type":"4p","party_eligible":true,"tags":["quick"]},
      {"id":")" + t + R"(.minigame.bravo","name":"Bravo","type":"4p","party_eligible":true,"tags":["mash"]},
      {"id":")" + t + R"(.minigame.charlie","name":"Charlie","type":"1v3","party_eligible":true,"tags":["mash"]},
      {"id":")" + t + R"(.minigame.delta","name":"Delta","type":"special","party_eligible":true,"tags":[],"excludable":false},
      {"id":")" + t + R"(.minigame.golf","name":"Golf","type":"special","party_eligible":false,"tags":["solo"]}
    ],
    "options":[
      {"key":")" + t + R"(.option.turbo_dice","name":"Turbo-Dice","type":"bool","hook":"DEVNOTE hook"},
      {"key":")" + t + R"(.option.wind","name":"Wind","type":"int","min":-3,"max":3,"hook":"DEVNOTE hook"},
      {"key":")" + t + R"(.option.camera","name":"Camera","type":"string","values":["near","far"],"hook":"DEVNOTE hook"}
    ]})";
  auto parsed = rules::parse_title_rules(json);
  if (const Result* bad = std::get_if<Result>(&parsed)) FAIL(bad->error());
  return std::get<rules::TitleRules>(parsed);
}

inline std::string file_text(std::string_view name, std::string_view extra = "", std::string_view titles = R"(["mp5"])") {
  return R"({"format":"mpt.ruleset","version":1,"name":")" + std::string(name) + R"(","titles":)" + std::string(titles) +
         std::string(extra) + "}";
}

inline rules::Ruleset parsed(std::string_view text) {
  rules::ParseOutcome out = rules::parse_ruleset(text);
  for (const rules::Diagnostic& d : out.diagnostics) INFO(rules::to_string(d));
  REQUIRE(out.ruleset);
  return *out.ruleset;
}

}  // namespace mpt::ui::test
