#include "mpt/ui/model/online_pages.h"

#include <algorithm>
#include <cctype>
#include <utility>

#include "mpt/ui/model/net_overlay.h"
#include "mpt/ui/model/online_text.h"
#include "mpt/ui/model/ruleset_text.h"
#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

using Tone = OnlinePages::Tone;

constexpr std::size_t kMaxInvite = 400;
constexpr std::size_t kMaxShownCode = 24;
constexpr std::uint64_t kFrameUs = 16'667;  // for the button delay in milliseconds
constexpr std::uint8_t kDelays[] = {2, 3, 4, 5, 6, 8, 10, 12, 15};

// 8 letters and digits, with or without separators: a code. Anything else is a direct invite.
bool looks_like_code(std::string_view text) {
  std::size_t n = 0;
  for (const char c : text) {
    if (c == '-' || c == ' ') continue;
    if (std::isalnum(static_cast<unsigned char>(c)) == 0) return false;
    ++n;
  }
  return n == 8;
}

std::string seat_name(std::size_t seat) { return "Player " + std::to_string(seat + 1); }

// By content: an edited ruleset keeps its id.
std::string content_of(const std::optional<ChosenRuleset>& chosen) { return chosen ? rules::to_json(chosen->ruleset) : std::string(); }

void wipe(std::string& text) {
  std::fill(text.begin(), text.end(), '\0');
  text.clear();
}

std::string refuse_password(std::string_view typed) {
  return password_characters(typed) ? std::string() : std::string("Use only plain letters, digits and signs, without accents.");
}

}  // namespace

OnlinePages::OnlinePages(IOnlineRoom* room, LauncherFlow& flow, const RulesetChoice& choice, Prompts& prompts, const input::PortAssigner& ports,
                         const std::vector<rules::TitleRules>& titles, Host host, OnlineSettings settings)
    : room_(room), flow_(flow), choice_(choice), prompts_(prompts), ports_(ports), titles_(titles), host_(std::move(host)), settings_(std::move(settings)) {}

bool OnlinePages::owns(Screen screen) {
  switch (screen) {
    case Screen::online_menu:
    case Screen::online_rooms:
    case Screen::online_host:
    case Screen::online_connection:
    case Screen::online_joining:
    case Screen::online_lobby:
    case Screen::online_player:
    case Screen::online_starting:
    case Screen::online_start_failed:
    case Screen::online_over:
    case Screen::online_rebuild: return true;
    default: return false;
  }
}

const rules::TitleRules* OnlinePages::title_rules() const {
  const auto at = std::find_if(titles_.begin(), titles_.end(), [&](const rules::TitleRules& t) { return t.title == title(); });
  return at == titles_.end() ? nullptr : &*at;
}

const PlayerView* OnlinePages::player(const LobbyView& lobby, PlayerId id) {
  const auto at = std::find_if(lobby.players.begin(), lobby.players.end(), [&](const PlayerView& p) { return p.id == id; });
  return at == lobby.players.end() ? nullptr : &*at;
}

const PlayerView* OnlinePages::self(const LobbyView& lobby) {
  const auto at = std::find_if(lobby.players.begin(), lobby.players.end(), [](const PlayerView& p) { return p.here; });
  return at == lobby.players.end() ? nullptr : &*at;
}

std::uint8_t OnlinePages::seats_of(const LobbyView& lobby, PlayerId player) {
  std::uint8_t mask = 0;
  for (std::size_t i = 0; i < lobby.seats.size(); ++i)
    if (lobby.seats[i].kind == SeatKind::player && lobby.seats[i].player == player) mask = static_cast<std::uint8_t>(mask | (1u << i));
  return mask;
}

// ---- Following the room --------------------------------------------------------------

void OnlinePages::open(const VerifiedDump& dump) {
  if (!room_) return;
  if (opened_) room_->close();
  dump_ = dump;
  opened_ = true;
  phase_ = OnlinePhase::off;
  port_sent_ = false;  // port_lost_ stays: what was lost before a game is still to be sent
  message_.clear();
  room_->open(dump);
  flow_.go(Screen::online_menu);
}

void OnlinePages::go(Screen screen) {
  message_.clear();
  flow_.go(screen);
}

void OnlinePages::guard() { guard_until_us_ = now_us_ + kGuardUs; }

void OnlinePages::update(std::uint64_t now_us, bool running) {
  now_us_ = now_us;
  pressed_ = false;
  if (!room_ || !opened_) return;
  const OnlineSnapshot& s = now();
  if (running) {
    phase_ = s.phase;
    return;
  }
  if (!flow_.has(Screen::online_menu)) {
    // The game has run, or the player went back to the library. The owner says goodbye by itself.
    if (s.phase == OnlinePhase::in_game) return;
    room_->close();
    opened_ = false;
    browsing_ = false;
    wipe(password_);
    phase_ = OnlinePhase::off;
    return;
  }
  if (s.phase != phase_) on_phase(std::exchange(phase_, s.phase));

  if (s.phase == OnlinePhase::joining) ask_password();
  follow_port();

  if (s.phase == OnlinePhase::lobby) {
    const LobbyView& l = s.lobby;
    if (l.rules_number != rules_seen_) {
      if (rules_seen_ != 0 && !l.host) rules_changed_ = true;
      if (!l.host) guard();  // also for a click: it was not meant for these rules
      rules_seen_ = l.rules_number;
    }
    if (const PlayerView* me = self(l); me && me->ready) rules_changed_ = false;
    if (l.start.problem != StartProblem::none && l.start.number != problem_seen_) {
      problem_seen_ = l.start.number;
      flow_.back_to(Screen::online_lobby);
      if (l.start.problem == StartProblem::stopped_here) {
        message_ = "You called the start off.";
        message_bad_ = false;
      } else {
        go(Screen::online_start_failed);
      }
      guard();
    }
    // The player whom this screen or question is about has left.
    if ((flow_.has(Screen::online_player) || (banning_ && flow_.screen() == Screen::confirm)) && !player(l, player_)) {
      flow_.back_to(Screen::online_lobby);
      guard();
    }
    // The choice changes only on other screens.
    if (flow_.screen() == Screen::online_lobby && shown_ != Screen::online_lobby && l.host) send_ruleset();
  }

  const bool browse = flow_.screen() == Screen::online_rooms && s.phase == OnlinePhase::menu;
  if (browse != browsing_) {
    browsing_ = browse;
    if (browse) {
      room_->browse(filter_);
    } else {
      room_->stop_browsing();
    }
  }

  if (flow_.screen() != Screen::confirm) banning_ = false;
  if (flow_.screen() != shown_) {
    shown_ = flow_.screen();
    if (shown_ != Screen::online_connection) address_shown_ = direct_shown_ = false;
    ++page_;
  }
  rebuild_view();
}

