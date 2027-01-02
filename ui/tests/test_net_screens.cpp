// The online game's panels in the real launcher (P2-62), by keyboard and one gamepad, on the
// dummy video driver. All states are made up; what they say is tested in test_net_overlay.cpp.
//
// For a look at the design: MPT_UI_NET_SHOTS=<folder> writes <folder>/<state>.bmp at 1280x720.
// The stripes behind the panels stand for the game.

#include <doctest/doctest.h>

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "event_routing.h"
#include "focus_rml.h"
#include "mpt/input/sdl_input.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/ui/launcher.h"
#include "net_words.h"
#include "overlay.h"
#include "temp_root.h"
#include "ui_host.h"

using namespace mpt;
using ui::NetCommand;
using ui::NetRole;
using ui::NetStatus;
using net::lockstep::EndReason;
using net::lockstep::PauseCause;
using net::lockstep::SessionState;
namespace fs = std::filesystem;

namespace {

constexpr std::uint64_t kTickNs = 16'666'667;

struct Shell final : shell::IShellCommands {
  void requestStart(const shell::StartRequest&) override {}
  void requestPause() override { ++pauses; }
  void requestResume() override {}
  void requestStop() override { ++stops; }
  void requestQuit() override {}
  int pauses = 0;
  int stops = 0;
};

struct App {
  SDL_Window* window = nullptr;
  SDL_Renderer* renderer = nullptr;
  std::unique_ptr<input::SdlInput> input;
  Shell commands;
  shell::SessionStatus session;
  std::optional<NetStatus> net;
  std::vector<NetCommand> asked;
  fs::path user_dir = mpt::ui::test::temp_root() / "mpt_ui_net_screens_tests";
  std::unique_ptr<shell::IOverlay> overlay;
  std::uint64_t tick = 0;

  explicit App(bool encryption = true) {
    if (!SDL_getenv("MPT_UI_NET_SHOTS")) {
      SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
      SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    }
    REQUIRE(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD));
    REQUIRE(SDL_CreateWindowAndRenderer("net ui test", 1280, 720, SDL_WINDOW_HIDDEN, &window, &renderer));
    input = std::make_unique<input::SdlInput>();
    fs::remove_all(user_dir);
    fs::create_directories(user_dir);
    shell::UiHost host;
    host.commands = &commands;
    host.window = window;
    host.ports = &input->ports();
    host.titles = {TitleId::mp4};
    host.user_dir = user_dir;
    host.cache_dir = user_dir / "cache";
    host.status = [this] { return session; };
    ui::LauncherOptions options;
    options.asset_root = fs::path(MPT_UI_SOURCE_DIR);
    options.start_encryption = [encryption] { return encryption; };
    options.online.status = [this] { return net; };
    options.online.command = [this](NetCommand c) { asked.push_back(c); };
    overlay = ui::make_launcher(host, options);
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

  void frames(int n = 2) {
    for (int i = 0; i < n; ++i) {
      if (net && net->state == SessionState::running && moving) ++net->next_frame;
      overlay->update(tick++ * kTickNs);
    }
  }
  bool moving = true;  // the game steps

  void play(NetRole role) {
    session.running = true;
    net = NetStatus{};
    net->role = role;
    net->input_delay = 4;
    net->next_frame = 1000;
    if (role == NetRole::host) {
      net->links = {{0b0010, 38, 0}, {0b0100, 85, 0}, {0b1000, 52, 0}};
    } else {
      net->links = {{0b0001, 38, 0}};
    }
    frames(3);
  }
  void pause(PauseCause cause, std::uint8_t lost = 0) {
    net->state = SessionState::paused;
    net->cause = cause;
    net->lost_seats = lost;
    frames(60);  // past the guard against a stray press
  }
  void end(EndReason reason) {
    net->state = SessionState::ended;
    net->end = reason;
    frames(60);
  }

