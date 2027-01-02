// The player's saved rulesets (P2-61): files that may come from anyone, drafts, and saving
// that never loses what was there. Synthetic titles and files.

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "mpt/ui/model/ruleset_store.h"
#include "mpt/ui/model/text_entry.h"
#include "ruleset_fixture.h"
#include "temp_root.h"

using namespace mpt;
using namespace mpt::ui;
using test::file_text;
using test::made_up_title;
using test::parsed;
namespace fs = std::filesystem;
using State = RulesetEntry::State;

namespace {

struct Folder {
  fs::path base = mpt::ui::test::temp_root() / "mpt_ui_ruleset_store_tests";
  fs::path dir = base / "rulesets";
  fs::path choice = base / "choice.json";
  bool fail_writes = false;
  Folder() {
    fs::remove_all(base);
    fs::create_directories(dir);
  }
  ~Folder() {
    std::error_code ec;
    fs::remove_all(base, ec);
  }
  void put(const std::string& name, const std::string& text) const { std::ofstream(dir / name, std::ios::binary) << text; }
  std::string get(const fs::path& file) const {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  }
  std::size_t count() const { return static_cast<std::size_t>(std::distance(fs::directory_iterator(dir), fs::directory_iterator())); }
  RulesetStore store(std::vector<std::string> unsupported = {}) {
    const std::vector<rules::Preset> presets = {{"plain", parsed(file_text("Plain"))},
                                                {"dear", parsed(file_text("Dear Stars", R"(,"stars":{"cost":30})"))}};
    RulesetStore s(dir, choice, {made_up_title("mp5", "turns", unsupported)}, presets, [this](const fs::path& file, std::string_view text) {
      if (fail_writes) return Result::failure("made-up disk error");
      std::ofstream(file, std::ios::binary) << text;
      return Result::success();
    });
    s.set_installed({TitleId::mp5});
    return s;
  }
};

const RulesetEntry& named(const RulesetStore& s, std::string_view name) {
  for (const RulesetEntry& e : s.entries())
    if (e.name() == name) return e;
  FAIL("no ruleset " << name);
  return s.entries().front();
}

}  // namespace

TEST_CASE("the picker lists presets, then the player's own by name, then files it can't read") {
  Folder f;
  f.put("b.json", file_text("zebra"));
  f.put("a.json", file_text("Apple", R"(,"description":"Mine")"));
  f.put("broken.json", "{");
  f.put("notes.txt", "not a ruleset");
  fs::create_directories(f.dir / "folder.json");
  const RulesetStore s = f.store();
  std::vector<std::string> names;
  for (const RulesetEntry& e : s.entries()) names.push_back(e.name());
  CHECK(names == std::vector<std::string>{"Plain", "Dear Stars", "Apple", "zebra", "broken.json"});
  CHECK(s.entries()[0].builtin);
  CHECK_FALSE(s.entries()[2].builtin);
  CHECK(named(s, "broken.json").state == State::unreadable);
}

TEST_CASE("each entry says whether it works with the player's games") {
  Folder f;
  f.put("a.json", file_text("Draft", R"(,"stars":{"cost":1})"));
  RulesetStore s = f.store();
  CHECK(named(s, "Plain").state == State::ready);
  CHECK(named(s, "Draft").state == State::draft);
  CHECK(named(s, "Draft").status == "Draft: 1 problem to fix");
  s.set_installed({});
  CHECK(named(s, "Plain").state == State::needs_game);
  CHECK(named(s, "Plain").status == "Needs Mario Party 5, which is not in your library");
  CHECK(named(s, "Draft").state == State::draft);
}