// The screens of the new phase, whatever was open before: a question or a text about the old one
// makes no sense any more.
void OnlinePages::on_phase(OnlinePhase from) {
  const auto base = [this](bool with_list) {
    flow_.back_to(Screen::online_menu);
    if (with_list) flow_.go(Screen::online_rooms);
  };
  cancel_focus_ = false;
  password_open_ = false;
  password_sent_us_.reset();
  switch (phase_) {
    case OnlinePhase::off: return;
    case OnlinePhase::menu:
      if (from == OnlinePhase::off) return;
      base(from_list_);
      from_list_ = false;
      break;
    case OnlinePhase::joining:
      base(from_list_);
      go(Screen::online_joining);
      break;
    case OnlinePhase::lobby:
      if (from == OnlinePhase::starting) {
        flow_.back_to(Screen::online_lobby);
        break;
      }
      from_list_ = false;
      base(false);
      go(Screen::online_lobby);
      rules_seen_ = problem_seen_ = 0;
      rules_changed_ = false;
      // The device the player used so far plays the first seat, until they choose another.
      for (std::size_t i = 0; i < now().lobby.seats.size(); ++i) {
        const SeatView& seat = now().lobby.seats[i];
        if (!seat.here) continue;
        if (seat.devices.empty()) room_->set_controller(i, last_device_);
        break;
      }
      break;
    case OnlinePhase::starting:
      if (!flow_.has(Screen::online_lobby)) base(false);
      if (flow_.has(Screen::online_lobby)) {
        flow_.back_to(Screen::online_lobby);
      } else {
        go(Screen::online_lobby);
      }
      go(Screen::online_starting);
      guard_until_us_ = 0;  // nor one left over from the lobby
      return;  // no guard: nothing has the focus, and a cancel may come from before the boot ended
    case OnlinePhase::in_game: return;
    case OnlinePhase::ended:
      base(from_list_ && !now().ended->was_in_room);
      go(Screen::online_over);
      break;
  }
  guard();
}

void OnlinePages::ask_password() {
  const JoinView& join = now().join;
  if (join.step != JoinStep::needs_password) {
    password_sent_us_.reset();
    return;
  }
  // Sent, and the owner has not taken it up yet.
  if (password_open_ || (password_sent_us_ && now_us_ - *password_sent_us_ < 1'000'000)) return;
  password_open_ = true;
  TextPrompt p;
  p.title = "Password for the room";
  p.hint = join.password_was_wrong ? "That password was wrong. Ask the host for it, then try again." : "Ask the host for the password.";
  p.max_chars = kMaxRoomPassword;
  p.secret = true;
  p.paste = true;
  p.refuse = refuse_password;
  p.done = [this](const std::string& text) -> std::string {
    if (text.empty()) return "Enter the password.";
    password_open_ = false;
    password_sent_us_ = now_us_;
    flow_.back();
    room_->enter_password(text);
    return {};
  };
  p.cancelled = [this] { room_->leave(); };
  prompts_.prompt(std::move(p));
}

// ---- Input ----------------------------------------------------------------------------

bool OnlinePages::takes_focus() const { return flow_.screen() != Screen::online_starting || cancel_focus_; }

void OnlinePages::press(std::size_t item) {
  if (!owns(flow_.screen()) || pressed_ || flow_.screen() != shown_ || now_us_ < guard_until_us_ || item >= view_.items.size()) return;
  const std::function<void()> run = view_.items[item].run;
  if (!run) return;
  pressed_ = true;
  message_.clear();
  run();
}

void OnlinePages::on_back() {
  const Screen screen = flow_.screen();
  switch (screen) {
    case Screen::online_starting:
      if (!view_.items.empty()) cancel_focus_ = true;
      return;
    case Screen::online_joining:
      if (!pressed_) room_->leave();
      pressed_ = true;
      return;
    case Screen::online_over:
      if (pressed_ || now_us_ < guard_until_us_) return;
      pressed_ = true;
      room_->dismiss_end();
      return;
    case Screen::online_start_failed:
      if (now_us_ < guard_until_us_) return;
      break;
    case Screen::online_lobby:
      if (!pressed_ && now_us_ >= guard_until_us_) leave_room();
      return;
    default: break;
  }
  message_.clear();
  if (screen == Screen::online_host) keep_settings();
  flow_.back();
}

void OnlinePages::refresh() {
  if (room_ && flow_.screen() == Screen::online_rooms && now().browse.can_refresh) room_->refresh();
}

bool OnlinePages::on_device(input::DeviceId device) {
  last_device_ = device;
  if (!room_ || flow_.screen() != Screen::online_lobby || now().phase != OnlinePhase::lobby || now().lobby.seats_locked) return false;
  const LobbyView& l = now().lobby;
  std::optional<std::size_t> free;
  for (std::size_t i = 0; i < l.seats.size(); ++i) {
    if (!l.seats[i].here) continue;
    if (std::find(l.seats[i].devices.begin(), l.seats[i].devices.end(), device) != l.seats[i].devices.end()) return false;
    if (without_controller(l.seats[i]) && !free) free = i;
  }
  if (!free) return false;
  for (const input::DeviceId gone : l.seats[*free].devices) room_->clear_controller(gone);
  room_->set_controller(*free, device);
  message_ = seat_name(*free) + " has this controller now.";
  message_bad_ = false;
  return true;
}

// ---- Actions ---------------------------------------------------------------------------

