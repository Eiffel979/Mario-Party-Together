// The launcher overlay (P1-23): RmlUi documents bound to the ui/model flows.
//
// Determinism (ADR 0010 §3): this file never sees a runtime, an adapter, a Session, a
// SaveState, a replay or the seed. It asks the shell for start, pause, resume, stop and
// quit through IShellCommands, and reads the session only through SessionStatus. Host
// time is used for animation and key repeat only.

#include "mpt/ui/launcher.h"

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "input_sdl.h"
#include "durable_file.h"
#include "focus_rml.h"
#include "mpt/asset_import/known_dumps.h"
#include "mpt/input/sdl_input.h"
#include "mpt/net/crypto/noise.h"
#include "mpt/ui/model/file_browser.h"
#include "mpt/ui/model/import_flow.h"
#include "mpt/ui/model/launcher_flow.h"
#include "mpt/ui/model/library.h"
#include "mpt/ui/model/nav_repeat.h"
#include "mpt/ui/model/net_overlay.h"
#include "mpt/ui/model/online_pages.h"
#include "mpt/ui/model/path_text.h"
#include "mpt/ui/model/ruleset_text.h"
#include "mpt/ui/model/seating.h"
#include "mpt/rules/title_rules.h"
#include "online_screens.h"
#include "render_sdl.h"
#include "ruleset_screens.h"
#include "system_sdl.h"

namespace mpt::ui {
namespace {

namespace fs = std::filesystem;

// ---- View data bound to the documents ----------------------------------------------

struct TitleRow {
  Rml::String name;
  Rml::String detail;
  Rml::String status;
  bool operator==(const TitleRow&) const = default;
};
struct FileRow {
  Rml::String label;
  Rml::String kind;  // "up", "root", "folder", "file"
  bool operator==(const FileRow&) const = default;
};
struct DeviceRow {
  Rml::String name;
  Rml::String port;
  bool operator==(const DeviceRow&) const = default;
};
struct PortRow {
  Rml::String label;
  Rml::String summary;
  bool seated = false;
  bool operator==(const PortRow&) const = default;
};

struct View {
  std::vector<TitleRow> titles;
  bool has_titles = false;
  Rml::String library_message;

  Rml::String files_location;
  std::vector<FileRow> files;
  Rml::String files_error;

  Rml::String imp_title;    // "Adding a game" / "Checking your game"
  Rml::String imp_phase;    // "busy", "done", "rejected"
  Rml::String imp_file;
  Rml::String imp_stage;
  Rml::String imp_width = "0%";  // progress bar width, e.g. "42%"
  Rml::String imp_heading;
  Rml::String imp_message;

  Rml::String seat_title;
  std::vector<DeviceRow> devices;
  std::vector<PortRow> ports;
  bool seat_ready = false;
  bool seat_starting = false;
  bool seat_quick = false;  // "Keyboard + controller" is offered
  Rml::String seat_note;
  Rml::String seat_status;

  Rml::String pause_title;
  Rml::String pause_turn;  // "Turn 3/20", or empty
  bool has_turn = false;

  bool end_pending = false;  // the stop has not been applied yet
  Rml::String end_heading;
  Rml::String end_detail;
  Rml::String end_replay;

  bool online_ok = true;
  std::vector<Rml::String> online_titles;  // in the order of `titles`; empty: no online rooms
  Rml::String net_strip;
  Rml::String net_note;
  Rml::String net_heading;
  std::vector<Rml::String> net_lines;
  std::vector<Rml::String> net_facts;
  std::vector<Rml::String> net_buttons;
  bool net_progress = false;
  Rml::String net_width = "0%";
};

// ---- The native file dialog's answer arrives on another thread --------------------

struct DialogInbox {
  std::mutex mutex;
  std::optional<std::string> path;
};
DialogInbox& dialog_inbox() {
  static DialogInbox inbox;  // outlives any launcher, so a late callback is harmless
  return inbox;
}

void SDLCALL on_dialog_result(void*, const char* const* files, int) {
  if (!files || !files[0]) return;  // error or cancelled
  DialogInbox& inbox = dialog_inbox();
  const std::lock_guard lock(inbox.mutex);
  inbox.path = files[0];
}

const char* const kDocuments[] = {"library", "add_dump", "files", "import", "seating", "pause", "session_end",
                                  "rulesets", "ruleset_detail", "ruleset_editor", "ruleset_minigames", "text_entry", "confirm",
                                  "online_error", "net_panel", "net_strip", "online_page", "online_rooms", "online_panel"};

const char* document_for(Screen screen) {
  switch (screen) {
    case Screen::library: return "library";
    case Screen::add_dump: return "add_dump";
    case Screen::file_browser: return "files";
    case Screen::import: return "import";
    case Screen::seating: return "seating";
    case Screen::pause: return "pause";
    case Screen::session_end: return "session_end";
    case Screen::online_error: return "online_error";
    case Screen::playing: return nullptr;
    default: break;
  }
  if (const char* name = OnlineScreens::document_for(screen)) return name;
  return RulesetScreens::document_for(screen);
}

// Their buttons come with their data, and their focus is the launcher's own.
bool data_screen(Screen screen) { return RulesetScreens::owns(screen) || OnlinePages::owns(screen); }

OnlineSettings read_online_settings(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return OnlineSettings::parse(std::string(std::istreambuf_iterator<char>(in), {}));
}

fs::path find_asset_root(const fs::path& requested) {
  if (!requested.empty()) return requested;
  if (const char* base = SDL_GetBasePath()) {
    const fs::path next_to_exe = from_utf8(base) / "ui";
    std::error_code ec;
    if (fs::is_regular_file(next_to_exe / "screens" / "library.rml", ec)) return next_to_exe;
  }
  return from_utf8(MPT_UI_SOURCE_DIR);
}

bool is_pause_action(const SDL_Event& e) {
  // input/'s host-reserved binding (ADR 0010 §3.2), the same one the shell routes with.
  // Whatever input/ reserves (Esc, Guide, and any gamepad combination it adds) opens the
  // pause screen without a change here.
  return input::SdlInput::host_action(e) == input::HostAction::pause;
}

std::optional<NavDir> arrow_dir(SDL_Keycode key) {
  switch (key) {
    case SDLK_UP: return NavDir::up;
    case SDLK_DOWN: return NavDir::down;
    case SDLK_LEFT: return NavDir::left;
    case SDLK_RIGHT: return NavDir::right;
    default: return std::nullopt;
  }
}

std::optional<NavDir> dpad_dir(Uint8 button) {
  switch (button) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return NavDir::up;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return NavDir::down;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return NavDir::left;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return NavDir::right;
    default: return std::nullopt;
  }
}

std::string percent(double fraction) {
  const int p = static_cast<int>(fraction * 100.0 + 0.5);
  return std::to_string(p < 0 ? 0 : (p > 100 ? 100 : p)) + "%";
}

// ---- The launcher ------------------------------------------------------------------

class Launcher final : public shell::IOverlay {
 public:
  Launcher(const shell::UiHost& host, fs::path root, std::function<bool(const std::string&)> open_folder,
           const LauncherOptions& options, bool online_ok)
      : host_(host),
        root_(std::move(root)),
        renderer_(SDL_GetRenderer(host.window)),
        render_(renderer_),
        backend_(host.known_dumps, host.cache_dir, host.recipe),
        import_(options.import_backend ? *options.import_backend : backend_),
        seating_(*host.ports),
        rulesets_(flow_, host.user_dir, std::move(open_folder)),
        online_(options.online),
        title_rules_(rules::builtin_title_rules()),
        // Without encryption there is no room: nothing can open one.
        pages_(online_ok ? options.room : nullptr, flow_, rulesets_.choice(), rulesets_, *host.ports, title_rules_, pages_host(),
               read_online_settings(host.user_dir / "online.json")),
        rooms_(pages_) {
    view_.online_ok = online_ok;
  }

