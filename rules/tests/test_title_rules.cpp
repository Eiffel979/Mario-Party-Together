// Title rules files: strict parsing, and the built-in set.
#include <algorithm>
#include <filesystem>
#include <set>

#include "support.h"

namespace mpt::rules::test {
namespace {

std::string replace(std::string s, std::string_view from, std::string_view to) {
  const std::size_t at = s.find(from);
  REQUIRE(at != std::string::npos);
  return s.replace(at, from.size(), to);
}

std::string parse_error(const std::string& json) {
  auto parsed = parse_title_rules(json);
  const Result* bad = std::get_if<Result>(&parsed);
  REQUIRE(bad != nullptr);
  return bad->error();
}

}  // namespace

TEST_CASE("synthetic title rules parse") {
  TitleRules t = synthetic_title();
  CHECK(t.title == TitleId::mp5);
  CHECK(t.boards.size() == 4);
  CHECK(t.minigames.size() == 8);
  CHECK(t.capability("board").supported);
  CHECK_FALSE(synthetic_title("mp5", "turns", {"board"}).capability("board").supported);
  CHECK(t.board("mp5.board.east")->unlock_required);
  CHECK_FALSE(t.minigame("mp5.minigame.foxtrot")->excludable);
}

TEST_CASE("title rules are strict") {
  const std::string good = synthetic_title_json();
  CHECK(parse_error(replace(good, R"("frame_rate":60,)", R"("frame_rate":60,"extra":1,)")).find("unknown key") != std::string::npos);
  CHECK(parse_error(replace(good, R"("cpu_difficulty":{"status":"supported","hook":"synthetic hook"})", R"("x":{})"))
            .find("unknown option") != std::string::npos);
  CHECK(parse_error(replace(good, R"(,"cpu_difficulty":{"status":"supported","hook":"synthetic hook"})", ""))
            .find("no row for 'cpu_difficulty'") != std::string::npos);
  CHECK(parse_error(replace(good, R"({"status":"supported","hook":"synthetic hook"})", R"({"status":"supported","reason":"r"})"))
            .find("hook") != std::string::npos);
  CHECK(parse_error(replace(good, "mp5.minigame.alpha", "mp6.minigame.alpha")).find("not a mp5.minigame ID") != std::string::npos);
  CHECK(parse_error(replace(good, "mp5.minigame.bravo", "mp5.minigame.alpha")).find("twice") != std::string::npos);
  CHECK(parse_error(replace(good, R"("type":"2v2")", R"("type":"3v1")")).find("unknown type") != std::string::npos);
  CHECK(parse_error(replace(good, R"("step":5)", R"("step":0)")).find("length") != std::string::npos);
  CHECK(parse_error("[]").size() > 0);
  CHECK(parse_error(replace(good, R"("frame_rate":60,)", R"("frame_rate":60,"unconfirmed":{"owner":"x","fields":["speed"]},)"))
            .find("unknown member") != std::string::npos);
  CHECK(synthetic_title().unconfirmed.empty());
  // Display names: required, non-empty, no control characters.
  CHECK(parse_error(replace(good, R"(,"name":"Alpha Game")", "")).find("needs 'name'") != std::string::npos);
  CHECK(parse_error(replace(good, R"("name":"North Board")", R"("name":"")")).find("name") != std::string::npos);
  CHECK(parse_error(replace(good, R"("name":"North Board")", R"("name":"North
Board")")).find("control") != std::string::npos);
  // Reasons are player text; notes are optional and for developers.
  const std::string off = synthetic_title_json("mp5", "turns", {"items"});
  CHECK(parse_error(replace(off, R"("reason":"synthetic reason")", R"("reason":"")")).find("reason") != std::string::npos);
  auto noted = parse_title_rules(replace(off, R"("reason":"synthetic reason")", R"("reason":"synthetic reason","note":"dev")"));
  REQUIRE(std::holds_alternative<TitleRules>(noted));
  CHECK(std::get<TitleRules>(noted).capability("items").note == "dev");
  CHECK(std::get<TitleRules>(noted).capability("items").reason == "synthetic reason");
}

TEST_CASE("title rules declare their title options") {
  TitleRules t = synthetic_title();
  REQUIRE(t.options.size() == 4);
  CHECK(t.options[0].key == "mp5.option.camera");  // sorted by key
  const TitleOptionRule* dice = t.option("mp5.option.dice");
  REQUIRE(dice != nullptr);
  CHECK(dice->kind == TitleOptionRule::Kind::integer);
  CHECK(dice->min == -3);
  CHECK(dice->max == 3);
  CHECK(t.option("mp5.option.camera")->values == std::vector<std::string>{"near", "far.v2"});
  CHECK(t.option("mp5.option.turbo")->kind == TitleOptionRule::Kind::boolean);
  CHECK(t.option("mp5.option.nitro") == nullptr);

  const std::string good = synthetic_title_json();
  const std::string turbo = R"({"key":"mp5.option.turbo","name":"Turbo","type":"bool","hook":"synthetic hook"})";
  auto with = [&](std::string_view option) { return replace(good, turbo, option); };
  CHECK(parse_error(with(R"({"key":"mp6.option.turbo","name":"T","type":"bool","hook":"h"})")).find("not a mp5.option ID") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.board.turbo","name":"T","type":"bool","hook":"h"})")).find("not a mp5.option ID") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.dice","name":"T","type":"bool","hook":"h"})")).find("twice") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"bool","hook":""})")).find("hook") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"float","hook":"h"})")).find("type") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"bool","min":0,"hook":"h"})")).find("unknown key") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"int","min":2,"max":1,"hook":"h"})")).find("min above max") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"int","min":0,"max":1000000000000000000,"hook":"h"})"))
            .find("18 digits") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"int","min":0,"hook":"h"})")).find("needs 'max'") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"string","values":[],"hook":"h"})")).find("at least one") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"string","values":["A"],"hook":"h"})")).find("[a-z0-9_.]") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"T","type":"string","values":["a","a"],"hook":"h"})")).find("twice") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","type":"bool","hook":"h"})")).find("needs 'name'") != std::string::npos);
  CHECK(parse_error(with(R"({"key":"mp5.option.turbo","name":"","type":"bool","hook":"h"})")).find("name") != std::string::npos);
}