void OnlinePages::keep_settings() {
  if (Result saved = host_.save(settings_.to_json()); !saved) {
    message_ = "Your online settings could not be saved. They count until you close Mario Party Together.";
    message_bad_ = true;
  }
}

bool OnlinePages::wants_rebuild(TitleId title) const {
  return std::find(settings_.rebuild.begin(), settings_.rebuild.end(), title) != settings_.rebuild.end();
}

void OnlinePages::forget_rebuild(TitleId title) {
  if (std::erase(settings_.rebuild, title) != 0) keep_settings();
}

void OnlinePages::leave_room() {
  const bool host = now().lobby.host;
  const bool alone = now().lobby.players.size() < 2;
  prompts_.question({.title = host ? "Close the room?" : "Leave the room?",
                     .text = !host ? "Your seats become free for others."
                             : alone ? "The invite then no longer works."
                                     : "The room closes for everybody in it.",
                     .options = {{"No, stay", {}}, {host ? "Yes, close it" : "Yes, leave", [this] { room_->leave(); }}}});
}

void OnlinePages::cancel_start() {
  if (!now().lobby.start.cancel_leaves_room) {
    room_->cancel_start();
    return;
  }
  cancel_focus_ = false;
  prompts_.question({.title = "Leave the room?",
                     .text = "Your game is loaded and the others are waiting for it. You can only stop by leaving the room, and the start is then called off for everybody.",
                     .options = {{"No, keep waiting", {}}, {"Yes, leave", [this] { room_->cancel_start(); }}}});
}

void OnlinePages::join_by_invite() {
  TextPrompt p;
  p.title = "Join with an invite";
  p.hint = "Type a code like ABCD-EFGH, or paste the direct invite you got.";
  p.max_chars = kMaxInvite;
  p.paste = true;
  p.done = [this](const std::string& typed) -> std::string {
    const std::string invite = trimmed(typed);
    if (invite.empty()) return "Enter the code or the invite.";
    flow_.back();
    from_list_ = false;
    if (looks_like_code(invite)) {
      room_->join_code(invite);
    } else {
      room_->join_direct(invite);
    }
    return {};
  };
  prompts_.prompt(std::move(p));
}

std::optional<ChosenRuleset> OnlinePages::usable_ruleset() const {
  if (!applies_rulesets(title())) return std::nullopt;
  std::optional<ChosenRuleset> chosen = choice_.chosen();
  if (chosen && std::find(chosen->ruleset.titles.begin(), chosen->ruleset.titles.end(), title()) == chosen->ruleset.titles.end()) return std::nullopt;
  return chosen;
}

std::string OnlinePages::ruleset_line() const {
  const std::optional<ChosenRuleset> chosen = usable_ruleset();
  if (!chosen) return "The game's own rules";
  const std::string name = one_line(chosen->ruleset.name, 48);
  return name.empty() ? "Your ruleset" : name;
}

std::string OnlinePages::ruleset_notice() const {
  if (!applies_rulesets(title())) return not_applied_notice({title()});
  if (std::string problem = choice_.problem(); !problem.empty()) return one_line(problem, 300);
  if (choice_.chosen() && !usable_ruleset()) return "The ruleset you picked is for another game, so this room uses the game's own rules.";
  return {};
}

void OnlinePages::send_ruleset() {
  const std::optional<ChosenRuleset> chosen = usable_ruleset();
  std::string content = content_of(chosen);
  if (content == sent_ruleset_) return;
  sent_ruleset_ = std::move(content);
  room_->set_ruleset(chosen ? std::optional(chosen->ruleset) : std::nullopt);
}

void OnlinePages::create_room() {
  keep_settings();
  const std::optional<ChosenRuleset> chosen = usable_ruleset();
  sent_ruleset_ = content_of(chosen);
  RoomSettings r;
  r.name = settings_.name;
  r.listed = settings_.listed;
  r.region = settings_.region;
  if (chosen) r.ruleset = chosen->ruleset;
  r.password = password_;
  r.seats_here = settings_.seats_here;
  room_->host(r);
  wipe(r.password);
  wipe(password_);
}

void OnlinePages::edit_room_name(bool in_room) {
  TextPrompt p;
  p.title = "Name of the room";
  p.hint = "Everybody who sees the room can read it. Don't use your real name.";
  p.text = in_room ? now().lobby.room_name : settings_.name;
  p.max_chars = kMaxRoomName;
  p.done = [this, in_room](const std::string& typed) -> std::string {
    const std::string name = trimmed(typed);
    if (one_line(name, kMaxRoomName).empty()) return "Enter a name.";
    settings_.name = name;
    flow_.back();
    keep_settings();
    if (in_room) room_->rename_room(name);
    return {};
  };
  prompts_.prompt(std::move(p));
}

void OnlinePages::set_port(std::uint16_t port, std::string address) {
  settings_.manual_port = port;
  settings_.manual_address = std::move(address);
  send_port();
  keep_settings();
}

void OnlinePages::send_port() {
  port_sent_ = port_lost_ = true;
  room_->set_manual_port(settings_.manual_port, settings_.manual_address);
}

// The saved port is sent again when it is not the one in use: once each time it can change, so that
// a port that is not to be had is not asked for over and over.
void OnlinePages::follow_port() {
  const OwnConnection& c = now().connection;
  const bool can = c.manual_port_changeable && (now().phase == OnlinePhase::menu || (now().phase == OnlinePhase::lobby && now().lobby.host));
  if (!can) {
    port_sent_ = false;
  } else if (!port_sent_ && (port_lost_ || c.manual_port != settings_.manual_port)) {
    send_port();
  } else {
    port_lost_ = false;
  }
}

std::string OnlinePages::port_locked() const {
  return now().connection.manual_port_changeable ? std::string() : std::string("Somebody is in the room now, so this can't change. Nothing was saved.");
}