  void route(const SDL_Event& e) {
    shell::route_event(e, overlay.get(), *input);
    frames();
  }
  void pad(SDL_GamepadButton button) {
    SDL_Event e{};
    e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    e.gbutton.which = 77;
    e.gbutton.button = static_cast<Uint8>(button);
    e.gbutton.down = true;
    route(e);
    e.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.down = false;
    route(e);
  }
  void key(SDL_Keycode code, bool repeat = false) {
    SDL_Event e{};
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.key = code;
    e.key.scancode = SDL_GetScancodeFromKey(code, nullptr);
    e.key.down = true;
    e.key.repeat = repeat;
    route(e);
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    e.key.repeat = false;
    route(e);
  }

  // Events of one pass of the shell's loop: no update() between them.
  void key_now(SDL_Keycode code, bool down = true, bool repeat = false) {
    SDL_Event e{};
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.key = code;
    e.key.scancode = SDL_GetScancodeFromKey(code, nullptr);
    e.key.down = down;
    e.key.repeat = repeat;
    shell::route_event(e, overlay.get(), *input);
  }
  void pad_now(SDL_GamepadButton button) {
    SDL_Event e{};
    e.gbutton.which = 77;
    e.gbutton.button = static_cast<Uint8>(button);
    e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    e.gbutton.down = true;
    shell::route_event(e, overlay.get(), *input);
    e.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.down = false;
    shell::route_event(e, overlay.get(), *input);
  }
  // A held key, as the system repeats it.
  void hold(SDL_Keycode code, int repeats) {
    for (int i = 0; i < repeats; ++i) {
      key_now(code, true, true);
      frames();
    }
  }
  void click(Rml::Vector2f at) {
    SDL_Event e{};
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.x = at.x;
    e.motion.y = at.y;
    route(e);
    e = {};
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    e.button.button = SDL_BUTTON_LEFT;
    e.button.x = at.x;
    e.button.y = at.y;
    route(e);
    e.type = SDL_EVENT_MOUSE_BUTTON_UP;
    route(e);
  }
  // Double-clicks the focused button at every height; no question may be answered by it.
  void double_click_everywhere() {
    Rml::Element* button = Rml::GetContext("launcher")->GetFocusElement();
    REQUIRE(button);
    const std::string panel = text();
    const Rml::Vector2f from = button->GetAbsoluteOffset(Rml::BoxArea::Border);
    const Rml::Vector2f size = button->GetBox().GetSize(Rml::BoxArea::Border);
    for (float y = 3; y < size.y; y += 6) {
      INFO(panel << " at " << y);
      const Rml::Vector2f at(from.x + 60, from.y + y);
      click(at);
      REQUIRE(shows("No, stay"));
      click(at);
      REQUIRE(asked.empty());
      if (shows("No, stay")) key(SDLK_ESCAPE);
      REQUIRE(text() == panel);
      frames(60);
    }
  }

  Rml::ElementDocument* doc() const {
    Rml::Context* context = Rml::GetContext("launcher");
    for (int i = 0; i < context->GetNumDocuments(); ++i)
      if (context->GetDocument(i)->IsVisible()) return context->GetDocument(i);
    return nullptr;
  }
  std::string title() const { return doc() ? doc()->GetTitle() : ""; }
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
    if (doc()) gather(doc(), out);
    return out;
  }
  bool shows(const std::string& needle) const { return text().find(needle) != std::string::npos; }
  std::string focused() const {
    std::string out;
    if (Rml::Element* el = Rml::GetContext("launcher")->GetFocusElement()) gather(el, out);
    return out.substr(0, out.find('\n'));
  }

  // Everything on the screen is readable, inside it, and in a player's words.
  void check(const std::string& name) {
    INFO(name << ": " << text());
    CHECK(ui::test::developer_word(text()) == "");
    Rml::ElementList all;
    doc()->QuerySelectorAll(all, "h1, h2, p, .btn, .panel, .line, .note, .hints");
    for (Rml::Element* el : all) {
      if (!el->IsVisible(true)) continue;
      const Rml::Vector2f at = el->GetAbsoluteOffset(Rml::BoxArea::Border);
      const Rml::Vector2f size = el->GetBox().GetSize(Rml::BoxArea::Border);
      CHECK(at.x >= 0);
      CHECK(at.y >= 0);
      CHECK(at.x + size.x <= 1280);
      CHECK(at.y + size.y <= 720);
    }
    const char* folder = SDL_getenv("MPT_UI_NET_SHOTS");
    if (!folder) return;
    frames(30);
    SDL_SetRenderDrawColor(renderer, 58, 74, 96, 255);
    SDL_RenderClear(renderer);
    SDL_SetRenderDrawColor(renderer, 70, 92, 112, 255);
    for (int x = 0; x < 1280; x += 160) {
      const SDL_FRect stripe{static_cast<float>(x), 0, 80, 720};
      if (net) SDL_RenderFillRect(renderer, &stripe);
    }
    overlay->render(renderer, 1280, 720);
    if (SDL_Surface* s = SDL_RenderReadPixels(renderer, nullptr)) {
      SDL_SaveBMP(s, (fs::path(folder) / (name + ".bmp")).string().c_str());
      SDL_DestroySurface(s);
    }
    SDL_RenderPresent(renderer);
  }
};

}  // namespace

