// The ruleset screens (P2-61) in the real launcher: the documents, driven by keyboard and by
// one gamepad, on the dummy video driver. The rules behind them are tested in
// test_ruleset_editor.cpp and test_ruleset_store.cpp.
//
// For a look at the design: MPT_UI_SHOTS=<folder> writes <folder>/<state>.bmp at 1280x720.

#include <doctest/doctest.h>

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

#include "focus_rml.h"
#include "mpt/input/sdl_input.h"
#include "mpt/rules/title_rules.h"
#include "mpt/ui/launcher.h"
#include "mpt/ui/model/ruleset_store.h"
#include "overlay.h"
#include "temp_root.h"
#include "ui_host.h"

using namespace mpt;
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kTickNs = 16'666'667;

class NoCommands final : public shell::IShellCommands {
 public:
  void requestStart(const shell::StartRequest&) override {}
  void requestPause() override {}
  void requestResume() override {}
  void requestStop() override {}
  void requestQuit() override {}
};

std::string file_text(const std::string& name, const std::string& extra = "") {
  return R"({"format":"mpt.ruleset","version":1,"name":")" + name + R"(","titles":["mp4"])" + extra + "}";
}

// The launcher with MP4 in the library (a made-up path and hash: nothing reads the file).
struct App {
  SDL_Window* window = nullptr;
  SDL_Renderer* renderer = nullptr;
  std::unique_ptr<input::SdlInput> input;
  NoCommands commands;
  fs::path user_dir = mpt::ui::test::temp_root() / "mpt_ui_ruleset_screens_tests";
  std::unique_ptr<shell::IOverlay> overlay;
  std::uint64_t tick = 0;
  std::vector<std::string> opened;  // folders handed to the (replaced) file manager
  bool can_open = true;