void OnlinePages::edit_port() {
  TextPrompt p;
  p.title = "Port to forward";
  p.hint = "A number from 1024 to 65535. Forward the same UDP port to this PC in your router. Leave it empty for none.";
  p.text = settings_.manual_port ? std::to_string(settings_.manual_port) : std::string();
  p.max_chars = 5;
  p.refuse = [](std::string_view typed) {
    const bool digits = std::all_of(typed.begin(), typed.end(), [](char c) { return c >= '0' && c <= '9'; });
    return digits ? std::string() : std::string("Use digits only.");
  };
  p.done = [this](const std::string& text) -> std::string {
    const int port = text.empty() ? 0 : std::stoi(text);
    if (port != 0 && (port < kMinManualPort || port > 65535)) return "Enter a number from 1024 to 65535.";
    if (std::string locked = port_locked(); !locked.empty()) return locked;
    flow_.back();
    set_port(static_cast<std::uint16_t>(port), port == 0 ? std::string() : settings_.manual_address);
    return {};
  };
  prompts_.prompt(std::move(p));
}

void OnlinePages::edit_address() {
  TextPrompt p;
  p.title = "Your public address";
  p.hint = "Only needed when it is not found by itself. Leave it empty to use the one that was found.";
  p.text = settings_.manual_address;
  p.max_chars = 255;
  p.paste = true;
  p.done = [this](const std::string& text) -> std::string {
    if (std::string locked = port_locked(); !locked.empty()) return locked;
    flow_.back();
    set_port(settings_.manual_port, trimmed(text));
    return {};
  };
  prompts_.prompt(std::move(p));
}

// The next device that plays no other seat here, then none, then from the start.
void OnlinePages::next_controller(std::size_t seat) {
  const LobbyView& l = now().lobby;
  if (now().phase != OnlinePhase::lobby || l.seats_locked || seat >= l.seats.size() || !l.seats[seat].here) return;
  std::vector<input::DeviceId> free;
  for (const input::DeviceInfo& d : ports_.devices()) {
    const bool elsewhere = std::any_of(l.seats.begin(), l.seats.end(), [&](const SeatView& s) {
      return &s != &l.seats[seat] && std::find(s.devices.begin(), s.devices.end(), d.id) != s.devices.end();
    });
    if (!elsewhere) free.push_back(d.id);
  }
  const std::vector<input::DeviceId> current = l.seats[seat].devices;
  auto next = free.begin();
  if (!current.empty()) {
    next = std::find(free.begin(), free.end(), current.back());
    if (next != free.end()) ++next;
  }
  // The new one first, so that the seat is never without a controller in between.
  const input::DeviceId* taken = next != free.end() ? &*next : nullptr;
  if (taken) room_->set_controller(seat, *taken);
  for (const input::DeviceId d : current)
    if (!taken || !(d == *taken)) room_->clear_controller(d);
  if (taken) return;
  if (current.empty()) {
    message_ = "Every controller already plays a seat. Connect another one.";
    message_bad_ = true;
  }
}

void OnlinePages::ask_ban(PlayerId id) {
  player_ = id;
  banning_ = true;
  prompts_.question({.title = "Ban " + seat_names(seats_of(now().lobby, id)) + "?",
                     .text = "They can't come back while this room is open. A ban also keeps out everybody else on the same internet connection, such as "
                             "the people they live with.",
                     .options = {{"No, don't ban", {}}, {"Yes, ban", [this, id] {
                                                           room_->kick(id, true);
                                                           flow_.back_to(Screen::online_lobby);
                                                         }}}});
}

// ---- What the pages show ------------------------------------------------------------------

void OnlinePages::rebuild_view() {
  if (!owns(shown_)) return;
  View v;
  switch (shown_) {
    case Screen::online_menu: build_menu(v); break;
    case Screen::online_rooms: build_rooms(v); break;
    case Screen::online_host: build_host(v); break;
    case Screen::online_connection: build_connection(v); break;
    case Screen::online_joining: build_joining(v); break;
    case Screen::online_lobby: build_lobby(v); break;
    case Screen::online_player: build_player(v); break;
    case Screen::online_starting: build_starting(v); break;
    case Screen::online_start_failed: build_start_failed(v); break;
    case Screen::online_over: build_over(v); break;
    case Screen::online_rebuild: build_rebuild(v); break;
    default: break;
  }
  if (!message_.empty()) v.lines.push_back({message_, message_bad_ ? Tone::error : Tone::good});
  view_ = std::move(v);
}

void OnlinePages::build_menu(View& v) {
  v.title = "Online play";
  v.lines.push_back({title_name(title()), Tone::muted});
  const Item back{.key = "back", .label = "Back to library", .run = [this] { on_back(); }};
  const GameState game = now().game;
  if (const std::string why = game_state_text(game); !why.empty()) {
    v.lines.push_back({why, Tone::error});
    v.items = {back};
    return;
  }
  const bool ready = now().phase == OnlinePhase::menu && game == GameState::ready;
  if (!ready) {
    v.lines.push_back({"Getting the game ready...", Tone::normal});
    v.items = {back};
    return;
  }
  v.items = {{.key = "rooms", .label = "Find a room", .detail = "Open rooms that anybody can join", .run = [this] { go(Screen::online_rooms); }},
             {.key = "invite", .label = "Join with an invite", .detail = "With a code or a direct invite from the host", .run = [this] { join_by_invite(); }},
             {.key = "host", .label = "Host a room", .detail = "For everybody, or for the people you invite", .run = [this] { go(Screen::online_host); }},
             {.key = "connection", .label = "My connection", .detail = "For when others can't reach you", .run = [this] { go(Screen::online_connection); }},
             back};
  v.side = {{"Your connection", Tone::heading},
            {reach_text(now().connection.reach), now().connection.reach == Reach::strict ? Tone::notice : Tone::normal},
            {manual_port_problem_text(now().connection.manual_port_problem), Tone::error},
            // ADR 0015, amendment for P2-60, item 14.
            {"To check the connection, this PC asks public address-check servers, which see your public address.", Tone::muted},
            {"When you join a room or somebody joins yours, the two PCs see each other's address too.", Tone::muted}};
  std::erase_if(v.side, [](const Line& l) { return l.text.empty(); });
}