TEST_CASE("online game: the strip leaves the input to the game, the menu takes it") {
  App app;
  app.play(NetRole::peer);
  CHECK(app.title() == "Online game running");
  CHECK_FALSE(app.overlay->hasFocus());
  CHECK(app.shows("Ping: 38 ms"));
  app.check("01-running");
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);  // the game's
  CHECK_FALSE(app.overlay->hasFocus());

  app.pad(SDL_GAMEPAD_BUTTON_GUIDE);
  CHECK(app.title() == "Online game");
  CHECK(app.overlay->hasFocus());
  CHECK(app.commands.pauses == 0);  // nobody can pause an online game alone
  CHECK(app.focused() == "Back to the game");
  app.check("02-menu-player");
  app.pad(SDL_GAMEPAD_BUTTON_START);
  CHECK_FALSE(app.overlay->hasFocus());
  app.key(SDLK_ESCAPE);
  CHECK(app.overlay->hasFocus());
  app.key(SDLK_ESCAPE);
  CHECK_FALSE(app.overlay->hasFocus());
  CHECK(app.asked.empty());
}

TEST_CASE("online game: a player leaves, by gamepad alone") {
  App app;
  app.play(NetRole::peer);
  app.pad(SDL_GAMEPAD_BUTTON_GUIDE);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  CHECK(app.focused() == "Leave the game");
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
  CHECK(app.focused() == "No, stay");
  app.check("03-leave-question");
  app.pad(SDL_GAMEPAD_BUTTON_EAST);
  CHECK(app.focused() == "Back to the game");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  CHECK(app.asked.empty());
  app.frames(60);  // the question has been up long enough to be read
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
  REQUIRE(app.asked == std::vector{NetCommand::leave});
  CHECK_FALSE(app.shows("Select"));  // there is nothing to select
  app.check("04-leaving");
  CHECK(app.commands.stops == 0);
  app.net->state = SessionState::ended;
  app.net->end = EndReason::left;
  app.frames();
  CHECK(app.commands.stops == 1);
  app.session.running = false;
  app.frames();
  CHECK(app.title() == "Party over");
  CHECK(app.asked.size() == 1);
}

TEST_CASE("online game: the host ends it for everyone") {
  App app;
  app.play(NetRole::host);
  app.key(SDLK_ESCAPE);
  app.check("05-menu-host");
  app.key(SDLK_DOWN);
  app.key(SDLK_RETURN);
  app.check("06-end-question");
  app.frames(60);
  app.key(SDLK_DOWN);
  app.key(SDLK_RETURN);
  CHECK(app.asked == std::vector{NetCommand::end_for_everyone});
}

TEST_CASE("online game: a double click asks, and does not answer") {
  for (const NetRole role : {NetRole::host, NetRole::peer}) {
    for (const bool recovery : {false, true}) {
      for (const PauseCause cause : {PauseCause::peer_lost, PauseCause::desync}) {
        App app;
        app.play(role);
        app.net->recovery = recovery;
        app.pause(cause, cause == PauseCause::peer_lost ? 0b0100 : 0);
        app.double_click_everywhere();
      }
    }
  }
}