TEST_CASE("the built-in title rules") {
  const std::vector<TitleRules>& all = builtin_title_rules();
  REQUIRE(all.size() == 1);
  const TitleRules& mp4 = all[0];
  CHECK(mp4.title == TitleId::mp4);
  CHECK(mp4.boards.size() == 8);
  CHECK(mp4.minigames.size() == 61);
  CHECK(std::count_if(mp4.minigames.begin(), mp4.minigames.end(), [](const MinigameRule& m) { return m.party_eligible; }) == 46);
  CHECK(std::count_if(mp4.boards.begin(), mp4.boards.end(), [](const BoardRule& b) { return b.party; }) == 6);
  // Phase 2's O7 options are the ones P2-12 hooks; the rest are reported as unsupported.
  for (const char* option : {"board", "turn_count", "starting_coins", "star_cost", "starting_stars", "bonus_stars", "minigame_pool"})
    CHECK_MESSAGE(mp4.capability(option).supported, option);
  for (const char* option : {"rounds", "stars_to_win", "bonus_star_awards", "minigame_time_limit", "items", "spaces", "cpu_difficulty",
                             "per_seat_starting_coins"})
    CHECK_FALSE_MESSAGE(mp4.capability(option).supported, option);
  CHECK(mp4.length.default_value == 20);
  CHECK_FALSE(mp4.capability("cpu_difficulty").supported);
  // Ranges, defaults and pool rules stay marked until runtime-gc-wii confirms them (P2-12).
  CHECK(mp4.unconfirmed_owner.find("runtime-gc-wii") != std::string::npos);
  for (const char* field : {"length", "defaults", "limits", "pool_required_types", "excludable", "unlock_required"})
    CHECK_MESSAGE(std::find(mp4.unconfirmed.begin(), mp4.unconfirmed.end(), field) != mp4.unconfirmed.end(), field);
}

TEST_CASE("every data file in presets/ and titles/ is embedded") {
  std::set<std::string> listed;
  std::string data = MPT_RULES_DATA;
  for (std::size_t start = 0;;) {
    const std::size_t bar = data.find('|', start);
    listed.insert(data.substr(start, bar - start));
    if (bar == std::string::npos) break;
    start = bar + 1;
  }
  namespace fs = std::filesystem;
  for (const char* dir : {"presets", "titles", "schema"}) {
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(MPT_RULES_DIR) / dir)) {
      const std::string rel = std::string(dir) + "/" + e.path().filename().string();
      CHECK_MESSAGE(listed.count(rel) == 1, (rel + " is not listed in MPT_RULES_DATA (rules/CMakeLists.txt)"));
    }
  }
}

}  // namespace mpt::rules::test