void OnlinePages::build_rooms(View& v) {
  const BrowseView& b = now().browse;
  v.title = "Find a room";
  // The focus and the join go by id, so a second row with the same one is left out.
  std::vector<const RoomRow*> rooms;
  for (const RoomRow& r : b.rooms)
    if (std::none_of(rooms.begin(), rooms.end(), [&](const RoomRow* other) { return other->id == r.id; })) rooms.push_back(&r);
  switch (b.state) {
    case BrowseState::idle:
    case BrowseState::loading: v.lines.push_back({"Looking for rooms...", Tone::normal}); break;
    case BrowseState::not_configured: v.lines.push_back({"This version has no list of rooms. You can still join with a direct invite.", Tone::notice}); break;
    case BrowseState::unreachable: v.lines.push_back({"The list can't be reached now, and is asked for again by itself. You can join with a direct invite.", Tone::error}); break;
    case BrowseState::too_busy: v.lines.push_back({"The room service is busy. The list is asked for again in a while.", Tone::notice}); break;
    case BrowseState::ready:
      if (b.rooms.empty()) {
        v.lines.push_back({"No rooms are open now. Host one yourself, or look again later.", Tone::normal});
      } else {
        v.lines.push_back({std::to_string(rooms.size()) + (rooms.size() == 1 ? " room" : " rooms") + (b.more ? ", the newest ones. Choose a region to see others." : "."), Tone::muted});
      }
      break;
  }
  if (b.refreshing) v.lines.back().text += " Updating...";

  const auto filter = [this] { room_->browse(filter_); };
  v.items = {{.key = "refresh", .label = "Refresh", .run = [this] { refresh(); }},
             {.key = "region", .label = "Region: " + (filter_.region ? region_name(*filter_.region) : std::string("all")), .run = [this, filter] {
                const int next = filter_.region ? static_cast<int>(*filter_.region) + 1 : 0;
                filter_.region = next > static_cast<int>(Region::africa) ? std::nullopt : std::optional(static_cast<Region>(next));
                filter();
              }},
             {.key = "open", .label = filter_.open_only ? "Showing: rooms I can join" : "Showing: all rooms", .run = [this, filter] {
                filter_.open_only = !filter_.open_only;
                filter();
              }},
             {.key = "invite", .label = "Join with an invite", .run = [this] { join_by_invite(); }},
             {.key = "back", .label = "Back", .run = [this] { on_back(); }}};
  for (const RoomRow* row : rooms) {
    const RoomRow& r = *row;
    Item item;
    item.key = "room:" + r.id;
    item.label = one_line(r.name, kMaxRoomName);
    if (item.label.empty()) item.label = "Room without a name";
    item.detail = region_name(r.region) + ". " + std::to_string(r.players) + (r.players == 1 ? " player, " : " players, ") +
                  (r.computers ? std::to_string(r.computers) + " computer, " : "") + std::to_string(r.free) + (r.free == 1 ? " free seat." : " free seats.");
    std::string rules = one_line(r.ruleset_name, 48);
    for (std::size_t i = 0; i < r.ruleset.size() && i < 8; ++i)
      if (const std::string line = one_line(r.ruleset[i], 48); !line.empty()) rules += (rules.empty() ? "" : ", ") + line;
    if (!rules.empty()) item.detail += " Rules: " + one_line(rules, 110);
    item.bad = r.block != RowBlock::none;
    item.note = row_block_text(r.block);
    if (!item.bad && r.needs_password) item.note += ", with a password";
    if (item.bad) {
      item.run = [this, block = r.block, codes = difference_text(r.difference)] {
        message_ = row_block_help(block, title()) + (codes.empty() ? "" : " " + codes);
        message_bad_ = true;
      };
    } else {
      item.run = [this, id = r.id] {
        from_list_ = true;
        room_->join_listed(id);
      };
    }
    v.items.push_back(std::move(item));
  }
}

void OnlinePages::build_host(View& v) {
  v.title = "Host a room";
  if (now().browse.state == BrowseState::not_configured)
    v.lines.push_back({"This version has no room service, so others can join only with a direct invite.", Tone::notice});
  const int seats = settings_.seats_here;
  v.items = {
      {.key = "create", .label = "Create the room", .run = [this] { create_room(); }},
      {.key = "name", .label = "Name: " + one_line(settings_.name, kMaxRoomName), .run = [this] { edit_room_name(false); }},
      {.key = "listed", .label = settings_.listed ? "Who can join: everybody" : "Who can join: people with the invite",
       .run = [this] { settings_.listed = !settings_.listed; }},
      {.key = "region", .label = "Region: " + region_name(settings_.region), .run = [this] {
         settings_.region = settings_.region == Region::africa ? Region::europe : static_cast<Region>(static_cast<int>(settings_.region) + 1);
       }},
      {.key = "rules", .label = "Rules: " + ruleset_line(), .run = [this] { host_.open_rulesets(); }},
      {.key = "password", .label = password_.empty() ? "Password: none" : "Password: set", .run = [this] {
         TextPrompt p;
         p.title = "Password for your room";
         p.hint = "Up to 32 plain letters, digits and signs. Leave it empty for none.";
         p.max_chars = kMaxRoomPassword;
         p.secret = true;
         p.refuse = refuse_password;
         p.done = [this](const std::string& text) -> std::string {
           password_ = text;
           flow_.back();
           return {};
         };
         prompts_.prompt(std::move(p));
       }},
      {.key = "seats", .label = "Players on this PC: " + std::to_string(seats), .run = [this] {
         settings_.seats_here = static_cast<std::uint8_t>(settings_.seats_here % 3 + 1);
       }},
      {.key = "back", .label = "Back", .run = [this] { on_back(); }},
  };
  v.side = {{"Your room", Tone::heading},
            {settings_.listed ? "Everybody can find the room in the list and join it." : "Only people with your invite can join.", Tone::normal},
            {"You can change the name and the rules later, but not who can join.", Tone::muted}};
  if (const std::string notice = ruleset_notice(); !notice.empty()) v.side.push_back({notice, Tone::notice});
  v.side.push_back({reach_text(now().connection.reach), now().connection.reach == Reach::strict ? Tone::notice : Tone::muted});
}