TEST_CASE("bad files give a readable message and never a crash") {
  Folder f;
  f.put("empty.json", "");
  f.put("binary.json", std::string("\x00\xff\xfe\x01", 4));
  f.put("list.json", "[1,2,3]");
  f.put("deep.json", std::string(5000, '['));
  f.put("huge.json", std::string(rules::kMaxRulesetBytes * 4, ' '));
  f.put("other.json", R"({"format":"something.else","version":1})");
  f.put("newer.json", R"({"format":"mpt.ruleset","version":2,"name":"N","titles":["mp5"]})");
  f.put("cost.json", file_text("Cost", R"(,"stars":{"cost":"lots"})"));
  f.put("lines.json", file_text("Two\\nlines"));
  f.put("long.json", file_text(std::string(49, 'x')));
  const RulesetStore s = f.store();
  std::size_t bad = 0;
  for (const RulesetEntry& e : s.entries()) {
    if (e.builtin) continue;
    INFO(e.name() << ": " << e.problem);
    CHECK(e.state == State::unreadable);
    CHECK(e.problem.size() > 20);
    CHECK(e.problem.size() < 400);
    ++bad;
  }
  CHECK(bad == 10);
  CHECK(named(s, "empty.json").problem == "This is not a ruleset file, or it is damaged.");
  CHECK(named(s, "huge.json").problem == "This file is too big to be a ruleset.");
  CHECK(named(s, "other.json").problem == "This is not a ruleset file.");
  CHECK(named(s, "newer.json").problem == "This ruleset was made for another version of Mario Party Together.");
  CHECK(named(s, "cost.json").problem.find("Star cost") != std::string::npos);
}

TEST_CASE("saving, copying, renaming and deleting") {
  Folder f;
  RulesetStore s = f.store();
  rules::Ruleset r = parsed(file_text("  My cup  ", R"(,"stars":{"cost":20})"));
  std::string id;
  REQUIRE(s.create(r, id).ok());
  CHECK(id == "file:my_cup.json");
  CHECK(s.find(id)->name() == "My cup");
  CHECK(f.store().find(id)->ruleset->star_cost == 20);  // read back from the disk

  r.name = "MY CUP";
  std::string other;
  const Result taken = s.create(r, other);
  CHECK_FALSE(taken.ok());
  CHECK(taken.error().find("already") != std::string::npos);
  CHECK(s.free_name("My cup") == "My cup 2");
  r.name = "My cup!";  // another name, the same file name
  REQUIRE(s.create(r, other).ok());
  CHECK(other == "file:my_cup_2.json");

  CHECK_FALSE(s.rename(id, "   ").ok());
  CHECK_FALSE(s.rename(id, "Plain").ok());  // a preset has it
  REQUIRE(s.rename(id, "Winter cup").ok());
  CHECK(s.find(id)->name() == "Winter cup");  // the same ruleset
  CHECK(parsed(f.get(f.dir / "my_cup.json")).name == "Winter cup");

  REQUIRE(s.remove(id).ok());
  CHECK(s.find(id) == nullptr);
  CHECK_FALSE(fs::exists(f.dir / "my_cup.json"));
  CHECK(f.count() == 1);
}

TEST_CASE("names of any script, of full length, and device names make usable files") {
  Folder f;
  RulesetStore s = f.store();
  std::string accents;
  for (std::size_t i = 0; i < kMaxRulesetName; ++i) accents += "\xC3\xA9";
  for (const std::string& name : {accents, std::string("CON"), std::string("com1"), std::string("../../up"), std::string("a\\\"b<b>&lt;")}) {
    rules::Ruleset r = parsed(file_text("x"));
    r.name = name;
    std::string id;
    INFO(name);
    REQUIRE(s.create(r, id).ok());
    CHECK(s.find(id)->name() == name);
    CHECK(s.find(id)->file.parent_path() == f.dir);
    CHECK(f.store().find(id)->name() == name);
  }
  CHECK(s.find("file:ruleset_con.json"));
  CHECK(utf8_length(s.free_name(accents)) <= kMaxRulesetName);
  CHECK_FALSE(s.name_problem(accents + "x").empty());
}

TEST_CASE("presets are read-only") {
  Folder f;
  RulesetStore s = f.store();
  const std::string id = s.entries()[0].id;
  CHECK_FALSE(s.save(id, *s.entries()[1].ruleset).ok());
  CHECK_FALSE(s.rename(id, "Other").ok());
  CHECK_FALSE(s.remove(id).ok());
  CHECK(s.entries()[0].name() == "Plain");
  CHECK(f.count() == 0);
}