  explicit App(bool with_game = true, const std::vector<std::pair<std::string, std::string>>& files = {}) {
    // Screenshots use the real renderer, as a player sees it, on a window that stays hidden.
    if (!SDL_getenv("MPT_UI_SHOTS")) {
      SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
      SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    }
    REQUIRE(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD));
    REQUIRE(SDL_CreateWindowAndRenderer("ruleset ui test", 1280, 720, SDL_WINDOW_HIDDEN, &window, &renderer));
    input = std::make_unique<input::SdlInput>();
    fs::remove_all(user_dir);
    fs::create_directories(user_dir / "rulesets");
    if (with_game) {
      std::ofstream(user_dir / "library.json", std::ios::binary)
          << R"({"format":"mpt.library","version":1,"titles":[{"title":"mp4","region":"USA","revision":"Rev 0","sha256":")"
          << std::string(64, 'a') << R"(","path":"made-up.iso"}]})";
    }
    for (const auto& [name, text] : files) std::ofstream(rulesets() / name, std::ios::binary) << text;
    shell::UiHost host;
    host.commands = &commands;
    host.window = window;
    host.ports = &input->ports();
    host.titles = {TitleId::mp4};
    host.user_dir = user_dir;
    host.cache_dir = user_dir / "cache";
    host.status = [] { return shell::SessionStatus{}; };
    start(host);
    launch = host;
  }
  shell::UiHost launch;
  void start(const shell::UiHost& host) {
    ui::LauncherOptions options;
    options.asset_root = fs::path(MPT_UI_SOURCE_DIR);
    options.open_folder = [this](const std::string& target) {
      opened.push_back(target);
      return can_open;
    };
    overlay = ui::make_launcher(host, options);
    REQUIRE(overlay);
    frames(3);
  }
  void restart() {
    overlay.reset();
    start(launch);
  }
  ~App() {
    overlay.reset();
    input.reset();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    std::error_code ec;
    fs::remove_all(user_dir, ec);
  }

  fs::path rulesets() const { return user_dir / "rulesets"; }
  std::string saved(const std::string& name) const {
    std::ifstream in(rulesets() / name, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
  }

  void put(const std::string& name, const std::string& text) const { std::ofstream(rulesets() / name, std::ios::binary) << text; }
  void window_focus() {
    SDL_Event e{};
    e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    send(e);
  }
  void drop(const std::string& path) {
    SDL_Event e{};
    e.type = SDL_EVENT_DROP_FILE;
    e.drop.data = path.c_str();
    send(e);
  }

  void frames(int n = 2) {
    for (int i = 0; i < n; ++i) overlay->update(tick++ * kTickNs);
  }
  void send(const SDL_Event& e) {
    overlay->handleEvent(e);
    frames();
    check_no_notes();
  }
  // Nothing written for developers may be on any screen, after any step of any test here.
  void check_no_notes() const {
    static const std::vector<std::string> kNotes = [] {
      std::vector<std::string> out = {"P2-", "ADR", "Phase 2", "phase-2", "hook"};
      // Without the first letter, which a sentence would turn into a capital.
      const auto add = [&](const std::string& note) {
        if (note.size() > 1) out.push_back(note.substr(1));
      };
      for (const rules::TitleRules& t : rules::builtin_title_rules()) {
        for (const auto& [option, c] : t.capabilities) add(c.note);
        for (const rules::TitleOptionRule& o : t.options) add(o.hook);
      }
      return out;
    }();
    REQUIRE(kNotes.size() > 10);
    const std::string now = text();
    for (const std::string& note : kNotes) {
      if (now.find(note) == std::string::npos) continue;
      INFO(title() << " shows: " << note);
      FAIL_CHECK("developer text on screen");
    }
  }
  void pad_event(SDL_GamepadButton button, bool down) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.which = 77;
    e.gbutton.button = static_cast<Uint8>(button);
    e.gbutton.down = down;
    send(e);
  }
  void pad(SDL_GamepadButton button) {
    pad_event(button, true);
    pad_event(button, false);
  }
  void key(SDL_Keycode code, SDL_Keymod mod = SDL_KMOD_NONE) {
    SDL_Event e{};
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.key = code;
    e.key.mod = mod;
    e.key.down = true;
    send(e);
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    send(e);
  }
  void type(const char* text) {
    SDL_Event e{};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = text;
    send(e);
  }
  void click(Rml::Element* el) {
    REQUIRE(el);
    const Rml::Vector2f at = el->GetAbsoluteOffset(Rml::BoxArea::Border) + el->GetBox().GetSize(Rml::BoxArea::Border) * 0.5f;
    SDL_Event e{};
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.x = at.x;
    e.motion.y = at.y;
    send(e);
    e = {};
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    e.button.button = SDL_BUTTON_LEFT;
    send(e);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP;
    send(e);
  }

  Rml::ElementDocument* doc() const {
    Rml::Context* context = Rml::GetContext("launcher");
    for (int i = 0; i < context->GetNumDocuments(); ++i)
      if (context->GetDocument(i)->IsVisible()) return context->GetDocument(i);
    FAIL("no document is shown");
    return nullptr;
  }
  std::string title() const { return doc()->GetTitle(); }

  // The text a player can see in `el`: visible text elements only, entities decoded.
  static void gather(Rml::Element* el, std::string& out) {
    for (int i = 0; i < el->GetNumChildren(); ++i) {
      Rml::Element* child = el->GetChild(i);
      if (!child->IsVisible()) continue;
      if (auto* text = rmlui_dynamic_cast<Rml::ElementText*>(child)) {
        out += Rml::StringUtilities::DecodeRml(text->GetText());
      } else {
        gather(child, out);
        out += "\n";
      }
    }
  }
  std::string text() const {
    std::string out;
    gather(doc(), out);
    return out;
  }
  bool shows(const std::string& needle) const { return text().find(needle) != std::string::npos; }
  Rml::Element* focus() const { return Rml::GetContext("launcher")->GetFocusElement(); }
  std::string focused() const {
    std::string out;
    if (focus()) gather(focus(), out);
    return out;
  }
  bool on(const std::string& needle) const { return focused().find(needle) != std::string::npos; }

  // Steps the focus with the D-pad until it is on `needle`.
  void go(SDL_GamepadButton dir, const std::string& needle) {
    for (int i = 0; i < 250 && !on(needle); ++i) pad(dir);
    INFO("focused: " << focused());
    REQUIRE(on(needle));
  }
  void key_to(SDL_Keycode code, const std::string& needle) {
    for (int i = 0; i < 120 && !on(needle); ++i) key(code);
    INFO("focused: " << focused());
    REQUIRE(on(needle));
  }
  void down_to(const std::string& needle) { go(SDL_GAMEPAD_BUTTON_DPAD_DOWN, needle); }
  void up_to(const std::string& needle) { go(SDL_GAMEPAD_BUTTON_DPAD_UP, needle); }
  void confirm() { pad(SDL_GAMEPAD_BUTTON_SOUTH); }

  void open_picker() {
    REQUIRE(title() == "Library");
    down_to("Add game dump");
    go(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, "Rulesets");
    confirm();
    REQUIRE(title() == "Rulesets");
  }
  void open_ruleset(const std::string& name) {
    down_to(name);
    confirm();
    REQUIRE(title() == "Ruleset");
  }

  void check_all_reachable() const {
    const ui::FocusTargets found = ui::collect_focus_targets(doc());
    REQUIRE_FALSE(found.targets.empty());
    for (std::size_t i = 0; i < found.targets.size(); ++i) {
      INFO(title() << ", from target " << i << ": " << found.elements[i]->GetInnerRML());
      CHECK(ui::count_reachable(found.targets, i) == found.targets.size());
    }
  }

  // What a list looks like at its top after a step: it starts with a whole row, and the
  // heading of the focused row's group can be read, in the list or above it.
  void check_list_edge() const {
    Rml::Element* list = focus() ? focus()->Closest(".snap") : nullptr;
    if (!list) return;
    INFO(title() << ": " << focused());
    const float top = list->GetAbsoluteTop();
    const float bottom = top + list->GetClientHeight();
    CHECK(focus()->GetAbsoluteTop() >= top - 0.6f);
    CHECK(focus()->GetAbsoluteTop() + focus()->GetBox().GetSize(Rml::BoxArea::Border).y <= bottom + 0.6f);
    Rml::ElementList items;
    list->QuerySelectorAll(items, ".row, .btn, .section");
    std::string group;
    bool group_seen = false;
    for (Rml::Element* item : items) {
      const float from = item->GetAbsoluteTop();
      const float to = from + item->GetBox().GetSize(Rml::BoxArea::Border).y;
      if (item->IsVisible()) CHECK_FALSE((from < top - 0.6f && to > top + 0.6f));  // cut at the top
      if (item->IsClassSet("section")) {
        group = item->GetAttribute<Rml::String>("group", "");
        group_seen = item->IsVisible() && from >= top - 0.6f;
      }
      if (item == focus()) break;
    }
    if (group.empty() || group_seen) return;
    Rml::Element* bar = doc()->QuerySelector(".group-bar");
    REQUIRE(bar);
    std::string above;
    gather(bar, above);
    CHECK(above.find(group) != std::string::npos);
  }

  void shot(const std::string& name) {
    const char* folder = SDL_getenv("MPT_UI_SHOTS");
    if (!folder) return;
    frames(30);  // past the focus transitions
    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    overlay->render(renderer, 1280, 720);
    if (SDL_Surface* s = SDL_RenderReadPixels(renderer, nullptr)) {
      SDL_SaveBMP(s, (fs::path(folder) / (name + ".bmp")).string().c_str());
      SDL_DestroySurface(s);
    }
    SDL_RenderPresent(renderer);
  }
};

}  // namespace