void OnlinePages::build_connection(View& v) {
  const OwnConnection& c = now().connection;
  const bool hosting = now().phase == OnlinePhase::lobby && now().lobby.host;
  v.title = "My connection";
  v.lines.push_back({reach_text(c.reach), c.reach == Reach::strict ? Tone::notice : Tone::normal});
  if (c.router_refused && c.manual_port == 0) v.lines.push_back({"Your router did not open a port by itself.", Tone::muted});

  if (const std::string problem = manual_port_problem_text(c.manual_port_problem); !problem.empty()) v.lines.push_back({problem, Tone::error});

  // The port in use is shown; the saved one only when it is another.
  std::string about = "Only if you forward a port in your router";
  if (c.manual_port != settings_.manual_port) {
    about = settings_.manual_port ? "Port " + std::to_string(settings_.manual_port) + " is saved" : std::string("No port is saved");
    about += !c.manual_port_changeable                               ? ". It counts once nobody else is in the room."
             : c.manual_port_problem != ManualPortProblem::none ? ", but could not be used."
                                                                     : ". Changing to it...";
  }
  const auto change = [this](auto edit) {
    return [this, edit] {
      if (now().connection.manual_port_changeable) {
        edit();
        return;
      }
      message_ = "You can change this only while nobody else is in the room.";
      message_bad_ = true;
    };
  };
  v.items.push_back({.key = "port", .label = "Port: " + (c.manual_port ? std::to_string(c.manual_port) : std::string("none")),
                     .detail = about, .run = change([this] { edit_port(); })});
  if (settings_.manual_port)
    v.items.push_back({.key = "typed", .label = settings_.manual_address.empty() ? "Address: found by itself" : "Address: typed by you",
                       .run = change([this] { edit_address(); })});
  if (!c.own_address.empty())
    v.items.push_back({.key = "address", .label = address_shown_ ? "Hide my address" : "Show my address", .run = [this] { address_shown_ = !address_shown_; }});
  const InviteView& invite = now().lobby.invite;
  if (hosting && !invite.direct.empty()) {
    v.items.push_back({.key = "copy", .label = "Copy the direct invite", .run = [this] {
                         host_.copy(now().lobby.invite.direct);
                         message_ = "Copied. Send it only to people you trust: it holds your address.";
                         message_bad_ = false;
                       }});
    v.items.push_back({.key = "direct", .label = direct_shown_ ? "Hide the direct invite" : "Show the direct invite", .run = [this] { direct_shown_ = !direct_shown_; }});
  }
  v.items.push_back({.key = "back", .label = "Back", .run = [this] { on_back(); }});

  if (address_shown_) v.side.insert(v.side.end(), {{"Your public address", Tone::heading}, {one_line(c.own_address, 64), Tone::normal}});
  if (hosting) {
    v.side.push_back({"Direct invite", Tone::heading});
    if (invite.direct.empty()) {
      v.side.push_back({"There is none yet: this PC has no address to offer.", Tone::normal});
    } else {
      v.side.push_back({"It works without the room service. It holds your address, so send it only to people you trust.", Tone::normal});
      if (invite.direct_same_network_only)
        v.side.push_back({"No port is open, so this invite works only for PCs in your own home network.", Tone::notice});
      if (direct_shown_) v.side.push_back({one_line(invite.direct, kMaxInvite), Tone::good});
    }
  }
  v.side.insert(v.side.end(), {{"Opening a port", Tone::heading},
                               {"1. Choose a port here, for example 40000.", Tone::normal},
                               {"2. In your router, forward this UDP port to this PC.", Tone::normal},
                               {"3. Allow Mario Party Together in this PC's firewall, if it asks.", Tone::normal}});
}

void OnlinePages::build_joining(View& v) {
  v.title = "Joining the room";
  v.lines.push_back({join_step_text(now().join.step), Tone::normal});
  v.items = {{.key = "cancel", .label = "Cancel", .run = [this] { room_->leave(); }}};
}

// There is always a keyboard.
bool OnlinePages::connected(input::DeviceId device) const {
  const auto& all = ports_.devices();
  return device.kind == input::DeviceKind::keyboard || std::any_of(all.begin(), all.end(), [&](const input::DeviceInfo& d) { return d.id == device; });
}

// The owner takes unplugged devices out. Until it has, they do not count here either.
bool OnlinePages::without_controller(const SeatView& seat) const {
  return std::none_of(seat.devices.begin(), seat.devices.end(), [this](input::DeviceId d) { return connected(d); });
}

bool OnlinePages::seat_without_controller() const {
  const auto& seats = now().lobby.seats;
  return std::any_of(seats.begin(), seats.end(), [this](const SeatView& s) { return s.here && without_controller(s); });
}

std::string OnlinePages::device_names(const SeatView& seat) const {
  std::string out;
  for (const input::DeviceId id : seat.devices) {
    const auto& all = ports_.devices();
    const auto at = std::find_if(all.begin(), all.end(), [&](const input::DeviceInfo& d) { return d.id == id; });
    std::string name = at != all.end() ? one_line(at->name, 32) : id.kind == input::DeviceKind::keyboard ? "Keyboard" : "Controller disconnected";
    out += (out.empty() ? "" : " + ") + name;
  }
  return out.empty() ? "No controller" : out;
}

void OnlinePages::add_seats(View& v) const {
  const LobbyView& l = now().lobby;
  for (std::size_t i = 0; i < l.seats.size(); ++i) {
    const SeatView& s = l.seats[i];
    Seat out{.label = seat_name(i), .here = s.here, .taken = s.kind == SeatKind::player};
    if (s.kind == SeatKind::open) out.who = "Open";
    if (s.kind == SeatKind::computer) out.who = "Computer";
    if (const PlayerView* p = s.kind == SeatKind::player ? player(l, s.player) : nullptr) {
      out.who = p->here ? "You" : p->id == kHostPlayer ? "Host" : "Guest";
      if (p->here) out.who += ": " + device_names(s);
      out.note = p->id == kHostPlayer ? "" : p->ready ? "Ready" : "Not ready";
      if (p->ping_ms) out.note += (out.note.empty() ? "" : ", ") + ("ping " + std::to_string(*p->ping_ms) + " ms");
    }
    v.seats.push_back(std::move(out));
  }
}