TEST_CASE("a failed write keeps the old ruleset, on disk and in the list") {
  Folder f;
  const std::string text = file_text("Keep me", R"(,"stars":{"cost":20})");
  f.put("keep.json", text);
  RulesetStore s = f.store();
  f.fail_writes = true;
  rules::Ruleset changed = *s.find("file:keep.json")->ruleset;
  changed.star_cost = 30;
  const Result saved = s.save("file:keep.json", changed);
  CHECK_FALSE(saved.ok());
  CHECK(saved.error().find("could not be saved") != std::string::npos);
  CHECK(saved.error().find(f.dir.string()) == std::string::npos);  // no paths in messages
  CHECK(s.find("file:keep.json")->ruleset->star_cost == 20);
  CHECK(f.get(f.dir / "keep.json") == text);
  std::string id;
  CHECK_FALSE(s.create(parsed(file_text("New")), id).ok());
  CHECK(s.entries().size() == 3);
}

TEST_CASE("what could not be read back is not written") {
  Folder f;
  f.put("keep.json", file_text("Keep me"));
  RulesetStore s = f.store();
  rules::Ruleset bad = *s.find("file:keep.json")->ruleset;
  bad.boards.emplace();  // no board in the pool: the format does not allow it
  CHECK_FALSE(s.save("file:keep.json", bad).ok());
  bad = *s.find("file:keep.json")->ruleset;
  bad.description = "\xff\xfe";  // not UTF-8
  CHECK_FALSE(s.save("file:keep.json", bad).ok());
  CHECK(f.get(f.dir / "keep.json") == file_text("Keep me"));
}

TEST_CASE("a draft can be saved and opened again, but not used for a room") {
  Folder f;
  RulesetStore s = f.store({"minigame_time_limit"});
  std::string id;
  REQUIRE(s.create(parsed(file_text("Rough", R"(,"minigame_time_limit_seconds":30)")), id).ok());
  CHECK(f.store({"minigame_time_limit"}).find(id)->state == State::draft);
  const Result chosen = s.choose(id);
  CHECK_FALSE(chosen.ok());
  CHECK(chosen.error().find("draft") != std::string::npos);
  CHECK_FALSE(s.chosen());
}

TEST_CASE("the ruleset for a room follows the list") {
  Folder f;
  RulesetStore s = f.store();
  const RulesetChoice& room = s;  // all that P2-60 sees
  std::string id;
  REQUIRE(s.create(parsed(file_text("Mine")), id).ok());
  CHECK_FALSE(room.chosen());
  REQUIRE(s.choose(id).ok());
  REQUIRE(room.chosen());
  CHECK(room.chosen()->ruleset.name == "Mine");

  rules::Ruleset r = *s.find(id)->ruleset;
  r.star_cost = 20;
  REQUIRE(s.save(id, r).ok());
  CHECK(room.chosen()->ruleset.star_cost == 20);  // the saved version, not a stale copy
  r.star_cost = 1;
  REQUIRE(s.save(id, r).ok());
  CHECK_FALSE(room.chosen());  // a draft now
  r.star_cost = 20;
  REQUIRE(s.save(id, r).ok());
  CHECK(room.chosen());
  s.set_installed({});
  CHECK_FALSE(room.chosen());
  CHECK_FALSE(s.choose(id).ok());
  s.set_installed({TitleId::mp5});
  REQUIRE(s.remove(id).ok());
  CHECK_FALSE(room.chosen());
  REQUIRE(s.create(parsed(file_text("Mine")), id).ok());  // the same file name again
  CHECK_FALSE(room.chosen());
  CHECK_FALSE(s.choose("file:gone.json").ok());
}