  ~Launcher() override {
    if (context_) Rml::RemoveContext(context_->GetName());
    if (initialised_) Rml::Shutdown();
  }

  bool init() {
    if (!renderer_ || !host_.commands || !host_.ports || !host_.status) {
      std::fprintf(stderr, "ui: the shell did not provide a window, renderer, commands, ports or status\n");
      return false;
    }
    Rml::SetRenderInterface(&render_);
    Rml::SetSystemInterface(&system_);
    Rml::SetFileInterface(&files_);
    if (!Rml::Initialise()) {
      std::fprintf(stderr, "ui: RmlUi did not initialise\n");
      return false;
    }
    initialised_ = true;
    const fs::path font = root_ / "assets" / "fonts" / "LatoLatin-Regular.ttf";
    if (!Rml::LoadFontFace(to_utf8(font), /*fallback_face=*/true)) {
      std::fprintf(stderr, "ui: could not load the font %s\n", to_utf8(font).c_str());
      return false;
    }
    int w = 0;
    int h = 0;
    SDL_GetCurrentRenderOutputSize(renderer_, &w, &h);
    context_ = Rml::CreateContext("launcher", Rml::Vector2i(w > 0 ? w : 1280, h > 0 ? h : 720));
    if (!context_ || !bind_model()) {
      std::fprintf(stderr, "ui: could not create the launcher context\n");
      return false;
    }
    for (const char* name : kDocuments) {
      const fs::path file = root_ / "screens" / (std::string(name) + ".rml");
      Rml::ElementDocument* doc = context_->LoadDocument(to_utf8(file));
      if (!doc) {
        std::fprintf(stderr, "ui: could not load %s\n", to_utf8(file).c_str());
        return false;
      }
      docs_[name] = doc;
    }
    std::string warning;
    library_ = Library::load(library_file(), warning);
    if (!warning.empty()) message_ = warning;
    return true;
  }

  // ---- IOverlay ----

  bool hasFocus() const override { return flow_.has_focus() || net_panel_up(); }