TEST_CASE("rulesets by gamepad alone: copy a preset, edit it, name it, use it for a room") {
  App app;
  app.shot("00-library");
  app.open_picker();
  CHECK(app.shows("Built in"));
  CHECK(app.shows("Works with your games"));
  CHECK(app.shows("Mario Party 4 does not apply custom rules yet."));
  app.check_all_reachable();
  app.down_to("Quick Spin");
  app.shot("01-picker");
  app.confirm();
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("10 turns"));
  CHECK(app.shows("A short party"));
  CHECK_FALSE(app.shows("Rename"));  // a preset is read-only
  CHECK_FALSE(app.shows("Delete"));
  app.check_all_reachable();
  app.shot("02-preset");
  app.down_to("Edit a copy");
  app.confirm();
  INFO(app.focused());
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.shows("Quick Spin 2"));
  CHECK_FALSE(app.shows("A short party"));  // that describes the preset
  CHECK(app.shows("Mario Party 4 does not apply custom rules yet."));
  app.check_all_reachable();

  // Left and right change the focused option; the focus stays on it.
  app.down_to("Party length in turns");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  CHECK(app.on("15 turns"));
  app.shot("03-editor");
  app.down_to("Star cost");
  app.pad_event(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, true);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  app.pad_event(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, false);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
  CHECK(app.on("29 coins"));

  // Options that can't be set are folded away at the end. Their rows are readable, and do nothing.
  CHECK_FALSE(app.shows("Stars to win"));
  app.down_to("Show 8 options");
  CHECK(app.shows("Not available in Mario Party 4"));
  app.shot("16-unavailable-folded");
  app.confirm();
  CHECK(app.on("Hide these options"));
  app.down_to("Stars to win");
  const std::string before = app.focused();
  app.shot("04-unsupported-option");
  app.confirm();
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  CHECK(app.focused() == before);
  app.up_to("Hide these options");
  app.confirm();
  CHECK_FALSE(app.shows("Stars to win"));

  // Unequal stars.
  app.up_to("Starting stars per player");
  app.confirm();
  app.down_to("Player 2");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  CHECK(app.shows("0, 1, 0, 0"));
  app.shot("05-stars-per-player");

  // Save asks for a name, on the on-screen keyboard.
  app.pad(SDL_GAMEPAD_BUTTON_START);
  REQUIRE(app.title() == "Text entry");
  CHECK(app.on("Done"));
  app.check_all_reachable();
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "ABC");
  app.go(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, "Delete");
  app.confirm();
  app.down_to("Cancel");
  app.go(SDL_GAMEPAD_BUTTON_DPAD_LEFT, "Done");
  app.confirm();
  CHECK(app.shows("There is already a ruleset called \"Quick Spin\"."));  // the preset's name
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "ABC");
  app.confirm();
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "Z");
  app.confirm();
  app.shot("06-name");
  app.pad(SDL_GAMEPAD_BUTTON_EAST);  // cancel: back in the editor, nothing saved
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.saved("quick_spin.json").empty());
  app.pad(SDL_GAMEPAD_BUTTON_START);
  app.confirm();
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("Saved."));
  CHECK(app.saved("quick_spin_2.json").find("\"starting_stars\":[0,1,0,0]") != std::string::npos);

  app.up_to("Use for my next room");
  app.confirm();
  CHECK(app.shows("Chosen for your next room"));
  app.shot("07-own-ruleset");
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  REQUIRE(app.title() == "Rulesets");
  CHECK(app.shows("Your own"));
  CHECK(app.shows("Chosen for your next room"));
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  CHECK(app.title() == "Library");
}

TEST_CASE("rulesets by keyboard alone: a new one from the defaults, typed name, leaving unsaved work") {
  App app;
  app.open_picker();
  app.key_to(SDLK_UP, "New for Mario Party 4");
  app.key(SDLK_RETURN);
  REQUIRE(app.title() == "Edit ruleset");
  app.key_to(SDLK_DOWN, "Star cost");
  app.key(SDLK_RIGHT);
  CHECK(app.on("21 coins"));
  app.key(SDLK_PAGEUP);
  CHECK(app.on("31 coins"));

  app.key(SDLK_ESCAPE);
  REQUIRE(app.title() == "Please confirm");
  CHECK(app.on("Keep editing"));  // the safe answer first
  app.check_all_reachable();
  app.shot("08-unsaved");
  app.key(SDLK_ESCAPE);
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.on("Star cost"));  // where the player was

  app.key(SDLK_S, SDL_KMOD_CTRL);
  REQUIRE(app.title() == "Text entry");
  for (int i = 0; i < 20; ++i) app.key(SDLK_BACKSPACE);
  app.key(SDLK_RETURN);
  CHECK(app.shows("Enter a name."));
  app.type("Rainy");
  app.key(SDLK_SPACE);  // the key press itself types nothing and presses nothing
  app.type(" ");
  app.type("day");
  CHECK(app.shows("Rainy day"));
  app.key(SDLK_RETURN);
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("Star cost: 31 coins"));
  CHECK(app.saved("rainy_day.json").find("\"name\":\"Rainy day\"") != std::string::npos);

  // Rename, then an edit left without saving.
  app.key_to(SDLK_DOWN, "Rename");
  app.key(SDLK_RETURN);
  app.type("s");
  app.key(SDLK_RETURN);
  CHECK(app.shows("Rainy days"));
  app.key_to(SDLK_UP, "Edit");
  app.key(SDLK_RETURN);
  REQUIRE(app.title() == "Edit ruleset");
  app.key_to(SDLK_DOWN, "Star cost");
  app.key(SDLK_RETURN);
  app.key(SDLK_ESCAPE);
  app.key_to(SDLK_DOWN, "Leave without saving");
  app.key(SDLK_RETURN);
  CHECK(app.title() == "Ruleset");
  CHECK(app.shows("Star cost: 31 coins"));
}