void OnlinePages::add_invite(View& v) const {
  const InviteView& invite = now().lobby.invite;
  v.side.push_back({"Invite", Tone::heading});
  const std::string code = one_line(invite.code, kMaxShownCode);
  switch (invite.state) {
    case InviteState::none: v.side.push_back({"This version has no invite codes. Give others the direct invite from \"My connection\".", Tone::normal}); break;
    case InviteState::checking: v.side.push_back({"Checking your connection, then you get a code...", Tone::normal}); break;
    case InviteState::publishing: v.side.push_back({"Getting a code...", Tone::normal}); break;
    case InviteState::open: v.side.push_back({"Code: " + code, Tone::good}); break;
    case InviteState::retrying:
      v.side.push_back({"The room service can't be reached. It is tried again by itself, and the code may change. Whoever is in the room stays.", Tone::notice});
      break;
    case InviteState::refused: v.side.push_back({invite_problem_text(invite.problem), Tone::error}); break;
  }
}

void OnlinePages::build_lobby(View& v) {
  const LobbyView& l = now().lobby;
  const PlayerView* me = self(l);
  v.title = one_line(l.room_name, kMaxRoomName);
  if (v.title.empty()) v.title = "Room";
  add_seats(v);

  if (l.host) {
    v.lines.push_back({start_block_text(l.start_block), l.start_block == StartBlock::none ? Tone::good : Tone::normal});
    v.items.push_back({.key = "start", .label = "Start the game", .run = [this] {
                         if (now().lobby.start_block == StartBlock::none) {
                           room_->start();
                         } else {
                           message_ = "Not yet. " + start_block_text(now().lobby.start_block);
                           message_bad_ = true;
                         }
                       }});
    if (l.rules_refused) v.lines.push_back({"This ruleset can't be used here. The room keeps the rules it had.", Tone::error});
  } else {
    const bool ready = me && me->ready;
    if (rules_changed_ && !ready) v.lines.push_back({"The host changed the rules. Read them, then say that you are ready.", Tone::notice});
    if (seat_without_controller()) v.lines.push_back({start_block_text(StartBlock::seat_without_controller), Tone::notice});
    if (!l.rules) {
      v.lines.push_back({"Getting the rules from the host...", Tone::normal});
    } else {
      v.lines.push_back({l.answer_due ? "Telling the host..." : ready ? "You are ready. Waiting for the host to start." : "Say that you are ready when you are.", Tone::normal});
      // Another key for other rules: a press meant for the old ones, or for the other button, is lost.
      v.items.push_back({.key = ready ? std::string("not_ready") : "ready:" + std::to_string(l.rules_number),
                         .label = ready ? "I'm not ready any more" : "I'm ready", .run = [this, ready] {
                           if (!ready && seat_without_controller()) {
                             message_ = start_block_text(StartBlock::seat_without_controller);
                             message_bad_ = true;
                             return;
                           }
                           room_->set_ready(!ready);
                         }});
    }
  }

  if (l.host && !l.invite.code.empty() && l.invite.state == InviteState::open)
    v.items.push_back({.key = "code", .label = "Copy the invite code", .run = [this] {
                         host_.copy(now().lobby.invite.code);
                         message_ = "Copied.";
                         message_bad_ = false;
                       }});
  if (l.host && l.invite.state == InviteState::refused && l.invite.problem != InviteProblem::name_refused)
    v.items.push_back({.key = "again", .label = "Get a new code", .run = [this] { room_->publish_again(); }});

  for (std::size_t i = 0; i < l.seats.size(); ++i) {
    const SeatView& s = l.seats[i];
    const std::string key = "seat" + std::to_string(i);
    if (s.here) {
      v.items.push_back({.key = key, .label = seat_name(i) + ": " + device_names(s), .detail = "Select to change the controller", .run = [this, i] { next_controller(i); }});
    } else if (l.host && s.kind == SeatKind::player) {
      // One button for each PC, at its first seat.
      const std::uint8_t mask = seats_of(l, s.player);
      if ((mask & ((1u << i) - 1)) != 0) continue;
      v.items.push_back({.key = "player" + std::to_string(s.player), .label = seat_names(mask) + ": remove...", .run = [this, id = s.player] {
                           player_ = id;
                           go(Screen::online_player);
                         }});
    } else if (l.host) {
      const bool open = s.kind == SeatKind::open;
      v.items.push_back({.key = key, .label = seat_name(i) + (open ? ": open" : ": computer"),
                         .detail = open ? "Select to let the computer play" : "Select to open the seat", .run = [this, i, open] { room_->set_computer(i, open); }});
    }
  }
  if (l.can_claim) v.items.push_back({.key = "claim", .label = "One more player on this PC", .run = [this] { room_->claim_seat(); }});
  if (l.can_release) v.items.push_back({.key = "release", .label = "One player fewer on this PC", .run = [this] { room_->release_seat(); }});

  if (l.host) {
    v.items.push_back({.key = "rules", .label = "Rules: " + ruleset_line(), .run = [this] { host_.open_rulesets(); }});
    v.items.push_back({.key = "name", .label = "Change the name", .run = [this] { edit_room_name(true); }});
    v.items.push_back({.key = "delay", .label = l.button_delay_auto ? "Button delay: automatic" : delay_text(l.button_delay, kFrameUs), .run = [this] {
                         const LobbyView& lobby = now().lobby;
                         const auto next = lobby.button_delay_auto ? std::begin(kDelays) : std::upper_bound(std::begin(kDelays), std::end(kDelays), lobby.button_delay);
                         room_->set_button_delay(next == std::end(kDelays) ? std::nullopt : std::optional(*next));
                       }});
    v.items.push_back({.key = "connection", .label = "My connection", .run = [this] { go(Screen::online_connection); }});
  }
  v.items.push_back({.key = "leave", .label = l.host ? "Close the room" : "Leave the room", .run = [this] { leave_room(); }});

  if (l.host) add_invite(v);
  v.side.push_back({"Rules", Tone::heading});
  if (l.rules) {
    for (std::string& line : rules_lines(*l.rules, title_rules())) v.side.push_back({std::move(line), Tone::normal});
  }
  if (l.host) {
    if (const std::string notice = ruleset_notice(); !notice.empty()) v.side.push_back({notice, Tone::notice});
  }
  v.side.push_back({"The game", Tone::heading});
  v.side.push_back({l.host_save ? "It runs on the host's save data. Yours is not touched." : "It starts with empty save data. Yours is not touched.", Tone::normal});
  v.side.push_back({delay_text(l.button_delay, kFrameUs) + ". It is the time from a press to the move, the same for everybody.", Tone::normal});
}

