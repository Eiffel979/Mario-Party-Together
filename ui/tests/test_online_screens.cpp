// The online room screens (P2-60) in the real launcher: the real documents, over a scripted room
// owner, driven by keyboard, mouse and gamepads, on the dummy video driver.
//
// For a look at the design: MPT_UI_ROOM_SHOTS=<folder> writes <folder>/<state>.bmp at 1280x720. No
// window opens for it. With MPT_UI_ROOM_SHOTS_REAL set too, the first test uses the real renderer, as a
// player sees it, on a window that stays hidden. The others never do: they write to the clipboard.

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

#include "fake_online_room.h"
#include "focus_rml.h"
#include "mpt/input/sdl_input.h"
#include "mpt/ui/launcher.h"
#include "mpt/ui/model/online_settings.h"
#include "mpt/ui/model/online_text.h"
#include "net_words.h"
#include "online_room_check.h"
#include "overlay.h"
#include "ruleset_screens.h"
#include "temp_root.h"
#include "ui_host.h"

using namespace mpt;
using namespace mpt::ui;
using mpt::ui::test::FakeOnlineRoom;
namespace ai = mpt::asset_import;
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kTickNs = 16'666'667;
constexpr std::uint32_t kPad = 77;
constexpr std::uint32_t kPad2 = 78;
constexpr SDL_GamepadButton kSouth = SDL_GAMEPAD_BUTTON_SOUTH;
constexpr SDL_GamepadButton kEast = SDL_GAMEPAD_BUTTON_EAST;
constexpr SDL_GamepadButton kDown = SDL_GAMEPAD_BUTTON_DPAD_DOWN;
constexpr SDL_GamepadButton kUp = SDL_GAMEPAD_BUTTON_DPAD_UP;
constexpr SDL_GamepadButton kRight = SDL_GAMEPAD_BUTTON_DPAD_RIGHT;
constexpr SDL_GamepadButton kLeft = SDL_GAMEPAD_BUTTON_DPAD_LEFT;

class Commands final : public shell::IShellCommands {
 public:
  int quits = 0;
  void requestStart(const shell::StartRequest&) override {}
  void requestPause() override {}
  void requestResume() override {}
  void requestStop() override {}
  void requestQuit() override { ++quits; }
};

// Every dump is a good MP4, and is built at once. Made-up data only.
class Backend final : public ImportBackend {
 public:
  fs::path build_dir;
  int builds = 0;
  int rebuilds = 0;
  bool rebuild_works = true;
  ai::IdentifyReport identify(const fs::path&) override {
    ai::KnownDump k;
    k.title = TitleId::mp4;
    k.region = "USA";
    k.revision = "Rev 0";
    k.supported = true;
    k.sha256 = std::string(64, 'a');
    ai::IdentifyReport r;
    r.format = ai::DumpFormat::gc_disc;
    r.sha256 = k.sha256;
    r.match = k;
    return r;
  }
  std::string cannot_build(TitleId) override { return {}; }
  std::optional<ai::BuildOutcome> build(const ai::IdentifyReport&, const fs::path&, const ai::ProgressCallback&, const std::function<bool()>&,
                                        std::string&) override {
    ++builds;
    return outcome();
  }
  std::optional<ai::BuildOutcome> rebuild(const ai::IdentifyReport&, const fs::path&, const ai::ProgressCallback&, const std::function<bool()>&,
                                          std::string& error) override {
    ++rebuilds;
    if (rebuild_works) return outcome();
    error = "synthetic failure";
    return std::nullopt;
  }
  void interrupt() override {}

 private:
  ai::BuildOutcome outcome() const {
    ai::BuildOutcome o;
    o.build_dir = build_dir;
    o.manifest.dump_sha256 = std::string(64, 'a');
    return o;
  }
};

struct App {
  SDL_Window* window = nullptr;
  SDL_Renderer* renderer = nullptr;
  std::unique_ptr<input::SdlInput> input;
  Commands commands;
  Backend backend;
  FakeOnlineRoom room;
  shell::SessionStatus session;
  fs::path user_dir = mpt::ui::test::temp_root() / "mpt_ui_online_screens_tests";
  std::unique_ptr<shell::IOverlay> overlay;
  std::uint64_t tick = 0;
  bool encryption = true;
  bool with_room = true;
  bool broken_owner = false;  // for what the screens do with a snapshot that no owner may give