TEST_CASE("deleting asks first, and keeps by default") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.down_to("Delete");
  app.confirm();
  REQUIRE(app.title() == "Please confirm");
  CHECK(app.on("Keep it"));
  app.shot("09-delete");
  app.confirm();
  CHECK(fs::exists(app.rulesets() / "mine.json"));
  REQUIRE(app.title() == "Ruleset");
  app.down_to("Delete");
  app.confirm();
  app.down_to("Delete it");
  app.confirm();
  REQUIRE(app.title() == "Rulesets");
  CHECK_FALSE(fs::exists(app.rulesets() / "mine.json"));
  CHECK_FALSE(app.shows("Your own"));
}

TEST_CASE("a draft from a file: messages at their fields, not for a room, and fixable by gamepad") {
  App app(true, {{"rough.json", file_text("Rough draft",
                                          R"(,"length":{"turns":7},"stars":{"cost":30,"to_win":5},"minigame_time_limit_seconds":30,
      "handicaps":{"starting_coins":[0,5,10,20]},"minigames":{"exclude":{"types":["battle","duel"]}})")}});
  app.open_picker();
  CHECK(app.shows("Draft: 5 problems to fix"));
  app.open_ruleset("Rough draft");
  CHECK_FALSE(app.shows("Use for my next room"));
  CHECK(app.shows("Problem: Party length in turns: Choose 10 to 50 turns, in steps of 5."));
  app.shot("10-draft");
  app.down_to("Edit");
  app.confirm();
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.shows("5 problems to fix, 1 note. You can save it as a draft, but not use it in a room."));
  CHECK(app.shows("Save as a draft"));
  app.down_to("Party length in turns");
  CHECK(app.on("Problem: Choose 10 to 50 turns, in steps of 5."));
  app.down_to("Minigame time limit");
  CHECK(app.on("Problem: Mario Party 4 can't limit minigame time yet."));
  app.shot("11-validation-errors");
  app.confirm();  // removes it: the focus goes on to the next option, not back to the top
  CHECK(app.on("Starting coins"));
  app.up_to("Party length in turns");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  app.down_to("Starting coins per player");
  app.confirm();
  app.down_to("Stars to win");
  app.confirm();
  app.down_to("Minigames");
  CHECK(app.on("Problem: The pool has no battle minigame"));
  CHECK(app.on("Note: Mario Party 4 has no duel minigame"));
  app.shot("12-error-and-note");
  app.confirm();
  REQUIRE(app.title() == "Minigames");
  app.check_all_reachable();
  CHECK(app.on("Manta Rings"));  // one minigame, not a whole group
  app.shot("20-minigames-start");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_UP);
  CHECK(app.on("Every minigame"));
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  app.confirm();  // a stray press takes out one
  CHECK(app.on("Out"));
  app.confirm();
  CHECK(app.shows("Toad's Quick Draw"));  // the title data's name
  app.up_to("All battle minigames");
  app.shot("13-minigames");
  app.confirm();
  CHECK_FALSE(app.shows("Problem:"));
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.on("Minigames"));  // back where the player was
  CHECK(app.shows("No problems"));
  app.pad(SDL_GAMEPAD_BUTTON_START);
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("Use for my next room"));
}

TEST_CASE("a bad file is listed with its reason and can only be deleted") {
  App app(true, {{"from_a_friend.json", file_text("Friend", R"(,"stars":{"cost":"lots"})")}, {"torn.json", "{\"format\":"}});
  app.open_picker();
  app.open_ruleset("from_a_friend.json");
  CHECK(app.shows("The setting \"Star cost\" can't be used."));
  CHECK_FALSE(app.shows("Edit"));
  CHECK_FALSE(app.shows("Copy"));
  CHECK(app.shows("Delete"));
  CHECK(app.on("Back"));  // not on Delete
  app.check_all_reachable();
  app.shot("14-bad-file");
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  CHECK(app.shows("This is not a ruleset file, or it is damaged."));
}

TEST_CASE("text from a file is shown as it is, never as markup or a binding") {
  const std::string name = R"(<b id='evil'>{{rs_error}}</b> &lt;i&gt; &amp;)";
  App app(true, {{"evil.json", file_text(name, R"(,"description":"<img src='x'/><h1>Hello</h1> {{library_message}}")")}});
  app.open_picker();
  const auto check = [&] {
    CHECK(app.doc()->GetElementById("evil") == nullptr);
    Rml::ElementList images;
    app.doc()->QuerySelectorAll(images, "img");
    CHECK(images.empty());
    // The exact text: the entity is decoded once by the layout, and was escaped once for it.
    INFO(app.text());
    CHECK(app.shows(name));
  };
  check();
  CHECK(app.shows("<img src='x'/><h1>Hello</h1> {{library_message}}"));
  app.down_to("evil");
  app.shot("15-hostile-text");
  app.confirm();
  REQUIRE(app.title() == "Ruleset");
  check();
  app.down_to("Edit");
  app.confirm();
  REQUIRE(app.title() == "Edit ruleset");
  check();
}

