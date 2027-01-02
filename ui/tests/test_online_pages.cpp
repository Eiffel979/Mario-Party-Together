// The words of the online screens, and what they remember. The screens themselves are driven in
// test_online_screens.cpp.

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include "fake_online_room.h"
#include "mpt/ui/model/online_pages.h"
#include "mpt/ui/model/online_settings.h"
#include "mpt/ui/model/online_text.h"
#include "mpt/ui/model/text_entry.h"
#include "mpt/ui/model/ruleset_store.h"
#include "net_words.h"
#include "ruleset_fixture.h"
#include "temp_root.h"

using namespace mpt;
using namespace mpt::ui;

namespace {

std::string all(const OnlineText& t) {
  std::string out = t.heading;
  for (const std::string& line : t.lines) out += " " + line;
  return out;
}

// Every text is there, is its own, and is for players.
void check_texts(const std::vector<std::string>& texts) {
  std::set<std::string> seen;
  for (const std::string& text : texts) {
    INFO(text);
    CHECK_FALSE(text.empty());
    CHECK(seen.insert(text).second);
    CHECK(test::developer_word(text) == "");
    CHECK(text.find("ADR") == std::string::npos);
    CHECK(text.find("mp4") == std::string::npos);
  }
}

template <typename E, typename F>
std::vector<std::string> each(E first, E last, F text) {
  std::vector<std::string> out;
  for (int i = static_cast<int>(first); i <= static_cast<int>(last); ++i) out.push_back(text(static_cast<E>(i)));
  return out;
}

}  // namespace

TEST_CASE("online text: every value of every enum has its own words") {
  const TitleId mp4 = TitleId::mp4;
  check_texts(each(RoomEnd{}, kLastRoomEnd, [&](RoomEnd e) { return all(end_text({.why = e}, mp4)); }));
  for (const std::string& s : each(RoomEnd{}, kLastRoomEnd, [&](RoomEnd e) { return end_text({.why = e}, mp4).lines.empty() ? std::string() : std::string("x"); }))
    CHECK(s == "x");  // a heading alone does not say what to do
  check_texts(each(RowBlock::none, RowBlock::full, [](RowBlock b) { return row_block_text(b); }));
  check_texts(each(RowBlock::other_app_version, RowBlock::full, [&](RowBlock b) { return row_block_help(b, mp4); }));
  check_texts(each(InviteProblem::name_refused, InviteProblem::other, [](InviteProblem p) { return invite_problem_text(p); }));
  check_texts(each(StartProblem::player_failed, StartProblem::called_off, [](StartProblem p) { return all(start_problem_text({.problem = p})); }));
  check_texts(each(GameState::cannot_load, GameState::custom_build, [](GameState g) { return game_state_text(g); }));
  check_texts(each(StartBlock::none, StartBlock::seat_without_controller, [](StartBlock b) { return start_block_text(b); }));
  check_texts(each(ManualPortProblem::port_in_use, ManualPortProblem::address_not_found, [](ManualPortProblem p) { return manual_port_problem_text(p); }));
  check_texts(each(Reach::checking, Reach::unknown, [](Reach r) { return reach_text(r); }));
  check_texts(each(Region::europe, Region::africa, [](Region r) { return region_name(r); }));
  check_texts(each(JoinStep::asking, JoinStep::entering, [](JoinStep s) { return join_step_text(s); }));
}

TEST_CASE("online text: a build that is not identical uses the ruled words and shows both codes") {
  const std::string text = all(end_text({.why = RoomEnd::other_build_files, .difference = {"0123456789ab", "ba9876543210"}}, TitleId::mp4));
  CHECK(text.find("Your MP4 build is not identical to the host's, although both have the same build ID. Install the same Visual Studio update on both "
                  "PCs, restart Mario Party Together, and rebuild MP4 from scratch on both.") != std::string::npos);
  CHECK(text.find("0123456789ab") != std::string::npos);
  CHECK(text.find("ba9876543210") != std::string::npos);
  CHECK(all(end_text({.why = RoomEnd::other_build}, TitleId::mp4)).find("install the same Visual Studio update on both") != std::string::npos);
}

TEST_CASE("online text: a ban names itself only to somebody who was in the room") {
  CHECK(all(end_text({.why = RoomEnd::banned, .was_in_room = true}, TitleId::mp4)).find("banned you") != std::string::npos);
  CHECK(all(end_text({.why = RoomEnd::banned}, TitleId::mp4)).find("ban") == std::string::npos);
}

TEST_CASE("online text: a start that failed names the seats") {
  CHECK(all(start_problem_text({.problem = StartProblem::player_failed, .problem_seats = 0b0110})).find("Player 2") != std::string::npos);
}

TEST_CASE("online passwords are 1 to 32 printable ASCII characters, and the on-screen keys have them all") {
  CHECK(password_characters("aZ 0~!"));
  CHECK_FALSE(password_characters("caf\xC3\xA9"));
  CHECK_FALSE(password_characters("a\tb"));
  TextEntry entry;
  std::set<char> keys{' '};
  const auto add = [&] {
    for (const TextEntry::Key& k : entry.keys())
      if (k.kind == TextEntry::Key::Kind::character) keys.insert(k.label.at(0));
  };
  entry.open("", 10);
  add();
  const auto press = [&](TextEntry::Key::Kind kind) {
    const auto all_keys = entry.keys();
    for (std::size_t i = 0; i < all_keys.size(); ++i)
      if (all_keys[i].kind == kind) return entry.press(i);
  };
  press(TextEntry::Key::Kind::shift);
  add();
  press(TextEntry::Key::Kind::symbols);
  add();
  for (char c = 0x20; c < 0x7F; ++c) CHECK_MESSAGE(keys.contains(c), std::string(1, c));
}