  bool handleEvent(const SDL_Event& e) override {
    if (!hasFocus()) {
      // While the game runs only the host pause action is offered (ADR 0010 §3.2). An online
      // game cannot be paused by one player: its menu opens over the running game.
      if (net_.active()) {
        if (!is_pause_action(e)) return false;
        net_.open_menu();
        nav_.clear();
        return true;
      }
      if (is_pause_action(e) && flow_.open_pause()) {
        host_.commands->requestPause();
        nav_.clear();
        return true;
      }
      return false;
    }
    switch (e.type) {
      case SDL_EVENT_KEY_DOWN:
        last_pad_.reset();  // a keyboard choice seats the controller by the rule, not the last pad
        pages_.set_last_device(input::kKeyboardDevice);
        on_key(e.key, true);
        break;
      case SDL_EVENT_KEY_UP: on_key(e.key, false); break;
      case SDL_EVENT_TEXT_INPUT:
        if (flow_.screen() == Screen::text_entry && e.text.text) {
          rulesets_.on_text(e.text.text);
          // Enter then finishes, wherever the focus was among the on-screen keys.
          if (Rml::Element* done = docs_["text_entry"]->GetElementById("done")) done->Focus(true);
        }
        break;
      case SDL_EVENT_MOUSE_MOTION:
        context_->ProcessMouseMove(static_cast<int>(e.motion.x * mouse_scale_), static_cast<int>(e.motion.y * mouse_scale_),
                                   rml_modifiers(SDL_GetModState()));
        break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
          last_pad_.reset();
          rooms_.player_moved();
        }
        const int button = e.button.button == SDL_BUTTON_LEFT ? 0 : (e.button.button == SDL_BUTTON_RIGHT ? 1 : 2);
        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
          context_->ProcessMouseButtonDown(button, rml_modifiers(SDL_GetModState()));
        } else {
          context_->ProcessMouseButtonUp(button, rml_modifiers(SDL_GetModState()));
        }
        break;
      }
      case SDL_EVENT_MOUSE_WHEEL:
        context_->ProcessMouseWheel(Rml::Vector2f(-e.wheel.x, -e.wheel.y), rml_modifiers(SDL_GetModState()));
        break;
      case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      case SDL_EVENT_GAMEPAD_BUTTON_UP: on_pad_button(e.gbutton, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN); break;
      case SDL_EVENT_GAMEPAD_AXIS_MOTION: on_pad_axis(e.gaxis); break;
      case SDL_EVENT_GAMEPAD_REMOVED: nav_.clear(); break;
      case SDL_EVENT_WINDOW_FOCUS_GAINED: rulesets_.on_window_focus(); break;
      case SDL_EVENT_DROP_FILE:
        if (e.drop.data) on_file_chosen(from_utf8(e.drop.data));
        break;
      default: break;
    }
    return true;
  }

  void update(std::uint64_t now_ns) override {
    now_ns_ = now_ns;
    system_.set_host_time(now_ns);

    const shell::SessionStatus status = host_.status();
    status_ = SessionView{.running = status.running,
                          .paused = status.paused,
                          .start_failures = status.start_failures,
                          .last_error = status.last_error,
                          .phase = status.phase,
                          .turn = status.turn,
                          .max_turns = status.max_turns,
                          .replay_path = status.replay_path};
    flow_.sync(status_);
    const std::optional<NetStatus> net = online_.status ? online_.status() : std::nullopt;
    if (const std::optional<NetCommand> command = net_.update(net, now_ns / 1000)) on_net_command(*command);
    rooms_.note_focus(shown_ ? context_->GetFocusElement() : nullptr, shown_screen_);
    pages_.update(now_ns / 1000, status.running);
    // Phase 1: seats change only while no session runs (the shell also turns input/'s
    // auto-assign off for the session).
    seating_.set_locked(status.running);

    if (import_.poll()) on_import_changed();
    take_dialog_result();
    // The game gets the releases while it runs, so a local game starts with nothing held over.
    if (flow_.screen() == Screen::playing && !net_.active()) panel_keys_.clear();
    if (hasFocus()) {
      for (NavDir dir : nav_.tick(now_ns)) navigate(dir);
    }

    // Size and density follow the window: a 10-foot layout designed at 720p (ADR 0010 §5).
    int w = 0;
    int h = 0;
    SDL_GetCurrentRenderOutputSize(renderer_, &w, &h);
    if (w > 0 && h > 0) {
      context_->SetDimensions(Rml::Vector2i(w, h));
      context_->SetDensityIndependentPixelRatio(static_cast<float>(h) / 720.0f);
      int ww = 0;
      int wh = 0;
      SDL_GetWindowSize(host_.window, &ww, &wh);
      mouse_scale_ = ww > 0 ? static_cast<float>(w) / static_cast<float>(ww) : 1.0f;
    }

    rulesets_.follow_files();
    show_current_document();
    refresh_view();
    context_->Update();
    restore_focus();
    if (shown_ && OnlinePages::owns(flow_.screen())) rooms_.follow_focus(docs_[shown_]);
    ensure_focus();
    arrange_lists();
    update_text_input();
  }

  void render(SDL_Renderer* renderer, int, int) override {
    if (renderer != renderer_ || !shown_) return;
    render_.begin_frame();
    context_->Render();
    render_.end_frame();
  }

 private:
  fs::path library_file() const { return host_.user_dir / "library.json"; }

  // ---- Input ----

  // Arrow keys, the D-pad and the left stick all step the focus here (focus_rml.h), so
  // every focusable element of a screen is reachable, in and out of scrolling lists.
  void navigate(NavDir dir) {
    if (!shown_) return;
    snap_ = true;
    if (!pages_.takes_focus() || flow_.screen() == Screen::online_starting) {
      pages_.drop_focus();  // no arrow leads to Cancel
      return;
    }
    rooms_.player_moved();
    if (read_on(dir)) return;
    if ((dir == NavDir::left || dir == NavDir::right) &&
        rulesets_.adjust(context_->GetFocusElement(), (dir == NavDir::left ? -1 : 1) * (coarse_ ? 10 : 1))) {
      return;
    }
    if (!step_focus(docs_[shown_], dir)) ensure_focus();
  }

  void on_key(const SDL_KeyboardEvent& key, bool down) {
    if (held_over_from_panel(key, down)) return;
    // While a text is typed, Backspace deletes and the space bar is a character
    // (SDL_EVENT_TEXT_INPUT brings it). Escape still leaves.
    if (flow_.screen() == Screen::text_entry && (key.key == SDLK_BACKSPACE || key.key == SDLK_SPACE)) {
      if (down && key.key == SDLK_BACKSPACE) rulesets_.on_erase();
      return;
    }
    if (down && (key.key == SDLK_PAGEUP || key.key == SDLK_PAGEDOWN)) snap_ = true;
    if (down && (key.key == SDLK_PAGEUP || key.key == SDLK_PAGEDOWN) &&
        rulesets_.adjust(context_->GetFocusElement(), key.key == SDLK_PAGEUP ? 10 : -10)) {
      return;
    }
    if (down && !key.repeat && key.key == SDLK_V && (key.mod & SDL_KMOD_CTRL)) {
      paste();
      return;
    }
    if (down && !key.repeat && key.key == SDLK_F5) {
      pages_.refresh();
      return;
    }
    // Held since the page before, or while a game loaded.
    if (down && key.repeat && is_press_key(key.key) && data_screen(flow_.screen())) return;
    if (down && !key.repeat && (key.key == SDLK_RETURN || key.key == SDLK_SPACE) && pages_.on_device(input::kKeyboardDevice)) return;
    if (key.key == SDLK_ESCAPE || key.key == SDLK_BACKSPACE) {
      if (down && !key.repeat) on_back();
      return;
    }
    // A keyboard that is not seated joins with Enter or Space on the seating screen.
    if (down && !key.repeat && flow_.screen() == Screen::seating && (key.key == SDLK_RETURN || key.key == SDLK_SPACE) &&
        seating_.join(input::kKeyboardDevice)) {
      return;
    }
    if (down && !key.repeat && key.key == SDLK_S && (key.mod & SDL_KMOD_CTRL)) {
      rulesets_.on_finish();
      return;
    }
    if (const std::optional<NavDir> dir = arrow_dir(key.key)) {
      if (down) navigate(*dir);  // key repeat steps again
      return;
    }
    const std::optional<Rml::Input::KeyIdentifier> k = rml_key(key.key);
    if (!k) return;
    snap_ = true;
    if (key.key == SDLK_TAB) rooms_.player_moved();
    const int mods = rml_modifiers(key.mod);
    if (down) {
      context_->ProcessKeyDown(*k, mods);
    } else {
      context_->ProcessKeyUp(*k, mods);
    }
  }

  // A key held since the game must not answer an online panel that came up over it, and a key
  // held on such a panel must do nothing on the screen after it. Such a key acts again once it
  // is pressed anew. Without an online panel nothing is ever held over.
  bool held_over_from_panel(const SDL_KeyboardEvent& key, bool down) {
    if (!down) {
      panel_keys_.erase(key.key);
      return false;
    }
    if (net_panel_up()) {
      panel_keys_.insert(key.key);
      return key.repeat && is_press_key(key.key);
    }
    if (key.repeat) return panel_keys_.contains(key.key);
    panel_keys_.erase(key.key);
    return false;
  }

  void on_pad_button(const SDL_GamepadButtonEvent& b, bool down) {
    if (b.button == SDL_GAMEPAD_BUTTON_LEFT_SHOULDER || b.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) {
      coarse_ = down;  // left and right in the ruleset editor then count by ten
    }
    if (const std::optional<NavDir> dir = dpad_dir(b.button)) {
      if (const std::optional<NavDir> step = nav_.dpad(*dir, down, now_ns_)) navigate(*step);
      return;
    }
    snap_ = true;
    if (!down) {
      if (b.button == SDL_GAMEPAD_BUTTON_SOUTH) context_->ProcessKeyUp(Rml::Input::KI_RETURN, 0);
      return;
    }
    // "Press any button to join" (ADR 0010 §5): a controller that is not seated takes
    // a seat, and that press does nothing else.
    const input::DeviceId pad{input::DeviceKind::gamepad, static_cast<std::uint32_t>(b.which)};
    last_pad_ = pad;  // "Keyboard + controller" seats the controller that chose it
    if (flow_.screen() == Screen::seating && seating_.join(pad)) return;
    if (pages_.on_device(pad)) return;  // the same in the lobby of a room
    switch (b.button) {
      case SDL_GAMEPAD_BUTTON_SOUTH: context_->ProcessKeyDown(Rml::Input::KI_RETURN, 0); break;  // confirm, by position
      case SDL_GAMEPAD_BUTTON_START:
        // Start closes the pause screen, as in the games. The shell masks it until it is
        // released (ADR 0010 §3.3), so the game never sees this press.
        if (net_panel_up()) {
          net_.back();  // closes the menu; the other panels stay
          break;
        }
        if (flow_.screen() == Screen::pause) resume();
        rulesets_.on_finish();
        break;
      case SDL_GAMEPAD_BUTTON_BACK:
        // On the pause screen Back may be the first half of a Back + Start combination:
        // resuming on it would hand the Start that follows to the game.
        if (flow_.screen() != Screen::pause && !net_panel_up()) on_back();
        break;
      case SDL_GAMEPAD_BUTTON_WEST: pages_.refresh(); break;  // the list of rooms
      case SDL_GAMEPAD_BUTTON_EAST:  // back, by position
      case SDL_GAMEPAD_BUTTON_GUIDE: on_back(); break;
      default: break;
    }
  }

  void on_pad_axis(const SDL_GamepadAxisEvent& a) {
    if (a.axis == SDL_GAMEPAD_AXIS_LEFTX) stick_x_ = a.value;
    else if (a.axis == SDL_GAMEPAD_AXIS_LEFTY) stick_y_ = a.value;
    else return;
    if (const std::optional<NavDir> step = nav_.stick(stick_x_, stick_y_, now_ns_)) navigate(*step);
  }

  void on_back() {
    if (net_panel_up()) {
      net_.back();
      return;
    }
    if (OnlinePages::owns(flow_.screen())) {
      pages_.on_back();
      return;
    }
    if (RulesetScreens::owns(flow_.screen())) {
      rulesets_.on_back();
      return;
    }
    switch (flow_.screen()) {
      case Screen::import:
        if (import_.busy()) {
          import_.cancel();
          return;
        }
        import_.reset();
        break;
      case Screen::seating:
        if (flow_.starting()) return;
        break;
      case Screen::pause:
        resume();  // back on the pause screen resumes
        return;
      case Screen::session_end:
        flow_.back();  // to the library
        return;
      default: break;
    }
    flow_.back();
  }

  // Held buttons (the confirm press) are masked by the shell's GameInputGate when game
  // input goes live again (ADR 0010 §3.3), so the UI resumes at once.
  void resume() {
    if (flow_.resume()) host_.commands->requestResume();
  }

  // ---- Online game (P2-62) ----

  // The panel of an online game lies over the game, and over the end screen until it is read.
  bool net_panel_up() const {
    const Screen s = flow_.screen();
    return net_.view().panel && (s == Screen::playing || s == Screen::pause || s == Screen::session_end);
  }

  void on_net_command(NetCommand command) {
    if (command != NetCommand::to_library) {
      if (online_.command) online_.command(command);
    } else if (flow_.screen() == Screen::playing || flow_.screen() == Screen::pause) {
      flow_.quit_to_library();
      host_.commands->requestStop();
    }
  }

  const char* wanted_document() const {
    if (net_panel_up()) return "net_panel";
    if (flow_.screen() == Screen::playing && !net_.view().strip.empty()) return "net_strip";
    return document_for(flow_.screen());
  }

  // ---- Actions ----

  void on_file_chosen(const fs::path& path) {
    if (rulesets_.on_file(path)) return;
    const Screen s = flow_.screen();
    if (import_.busy() || !(s == Screen::library || s == Screen::add_dump || s == Screen::file_browser ||
                            s == Screen::import)) {
      return;
    }
    last_folder_ = path.parent_path();
    verifying_ = std::nullopt;
    import_.reset();
    import_.start(path);
    if (s != Screen::import) flow_.go(Screen::import);
  }

  void play(std::size_t index, bool online = false, bool rebuild = false) {
    LibraryEntry* entry = library_.at(index);
    if (!entry || import_.busy()) return;
    selected_ = index;
    for_online_ = online;
    rebuilding_ = rebuild;
    message_.clear();
    if (entry->verified && !rebuild) {
      enter(*entry);
      return;
    }
    // After a restart the dump is checked again, and the build is a cache hit. The
    // VerifiedDump always comes from make_verified (ADR 0009, P1-06).
    verifying_ = index;
    import_.reset();
    import_.start(entry->dump_path, entry->sha256, rebuild);
    flow_.go(Screen::import);
  }

  // A checked game: to the seats of this PC, or to the online rooms.
  void enter(const LibraryEntry& entry) {
    flow_.to_library();
    if (for_online_) {
      pages_.open(*entry.verified);
    } else {
      flow_.go(Screen::seating);
    }
  }

  void play_online(std::size_t index) {
    const LibraryEntry* entry = library_.at(index);
    if (!entry || !pages_.available() || flow_.screen() != Screen::library) return;
    if (!pages_.wants_rebuild(entry->title)) {
      play(index, true);
      return;
    }
    rulesets_.question({.title = "Rebuild " + entry->display_name() + " from scratch now?",
                        .text = "You asked for this because your build was not the same as the host's. It takes several minutes.",
                        .options = {{"Rebuild it now", [this, index] { play(index, true, true); }},
                                    {"Play online without it", [this, index] { play(index, true); }},
                                    {"Back to library", {}}},
                        .back = 2});
  }

  OnlinePages::Host pages_host() {
    OnlinePages::Host h;
    h.open_rulesets = [this] { rulesets_.open(); };
    h.copy = [](const std::string& text) { SDL_SetClipboardText(text.c_str()); };
    h.save = [file = host_.user_dir / "online.json"](const std::string& text) {
      const auto* bytes = reinterpret_cast<const std::byte*>(text.data());
      Result written = shell::write_file_atomic(file, std::span<const std::byte>(bytes, text.size()));
      if (!written) std::fprintf(stderr, "ui: online settings: %s\n", written.error().c_str());
      return written;
    };
    h.quit = [this] { host_.commands->requestQuit(); };
    return h;
  }

  void paste() {
    if (flow_.screen() != Screen::text_entry) return;
    char* text = SDL_GetClipboardText();
    rulesets_.on_paste(text ? text : "");
    SDL_free(text);
    if (Rml::Element* done = docs_["text_entry"]->GetElementById("done")) done->Focus(true);
  }

  void on_import_changed() {
    if (import_.state() != ImportFlow::State::done || !import_.result()) return;
    const ImportResult& result = *import_.result();
    if (verifying_) {
      LibraryEntry* entry = library_.at(*verifying_);
      if (entry) entry->verified = result.dump;
      selected_ = *verifying_;
      verifying_.reset();
      import_.reset();
      if (!entry) return flow_.to_library();
      if (std::exchange(rebuilding_, false)) pages_.forget_rebuild(entry->title);
      enter(*entry);
      return;
    }
    selected_ = library_.add(result.dump, result.path);
    save_library();
  }

  // Durable and atomic (core/shell/durable_file.h): a crash leaves the old list or the
  // new one, never a mix.
  void save_library() {
    const std::string text = library_.to_json();
    const auto* bytes = reinterpret_cast<const std::byte*>(text.data());
    if (Result written = shell::write_file_atomic(library_file(), std::span<const std::byte>(bytes, text.size()));
        !written) {
      message_ = "Your library list could not be saved: " + written.error();
      std::fprintf(stderr, "ui: library: %s\n", written.error().c_str());
    }
  }

  void start_party() {
    LibraryEntry* entry = selected_ ? library_.at(*selected_) : nullptr;
    if (!entry || !entry->verified || !seating_.ready() || seating_.locked() || flow_.starting()) return;
    flow_.begin_start(host_.status().start_failures);
    shell::StartRequest request;
    request.dump = *entry->verified;  // from asset_import::make_verified; the shell picks the seed
    host_.commands->requestStart(request);
  }

  void open_native_dialog() {
    static const SDL_DialogFileFilter kFilters[] = {
        {"Game dumps", "iso;gcm;z64;n64;v64;rvz;wia;gcz;wbfs;ciso"},
        {"All files", "*"},
    };
    const std::string start = last_folder_.empty() ? std::string() : to_utf8(last_folder_);
    SDL_ShowOpenFileDialog(&on_dialog_result, nullptr, host_.window, kFilters, 2, start.empty() ? nullptr : start.c_str(),
                           false);
  }

  void take_dialog_result() {
    std::optional<std::string> path;
    {
      DialogInbox& inbox = dialog_inbox();
      const std::lock_guard lock(inbox.mutex);
      path.swap(inbox.path);
    }
    if (path) on_file_chosen(from_utf8(*path));
  }

  // ---- Data model ----

  bool bind_model() {
    Rml::DataModelConstructor c = context_->CreateDataModel("ui");
    if (!c) return false;
    if (auto s = c.RegisterStruct<TitleRow>()) {
      s.RegisterMember("name", &TitleRow::name);
      s.RegisterMember("detail", &TitleRow::detail);
      s.RegisterMember("status", &TitleRow::status);
    }
    if (auto s = c.RegisterStruct<FileRow>()) {
      s.RegisterMember("label", &FileRow::label);
      s.RegisterMember("kind", &FileRow::kind);
    }
    if (auto s = c.RegisterStruct<DeviceRow>()) {
      s.RegisterMember("name", &DeviceRow::name);
      s.RegisterMember("port", &DeviceRow::port);
    }
    if (auto s = c.RegisterStruct<PortRow>()) {
      s.RegisterMember("label", &PortRow::label);
      s.RegisterMember("summary", &PortRow::summary);
      s.RegisterMember("seated", &PortRow::seated);
    }
    c.RegisterArray<std::vector<TitleRow>>();
    c.RegisterArray<std::vector<FileRow>>();
    c.RegisterArray<std::vector<DeviceRow>>();
    c.RegisterArray<std::vector<PortRow>>();

    c.Bind("titles", &view_.titles);
    c.Bind("has_titles", &view_.has_titles);
    c.Bind("library_message", &view_.library_message);
    c.Bind("files_location", &view_.files_location);
    c.Bind("files", &view_.files);
    c.Bind("files_error", &view_.files_error);
    c.Bind("imp_title", &view_.imp_title);
    c.Bind("imp_phase", &view_.imp_phase);
    c.Bind("imp_file", &view_.imp_file);
    c.Bind("imp_stage", &view_.imp_stage);
    c.Bind("imp_width", &view_.imp_width);
    c.Bind("imp_heading", &view_.imp_heading);
    c.Bind("imp_message", &view_.imp_message);
    c.Bind("seat_title", &view_.seat_title);
    c.Bind("devices", &view_.devices);
    c.Bind("ports", &view_.ports);
    c.Bind("seat_ready", &view_.seat_ready);
    c.Bind("seat_starting", &view_.seat_starting);
    c.Bind("seat_note", &view_.seat_note);
    c.Bind("seat_status", &view_.seat_status);
    c.Bind("seat_quick", &view_.seat_quick);
    c.Bind("pause_title", &view_.pause_title);
    c.Bind("pause_turn", &view_.pause_turn);
    c.Bind("has_turn", &view_.has_turn);
    c.Bind("end_pending", &view_.end_pending);
    c.Bind("end_heading", &view_.end_heading);
    c.Bind("end_detail", &view_.end_detail);
    c.Bind("end_replay", &view_.end_replay);

    const auto on = [&c](const char* name, std::function<void(const Rml::VariantList&)> fn) {
      c.BindEventCallback(name, [fn = std::move(fn)](Rml::DataModelHandle, Rml::Event&, const Rml::VariantList& args) {
        fn(args);
      });
    };
    const auto index_arg = [](const Rml::VariantList& args, std::size_t i) -> int {
      return i < args.size() ? args[i].Get<int>(-1) : -1;
    };
    on("back", [this](const Rml::VariantList&) { on_back(); });
    on("exit_app", [this](const Rml::VariantList&) { host_.commands->requestQuit(); });
    on("add_dump", [this](const Rml::VariantList&) {
      message_.clear();
      flow_.go(Screen::add_dump);
    });
    on("play", [this, index_arg](const Rml::VariantList& a) {
      if (const int i = index_arg(a, 0); i >= 0) play(static_cast<std::size_t>(i));
    });
    on("play_online", [this, index_arg](const Rml::VariantList& a) {
      if (const int i = index_arg(a, 0); i >= 0) play_online(static_cast<std::size_t>(i));
    });
    on("text_paste", [this](const Rml::VariantList&) { paste(); });
    on("browse_native", [this](const Rml::VariantList&) { open_native_dialog(); });
    on("browse_list", [this](const Rml::VariantList&) {
      browser_.open(last_folder_);
      flow_.go(Screen::file_browser);
    });
    on("file_open", [this, index_arg](const Rml::VariantList& a) {
      const int i = index_arg(a, 0);
      if (i < 0) return;
      if (const std::optional<fs::path> file = browser_.activate(static_cast<std::size_t>(i))) on_file_chosen(*file);
    });
    on("import_cancel", [this](const Rml::VariantList&) { import_.cancel(); });
    on("import_retry", [this](const Rml::VariantList&) {
      import_.reset();
      flow_.to_library();
      flow_.go(Screen::add_dump);
    });
    on("import_library", [this](const Rml::VariantList&) {
      import_.reset();
      verifying_.reset();
      flow_.to_library();
    });
    on("import_play", [this](const Rml::VariantList&) {
      import_.reset();
      flow_.to_library();
      if (selected_) flow_.go(Screen::seating);
    });
    on("seat_cycle", [this, index_arg](const Rml::VariantList& a) {
      const int i = index_arg(a, 0);
      const std::vector<SeatDevice> devices = seating_.devices();
      if (i < 0 || static_cast<std::size_t>(i) >= devices.size()) return;
      seating_.cycle(devices[static_cast<std::size_t>(i)].id, index_arg(a, 1) < 0 ? -1 : 1);
    });
    on("seat_quick", [this](const Rml::VariantList&) { seating_.seat_keyboard_and_controller(last_pad_); });
    on("start_party", [this](const Rml::VariantList&) { start_party(); });
    on("end_library", [this](const Rml::VariantList&) { flow_.to_library(); });
    on("online_error", [this](const Rml::VariantList&) { flow_.go(Screen::online_error); });
    on("net_press", [this, index_arg](const Rml::VariantList& a) {
      const int i = index_arg(a, 0);
      // Only from the buttons on the screen: until the next update they may be those of the
      // panel before, when two presses come in one pass of the shell's loop.
      if (i < 0 || !net_panel_up() || net_page_ != net_.view().page) return;
      if (const std::optional<NetCommand> command = net_.press(static_cast<std::size_t>(i))) on_net_command(*command);
    });
    on("resume", [this](const Rml::VariantList&) { resume(); });
    on("quit_library", [this](const Rml::VariantList&) {
      flow_.quit_to_library();
      host_.commands->requestStop();
    });
    rulesets_.bind(c);  // registers the lists of texts, too
    rooms_.bind(c);
    c.Bind("online_titles", &view_.online_titles);
    c.Bind("online_ok", &view_.online_ok);
    c.Bind("net_strip", &view_.net_strip);
    c.Bind("net_note", &view_.net_note);
    c.Bind("net_heading", &view_.net_heading);
    c.Bind("net_lines", &view_.net_lines);
    c.Bind("net_facts", &view_.net_facts);
    c.Bind("net_buttons", &view_.net_buttons);
    c.Bind("net_progress", &view_.net_progress);
    c.Bind("net_width", &view_.net_width);
    model_ = c.GetModelHandle();
    return true;
  }

  template <typename T>
  void set(const char* name, T& field, T value) {
    if (field == value) return;
    field = std::move(value);
    model_.DirtyVariable(name);
  }

  void refresh_view() {
    // Library
    std::vector<TitleRow> titles;
    for (const LibraryEntry& e : library_.entries()) {
      titles.push_back(TitleRow{e.display_name(), e.detail(), e.verified ? "Ready" : "Select to check and play"});
    }
    std::vector<Rml::String> online;
    if (pages_.available())
      for (const LibraryEntry& e : library_.entries()) online.push_back(plain_text(e.display_name()));
    set("online_titles", view_.online_titles, std::move(online));
    set("has_titles", view_.has_titles, !titles.empty());
    set("titles", view_.titles, std::move(titles));
    set("library_message", view_.library_message, Rml::String(flow_.message().empty() ? message_ : flow_.message()));

    // File list
    std::vector<FileRow> files;
    for (const FileEntry& f : browser_.entries()) {
      const char* kind = f.kind == FileEntry::Kind::up       ? "up"
                         : f.kind == FileEntry::Kind::root   ? "root"
                         : f.kind == FileEntry::Kind::folder ? "folder"
                                                             : "file";
      files.push_back(FileRow{f.label, kind});
    }
    set("files", view_.files, std::move(files));
    set("files_location", view_.files_location, browser_.location());
    set("files_error", view_.files_error, browser_.error());

    // Import
    const ImportFlow::State st = import_.state();
    set("imp_title", view_.imp_title, Rml::String(verifying_ && rebuilding_ ? "Rebuilding your game" : verifying_ ? "Checking your game" : "Adding a game"));
    set("imp_phase", view_.imp_phase,
        Rml::String(st == ImportFlow::State::done ? "done" : st == ImportFlow::State::rejected ? "rejected" : "busy"));
    set("imp_file", view_.imp_file, import_.path().empty() ? std::string() : to_utf8(import_.path().filename()));
    std::string stage = import_.progress().stage;
    if (st == ImportFlow::State::cancelling) stage = "Stopping...";
    if (!import_.progress().detail.empty()) stage += ": " + import_.progress().detail;
    set("imp_stage", view_.imp_stage, stage);
    set("imp_width", view_.imp_width, percent(st == ImportFlow::State::identifying ? 0.0 : import_.progress().overall()));
    std::string heading;
    std::string message;
    if (const std::optional<Rejection>& r = import_.rejection()) {
      heading = r->heading;
      message = r->message;
    } else if (const std::optional<ImportResult>& done = import_.result()) {
      const std::string name(asset_import::title_display_name(done->known.title));
      heading = name + " is ready";
      message = "Verified: " + name + " (" + done->known.region + ", " + done->known.revision + ")." +
                (done->reused_build ? " The local build was already up to date." : " It was built on this computer.");
    } else if (const std::optional<asset_import::KnownDump>& known = import_.identified()) {
      heading = std::string(asset_import::title_display_name(known->title)) + " (" + known->region + ", " +
                known->revision + ")";
    }
    set("imp_heading", view_.imp_heading, heading);
    set("imp_message", view_.imp_message, message);

    // Seating
    const LibraryEntry* entry = selected_ ? library_.at(*selected_) : nullptr;
    set("seat_title", view_.seat_title, entry ? entry->display_name() : std::string());
    std::vector<DeviceRow> devices;
    for (const SeatDevice& d : seating_.devices()) devices.push_back(DeviceRow{d.name, d.port_label()});
    set("devices", view_.devices, std::move(devices));
    std::vector<PortRow> ports;
    const auto seats = seating_.ports();
    for (std::size_t p = 0; p < seats.size(); ++p) {
      ports.push_back(PortRow{"Player " + std::to_string(p + 1), seats[p].summary(), seats[p].seated});
    }
    set("ports", view_.ports, std::move(ports));
    set("seat_ready", view_.seat_ready,
        seating_.ready() && !seating_.locked() && entry && entry->verified.has_value());
    set("seat_starting", view_.seat_starting, flow_.starting());
    set("seat_quick", view_.seat_quick, seating_.can_seat_keyboard_and_controller());
    set("seat_note", view_.seat_note,
        seating_.locked() ? std::string("Seats are locked while a game is running.") : seating_.cpu_note());
    set("seat_status", view_.seat_status,
        Rml::String(flow_.starting() ? "Starting the game..." : (flow_.screen() == Screen::seating ? flow_.message() : "")));

    // Pause
    set("pause_title", view_.pause_title, entry ? entry->display_name() : std::string());
    const std::string turn = turn_text(status_);
    set("has_turn", view_.has_turn, !turn.empty());
    set("pause_turn", view_.pause_turn, turn);

    // After the session (ruling M4-C: the replay path relative to the user dir only)
    set("end_pending", view_.end_pending, flow_.ending());
    SessionEnd end;
    if (flow_.ending()) {
      end.heading = "Ending the game...";
    } else if (flow_.ended()) {
      end = describe_session_end(*flow_.ended(), host_.user_dir);
    }
    set("end_heading", view_.end_heading, end.heading);
    set("end_detail", view_.end_detail, end.detail);
    set("end_replay", view_.end_replay, end.replay);

    // Online game. The texts are the model's own; nothing in them comes from another PC.
    const NetView& net = net_.view();
    set("net_strip", view_.net_strip, Rml::String(net.strip));
    set("net_note", view_.net_note, Rml::String(net.note));
    set("net_heading", view_.net_heading, Rml::String(net.heading));
    set("net_lines", view_.net_lines, std::vector<Rml::String>(net.lines));
    set("net_facts", view_.net_facts, std::vector<Rml::String>(net.facts));
    std::vector<Rml::String> buttons;
    for (const NetButton& b : net.buttons) buttons.push_back(b.label);
    set("net_buttons", view_.net_buttons, std::move(buttons));
    set("net_progress", view_.net_progress, net.progress.has_value());
    set("net_width", view_.net_width, Rml::String(percent(net.progress.value_or(0.0))));

    std::vector<TitleId> installed;
    for (const LibraryEntry& e : library_.entries()) installed.push_back(e.title);
    rulesets_.refresh(model_, installed);
    rooms_.refresh(model_);
  }

  // ---- Documents and focus ----

  void show_current_document() {
    const char* want = wanted_document();
    const bool new_page = std::exchange(room_page_, pages_.page()) != pages_.page();
    const bool new_panel = std::exchange(net_page_, net_.view().page) != net_.view().page;
    if (shown_ == want) {
      if (new_page && OnlinePages::owns(flow_.screen())) {
        remember_focus();
        docs_[want]->Focus();
        if (Rml::Element* text = docs_[want]->GetElementById("read")) reset_text(text);
        snap_ = true;
        focus_at_.reset();
        nav_.clear();
      }
      if (new_panel && net_panel_up()) {
        docs_[want]->Focus();
        focus_at_.reset();
      }
      // Another question on the same screen: its focus starts at the first answer again.
      if (std::exchange(question_, rulesets_.questions()) != rulesets_.questions() &&
          (flow_.screen() == Screen::confirm || flow_.screen() == Screen::text_entry)) {
        docs_[want]->Focus();
        focus_at_.reset();
      }
      return;
    }
    question_ = rulesets_.questions();
    remember_focus();
    for (auto& [name, doc] : docs_) {
      if (!want || name != want) doc->Hide();
    }
    // The ruleset screens show and hide buttons with their data, which is only applied in the
    // coming Update(): RmlUi would pick among the buttons of the last visit. ensure_focus()
    // picks after it.
    if (want) {
      docs_[want]->Show(Rml::ModalFlag::None,
                        data_screen(flow_.screen()) || net_panel_up() ? Rml::FocusFlag::Document : Rml::FocusFlag::Auto);
    }
    if (want) {
      if (Rml::Element* text = docs_[want]->GetElementById("read")) reset_text(text);
    }
    shown_ = want;
    snap_ = true;
    focus_at_.reset();
    nav_.clear();
  }

  // Coming back to a long ruleset screen (from naming, a question, the minigames) puts the
  // focus where it was. Kept by position: the rows are the same ones.
  void remember_focus() {
    const Screen screen = flow_.screen();
    if (shown_ && RulesetScreens::owns(shown_screen_)) {
      if (const std::optional<std::size_t> at = focus_index()) focus_memory_[shown_screen_] = *at;
    }
    const bool returning = flow_.depth() < shown_depth_;
    restore_ = returning && RulesetScreens::owns(screen) && focus_memory_.contains(screen);
    if (OnlinePages::owns(screen)) rooms_.new_page(screen, returning);
    shown_screen_ = screen;
    shown_depth_ = flow_.depth();
  }

  // Which of the shown document's focus targets has the focus.
  std::optional<std::size_t> focus_index() const {
    const FocusTargets found = collect_focus_targets(docs_.at(shown_));
    const auto at = std::find(found.elements.begin(), found.elements.end(), context_->GetFocusElement());
    if (at == found.elements.end()) return std::nullopt;
    return static_cast<std::size_t>(at - found.elements.begin());
  }

  void restore_focus() {
    if (!std::exchange(restore_, false) || !shown_) return;
    const FocusTargets found = collect_focus_targets(docs_[shown_]);
    const std::size_t at = focus_memory_[shown_screen_];
    if (at >= found.elements.size() || !found.elements[at]->Focus(true)) return;
    found.elements[at]->ScrollIntoView(Rml::ScrollIntoViewOptions(Rml::ScrollAlignment::Nearest));
  }

  // After a step by keyboard or controller a list starts with a whole row, below the heading
  // of its group. Not after the mouse: the row under the pointer would move away.
  void arrange_lists() {
    const bool snap = std::exchange(snap_, false);
    if (!shown_) return;
    Rml::ElementDocument* doc = docs_[shown_];
    if (snap) snap_list(context_->GetFocusElement());
    if (Rml::Element* text = doc->GetElementById("read"))
      text->SetClass("scrolls", text->GetScrollHeight() > text->GetClientHeight() + 1.0f);
    if (!data_screen(flow_.screen())) return;
    if (RulesetScreens::owns(flow_.screen())) rulesets_.set_group(top_group(doc));
    context_->Update();
    focus_at_ = focus_index();
  }

  // A text longer than its box can take the focus; up and down then scroll it.
  bool read_on(NavDir dir) {
    Rml::Element* text = context_->GetFocusElement();
    if (!text || !text->IsClassSet("scrolls") || (dir != NavDir::up && dir != NavDir::down)) return false;
    scroll_text(text, dir, 80.0f * context_->GetDensityIndependentPixelRatio());
    return true;
  }

  // The operating system sends typed text (and shows a touch keyboard) only while asked.
  void update_text_input() {
    const bool want = flow_.screen() == Screen::text_entry;
    if (want == typing_) return;
    typing_ = want;
    if (want) {
      SDL_StartTextInput(host_.window);
    } else {
      SDL_StopTextInput(host_.window);
    }
  }

  // Every screen opens with a focused element, so a controller user is never stuck
  // (ADR 0010 §5). Lists made by data-for only exist after Update(), so this runs after it.
  void ensure_focus() {
    if (!shown_) return;
    Rml::ElementDocument* doc = docs_[shown_];
    Rml::Element* focus = context_->GetFocusElement();
    // While a game starts, a late press must find nothing to call it off with.
    if (!pages_.takes_focus()) {
      if (focus != doc) doc->Focus();
      return;
    }
    // Only a real target counts: RmlUi may leave the focus on a plain box around the buttons
    // (when the element it wanted is hidden), and no step could start from there.
    if (focus && focus != doc && focus->GetOwnerDocument() == doc && focus->IsVisible(true) &&
        focus->GetComputedValues().tab_index() == Rml::Style::TabIndex::Auto) {
      return;
    }
    // An action took the focused row away (a removed option): go on with the one after it.
    if (focus_at_) {
      const FocusTargets found = collect_focus_targets(doc);
      if (!found.elements.empty() && found.elements[std::min(*focus_at_, found.elements.size() - 1)]->Focus(true)) return;
    }
    for (const char* selector : {"[autofocus]", ".btn"}) {
      Rml::ElementList candidates;
      doc->QuerySelectorAll(candidates, selector);
      for (Rml::Element* el : candidates) {
        if (el->IsVisible(true) && el->Focus(true)) return;
      }
    }
  }

  const shell::UiHost host_;
  const fs::path root_;
  SDL_Renderer* renderer_;
  SdlRenderInterface render_;
  HostSystemInterface system_;
  Utf8FileInterface files_;
  bool initialised_ = false;
  Rml::Context* context_ = nullptr;
  Rml::DataModelHandle model_;
  std::map<std::string, Rml::ElementDocument*> docs_;
  const char* shown_ = nullptr;

  AssetImportBackend backend_;
  ImportFlow import_;
  Seating seating_;
  LauncherFlow flow_;
  Library library_;
  RulesetScreens rulesets_;  // after flow_, which it steps
  OnlineSession online_;
  const std::vector<rules::TitleRules> title_rules_;
  OnlinePages pages_;  // after flow_ and rulesets_, which it uses
  OnlineScreens rooms_;
  std::size_t room_page_ = 0;
  NetOverlay net_;
  std::size_t net_page_ = 0;             // the panel that the documents show
  std::set<SDL_Keycode> panel_keys_;     // pressed or held while an online panel was up
  FileBrowser browser_;
  NavRepeat nav_;
  View view_;

  std::optional<std::size_t> selected_;   // the library entry being played
  std::optional<std::size_t> verifying_;  // re-checking this entry
  bool for_online_ = false;                // and then to the online rooms
  bool rebuilding_ = false;                // building it from scratch
  SessionView status_;                     // the shell's status from the last update
  std::optional<input::DeviceId> last_pad_;  // the controller pressed last
  fs::path last_folder_;
  std::string message_;
  std::uint64_t now_ns_ = 0;
  bool coarse_ = false;  // a shoulder button is held
  bool typing_ = false;  // SDL text input is on
  Screen shown_screen_ = Screen::library;
  std::size_t shown_depth_ = 0;
  std::map<Screen, std::size_t> focus_memory_;
  bool restore_ = false;
  std::size_t question_ = 0;
  std::optional<std::size_t> focus_at_;  // on a ruleset screen, after the last update
  bool snap_ = false;  // arrange_lists() has a list to align
  int stick_x_ = 0;
  int stick_y_ = 0;
  float mouse_scale_ = 1.0f;
};

}  // namespace

std::unique_ptr<shell::IOverlay> make_launcher(const shell::UiHost& host, const LauncherOptions& options) {
  auto open_folder = options.open_folder;
  if (!open_folder) open_folder = [](const std::string& target) { return SDL_OpenURL(target.c_str()); };
  const bool online_ok = options.start_encryption ? options.start_encryption() : net::crypto::initialize();
  if (!online_ok) std::fprintf(stderr, "ui: libsodium did not initialise, online play is off\n");
  auto launcher = std::make_unique<Launcher>(host, find_asset_root(options.asset_root), std::move(open_folder), options, online_ok);
  if (!launcher->init()) return nullptr;
  return launcher;
}

}  // namespace mpt::ui