TEST_CASE("without the game, presets say what they need and can't be chosen") {
  App app(false);
  REQUIRE(app.title() == "Library");
  app.open_picker();
  CHECK(app.shows("Needs Mario Party 4, which is not in your library"));
  app.open_ruleset("Quick Spin");
  CHECK_FALSE(app.shows("Use for my next room"));
  CHECK(app.shows("Edit a copy"));
}

TEST_CASE("a file dropped on the picker is added, and a bad one says why") {
  App app;
  const fs::path good = app.user_dir / "shared.json";
  std::ofstream(good, std::ios::binary) << file_text("From a friend");
  app.open_picker();
  SDL_Event e{};
  e.type = SDL_EVENT_DROP_FILE;
  const std::string good_path = good.string();
  e.drop.data = good_path.c_str();
  app.send(e);
  CHECK(app.title() == "Rulesets");
  CHECK(app.shows("Added \"From a friend\"."));
  CHECK(fs::exists(app.rulesets() / "from_a_friend.json"));
  std::ofstream(good, std::ios::binary) << "no";
  app.send(e);
  CHECK(app.shows("was not added. This is not a ruleset file, or it is damaged."));
}

TEST_CASE("copying a preset clears its description, copying the player's own keeps it") {
  App app(true, {{"mine.json", file_text("Mine", R"(,"description":"My own words")")}});
  app.open_picker();
  app.open_ruleset("Quick Spin");
  app.down_to("Copy");
  app.confirm();
  app.key(SDLK_RETURN);
  REQUIRE(app.shows("Copied."));
  CHECK_FALSE(app.shows("A short party"));
  CHECK(app.saved("quick_spin_2.json").find("A short party") == std::string::npos);
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.go(SDL_GAMEPAD_BUTTON_DPAD_DOWN, "My own words");
  app.confirm();
  app.down_to("Copy");
  app.confirm();
  app.key(SDLK_RETURN);
  REQUIRE(app.shows("Copied."));
  CHECK(app.shows("My own words"));
}

TEST_CASE("the ruleset for the next room is remembered, and a lost one is explained") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.up_to("Use for my next room");
  app.confirm();
  app.restart();
  app.open_picker();
  CHECK(app.shows("Chosen for your next room"));
  CHECK_FALSE(app.shows("No ruleset is chosen."));
  fs::remove(app.rulesets() / "mine.json");
  app.restart();
  app.open_picker();
  CHECK_FALSE(app.shows("Chosen for your next room"));
  CHECK(app.shows("\"Mine\" was chosen for your next room, but its file is gone. No ruleset is chosen."));
  app.check_all_reachable();
  app.shot("17-choice-lost");
}

TEST_CASE("Open folder opens the rulesets folder and nothing else, and new files show on return") {
  App app(true, {{"mine.json", file_text("C:/Windows")}});
  app.open_picker();
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "New for");
  app.go(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, "Open folder");
  app.confirm();
  REQUIRE(app.opened.size() == 1);
  CHECK(app.opened[0] == ui::folder_target(app.rulesets()));
  std::ofstream(app.rulesets() / "new.json", std::ios::binary) << file_text("Put there by hand");
  SDL_Event e{};
  e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
  app.send(e);
  CHECK(app.shows("Put there by hand"));
  fs::remove_all(app.rulesets());
  app.confirm();
  CHECK(fs::is_directory(app.rulesets()));  // made when it is missing
  app.can_open = false;
  app.confirm();
  CHECK(app.shows("The rulesets folder could not be opened."));
}

TEST_CASE("lists start with a whole row under the heading of its group, down and up") {
  App app(true, {{"a.json", file_text("Aa")}, {"b.json", file_text("Bb")}, {"c.json", file_text("Cc")}, {"tags.json", file_text("Dd",
      R"(,"boards":{"selection":"random","pool":["mp4.board.nowhere"]},"minigames":{"exclude":{"types":["battle"]}})")}});
  const auto walk = [&](const std::string& last) {
    app.check_list_edge();
    for (int i = 0; i < 150 && !app.on(last); ++i) {
      app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
      app.check_list_edge();
    }
    CHECK(app.on(last));
    for (int i = 0; i < 150; ++i) {
      const Rml::Element* was = app.focus();
      app.pad(SDL_GAMEPAD_BUTTON_DPAD_UP);
      app.check_list_edge();
      if (app.focus() == was) break;
    }
  };
  app.open_picker();
  walk("Dd");
  app.open_ruleset("Dd");
  app.down_to("Edit");
  app.confirm();
  REQUIRE(app.title() == "Edit ruleset");
  walk("Show ");
  app.down_to("Show ");
  app.confirm();
  walk("Save");
  app.down_to("Minigames");
  app.confirm();
  REQUIRE(app.title() == "Minigames");
  CHECK(app.shows("Changing the pool replaces the rule"));
  CHECK(app.shows("Mario Party 4 does not apply custom rules yet."));
  app.shot("18-rule-note");
  walk("Done");
  app.down_to("Every minigame");
  app.confirm();
  CHECK_FALSE(app.shows("Changing the pool replaces the rule"));
}