TEST_CASE("the choice for the next room is kept across restarts") {
  Folder f;
  std::string id;
  {
    RulesetStore s = f.store();
    CHECK(s.problem().empty());
    REQUIRE(s.create(parsed(file_text("Mine")), id).ok());
    REQUIRE(s.choose(id).ok());
    CHECK(s.choice_kept());
    REQUIRE(s.rename(id, "Mine too").ok());
  }
  {
    const RulesetStore s = f.store();
    REQUIRE(s.chosen());
    CHECK(s.chosen()->ruleset.name == "Mine too");
    CHECK(s.problem().empty());
    CHECK(f.count() == 1);  // the choice is not among the rulesets
  }
  // Every way to lose it: nothing is chosen, and the reason names the ruleset.
  const std::string lost = "\"Mine too\" was chosen for your next room, but ";
  f.put("mine.json", file_text("Mine too", R"(,"stars":{"cost":1})"));
  CHECK_FALSE(f.store().chosen());
  CHECK(f.store().problem() == lost + "it now has problems to fix. No ruleset is chosen.");
  f.put("mine.json", "{");
  CHECK_FALSE(f.store().chosen());
  CHECK(f.store().problem() == lost + "its file can't be read any more. No ruleset is chosen.");
  fs::remove(f.dir / "mine.json");
  CHECK_FALSE(f.store().chosen());
  CHECK(f.store().problem() == lost + "its file is gone. No ruleset is chosen.");

  RulesetStore s = f.store();
  REQUIRE(s.create(parsed(file_text("Mine")), id).ok());  // the same file name, another ruleset
  CHECK_FALSE(s.chosen());
  CHECK(s.problem().empty());
  REQUIRE(s.choose("preset:dear").ok());
  CHECK(f.store().chosen()->id == "preset:dear");
  s.set_installed({});
  CHECK(s.problem() == "\"Dear Stars\" was chosen for your next room, but it needs a game that is not in your library. No ruleset is chosen.");
  s.set_installed({TitleId::mp5});
  REQUIRE(s.choose(id).ok());
  REQUIRE(s.remove(id).ok());
  CHECK_FALSE(f.store().chosen());
  CHECK(f.store().problem().empty());  // the player deleted it on purpose
}

TEST_CASE("a choice file that is damaged, or can't be written") {
  Folder f;
  for (const std::string& text : {std::string("{"), std::string("[]"), std::string(100000, '['), std::string(R"({"format":"mpt.ruleset_choice","id":5})"),
                                  std::string(R"({"format":"other","id":"preset:plain"})")}) {
    std::ofstream(f.choice, std::ios::binary) << text;
    RulesetStore s = f.store();
    CHECK_FALSE(s.chosen());
    CHECK(s.problem() == "The ruleset chosen for your next room could not be read back. No ruleset is chosen.");
    REQUIRE(s.choose("preset:plain").ok());
    CHECK(s.problem().empty());
  }
  // An ID is only compared with the list: a path in it leads nowhere.
  std::ofstream(f.choice, std::ios::binary) << R"({"format":"mpt.ruleset_choice","id":"file:../choice.json","name":"X"})";
  CHECK_FALSE(f.store().chosen());

  fs::remove(f.choice);
  RulesetStore s = f.store();
  f.fail_writes = true;
  REQUIRE(s.choose("preset:plain").ok());  // still good for this session
  CHECK(s.chosen());
  CHECK_FALSE(s.choice_kept());
  CHECK_FALSE(f.store().chosen());
}

TEST_CASE("the target for the file manager is the folder itself") {
  const std::string target = folder_target(mpt::ui::test::temp_root() / "a b%" / "rulesets");
#ifdef _WIN32
  CHECK(target.ends_with("\\a b%\\rulesets\\"));
#else
  CHECK(target.starts_with("file:///"));
  CHECK(target.ends_with("/a%20b%25/rulesets/"));
#endif
}

TEST_CASE("adding a shared file copies it under a free name, and refuses a bad one") {
  Folder f;
  RulesetStore s = f.store();
  const fs::path outside = mpt::ui::test::temp_root() / "mpt_ui_ruleset_shared.json";
  std::ofstream(outside, std::ios::binary) << file_text("Plain", R"(,"stars":{"cost":20})");
  std::string id;
  REQUIRE(s.import_file(outside, id).ok());
  CHECK(s.find(id)->name() == "Plain 2");
  CHECK(s.find(id)->ruleset->star_cost == 20);
  std::ofstream(outside, std::ios::binary) << "nonsense";
  const Result bad = s.import_file(outside, id);
  CHECK_FALSE(bad.ok());
  CHECK(bad.error().find("not a ruleset file") != std::string::npos);
  fs::remove(outside);
  CHECK_FALSE(s.import_file(outside, id).ok());  // gone
  CHECK(f.count() == 1);
}

TEST_CASE("a file changed outside is not overwritten by a save") {
  Folder f;
  f.put("mine.json", file_text("Mine"));
  RulesetStore s = f.store();
  rules::Ruleset r = *s.find("file:mine.json")->ruleset;
  r.star_cost = 20;
  // The same length and, within its precision, the same time of change: only the bytes tell.
  f.put("mine.json", file_text("Nine"));
  CHECK_FALSE(s.save("file:mine.json", r).ok());
  CHECK(f.get(f.dir / "mine.json") == file_text("Nine"));
  s.reload();
  REQUIRE(s.save("file:mine.json", r).ok());
  REQUIRE(s.save("file:mine.json", r).ok());  // its own write is not a change from outside
  fs::remove(f.dir / "mine.json");
  REQUIRE(s.save("file:mine.json", r).ok());  // deleted: written again
  CHECK(parsed(f.get(f.dir / "mine.json")).star_cost == 20);
}