TEST_CASE("online game: two presses in one pass of the loop do not answer a question not yet drawn") {
  for (const bool keyboard : {true, false}) {
    App app;
    app.play(NetRole::host);
    app.key(SDLK_ESCAPE);
    app.frames(60);
    app.key(SDLK_DOWN);
    REQUIRE(app.focused() == "End the game for everyone");
    for (int i = 0; i < 2; ++i) {
      if (keyboard) {
        app.key_now(SDLK_RETURN);
        app.key_now(SDLK_RETURN, false);
      } else {
        app.pad_now(SDL_GAMEPAD_BUTTON_SOUTH);
      }
    }
    CHECK(app.asked.empty());
    app.frames();
    CHECK(app.asked.empty());
    CHECK(app.shows("End the game for everyone?"));
    CHECK(app.focused() == "No, stay");
  }
}

TEST_CASE("online game: a press on buttons no longer the panel's does nothing, however late") {
  // The guard cannot help here: the menu was up for long, and closing it needs no guard.
  App app;
  app.play(NetRole::peer);
  app.key(SDLK_ESCAPE);
  app.frames(60);
  REQUIRE(app.focused() == "Back to the game");
  app.key_now(SDLK_ESCAPE);          // closes the menu
  app.key_now(SDLK_ESCAPE, false);
  app.key_now(SDLK_ESCAPE);          // and opens it anew
  app.key_now(SDLK_RETURN);          // meant for no button that is drawn
  app.frames();
  CHECK(app.title() == "Online game");
}

TEST_CASE("online game: a held key answers no panel, and nothing after it") {
  for (const SDL_Keycode code : {SDLK_RETURN, SDLK_KP_ENTER, SDLK_SPACE}) {
    INFO("key " << code);
    App app;
    app.play(NetRole::peer);
    app.end(EndReason::host_ended);
    app.hold(code, 60);  // held since the game
    CHECK(app.title() == "Online game");
    app.key_now(code, false);
    app.session.running = false;
    app.frames();

    app.key_now(code);  // a real press: "Continue", and then held on
    app.frames();
    CHECK(app.title() == "Party over");
    app.hold(code, 60);
    CHECK(app.title() == "Party over");
    app.key_now(code, false);
    app.net.reset();
    app.frames();
    app.key_now(code);
    app.frames();
    CHECK(app.title() == "Library");
    app.key_now(code, false);
  }
}

TEST_CASE("online game: a key held when the panel is closed by gamepad does nothing after it") {
  App app;
  app.play(NetRole::peer);
  app.end(EndReason::host_ended);
  app.hold(SDLK_KP_ENTER, 3);
  app.session.running = false;
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
  REQUIRE(app.title() == "Party over");
  app.hold(SDLK_KP_ENTER, 20);
  CHECK(app.title() == "Party over");
}

TEST_CASE("local game: a held key works on the pause screen as ever, also after an online game") {
  for (const bool online_before : {false, true}) {
    App app;
    if (online_before) {
      app.play(NetRole::peer);
      app.key(SDLK_ESCAPE);
      app.key_now(SDLK_RETURN);  // back to the game, which gets the release
      app.frames();
      REQUIRE_FALSE(app.overlay->hasFocus());
      app.net.reset();
    }
    app.session.running = true;
    app.frames();
    app.key(SDLK_ESCAPE);
    REQUIRE(app.title() == "Paused");
    app.hold(SDLK_RETURN, 1);
    CHECK_FALSE(app.overlay->hasFocus());  // resumed
  }
}

TEST_CASE("online game: waiting for a player") {
  App app;
  app.play(NetRole::host);
  app.net->links[1].silent_us = 3'000'000;
  app.frames();
  CHECK(app.shows("Waiting for Player 3."));
  CHECK_FALSE(app.overlay->hasFocus());
  app.check("07-waiting-host");
  app.play(NetRole::peer);
  app.moving = false;
  app.frames(130);
  CHECK(app.shows("Waiting for the other players."));
  app.check("08-waiting-player");
}