TEST_CASE("online settings: kept as they are, and a damaged file gives the defaults") {
  OnlineSettings s;
  s.name = "Friday \"party\"";
  s.listed = true;
  s.region = Region::asia;
  s.seats_here = 2;
  s.manual_port = 40000;
  s.manual_address = "203.0.113.5";
  s.rebuild = {TitleId::mp4};
  CHECK(OnlineSettings::parse(s.to_json()) == s);
  CHECK(s.to_json().find("password") == std::string::npos);
  for (const char* bad : {"", "[]", "{", "null", R"({"name":5,"listed":"x","region":99,"seats_here":4,"manual_port":-1,"rebuild":["nope",3]})",
                          R"({"seats_here":18446744073709551615,"manual_port":1e99})"})
    CHECK(OnlineSettings::parse(bad) == OnlineSettings{});
  for (const auto& [text, port] : {std::pair{"0", 0}, {"1", 0}, {"1023", 0}, {"1024", 1024}, {"65535", 65535}, {"65536", 0}})
    CHECK(OnlineSettings::parse("{\"manual_port\":" + std::string(text) + "}").manual_port == port);
  CHECK(utf8_length(OnlineSettings::parse("{\"name\":\"" + std::string(500, 'x') + "\"}").name) <= kMaxRoomName);
}

// On a made-up title, because no real one applies rulesets yet.
TEST_CASE("online pages: a ruleset edited under the same id reaches the room, once") {
  namespace fs = std::filesystem;
  const fs::path base = mpt::ui::test::temp_root() / "mpt_ui_online_pages_tests";
  fs::remove_all(base);
  fs::create_directories(base / "rulesets");
  {
    const std::vector<rules::TitleRules> titles = {test::made_up_title("mp5")};
    RulesetStore store(base / "rulesets", base / "choice.json", titles, {}, [](const fs::path& file, std::string_view text) {
      std::ofstream(file, std::ios::binary) << text;
      return Result::success();
    });
    store.set_installed({TitleId::mp5});
    std::string id;
    REQUIRE(store.create(test::parsed(test::file_text("Mine", R"(,"stars":{"cost":20})")), id));
    REQUIRE(store.choose(id));

    struct NoPrompts final : Prompts {
      void prompt(TextPrompt) override {}
      void question(Question) override {}
    } prompts;
    test::FakeOnlineRoom room;
    LauncherFlow flow;
    const input::PortAssigner ports;
    OnlinePages pages(&room, flow, store, prompts, ports, titles,
                      {.open_rulesets = [&] { flow.go(Screen::rulesets); }, .copy = [](const std::string&) {}, .save = [](const std::string&) { return Result::success(); }, .quit = [] {}},
                      {});
    std::uint64_t now = 0;
    const auto pass = [&] {
      for (int i = 0; i < 60; ++i) {
        room.tick();
        pages.update(now += 16'667, false);
      }
    };
    const auto press = [&](const std::string& key) {
      const auto& items = pages.view().items;
      const auto at = std::find_if(items.begin(), items.end(), [&](const OnlinePages::Item& i) { return i.key == key; });
      REQUIRE(at != items.end());
      pages.press(static_cast<std::size_t>(at - items.begin()));
      pass();
    };
    const auto sent = [&] { return std::count(room.calls.begin(), room.calls.end(), "set_ruleset"); };
    const auto visit_rulesets = [&](const auto& change) {
      press("rules");
      REQUIRE(flow.screen() == Screen::rulesets);
      change();
      flow.back();
      pass();
      REQUIRE(flow.screen() == Screen::online_lobby);
    };
    const auto star_cost = [](const rules::Ruleset& r) { return rules::to_json(r).find("\"cost\":25") != std::string::npos; };

    VerifiedDump dump;
    dump.title = TitleId::mp5;
    pages.open(dump);
    pass();
    press("host");
    press("create");
    REQUIRE(flow.screen() == Screen::online_lobby);
    REQUIRE(room.settings.ruleset);
    CHECK_FALSE(star_cost(*room.settings.ruleset));

    visit_rulesets([] {});
    visit_rulesets([&] { store.reload(); });
    CHECK(sent() == 0);

    visit_rulesets([&] { REQUIRE(store.save(id, test::parsed(test::file_text("Mine", R"(,"stars":{"cost":25})")))); });
    REQUIRE(store.chosen());
    CHECK(store.chosen()->id == id);
    CHECK(sent() == 1);
    REQUIRE(room.settings.ruleset);
    CHECK(star_cost(*room.settings.ruleset));
    visit_rulesets([] {});
    CHECK(sent() == 1);

    // The next room gets what the ruleset says now, and nothing twice.
    room.leave();
    pass();
    press("host");
    press("create");
    REQUIRE(flow.screen() == Screen::online_lobby);
    CHECK(star_cost(*room.settings.ruleset));
    visit_rulesets([] {});
    CHECK(sent() == 1);

    visit_rulesets([&] { store.clear_choice(); });
    CHECK(sent() == 2);
    CHECK_FALSE(room.settings.ruleset);
  }
  std::error_code ec;
  fs::remove_all(base, ec);
}