TEST_CASE("a rename keeps what the file holds now") {
  Folder f;
  f.put("mine.json", file_text("Mine"));
  RulesetStore s = f.store();
  f.put("mine.json", file_text("Mine", R"(,"stars":{"cost":30})"));
  REQUIRE(s.rename("file:mine.json", "Ours").ok());
  CHECK(parsed(f.get(f.dir / "mine.json")).star_cost == 30);
  CHECK(s.find("file:mine.json")->ruleset->star_cost == 30);
  f.put("mine.json", "{");
  CHECK_FALSE(s.rename("file:mine.json", "Other").ok());
  CHECK(f.get(f.dir / "mine.json") == "{");
  REQUIRE(s.find("file:mine.json"));
  CHECK(s.find("file:mine.json")->state == State::unreadable);  // the list was read again
  fs::remove(f.dir / "mine.json");
  f.put("mine.json", file_text("Mine"));
  s.reload();
  fs::remove(f.dir / "mine.json");
  CHECK_FALSE(s.rename("file:mine.json", "Other").ok());
  CHECK(f.count() == 0);
  CHECK_FALSE(s.find("file:mine.json"));
}

TEST_CASE("a file changed outside is not deleted unseen") {
  Folder f;
  f.put("mine.json", file_text("Mine"));
  f.put("bad.json", "{");
  RulesetStore s = f.store();
  f.put("mine.json", file_text("Theirs"));
  CHECK_FALSE(s.remove("file:mine.json").ok());
  CHECK(fs::exists(f.dir / "mine.json"));
  s.reload();
  CHECK(s.remove("file:mine.json").ok());
  CHECK(s.remove("file:bad.json").ok());
  CHECK(f.count() == 0);
}

TEST_CASE("a new ruleset takes no existing file, and its entry replaces a stale one") {
  Folder f;
  f.put("mine.json", file_text("Mine"));
  RulesetStore s = f.store();
  fs::remove(f.dir / "mine.json");
  std::string id;
  REQUIRE(s.create(parsed(file_text("Mine!")), id).ok());  // the same file name
  CHECK(id == "file:mine.json");
  CHECK(std::count_if(s.entries().begin(), s.entries().end(), [&](const RulesetEntry& e) { return e.id == id; }) == 1);
  CHECK(s.find(id)->name() == "Mine!");
  f.put("cup.json", file_text("Put there meanwhile"));
  REQUIRE(s.create(parsed(file_text("Cup")), id).ok());
  CHECK(id == "file:cup_2.json");
  CHECK(f.get(f.dir / "cup.json") == file_text("Put there meanwhile"));
}

TEST_CASE("names nobody can see") {
  Folder f;
  const std::string blank = "\xE2\x80\x8B\xE2\x80\xAE\xE3\x85\xA4";
  f.put("blank.json", file_text(blank));
  RulesetStore s = f.store();
  CHECK(s.find("file:blank.json")->name() == "blank.json");
  CHECK_FALSE(s.name_problem(blank).empty());
  CHECK_FALSE(s.name_problem("Pl\xE2\x80\x8B" "ain").empty());  // looks like the preset "Plain"
}

#ifdef _WIN32
TEST_CASE("file names that are not valid Unicode are skipped, and refused from elsewhere") {
  Folder f;
  f.put("mine.json", file_text("Mine"));
  std::ofstream(f.dir / L"bad\xD800.json", std::ios::binary) << file_text("Bad");
  std::ofstream(f.dir / L"bad.\xD800", std::ios::binary) << "x";
  RulesetStore s = f.store();
  CHECK(s.entries().size() == 3);
  std::string id;
  const Result added = s.import_file(f.dir / L"bad\xD800.json", id);
  CHECK_FALSE(added.ok());
  CHECK(added.error().find("was not added.") != std::string::npos);
  CHECK(folder_target(f.dir / L"\xD800").empty());
}
#endif