void OnlinePages::build_player(View& v) {
  const LobbyView& l = now().lobby;
  const PlayerView* p = player(l, player_);
  if (!p) return;  // update() leaves the page
  v.title = seat_names(seats_of(l, player_));
  v.lines.push_back({"Somebody you remove can join again. Somebody you ban can't, while this room is open.", Tone::normal});
  if (p->blocked_starts > 0)
    v.lines.push_back({"The game did not start " + std::to_string(p->blocked_starts) + (p->blocked_starts == 1 ? " time" : " times") + " because of this player.", Tone::notice});
  v.items = {{.key = "back", .label = "Back", .run = [this] { on_back(); }},
             {.key = "kick", .label = "Remove from the room", .run = [this] {
                room_->kick(player_, false);
                flow_.back_to(Screen::online_lobby);
              }},
             {.key = "ban", .label = "Ban from the room", .run = [this] { ask_ban(player_); }}};
}

void OnlinePages::build_starting(View& v) {
  const LobbyView& l = now().lobby;
  v.title = "Starting the game";
  if (now().phase == OnlinePhase::in_game) {
    v.lines.push_back({"Here it comes.", Tone::normal});
    return;  // nothing to cancel any more
  }
  const PlayerView* me = self(l);
  const LoadState own = me ? me->load : LoadState::unknown;
  switch (own) {
    case LoadState::receiving_save: v.lines.push_back({"Getting the save data from the host. This can take a while.", Tone::normal}); break;
    case LoadState::ready: break;
    default: v.lines.push_back({"Loading the game. This window does not answer until that is done.", Tone::normal}); break;
  }
  std::uint8_t receiving = 0;
  std::uint8_t loading = 0;
  bool unknown = false;
  for (const PlayerView& p : l.players) {
    if (p.here) continue;
    const std::uint8_t seats = seats_of(l, p.id);
    if (p.load == LoadState::receiving_save) receiving = static_cast<std::uint8_t>(receiving | seats);
    if (p.load == LoadState::loading) loading = static_cast<std::uint8_t>(loading | seats);
    if (p.load == LoadState::unknown) unknown = true;
  }
  if (receiving) v.lines.push_back({seat_names(receiving) + ": getting the save data.", Tone::normal});
  if (loading) v.lines.push_back({(own == LoadState::ready ? "Waiting for " : "Loading too: ") + seat_names(loading) + ".", Tone::normal});
  if (own == LoadState::ready && (unknown || (!receiving && !loading))) v.lines.push_back({"Your game is loaded. Waiting for the other players.", Tone::normal});
  v.lines.push_back({cancel_focus_ ? "Select Cancel to stop, or press an arrow to go on." : "To stop, press Back, then select Cancel.", Tone::muted});
  v.items = {{.key = "cancel", .label = "Cancel", .run = [this] { cancel_start(); }}};
}

void OnlinePages::build_start_failed(View& v) {
  const LobbyView& l = now().lobby;
  OnlineText text = start_problem_text(l.start);
  v.title = std::move(text.heading);
  for (std::string& line : text.lines) v.lines.push_back({std::move(line), Tone::normal});
  if (const std::string detail = one_line(l.start.local_detail, 300); !detail.empty()) v.lines.push_back({detail, Tone::muted});
  v.items = {{.key = "ok", .label = "Back to the room", .run = [this] { on_back(); }}};
  if (!l.host) return;
  for (const PlayerId id : l.start.problem_players) {
    const PlayerView* p = player(l, id);
    if (!p) continue;
    const std::string who = seat_names(seats_of(l, id));
    v.items.push_back({.key = "kick" + std::to_string(id), .label = "Remove " + who, .run = [this, id] {
                         room_->kick(id, false);
                         flow_.back_to(Screen::online_lobby);
                       }});
    if (p->blocked_starts >= kOfferBanAfter) v.items.push_back({.key = "ban" + std::to_string(id), .label = "Ban " + who, .run = [this, id] { ask_ban(id); }});
  }
}

void OnlinePages::build_over(View& v) {
  if (!now().ended) return;
  const Ended& ended = *now().ended;
  OnlineText text = end_text(ended, title());
  v.title = std::move(text.heading);
  for (std::string& line : text.lines) v.lines.push_back({std::move(line), Tone::normal});
  v.items = {{.key = "ok", .label = "Continue", .run = [this] { room_->dismiss_end(); }}};
  if (ended.why == RoomEnd::other_build_files || ended.why == RoomEnd::other_build)
    v.items.push_back({.key = "rebuild", .label = "Rebuild the game from scratch", .run = [this] { go(Screen::online_rebuild); }});
}

void OnlinePages::build_rebuild(View& v) {
  v.title = "Rebuild the game from scratch?";
  v.lines = {{"Install the same Visual Studio update as the host first. The host has to rebuild too.", Tone::normal},
             {"The game's files are in use now, so Mario Party Together closes. Open it again and choose online play: the game is rebuilt then. This takes several minutes.",
              Tone::normal}};
  v.items = {{.key = "back", .label = "Not now", .run = [this] { on_back(); }},
             {.key = "close", .label = "Close now and rebuild next time", .run = [this] {
                if (!wants_rebuild(title())) settings_.rebuild.push_back(title());
                keep_settings();
                if (!message_bad_ || message_.empty()) {
                  host_.quit();
                } else {
                  std::erase(settings_.rebuild, title());
                  message_ = "This could not be remembered, so nothing was done: your user folder can't be written.";
                }
              }}};
}

}  // namespace mpt::ui