TEST_CASE("a long list of problems can be read with a controller") {
  App app(true, {{"rough.json", file_text("Rough", R"(,"length":{"rounds":7},"stars":{"to_win":5},"minigame_time_limit_seconds":30,
      "bonus_stars":{"enabled":true,"awards":["a","b"]},"spaces":{"exclude":["mp4.space.a"]},"cpu":{"difficulty":"hard"},"boards":{"selection":"random","pool":["mp4.board.a","mp4.board.b","mp4.board.c","mp4.board.d"]},
      "handicaps":{"starting_coins":[0,5,10,20]},"items":{"exclude":["mp4.item.a"]},"minigames":{"exclude":{"types":["battle","duel"]}})")}});
  app.open_picker();
  app.open_ruleset("Rough");
  app.check_all_reachable();
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  REQUIRE(app.focus()->GetId() == "read");
  for (int i = 0; i < 40; ++i) app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  Rml::Element* box = app.focus();
  Rml::ElementList lines;
  box->QuerySelectorAll(lines, "p");
  std::erase_if(lines, [](Rml::Element* p) { return !p->IsVisible(true); });
  const auto top_of = [&](Rml::Element* p) { return p->GetAbsoluteTop() - box->GetAbsoluteTop(); };
  CHECK(top_of(lines.front()) < 0.0f);
  CHECK(top_of(lines.back()) + lines.back()->GetBox().GetSize(Rml::BoxArea::Border).y <= box->GetBox().GetSize(Rml::BoxArea::Border).y);
  for (Rml::Element* p : lines)  // none is cut at the top
    CHECK_FALSE((top_of(p) < 0.0f && top_of(p) + p->GetBox().GetSize(Rml::BoxArea::Border).y > 3.6f));
  app.shot("19-long-problems");
  for (int i = 0; i < 40; ++i) app.pad(SDL_GAMEPAD_BUTTON_DPAD_UP);
  CHECK(box->GetScrollTop() == 0.0f);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
  CHECK_FALSE(app.focus()->GetId() == "read");
  // Every option MP4 can't do, set and not set, passes check_no_notes() on the way down.
  app.up_to("Edit");
  app.confirm();
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.shows("can't limit minigame time yet."));
  app.down_to("Save as a draft");
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "New for");
  app.confirm();
  app.down_to("Show ");
  app.confirm();
  CHECK(app.shows("Mario Party 4 can't leave out items."));
  app.down_to("Computer player level");
}

TEST_CASE("saving over a file changed outside asks, and the copy is the default") {
  App app(true, {{"mine.json", file_text("Mine")}});
  const std::string theirs = file_text("Mine", R"(,"stars":{"cost":30})");
  app.open_picker();
  app.open_ruleset("Mine");
  app.down_to("Edit");
  app.confirm();
  app.down_to("Star cost");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  app.put("mine.json", theirs);
  app.window_focus();  // must not make the editor's next save look harmless
  const auto asked = [&] {
    REQUIRE(app.title() == "Please confirm");
    CHECK(app.shows("This ruleset was changed outside the game."));
    CHECK(app.on("Save as a copy"));
    CHECK(app.saved("mine.json") == theirs);
  };
  app.pad(SDL_GAMEPAD_BUTTON_START);
  asked();
  app.check_all_reachable();
  app.shot("21-changed-outside");
  app.pad(SDL_GAMEPAD_BUTTON_EAST);  // back means: keep editing
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.on("21 coins"));

  // From the question on leaving, where "Save" is the second button: the focus starts anew.
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  REQUIRE(app.on("Save"));
  app.confirm();
  asked();

  SUBCASE("a copy keeps both") {
    app.confirm();
    REQUIRE(app.title() == "Text entry");
    app.pad(SDL_GAMEPAD_BUTTON_EAST);  // no name after all: nothing is saved, and it asks again
    REQUIRE(app.title() == "Edit ruleset");
    app.pad(SDL_GAMEPAD_BUTTON_START);
    asked();
    app.confirm();
    app.key(SDLK_RETURN);
    REQUIRE(app.title() == "Ruleset");
    CHECK(app.shows("Star cost: 21 coins"));
    CHECK(app.saved("mine.json") == theirs);
    CHECK(app.saved("mine_2.json").find("\"cost\":21") != std::string::npos);
  }
  SUBCASE("replace") {
    app.down_to("Replace it");
    app.confirm();
    REQUIRE(app.title() == "Ruleset");
    CHECK(app.saved("mine.json").find("\"cost\":21") != std::string::npos);
  }
  SUBCASE("keep editing") {
    app.down_to("Keep editing");
    app.confirm();
    REQUIRE(app.title() == "Edit ruleset");
    CHECK(app.saved("mine.json") == theirs);
    fs::remove(app.rulesets() / "mine.json");  // deleted outside: written again without asking
    app.pad(SDL_GAMEPAD_BUTTON_START);
    REQUIRE(app.title() == "Ruleset");
    CHECK(app.saved("mine.json").find("\"cost\":21") != std::string::npos);
  }
}

TEST_CASE("the ruleset screen follows the file when the window gets the focus") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.put("mine.json", file_text("Theirs", R"(,"stars":{"cost":30})"));
  app.window_focus();
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("Theirs"));
  CHECK(app.shows("Star cost: 30 coins"));

  // Changed while a question or a name is on screen: read when the ruleset is back on screen.
  app.down_to("Rename");
  app.confirm();
  app.put("mine.json", file_text("Ours", R"(,"stars":{"cost":31})"));
  app.window_focus();
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("Star cost: 31 coins"));

  fs::remove(app.rulesets() / "mine.json");
  app.window_focus();
  REQUIRE(app.title() == "Rulesets");
  CHECK(app.shows("\"Ours\" is no longer in your rulesets folder."));
}

