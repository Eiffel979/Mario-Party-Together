// rules/titles/mp4.json against Mp4Adapter's catalog (adapters/mp4), when the adapter is built:
// the same boards and minigames, and the same party-eligible set (P2-42).
#include <cstdio>
#include <set>
#include <string>

#include "mpt/mp4/adapter.h"
#include "support.h"

namespace mpt::rules::test {

TEST_CASE("mp4 title rules match the adapter catalog") {
  const TitleRules* mp4 = nullptr;
  for (const TitleRules& t : builtin_title_rules())
    if (t.title == TitleId::mp4) mp4 = &t;
  REQUIRE(mp4 != nullptr);

  std::set<std::string> boards;
  for (std::int32_t v = -1; v < 64; ++v)
    if (std::optional<BoardId> b = mpt::mp4::board_for(v)) boards.insert(b->str());
  std::set<std::string> rule_boards;
  for (const BoardRule& b : mp4->boards) rule_boards.insert(b.id.str());
  CHECK(boards == rule_boards);

  std::set<std::string> minigames;
  for (int n = 0; n < 1000; ++n) {
    char name[16];
    std::snprintf(name, sizeof name, "m%03dDll", n);
    if (std::optional<MinigameId> m = mpt::mp4::minigame_for_overlay(name)) minigames.insert(m->str());
  }
  std::set<std::string> rule_minigames;
  for (const MinigameRule& m : mp4->minigames) {
    rule_minigames.insert(m.id.str());
    CHECK_MESSAGE(m.party_eligible == mpt::mp4::party_eligible(m.id), m.id.str());
  }
  CHECK(minigames == rule_minigames);
}

}  // namespace mpt::rules::test