TEST_CASE("online game: pauses") {
  App app;
  app.play(NetRole::host);
  app.pause(PauseCause::peer_lost, 0b0100);
  CHECK(app.overlay->hasFocus());
  CHECK(app.focused() == "End the game for everyone");
  app.check("09-player-lost-host");
  app.net->recovery = true;
  app.net->links.erase(app.net->links.begin() + 1);
  app.frames();
  app.check("10-player-lost-host-can-return");
  app.net->links.push_back({0b0100, 90, 0});
  app.net->syncing = 1;
  app.frames();
  app.check("11-player-returns-host");
  app.play(NetRole::host);
  app.pause(PauseCause::desync);
  app.check("12-out-of-step-host");
  app.net->recovery = true;
  app.net->syncing = 3;
  app.frames();
  app.net->syncing = 1;
  app.frames();
  CHECK(app.shows("2 of 3 PCs are ready."));
  app.check("13-matching-host");

  app.play(NetRole::peer);
  app.pause(PauseCause::peer_lost, 0b0100);
  CHECK(app.focused() == "Leave the game");
  app.check("14-player-lost-player");
  app.net->recovery = true;
  app.frames();
  app.check("15-player-lost-player-can-return");
  app.play(NetRole::peer);
  app.pause(PauseCause::desync);
  app.check("16-out-of-step-player");
  app.net->recovery = true;
  app.frames();
  app.check("17-matching-player");
  app.net->synced = true;
  app.frames();
  app.check("18-matching-player-ready");
  app.play(NetRole::peer);
  app.net->rejoining = true;
  app.net->recovery = true;
  app.net->next_frame = 0;
  app.pause(PauseCause::peer_lost);
  app.check("19-coming-back");
  app.net->next_frame = 60 * 754;
  app.frames();
  app.check("20-coming-back-playing-through");
  CHECK(app.asked.empty());
  CHECK(app.commands.stops == 0);
}

TEST_CASE("online game: the reason it ended stays until it is read") {
  const std::vector<std::pair<EndReason, std::string>> ends = {
      {EndReason::host_ended, "21-end-host-ended"},   {EndReason::host_lost, "22-end-host-lost"},
      {EndReason::desync, "23-end-out-of-step"},      {EndReason::host_values, "24-end-host-values"},
      {EndReason::malformed, "25-end-not-understood"}, {EndReason::halted, "26-end-game-stopped"},
      {EndReason::resim_failed, "27-end-coming-back"}};
  for (const auto& [reason, name] : ends) {
    App app;
    app.play(NetRole::peer);
    app.net->state = SessionState::ended;
    app.net->end = reason;
    app.frames();
    app.key(SDLK_RETURN);  // the player was playing: this press is not an answer
    CHECK(app.title() == "Online game");
    app.end(reason);
    app.key(SDLK_RETURN, true);  // nor is a held key
    CHECK(app.title() == "Online game");
    app.session.running = false;  // the shell may be done first
    app.frames();
    CHECK(app.title() == "Online game");
    CHECK(app.focused() == "Continue");
    app.check(name);
    app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
    CHECK(app.title() == "Party over");
    app.net.reset();
    app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
    CHECK(app.title() == "Library");
  }
}

TEST_CASE("online game: a player who could not come back reads why") {
  using net::lobby::RefuseReason;
  const std::vector<std::pair<std::optional<RefuseReason>, std::string>> reasons = {
      {RefuseReason::in_session, "30-refused-not-yet"},
      {RefuseReason::banned, "31-refused-banned"},
      {RefuseReason::password, "32-refused-password"},
      {RefuseReason::app_version, "33-refused-version"},
      {std::nullopt, "34-refused-general"}};
  for (const auto& [reason, name] : reasons) {
    App app;
    app.play(NetRole::peer);
    if (reason) app.net->refusal = static_cast<std::uint8_t>(*reason);
    app.end(EndReason::refused);
    CHECK(app.focused() == "Continue");
    app.check(name);
    app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
    CHECK(app.commands.stops == 1);
  }
}

TEST_CASE("online play not available: the library says so, local play stays") {
  {
    App app;
    CHECK_FALSE(app.shows("Online play is not available"));
  }
  App app(false);
  CHECK(app.title() == "Library");
  CHECK(app.shows("Online play is not available"));
  app.check("28-library-no-online");
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  app.pad(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  REQUIRE(app.focused() == "Online play is not available");
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
  CHECK(app.title() == "Online play is not available");
  CHECK(app.shows("Games on this PC alone work as usual."));
  app.check("29-online-not-available");
  app.pad(SDL_GAMEPAD_BUTTON_SOUTH);
  CHECK(app.title() == "Library");
}