TEST_CASE("renaming keeps what was changed outside, and says when the file is gone or broken") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.down_to("Rename");
  app.confirm();
  app.put("mine.json", file_text("Mine", R"(,"stars":{"cost":30})"));
  app.type("s");
  app.key(SDLK_RETURN);
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.shows("Star cost: 30 coins"));
  CHECK(app.saved("mine.json").find("\"cost\":30") != std::string::npos);
  CHECK(app.saved("mine.json").find("\"name\":\"Mines\"") != std::string::npos);

  app.down_to("Rename");
  app.confirm();
  app.type("x");
  SUBCASE("broken") {
    app.put("mine.json", "{");
    app.key(SDLK_RETURN);
    CHECK(app.shows("can't be read any more"));
    CHECK(app.saved("mine.json") == "{");
    app.pad(SDL_GAMEPAD_BUTTON_EAST);
    REQUIRE(app.title() == "Ruleset");
    CHECK(app.shows("Can't be read"));
  }
  SUBCASE("gone") {
    fs::remove(app.rulesets() / "mine.json");
    app.key(SDLK_RETURN);
    CHECK(app.shows("its file is gone"));
    CHECK_FALSE(fs::exists(app.rulesets() / "mine.json"));
    app.pad(SDL_GAMEPAD_BUTTON_EAST);
    CHECK(app.title() == "Rulesets");
  }
}

TEST_CASE("deleting a file changed outside asks again with its name of now") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.down_to("Delete");
  app.confirm();
  app.down_to("Delete it");
  app.put("mine.json", file_text("Theirs"));
  app.confirm();
  REQUIRE(app.title() == "Please confirm");
  CHECK(app.shows("\"Theirs\" will be deleted"));
  CHECK(app.on("Keep it"));  // not on "Delete it", where the focus was
  REQUIRE(fs::exists(app.rulesets() / "mine.json"));
  app.down_to("Delete it");
  app.confirm();
  CHECK(app.title() == "Rulesets");
  CHECK_FALSE(fs::exists(app.rulesets() / "mine.json"));
}

TEST_CASE("names and descriptions are shown without control and direction characters") {
  App app(true, {{"rlo.json", file_text("Good\xE2\x80\xAE" "live", ",\"description\":\"one\xE2\x80\xA8two\xC2\x85three\"")},
                 {"blank.json", file_text("\xE2\x80\x8B\xE3\x85\xA4")}});
  const auto clean = [&] {
    INFO(app.text());
    CHECK_FALSE(app.shows("\xE2\x80\xAE"));
    CHECK_FALSE(app.shows("\xE2\x80\xA8"));
    CHECK_FALSE(app.shows("\xC2\x85"));
  };
  app.open_picker();
  clean();
  CHECK(app.shows("Good live"));
  CHECK(app.shows("one two three"));
  CHECK(app.shows("blank.json"));  // nothing of its name can be seen
  app.open_ruleset("Good live");
  clean();
  app.down_to("Rename");
  app.confirm();
  clean();
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.up_to("Edit");
  app.confirm();
  clean();
  CHECK(app.shows("one two three"));
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "blank.json");
  app.confirm();
  CHECK(app.shows("blank.json"));
  app.down_to("Rename");
  app.confirm();
  for (int i = 0; i < 20; ++i) app.key(SDLK_BACKSPACE);
  app.type("\xE3\x85\xA4\xE2\x80\x8B");
  app.key(SDLK_RETURN);
  REQUIRE(app.title() == "Text entry");
  CHECK(app.shows("Enter a name."));
}

TEST_CASE("a folder with very many files shows the first 200 and says how many are left out") {
  std::vector<std::pair<std::string, std::string>> files;
  for (int i = 1000; i < 1203; ++i) files.emplace_back("f" + std::to_string(i) + ".json", file_text("Set " + std::to_string(i)));
  App app(true, files);
  app.open_picker();
  CHECK(app.shows("Set 1199"));
  CHECK_FALSE(app.shows("Set 1200"));
  CHECK(app.shows("3 more are left out."));
  app.shot("22-many-files");
}

TEST_CASE("a path that is not valid text is refused, not fatal") {
  App app;
  app.open_picker();
  app.drop((app.user_dir / "bad").string() + "\xED\xA0\x80.json");
  CHECK(app.title() == "Rulesets");
  CHECK(app.shows("was not added."));
}

TEST_CASE("replacing asks again when the file changed while the question was open") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.down_to("Edit");
  app.confirm();
  app.down_to("Star cost");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  app.put("mine.json", file_text("Mine", R"(,"stars":{"cost":30})"));
  app.pad(SDL_GAMEPAD_BUTTON_START);
  REQUIRE(app.title() == "Please confirm");
  app.down_to("Replace it");
  const std::string newer = file_text("Mine", R"(,"stars":{"cost":31})");
  app.put("mine.json", newer);
  app.confirm();
  CHECK(app.saved("mine.json") == newer);
  REQUIRE(app.title() == "Please confirm");
  CHECK(app.on("Save as a copy"));  // the new question starts at its safe answer
  app.down_to("Replace it");
  app.confirm();
  REQUIRE(app.title() == "Ruleset");
  CHECK(app.saved("mine.json").find("\"cost\":21") != std::string::npos);
}

