#pragma once

// The online room screens (P2-60) without their looks: what each one shows, what its buttons do,
// and which screen belongs to what the room owner reports. State in, text and buttons out.
//
// It calls IOnlineRoom's commands and steps LauncherFlow, nothing else. Texts from other people
// went through one_line(); whoever shows a View must not read any of it as markup.
//
// Plain C++: no RmlUi, no SDL, no clock (the caller passes the time).

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/dump.h"
#include "mpt/core/result.h"
#include "mpt/input/ports.h"
#include "mpt/rules/title_rules.h"
#include "mpt/ui/model/launcher_flow.h"
#include "mpt/ui/model/online_room.h"
#include "mpt/ui/model/online_settings.h"
#include "mpt/ui/model/prompts.h"
#include "mpt/ui/model/ruleset_choice.h"

namespace mpt::ui {

class OnlinePages {
 public:
  // What the pages need from the launcher. Every function is set.
  struct Host {
    std::function<void()> open_rulesets{};
    std::function<void(const std::string&)> copy{};          // to the clipboard
    std::function<Result(const std::string&)> save{};        // online.json
    std::function<void()> quit{};                            // closes the application
  };

  enum class Tone : std::uint8_t { normal, muted, heading, good, notice, error };
  struct Line {
    std::string text{};
    Tone tone = Tone::normal;
    friend bool operator==(const Line&, const Line&) = default;
  };
  struct Item {  // a button, or a card of the list
    std::string key{};  // stays the same while the page changes around it: the focus follows it
    std::string label{};
    std::string detail{};
    std::string note{};
    bool bad = false;  // `note` says why it can't be used
    std::function<void()> run{};
  };
  struct Seat {
    std::string label{};  // "Player 2"
    std::string who{};
    std::string note{};
    bool here = false;
    bool taken = false;
    friend bool operator==(const Seat&, const Seat&) = default;
  };
  struct View {
    std::string title{};
    std::vector<Line> lines{};
    std::vector<Seat> seats{};
    std::vector<Item> items{};
    std::vector<Line> side{};
  };

  // A page that came up by itself, or a button that was put under the focus, takes no press for this
  // long: the press was meant for what was there before.
  static constexpr std::uint64_t kGuardUs = 700'000;

  // `room` may be null: then there is no online play, and nothing here does anything.
  OnlinePages(IOnlineRoom* room, LauncherFlow& flow, const RulesetChoice& choice, Prompts& prompts, const input::PortAssigner& ports,
              const std::vector<rules::TitleRules>& titles, Host host, OnlineSettings settings);

  static bool owns(Screen screen);
  bool available() const { return room_ != nullptr; }
  const OnlineSettings& settings() const { return settings_; }

  // Online play with this game: the first screen. The caller has checked that encryption works.
  void open(const VerifiedDump& dump);
  bool wants_rebuild(TitleId title) const;
  void forget_rebuild(TitleId title);

  // Once per update, before anything is shown. `running`: a game runs in the shell.
  void update(std::uint64_t now_us, bool running);

  const View& view() const { return view_; }
  std::size_t page() const { return page_; }  // another number: another page, whose focus starts anew
  // While a game starts no button has the focus by itself (see the README): false until "back" asks for it.
  bool takes_focus() const;
  void drop_focus() { cancel_focus_ = false; }  // starting: an arrow leaves Cancel again

  // A button as shown by view(). One press per update counts: the next one was meant for a page
  // that is no longer there.
  void press(std::size_t item);
  void on_back();
  void refresh();  // the list
  // A device was used. True when that press gave it a seat in the lobby, and does nothing else.
  bool on_device(input::DeviceId device);
  void set_last_device(input::DeviceId device) { last_device_ = device; }
  // Something else came under the focus than the player saw.
  void guard();

 private:
  const OnlineSnapshot& now() const { return room_->snapshot(); }
  TitleId title() const { return dump_.title; }
  const rules::TitleRules* title_rules() const;

  void on_phase(OnlinePhase from);
  void ask_password();
  void go(Screen screen);
  void leave_room();
  void cancel_start();
  void keep_settings();
  void send_ruleset();
  std::optional<ChosenRuleset> usable_ruleset() const;
  std::string ruleset_line() const;
  std::string ruleset_notice() const;

  void rebuild_view();
  void build_menu(View& v);
  void build_rooms(View& v);
  void build_host(View& v);
  void build_connection(View& v);
  void build_joining(View& v);
  void build_lobby(View& v);
  void build_player(View& v);
  void build_starting(View& v);
  void build_start_failed(View& v);
  void build_over(View& v);
  void build_rebuild(View& v);

  void join_by_invite();
  void create_room();
  void edit_room_name(bool in_room);
  void edit_port();
  void edit_address();
  void set_port(std::uint16_t port, std::string address);
  void send_port();
  void follow_port();
  std::string port_locked() const;
  void next_controller(std::size_t seat);
  void ask_ban(PlayerId player);
  bool connected(input::DeviceId device) const;
  bool without_controller(const SeatView& seat) const;
  bool seat_without_controller() const;  // one of this PC's
  void add_seats(View& v) const;
  void add_invite(View& v) const;
  std::string device_names(const SeatView& seat) const;
  static std::uint8_t seats_of(const LobbyView& lobby, PlayerId player);
  static const PlayerView* player(const LobbyView& lobby, PlayerId id);
  static const PlayerView* self(const LobbyView& lobby);

  IOnlineRoom* room_;
  LauncherFlow& flow_;
  const RulesetChoice& choice_;
  Prompts& prompts_;
  const input::PortAssigner& ports_;
  const std::vector<rules::TitleRules>& titles_;
  Host host_;
  OnlineSettings settings_;
  VerifiedDump dump_{};
  input::DeviceId last_device_ = input::kKeyboardDevice;

  bool opened_ = false;
  OnlinePhase phase_ = OnlinePhase::off;
  std::uint64_t now_us_ = 0;
  std::uint64_t guard_until_us_ = 0;
  bool pressed_ = false;

  Screen shown_ = Screen::library;
  std::size_t page_ = 0;
  View view_{};

  std::string message_;  // about the last thing the player did on this page
  bool message_bad_ = false;
  RoomFilter filter_{};
  bool browsing_ = false;
  bool from_list_ = false;          // the join began in the list
  std::string password_;            // for the room to be made; wiped when it is
  bool password_open_ = false;      // the password prompt is up
  std::optional<std::uint64_t> password_sent_us_;
  bool port_sent_ = false;          // the saved port, since it could last change
  bool port_lost_ = false;          // sent, and not known to be taken: somebody may have joined just then
  bool address_shown_ = false;
  bool direct_shown_ = false;
  std::string sent_ruleset_;        // the content of the ruleset the room has; empty: the game's own
  std::uint32_t rules_seen_ = 0;
  bool rules_changed_ = false;      // guest: since it last said "ready"
  std::uint32_t problem_seen_ = 0;  // the start whose problem was shown
  PlayerId player_ = kHostPlayer;   // on the player screen, or to be banned
  bool banning_ = false;            // the question about it is up
  bool cancel_focus_ = false;
};

}  // namespace mpt::ui