  explicit App(bool encryption_works = true, bool has_room = true, bool real = false) : encryption(encryption_works), with_room(has_room) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, real ? nullptr : "dummy");
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, real ? nullptr : "software");
    REQUIRE(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD));
    REQUIRE(SDL_CreateWindowAndRenderer("online ui test", 1280, 720, SDL_WINDOW_HIDDEN, &window, &renderer));
    input = std::make_unique<input::SdlInput>();
    for (const auto& [id, name] : {std::pair{kPad, "Blue pad"}, std::pair{kPad2, "Red pad"}}) {
      input::DeviceInfo d;
      d.id = {input::DeviceKind::gamepad, id};
      d.name = name;
      d.persistent_key = name;
      input->ports().device_added(d);
    }
    fs::remove_all(user_dir);
    fs::create_directories(user_dir / "build");
    std::ofstream(user_dir / "build" / "manifest.json") << "{}";
    backend.build_dir = user_dir / "build";
    std::ofstream(user_dir / "library.json", std::ios::binary)
        << R"({"format":"mpt.library","version":1,"titles":[{"title":"mp4","region":"USA","revision":"Rev 0","sha256":")" << std::string(64, 'a')
        << R"(","path":"made-up.iso"}]})";
    start();
  }
  void start() {
    shell::UiHost host;
    host.commands = &commands;
    host.window = window;
    host.ports = &input->ports();
    host.titles = {TitleId::mp4};
    host.user_dir = user_dir;
    host.cache_dir = user_dir / "cache";
    host.status = [this] { return session; };
    LauncherOptions options;
    options.asset_root = fs::path(MPT_UI_SOURCE_DIR);
    options.open_folder = [](const std::string&) { return true; };
    options.start_encryption = [this] { return encryption; };
    options.room = with_room ? &room : nullptr;
    options.import_backend = &backend;
    overlay = make_launcher(host, options);
    REQUIRE(overlay);
    frames(3);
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

  // As the shell does it: the room owner first, then the screens.
  void frame() {
    room.tick();
    const std::string broken = test::contract_violation(room.snapshot(), session.running);
    if (!broken_owner) REQUIRE_MESSAGE(broken.empty(), broken);
    overlay->update(tick++ * kTickNs);
  }
  void frames(int n = 2) {
    for (int i = 0; i < n; ++i) frame();
  }
  void wait() { frames(50); }  // past the time in which a new page takes no press
  void send(const SDL_Event& e) {
    overlay->handleEvent(e);
    frames();
    check_screen();
  }
  // True for every screen, after every step of every test here.
  void check_screen() const {
    if (session.running) return;
    const std::string now = text();
    INFO(now);
    CHECK(test::developer_word(now) == "");
    CHECK(doc()->GetScrollHeight() <= 720.5f);  // nothing is cut off at the bottom
    for (Rml::Element* el : ui::collect_focus_targets(doc()).elements)
      CHECK(el->GetAbsoluteLeft() + el->GetBox().GetSize(Rml::BoxArea::Border).x <= 1280.5f);
  }

  void pad_event(SDL_GamepadButton button, bool down, std::uint32_t which = kPad) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.which = which;
    e.gbutton.button = static_cast<Uint8>(button);
    e.gbutton.down = down;
    send(e);
  }
  void pad(SDL_GamepadButton button, std::uint32_t which = kPad) {
    pad_event(button, true, which);
    pad_event(button, false, which);
  }
  static SDL_Event key_event(SDL_Keycode code, bool down, bool repeat = false, SDL_Keymod mod = SDL_KMOD_NONE) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.key = code;
    e.key.mod = mod;
    e.key.down = down;
    e.key.repeat = repeat;
    return e;
  }
  void key(SDL_Keycode code, SDL_Keymod mod = SDL_KMOD_NONE) {
    send(key_event(code, true, false, mod));
    send(key_event(code, false, false, mod));
  }
  void type(const char* text) {
    SDL_Event e{};
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = text;
    send(e);
  }
  void click(const std::string& label) {
    Rml::Element* el = button(label);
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
  static std::string text_of(Rml::Element* el) {
    std::string out;
    if (el) gather(el, out);
    return out;
  }
  std::string text() const { return text_of(doc()); }
  bool shows(const std::string& needle) const { return text().find(needle) != std::string::npos; }
  std::string heading() const {
    Rml::Element* h = doc()->QuerySelector("h1");
    if (!h) h = doc()->QuerySelector("h2");
    std::string out = text_of(h);
    return out.substr(0, out.find('\n'));
  }
  Rml::Element* button(const std::string& label) const {
    for (Rml::Element* el : ui::collect_focus_targets(doc()).elements)
      if (text_of(el).find(label) != std::string::npos) return el;
    return nullptr;
  }
  std::string focused() const {
    Rml::Element* el = Rml::GetContext("launcher")->GetFocusElement();
    return el == doc() ? std::string() : text_of(el);
  }
  bool on(const std::string& needle) const { return focused().find(needle) != std::string::npos; }

  // To a button and on it, by gamepad or by keyboard alone.
  bool by_keyboard = false;
  void step(SDL_GamepadButton dir) {
    if (!by_keyboard) return pad(dir);
    key(dir == kDown ? SDLK_DOWN : dir == kUp ? SDLK_UP : dir == kLeft ? SDLK_LEFT : SDLK_RIGHT);
  }
  void go(const std::string& label) {
    for (int i = 0; i < 150 && !on(label); ++i) {
      Rml::Element* to = button(label);
      Rml::Element* from = Rml::GetContext("launcher")->GetFocusElement();
      INFO(text());
      REQUIRE_MESSAGE(to, label);
      REQUIRE(from);
      const float height = to->GetBox().GetSize(Rml::BoxArea::Border).y;
      const float dy = to->GetAbsoluteTop() - from->GetAbsoluteTop();
      const float dx = to->GetAbsoluteLeft() - from->GetAbsoluteLeft();
      const bool same_column = dx > -2.0f && dx < 2.0f;
      const SDL_GamepadButton across = dx > 0 ? kRight : kLeft;
      const SDL_GamepadButton along = dy > 0 ? kDown : kUp;
      const bool row = !same_column && dy > -height / 2 && dy < height / 2;
      const std::string before = focused();
      step(row ? across : along);
      if (focused() == before && !same_column) step(row ? along : across);
    }
    INFO(heading() << ", focused: " << focused());
    REQUIRE(on(label));
  }
  void confirm() { by_keyboard ? key(SDLK_RETURN) : pad(kSouth); }
  void back() { by_keyboard ? key(SDLK_ESCAPE) : pad(kEast); }
  void choose(const std::string& label) {
    go(label);
    confirm();
  }

  void check_all_reachable() const {
    const ui::FocusTargets found = ui::collect_focus_targets(doc());
    REQUIRE_FALSE(found.targets.empty());
    for (std::size_t i = 0; i < found.targets.size(); ++i) {
      INFO(heading() << ", from target " << i << ": " << found.elements[i]->GetInnerRML());
      CHECK(ui::count_reachable(found.targets, i) == found.targets.size());
    }
  }
  std::size_t count(const std::string& call) const { return static_cast<std::size_t>(std::count(room.calls.begin(), room.calls.end(), call)); }

  // ---- The way there ----
  void open_menu() {
    choose("Play Mario Party 4 online");
    for (int i = 0; i < 500 && heading() != "Online play"; ++i) {  // the import thread
      SDL_Delay(2);
      frame();
    }
    REQUIRE(heading() == "Online play");
    room.connection_checked(Reach::likely);
    wait();
  }
  void open_room() {
    open_menu();
    choose("Host a room");
    choose("Create the room");
    wait();
    REQUIRE(heading() == "My room");
    room.connection_checked(Reach::likely);
    frames();
    room.published("ABCD-EFGH");
    frames();
  }
  OnlineSettings saved() const {
    std::ifstream in(user_dir / "online.json", std::ios::binary);
    return OnlineSettings::parse(std::string(std::istreambuf_iterator<char>(in), {}));
  }
  void plug_in(std::uint32_t id) const {
    input::DeviceInfo d;
    d.id = {input::DeviceKind::gamepad, id};
    d.name = "Blue pad";
    d.persistent_key = "Blue pad";
    input->ports().device_added(d);
  }
  void with_guest() {
    open_room();
    room.player_joins(1);
    frames();
    room.player_ready(1);
    wait();
  }
  void be_guest(bool host_save = false) {
    open_menu();
    choose("Join with an invite");
    type("ABCD-EFGH");
    confirm();
    REQUIRE(heading() == "Joining the room");
    room.let_in(4, host_save);
    room.rules_arrive();
    wait();
  }
  void start_as_guest(bool host_save = false) {
    be_guest(host_save);
    choose("I'm ready");
    room.host_confirms();
    frames();
    room.host_starts();
    frames();
    REQUIRE(heading() == "Starting the game");
  }

  void shot(const std::string& name) {
    const char* folder = SDL_getenv("MPT_UI_ROOM_SHOTS");
    if (!folder) return;
    frames(30);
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

RoomRow row(const std::string& id, const std::string& name, RowBlock block = RowBlock::none) {
  RoomRow r;
  r.id = id;
  r.name = name;
  r.players = 1;
  r.free = 3;
  r.block = block;
  return r;
}

}  // namespace

TEST_CASE("online screens: every screen by gamepad alone, and by keyboard alone") {
  for (const bool keyboard : {false, true}) {
    INFO("keyboard: " << keyboard);
    App app(true, true, SDL_getenv("MPT_UI_ROOM_SHOTS") && SDL_getenv("MPT_UI_ROOM_SHOTS_REAL"));
    if (SDL_getenv("MPT_UI_ROOM_SHOTS")) MESSAGE("renderer: " << std::string(SDL_GetRendererName(app.renderer)));
    app.by_keyboard = keyboard;
    app.shot("00-library");
    app.check_all_reachable();
    app.open_menu();
    CHECK(app.shows("address-check servers"));
    app.check_all_reachable();
    app.shot("01-menu");

    app.choose("Find a room");
    CHECK(app.heading() == "Find a room");
    CHECK(app.count("browse") == 1);
    std::vector<RoomRow> rooms = {row("a", "Friday night"), row("b", "Full house", RowBlock::full), row("c", "Secret", RowBlock::other_build_files)};
    rooms[0].needs_password = true;
    rooms[0].ruleset_name = "Quick Spin";
    rooms[2].difference = {"0123456789ab", "ba9876543210"};
    app.room.list_arrives(rooms);
    app.frames();
    app.check_all_reachable();
    app.shot("02-rooms");
    keyboard ? app.key(SDLK_F5) : app.pad(SDL_GAMEPAD_BUTTON_WEST);
    CHECK(app.count("refresh") == 1);
    CHECK(app.shows("Updating..."));
    app.choose("Secret");  // the reason, and no join
    CHECK(app.shows("is not identical to the host's"));
    CHECK(app.shows("ba9876543210"));
    CHECK(app.count("join_listed c") == 0);
    app.shot("03-rooms-blocked");
    app.choose("Region: all");
    CHECK(app.on("Region: Europe"));
    CHECK(app.count("browse") == 2);
    app.room.list_arrives(rooms);
    app.frames();
    app.choose("Friday night");
    CHECK(app.count("join_listed a") == 1);
    CHECK(app.heading() == "Joining the room");
    app.check_all_reachable();
    app.shot("04-joining");

    app.room.join_reaches(JoinStep::needs_password);
    app.frames();
    CHECK(app.heading() == "Password for the room");
    app.check_all_reachable();
    app.type("s3cret!");
    CHECK(app.shows("*******"));
    CHECK_FALSE(app.shows("s3cret"));
    app.shot("05-password");
    app.choose("Done");
    CHECK(app.count("enter_password") == 1);
    CHECK(app.heading() == "Joining the room");
    app.room.join_reaches(JoinStep::needs_password, true);
    app.wait();
    app.wait();
    CHECK(app.heading() == "Password for the room");
    CHECK(app.shows("That password was wrong."));
    CHECK_FALSE(app.shows("*"));
    app.back();
    CHECK(app.count("leave") == 1);
    app.wait();
    CHECK(app.heading() == "Find a room");  // where the join began
    app.back();
    CHECK(app.heading() == "Online play");

    app.choose("Join with an invite");
    app.shot("06-invite");
    app.choose("Cancel");
    app.choose("My connection");
    app.check_all_reachable();
    app.choose("Port: none");
    app.type("x");
    CHECK(app.shows("Use digits only."));
    app.type("80");
    app.confirm();
    CHECK(app.shows("Enter a number from 1024 to 65535."));
    app.type("80");
    app.confirm();
    CHECK(app.heading() == "My connection");
    CHECK(app.shows("Port: 8080"));
    CHECK(app.shows("Your connection is open"));
    app.shot("07-connection");
    app.back();

    app.choose("Host a room");
    app.check_all_reachable();
    app.choose("Who can join: people with the invite");
    CHECK(app.on("Who can join: everybody"));
    app.choose("Password: none");
    app.type("caf\xC3\xA9");
    CHECK(app.shows("Use only plain letters"));
    app.type("tea");
    app.confirm();
    CHECK(app.shows("Password: set"));
    app.choose("Name: My room");
    app.type(" 2");
    app.confirm();
    app.choose("Rules: ");
    CHECK(app.heading() == "Rulesets");
    app.shot("08a-rulesets");
    app.back();
    CHECK(app.on("Rules: "));
    app.shot("08-host");
    app.choose("Create the room");
    CHECK(app.room.settings.name == "My room 2");
    CHECK(app.room.settings.listed);
    app.wait();
    CHECK(app.heading() == "My room 2");
    CHECK(app.shows(keyboard ? "You: Keyboard" : "You: Blue pad"));  // what they used so far
    app.room.published("ABCD-EFGH");
    app.room.player_joins(1);
    app.wait();
    CHECK(app.shows("Code: ABCD-EFGH"));
    app.check_all_reachable();
    app.shot("09-lobby-host");
    app.choose("Player 3: open");
    CHECK(app.on("Player 3: computer"));
    app.choose("Player 2: remove...");
    app.check_all_reachable();
    app.shot("10-player");
    app.choose("Ban from the room");
    CHECK(app.shows("everybody else on the same internet connection"));
    CHECK(app.on("No, don't ban"));
    app.shot("11-ban");
    app.back();
    app.back();
    app.choose("Start the game");
    CHECK(app.shows("Not yet."));
    CHECK(app.count("start") == 0);
    app.room.player_ready(1);
    app.frames();
    app.choose("Start the game");
    CHECK(app.count("start") == 1);
    CHECK(app.heading() == "Starting the game");
    app.shot("12-starting");
    app.room.player_fails(1, StartProblem::player_failed);
    app.frames();
    app.room.player_ready(1);
    app.wait();
    CHECK(app.heading() == "The game did not start");
    CHECK(app.shows("Remove Player 2"));
    CHECK_FALSE(app.button("Ban Player 2"));  // not for the first time
    app.check_all_reachable();
    app.shot("13-start-failed");
    app.confirm();
    app.choose("Start the game");
    app.room.player_fails(1, StartProblem::player_too_slow);
    app.wait();
    CHECK(app.button("Ban Player 2"));
    app.back();

    app.room.ends(RoomEnd::other_build_files, {"0123456789ab", "ba9876543210"});
    app.wait();
    app.check_all_reachable();
    app.shot("14-over");
    app.choose("Rebuild the game from scratch");
    CHECK(app.heading() == "Rebuild the game from scratch?");
    CHECK(app.on("Not now"));
    app.check_all_reachable();
    app.shot("15-rebuild");
    app.back();
    app.choose("Continue");
    app.wait();
    CHECK(app.heading() == "Online play");
    app.back();
    CHECK(app.heading() == "Mario Party Together");
    CHECK(app.count("close") == 1);
  }
}

TEST_CASE("online screens: every end, blocked room and refused invite is on a real screen") {
  App app;
  app.open_menu();
  for (int i = 0; i <= static_cast<int>(kLastRoomEnd); ++i) {
    const Ended ended{.why = static_cast<RoomEnd>(i)};
    app.room.ends(ended.why);
    app.wait();
    CHECK(app.heading() == end_text(ended, TitleId::mp4).heading);
    app.check_screen();
    app.check_all_reachable();
    app.confirm();
    app.wait();
    REQUIRE(app.heading() == "Online play");
  }
  app.choose("Find a room");
  for (int i = 1; i <= static_cast<int>(RowBlock::full); ++i) {
    app.room.list_arrives({row("x", "Room", static_cast<RowBlock>(i))});
    app.frames();
    CHECK(app.shows(row_block_text(static_cast<RowBlock>(i))));
    app.choose("Room\n");
    CHECK(app.shows(row_block_help(static_cast<RowBlock>(i), TitleId::mp4).substr(0, 20)));
  }
  CHECK(app.count("join_listed x") == 0);
  app.back();
  app.choose("Host a room");
  app.choose("Create the room");
  app.wait();
  for (int i = 1; i <= static_cast<int>(InviteProblem::other); ++i) {
    app.room.publish_refused(static_cast<InviteProblem>(i));
    app.frames();
    CHECK(app.shows(invite_problem_text(static_cast<InviteProblem>(i)).substr(0, 20)));
    app.check_screen();
  }
}

TEST_CASE("online screens: text from other people stays text, and fits") {
  App app;
  const std::string evil = "<h1>A</h1>&lt;b&gt;{{op_title}}\n\xE2\x80\xAE!";
  app.open_menu();
  app.choose("Find a room");
  RoomRow r = row("<id>\"", evil);
  r.ruleset_name = "<p>rules</p>";
  r.ruleset = std::vector<std::string>(20, std::string(200, 'W'));
  std::vector<RoomRow> many = {r};
  for (int i = 0; i < 60; ++i) many.push_back(row(std::to_string(i), std::string(200, 'W')));
  app.room.list_arrives(many);
  app.frames();
  CHECK(app.shows("<h1>A</h1>&lt;b&gt;{{op_title}}"));
  CHECK(app.shows("<p>rules</p>"));
  CHECK_FALSE(app.shows("\xE2\x80\xAE"));
  app.check_screen();
  app.shot("20-hostile-list");
  app.choose("&lt;b&gt;");
  app.room.let_in(4, false);
  app.room.rules_arrive();
  app.room.rename_room(evil);
  app.wait();
  app.check_screen();
}

TEST_CASE("online screens: while a game starts, nothing calls it off by accident") {
  App app;
  app.start_as_guest();
  CHECK(app.focused().empty());
  for (int i = 0; i < 3; ++i) {
    app.key(SDLK_RETURN);
    app.key(SDLK_SPACE);
    app.pad(kSouth);
    app.pad(SDL_GAMEPAD_BUTTON_START);
    for (const SDL_GamepadButton dir : {kDown, kUp, kLeft, kRight}) app.pad(dir);
    app.key(SDLK_DOWN);
  }
  CHECK(app.focused().empty());
  CHECK(app.count("cancel_start") == 0);
  // "Back" only puts the focus on Cancel; an arrow takes it away again.
  app.pad(kEast);
  CHECK(app.on("Cancel"));
  CHECK(app.count("cancel_start") == 0);
  app.pad(kDown);
  CHECK(app.focused().empty());
  app.pad(kSouth);
  CHECK(app.count("cancel_start") == 0);
  app.key(SDLK_ESCAPE);
  app.key(SDLK_ESCAPE);  // twice is still no
  CHECK(app.count("cancel_start") == 0);
  app.key(SDLK_RETURN);
  CHECK(app.count("cancel_start") == 1);
  app.wait();
  CHECK(app.shows("You called the start off."));
}

TEST_CASE("online screens: once the own game is loaded, a cancel leaves the room, so it asks") {
  App app;
  app.start_as_guest(/*host_save=*/true);
  CHECK(app.shows("Getting the save data"));
  app.room.save_arrives();
  app.frames();
  app.room.boot_ends(true);
  app.frames();
  CHECK(app.shows("Your game is loaded. Waiting for the other players."));
  app.shot("21-starting-loaded");
  app.click("Cancel");
  CHECK(app.heading() == "Leave the room?");
  CHECK(app.on("No, keep waiting"));
  app.confirm();
  CHECK(app.count("cancel_start") == 0);
  CHECK(app.heading() == "Starting the game");
  CHECK(app.focused().empty());
  // Everybody is ready while the question is up: there is nothing to cancel any more.
  app.click("Cancel");
  app.room.everybody_loaded();
  app.session.running = true;
  app.frames();
  CHECK_FALSE(app.overlay->hasFocus());
  app.session.running = false;
  app.room.game_ends();
  app.wait();
  CHECK(app.count("close") == 1);
  CHECK(app.count("cancel_start") == 0);
}

TEST_CASE("online screens: presses that queued up while the game loaded do nothing") {
  App app;
  app.with_guest();
  app.choose("Start the game");
  // The boot blocks; then its end and all the presses come in one pass.
  app.room.player_leaves(1);
  app.room.tick();
  for (int i = 0; i < 4; ++i)
    for (const bool down : {true, false}) app.overlay->handleEvent(App::key_event(SDLK_RETURN, down));
  app.frames();
  CHECK(app.heading() == "The game did not start");
  app.key(SDLK_RETURN);
  app.key(SDLK_ESCAPE);
  CHECK(app.heading() == "The game did not start");  // still within the time
  CHECK(app.count("cancel_start") == 0);
  CHECK(app.count("kick") == 0);
  app.wait();
  app.key(SDLK_RETURN);
  CHECK(app.heading() == "My room");
}

TEST_CASE("online screens: a key held down counts once") {
  App app;
  app.open_menu();
  app.key(SDLK_DOWN);
  app.key(SDLK_DOWN);
  REQUIRE(app.on("Host a room"));
  app.send(App::key_event(SDLK_RETURN, true));
  REQUIRE(app.on("Create the room"));
  for (int i = 0; i < 20; ++i) app.send(App::key_event(SDLK_RETURN, true, true));
  CHECK(app.count("host") == 0);
}

TEST_CASE("online screens: the focus stays with its button, and a press for one that went away is lost") {
  App app;
  app.with_guest();
  app.go("Player 2: remove...");
  app.room.player_leaves(1);
  app.frames();
  CHECK_FALSE(app.focused().empty());
  const auto calls = app.room.calls.size();
  app.confirm();
  CHECK(app.room.calls.size() == calls);
  app.wait();
  app.go("Close the room");
  app.room.publish_refused(InviteProblem::address_changed);  // other buttons, another order
  app.frames();
  CHECK(app.on("Close the room"));
  app.back();
  app.choose("Yes, close it");
  CHECK(app.count("leave") == 1);

  app.wait();
  app.choose("Find a room");
  app.room.list_arrives({row("a", "First"), row("b", "Second")});
  app.frames();
  app.go("Second");
  app.room.list_arrives({row("n", "New"), row("a", "First"), row("b", "Second")});
  app.frames();
  CHECK(app.on("Second"));
  app.confirm();
  CHECK(app.count("join_listed b") == 1);
}

TEST_CASE("online screens: controllers take the own seats, and a start locks them") {
  App app;
  app.by_keyboard = true;
  app.open_room();
  CHECK(app.shows("You: Keyboard"));
  app.choose("One more player on this PC");
  CHECK(app.shows("You: No controller"));
  app.go("Close the room");
  app.pad(kSouth, kPad2);  // takes the seat, and presses nothing
  CHECK(app.shows("You: Red pad"));
  CHECK(app.heading() == "My room");
  app.choose("Player 2: Red pad");  // the next free one
  CHECK(app.shows("Player 2: Red pad") == false);
  app.room.player_joins(1);
  app.room.player_ready(1);
  app.wait();
  if (app.shows("No controller")) app.pad(kSouth, kPad2);
  const auto seat_calls = [&] { return app.count("set_controller") + app.count("clear_controller") + app.count("claim_seat") + app.count("release_seat"); };
  app.choose("Start the game");
  REQUIRE(app.heading() == "Starting the game");
  const auto before = seat_calls();
  app.pad(kSouth, 99);
  app.pad(kSouth, kPad);
  app.key(SDLK_RETURN);
  CHECK(seat_calls() == before);
}

TEST_CASE("online screens: a guest hears of new rules and is not ready any more") {
  App app;
  app.be_guest();
  CHECK_FALSE(app.button("Start the game"));
  CHECK_FALSE(app.button("remove"));
  app.choose("I'm ready");
  app.room.host_confirms();
  app.frames();
  CHECK(app.shows("You are ready."));
  app.shot("22-lobby-guest");
  app.room.rules_arrive();
  app.frames();
  CHECK(app.shows("The host changed the rules."));
  app.wait();
  app.back();
  CHECK(app.heading() == "Leave the room?");
  app.back();
  CHECK(app.count("leave") == 0);
}

TEST_CASE("online screens: the direct invite shows only when asked, and says where it works") {
  App app;
  app.open_room();
  const std::string direct = app.room.snapshot().lobby.invite.direct;
  REQUIRE_FALSE(direct.empty());
  CHECK_FALSE(app.shows(direct));
  app.choose("Copy the invite code");
  char* copied = SDL_GetClipboardText();
  CHECK(std::string(copied) == "ABCD-EFGH");
  SDL_free(copied);
  app.choose("My connection");
  CHECK_FALSE(app.shows(direct));
  CHECK(app.shows("works only for PCs in your own home network"));
  app.choose("Show the direct invite");
  CHECK(app.shows(direct));
  app.shot("23-direct");
  app.choose("Copy the direct invite");
  app.back();
  app.choose("My connection");
  CHECK_FALSE(app.shows(direct));  // hidden again
  app.choose("Port: none");
  app.type("40000");
  app.confirm();
  CHECK_FALSE(app.shows("works only for PCs in your own home network"));
  app.back();
  app.back();
  app.choose("Yes, close it");
  app.wait();

  // It is pasted whole.
  app.choose("Join with an invite");
  app.choose("Paste");
  CHECK(app.shows(direct));
  app.confirm();
  CHECK(app.count("join_direct") == 1);
}

TEST_CASE("online screens: a text that is too long is not pasted in part") {
  App app;
  app.open_menu();
  app.choose("Join with an invite");
  SDL_SetClipboardText(std::string(5000, 'x').c_str());
  app.key(SDLK_V, SDL_KMOD_CTRL);
  CHECK(app.shows("The copied text is too long."));
  CHECK_FALSE(app.shows("xxx"));
}

TEST_CASE("online screens: without encryption nothing opens the room owner") {
  App app(/*encryption_works=*/false);
  CHECK_FALSE(app.button("Play Mario Party 4 online"));
  app.choose("Online play is not available");
  app.confirm();
  for (const SDL_GamepadButton b : {kSouth, kDown, kSouth, kEast}) app.pad(b);
  CHECK(app.room.calls.empty());
}

TEST_CASE("online screens: without a room owner the library does not offer them") {
  App app(true, /*has_room=*/false);
  CHECK_FALSE(app.shows("online"));
}

TEST_CASE("online screens: a wish to rebuild is kept until it worked") {
  App app;
  app.open_menu();
  app.room.ends(RoomEnd::other_build);
  app.wait();
  app.choose("Rebuild the game from scratch");
  app.choose("Close now and rebuild next time");
  CHECK(app.commands.quits == 1);

  app.overlay.reset();
  app.room.close();
  app.backend.rebuild_works = false;
  app.start();
  app.choose("Play Mario Party 4 online");
  CHECK(app.heading() == "Rebuild Mario Party 4 from scratch now?");
  app.shot("24-rebuild-now");
  app.confirm();
  for (int i = 0; i < 500 && !app.shows("synthetic failure"); ++i) {
    SDL_Delay(2);
    app.frame();
  }
  CHECK(app.shows("synthetic failure"));
  CHECK(app.count("open") == 1);
  app.back();

  app.backend.rebuild_works = true;
  app.choose("Play Mario Party 4 online");
  app.confirm();
  for (int i = 0; i < 500 && app.heading() != "Online play"; ++i) {
    SDL_Delay(2);
    app.frame();
  }
  CHECK(app.heading() == "Online play");
  CHECK(app.backend.rebuilds == 2);
  app.back();
  app.choose("Play Mario Party 4 online");
  CHECK(app.heading() == "Online play");  // not asked again
}

TEST_CASE("online screens: the settings of the last room are there again, without its password") {
  App app;
  app.open_menu();
  app.choose("Host a room");
  app.choose("Password: none");
  app.type("hunter2");
  app.confirm();
  app.choose("Players on this PC: 1");
  app.choose("Create the room");
  app.wait();
  std::ifstream in(app.user_dir / "online.json", std::ios::binary);
  const std::string file(std::istreambuf_iterator<char>(in), {});
  CHECK(OnlineSettings::parse(file).seats_here == 2);
  CHECK(file.find("hunter2") == std::string::npos);
  app.back();
  app.choose("Yes, close it");
  app.wait();
  app.choose("Host a room");
  CHECK(app.shows("Players on this PC: 2"));
  CHECK(app.shows("Password: none"));
}

TEST_CASE("online screens: a guest who joins while the host types a port") {
  App app;
  app.open_room();
  app.choose("My connection");
  app.choose("Port: none");
  app.type("40000");
  SUBCASE("before Done: nothing is taken, and the player is told") {
    app.room.player_joins(1);
    app.frames();
    app.confirm();
    CHECK(app.shows("Somebody is in the room now, so this can't change."));
    CHECK(app.count("set_manual_port") == 0);
    CHECK(app.saved().manual_port == 0);
    app.back();
    CHECK(app.shows("Port: none"));
  }
  SUBCASE("in the same moment: the page shows the port in use, and sends the saved one later") {
    app.room.player_joins(1);  // not in the snapshot yet
    app.confirm();
    CHECK(app.count("set_manual_port") == 1);
    CHECK(app.shows("Port: none"));
    CHECK(app.shows("Port 40000 is saved. It counts once nobody else is in the room."));
    app.wait();
    CHECK(app.count("set_manual_port") == 1);
    app.room.player_leaves(1);
    app.wait();
    CHECK(app.count("set_manual_port") == 2);
    CHECK(app.shows("Port: 40000"));
    CHECK_FALSE(app.shows("is saved"));
  }
}

TEST_CASE("online screens: the same for the typed address") {
  App app;
  app.open_room();
  app.choose("My connection");
  app.choose("Port: none");
  app.type("40000");
  app.confirm();
  app.choose("Address: found by itself");
  app.type("203.0.113.5");
  SUBCASE("before Done") {
    app.room.player_joins(1);
    app.frames();
    app.confirm();
    CHECK(app.shows("Somebody is in the room now"));
    CHECK(app.saved().manual_address.empty());
    CHECK(app.count("set_manual_port") == 1);
  }
  SUBCASE("in the same moment: sent again later, although the port is the same") {
    app.room.player_joins(1);
    app.confirm();
    app.wait();
    CHECK(app.count("set_manual_port") == 2);
    app.room.player_leaves(1);
    app.wait();
    CHECK(app.count("set_manual_port") == 3);
  }
  SUBCASE("in the same moment, and then a game: sent again when online play is opened again") {
    app.room.player_joins(1);
    app.confirm();
    app.room.player_ready(1);
    app.wait();
    app.back();
    app.choose("Start the game");
    app.room.boot_ends(true);
    app.frames();
    app.room.everybody_loaded();
    app.session.running = true;
    app.frames();
    app.session.running = false;
    app.room.game_ends();
    app.wait();
    REQUIRE(app.count("close") == 1);
    REQUIRE(app.count("set_manual_port") == 2);
    app.choose("Back to library");
    app.open_menu();
    CHECK(app.count("set_manual_port") == 3);
  }
  SUBCASE("taken: a guest who comes and goes later does not send it again") {
    app.confirm();
    app.wait();
    app.room.player_joins(1);
    app.wait();
    app.room.player_leaves(1);
    app.wait();
    CHECK(app.count("set_manual_port") == 2);
  }
}

TEST_CASE("online screens: a port that is not to be had is explained, and not asked for over and over") {
  App app;
  app.open_menu();
  app.room.port_problem = ManualPortProblem::port_in_use;
  app.choose("My connection");
  app.choose("Port: none");
  app.type("40000");
  app.confirm();
  app.wait();
  CHECK(app.count("set_manual_port") == 1);
  CHECK(app.heading() == "My connection");
  CHECK(app.shows("Another program uses the port you chose."));
  CHECK(app.shows("Port: none"));
  CHECK(app.shows("Port 40000 is saved, but could not be used."));
  app.back();
  CHECK(app.shows("Another program uses the port you chose."));
}

TEST_CASE("online screens: a press for \"ready\" counts only for the button and the rules that were shown") {
  App app;
  app.be_guest();
  app.go("I'm ready");
  app.room.rules_arrive();
  app.frames();
  REQUIRE(app.on("I'm ready"));
  app.confirm();  // meant for the rules before
  CHECK(app.count("ready") == 0);
  app.wait();
  app.confirm();
  CHECK(app.count("ready") == 1);
  app.room.host_confirms();
  app.wait();
  REQUIRE(app.on("I'm not ready any more"));
  app.room.rules_arrive();
  app.frames();
  app.confirm();  // meant for "not ready"
  CHECK(app.count("ready") == 1);
  CHECK(app.count("not ready") == 0);
}

TEST_CASE("online screens: a guest whose controller is unplugged is told, and gets the seat back") {
  App app;
  app.be_guest();
  app.choose("I'm ready");
  app.room.host_confirms();
  app.wait();
  CHECK(app.shows("You: Blue pad"));
  const input::DeviceId pad{input::DeviceKind::gamepad, kPad};
  const std::string told = "One of your seats has no controller.";
  CHECK_FALSE(app.shows(told));
  app.input->ports().device_removed(pad);
  SUBCASE("by the owner") {
    app.room.unplugged(pad);
    app.wait();
    CHECK(app.shows(told));
    CHECK(app.shows("You: No controller"));
    app.by_keyboard = true;
    app.room.set_controller(1, pad);  // only so that the keyboard does not take the seat
    app.room.unplugged(pad);
    app.plug_in(79);
    app.room.plugged_in_again({input::DeviceKind::gamepad, 79});
    app.wait();
    CHECK(app.shows("You: Blue pad"));
    CHECK_FALSE(app.shows(told));
    CHECK(app.button("I'm ready"));
  }
  SUBCASE("with a press, when the owner still lists the one that is gone") {
    app.frames();
    CHECK(app.shows(told));
    app.plug_in(79);
    app.pad(kSouth, 79);
    CHECK(app.shows("You: Blue pad"));
    CHECK_FALSE(app.shows(told));
    CHECK(app.count("not ready") == 0);  // the press did nothing else
  }
}

TEST_CASE("online screens: the focus goes to the main button when it comes up later, unless the player moved") {
  App app;
  app.open_menu();
  CHECK(app.on("Find a room"));
  app.choose("Join with an invite");
  app.type("ABCD-EFGH");
  app.confirm();
  app.room.let_in(4, false);
  app.wait();
  CHECK_FALSE(app.button("I'm ready"));
  SUBCASE("not moved") {
    app.room.rules_arrive();
    app.frames();
    CHECK(app.on("I'm ready"));
    app.confirm();  // it has only just come up
    CHECK(app.count("ready") == 0);
  }
  SUBCASE("moved") {
    app.go("Leave the room");
    app.room.rules_arrive();
    app.wait();
    CHECK(app.on("Leave the room"));
  }
}

TEST_CASE("online screens: a second room with the same id is left out") {
  App app;
  app.open_menu();
  app.choose("Find a room");
  app.broken_owner = true;
  app.room.list_arrives({row("a", "First"), row("a", "Twin"), row("b", "Second")});
  app.frames();
  CHECK(app.shows("2 rooms."));
  CHECK_FALSE(app.shows("Twin"));
  app.choose("Second");
  CHECK(app.count("join_listed b") == 1);
}

TEST_CASE("online screens: a typed password is gone once its screen is closed") {
  App app;  // for RmlUi
  Rml::Context* context = Rml::CreateContext("prompts", Rml::Vector2i(1280, 720));
  REQUIRE(context);
  {
    Rml::DataModelConstructor c = context->CreateDataModel("ui");
    REQUIRE(static_cast<bool>(c));
    LauncherFlow flow;
    RulesetScreens screens(flow, app.user_dir, [](const std::string&) { return false; });
    screens.bind(c);
    Rml::DataModelHandle model = c.GetModelHandle();
    const auto ask = [&] {
      TextPrompt p;
      p.max_chars = 32;
      p.secret = true;
      p.done = [](const std::string&) { return std::string(); };
      screens.prompt(std::move(p));
      screens.on_text("hunter2");
      screens.refresh(model, {});
      REQUIRE(screens.typed() == "hunter2");
    };
    ask();
    flow.back();  // after Done, or when the page under it went away
    screens.refresh(model, {});
    CHECK(screens.typed().empty());
    ask();
    screens.on_back();
    screens.refresh(model, {});
    CHECK(screens.typed().empty());
    Rml::RemoveContext("prompts");
  }
}

TEST_CASE("online screens: a guest who changes the controller stays ready") {
  App app;
  app.be_guest();
  app.choose("I'm ready");
  app.room.host_confirms();
  app.wait();
  const input::DeviceId blue{input::DeviceKind::gamepad, kPad};
  const input::DeviceId red{input::DeviceKind::gamepad, kPad2};
  const std::vector<input::DeviceId>& devices = app.room.snapshot().lobby.seats[1].devices;
  REQUIRE(devices == std::vector<input::DeviceId>{blue});
  SUBCASE("the new one is set before the old one is cleared") {
    app.go("Player 2: Blue pad");
    app.room.calls.clear();
    app.confirm();
    CHECK(app.room.calls == std::vector<std::string>{"set_controller", "clear_controller"});
    CHECK(devices == std::vector<input::DeviceId>{red});
  }
  SUBCASE("of two on the seat, the one that is next stays") {
    app.room.clear_controller(blue);
    app.room.set_controller(1, red);
    app.room.set_controller(1, blue);
    app.frames();
    REQUIRE(devices.size() == 2);
    app.choose("Player 2: ");
    CHECK(devices == std::vector<input::DeviceId>{red});
  }
  CHECK(app.shows("You are ready."));
}

TEST_CASE("online screens: a click right after new rules does not agree to them") {
  App app;
  app.be_guest();
  app.go("Leave the room");  // the focus is on another button
  app.room.rules_arrive();
  app.frames();
  app.click("I'm ready");
  CHECK(app.count("ready") == 0);
  app.wait();
  app.click("I'm ready");
  CHECK(app.count("ready") == 1);
}