TEST_CASE("a ruleset saved over the limit of files is said to be saved, by its own name") {
  std::vector<std::pair<std::string, std::string>> files;
  for (int i = 1000; i < 1200; ++i) files.emplace_back("f" + std::to_string(i) + ".json", file_text("Set " + std::to_string(i)));
  App app(true, files);
  app.open_picker();
  app.open_ruleset("Quick Spin");  // the last one shown: must not be the one named below
  app.down_to("Edit a copy");
  app.confirm();
  app.pad(SDL_GAMEPAD_BUTTON_START);
  app.key(SDLK_RETURN);
  CHECK_FALSE(app.saved("quick_spin_2.json").empty());
  app.window_focus();
  REQUIRE(app.title() == "Rulesets");
  CHECK(app.shows("\"Quick Spin 2\" was saved, but it is not listed: your rulesets folder holds more than 200 files."));
  CHECK_FALSE(app.shows("\"Quick Spin\""));

  // One on screen that files put there later push out of the list is not gone either.
  app.open_ruleset("Set 1199");
  app.put("a.json", file_text("Early"));
  app.window_focus();
  REQUIRE(app.title() == "Rulesets");
  CHECK(app.shows("\"Set 1199\" is still in your rulesets folder, but it is not listed"));
  fs::remove(app.rulesets() / "a.json");
  app.window_focus();
  app.open_ruleset("Set 1199");
  fs::remove(app.rulesets() / "f1199.json");
  app.window_focus();
  CHECK(app.shows("\"Set 1199\" is no longer in your rulesets folder."));

  app.put("f1199.json", file_text("Set 1199"));
  const fs::path shared = app.user_dir / "shared.json";
  std::ofstream(shared, std::ios::binary) << file_text("Zz");
  app.drop(shared.string());
  CHECK(app.shows("Added \"Zz\", but it is not listed"));
}

TEST_CASE("a save under a new name that fails leaves the editor's name alone") {
  App app;
  app.open_picker();
  app.go(SDL_GAMEPAD_BUTTON_DPAD_UP, "New for");
  app.confirm();
  REQUIRE(app.shows("My ruleset"));
  fs::remove_all(app.rulesets());
  std::ofstream(app.rulesets()) << "a file where the folder should be";
  app.pad(SDL_GAMEPAD_BUTTON_START);
  app.type("xyz");
  app.key(SDLK_RETURN);
  REQUIRE(app.title() == "Text entry");
  CHECK(app.shows("could not be saved"));
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  REQUIRE(app.title() == "Edit ruleset");
  CHECK(app.shows("My ruleset"));
  CHECK_FALSE(app.shows("My rulesetxyz"));
}

#ifdef _WIN32
TEST_CASE("files whose names are not valid Unicode are skipped at start and when the window gets the focus") {
  App app(true, {{"mine.json", file_text("Mine")}});
  std::ofstream(app.rulesets() / L"bad\xD800.json", std::ios::binary) << file_text("Bad");
  std::ofstream(app.rulesets() / L"bad.\xDC00", std::ios::binary) << "x";
  app.restart();
  app.open_picker();
  CHECK(app.shows("Mine"));
  CHECK_FALSE(app.shows("Bad"));
  std::ofstream(app.rulesets() / L"\xD801.json", std::ios::binary) << file_text("Bad");
  app.window_focus();
  CHECK(app.shows("Mine"));
  CHECK_FALSE(app.shows("Bad"));
}

TEST_CASE("a write that fails keeps the old file and says so") {
  App app(true, {{"mine.json", file_text("Mine")}});
  app.open_picker();
  app.open_ruleset("Mine");
  app.down_to("Edit");
  app.confirm();
  app.down_to("Star cost");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  {
    // An open file cannot be replaced on Windows, as when another program holds it.
    std::ifstream hold(app.rulesets() / "mine.json", std::ios::binary);
    REQUIRE(hold);
    app.pad(SDL_GAMEPAD_BUTTON_START);
    CHECK(app.title() == "Edit ruleset");  // nothing is lost: the edit is still here
    CHECK(app.shows("could not be saved"));
    CHECK(app.on("21 coins"));
  }
  CHECK(app.saved("mine.json") == file_text("Mine"));
  CHECK(std::distance(fs::directory_iterator(app.rulesets()), fs::directory_iterator()) == 1);  // no temporary file left
  app.pad(SDL_GAMEPAD_BUTTON_START);
  CHECK(app.title() == "Ruleset");
  CHECK(app.saved("mine.json").find("\"cost\":21") != std::string::npos);
}
#endif

TEST_CASE("the mouse works too, and hands over to the controller") {
  App app;
  app.open_picker();
  app.open_ruleset("Quick Spin");
  app.down_to("Edit a copy");
  app.confirm();
  app.down_to("Party length in turns");
  Rml::Element* row = app.focus();
  Rml::ElementList steps;
  row->QuerySelectorAll(steps, ".step");
  REQUIRE(steps.size() == 2);
  // Minus, value and plus are together.
  CHECK(steps[1]->GetAbsoluteLeft() - steps[0]->GetAbsoluteLeft() < 260.0f);
  app.click(steps[1]);
  CHECK(app.on("Party length in turns"));  // the row, not the + inside it
  CHECK(app.on("15 turns"));
  app.click(steps[0]);
  CHECK(app.on("10 turns"));
  app.click(row->QuerySelector(".label"));
  CHECK(app.on("Game default (20)"));
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  CHECK_FALSE(app.on("Party length in turns"));
  // The picker's cards hold text too.
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  app.down_to("Leave without saving");
  app.confirm();
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  REQUIRE(app.title() == "Rulesets");
  Rml::Element* card = app.focus();
  REQUIRE(card);
  app.click(card->QuerySelector(".name"));
  CHECK(app.title() == "Ruleset");
}
