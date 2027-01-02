#pragma once

// A scripted room owner for tests of the online screens: no network, no boot. Commands do what the
// contract says they do on this PC. What the service, the other PCs and the boot do comes from the
// test, through the functions under "The world". As in the real one, nothing shows before tick().

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "mpt/ui/model/online_room.h"

namespace mpt::ui::test {

class FakeOnlineRoom final : public IOnlineRoom {
 public:
  std::vector<std::string> calls{};  // every command, in order, also an ignored one
  RoomSettings settings{};           // the last host(), with the ruleset of the last set_ruleset()

  void tick() {
    judge();
    const bool connected = next_.phase == OnlinePhase::in_game || in_room();
    next_.connection.manual_port_changeable = !connected || next_.lobby.players.size() < 2;
    shown_ = next_;
  }
  const OnlineSnapshot& snapshot() const override { return shown_; }

  // ---- Commands ----
  void open(const VerifiedDump&) override {
    calls.push_back("open");
    if (next_.phase != OnlinePhase::off) return;
    next_.phase = OnlinePhase::menu;
    next_.game = GameState::ready;
    next_.game_in_use = true;
  }
  void close() override {
    calls.push_back("close");
    const bool in_use = next_.game_in_use;
    const std::uint16_t port = next_.connection.manual_port;  // kept until the app closes
    next_ = {};
    next_.game_in_use = in_use;
    next_.connection.manual_port = port;
  }
  void browse(const RoomFilter&) override {
    calls.push_back("browse");
    if (next_.phase == OnlinePhase::menu) next_.browse.state = BrowseState::loading;
  }
  void refresh() override {
    calls.push_back("refresh");
    if (next_.browse.can_refresh) next_.browse.refreshing = true;
  }
  void stop_browsing() override { calls.push_back("stop_browsing"); }
  void join_listed(const std::string& id) override { join("join_listed " + id, JoinWay::listed); }
  void join_code(const std::string& code) override { join("join_code " + code, JoinWay::code); }
  void join_direct(const std::string&) override { join("join_direct", JoinWay::direct); }
  void enter_password(const std::string&) override {
    calls.push_back("enter_password");
    if (next_.phase == OnlinePhase::joining && next_.join.step == JoinStep::needs_password) next_.join.step = JoinStep::asking;
  }
  void host(const RoomSettings& s) override {
    calls.push_back("host");
    if (next_.phase != OnlinePhase::menu) return;
    settings = s;
    settings.password.clear();
    next_.phase = OnlinePhase::lobby;
    LobbyView& l = next_.lobby = {};
    l.host = true;
    l.room_name = s.name;
    l.listed = s.listed;
    l.host_save = s.use_own_save && !s.listed;
    l.players.push_back({.id = kHostPlayer, .here = true, .ready = true});
    for (std::size_t i = 0; i < s.seats_here; ++i) l.seats[i] = {.kind = SeatKind::player, .player = kHostPlayer, .here = true};
    l.rules = std::make_shared<TitledRuleset>();
    l.rules_number = 1;
    l.invite.state = InviteState::checking;
    settle();
  }
  void leave() override {
    calls.push_back("leave");
    if (next_.phase == OnlinePhase::joining || in_room()) next_.phase = OnlinePhase::menu;
  }
  void dismiss_end() override {
    calls.push_back("dismiss_end");
    if (next_.phase != OnlinePhase::ended) return;
    next_.ended.reset();
    next_.phase = OnlinePhase::menu;
  }
  void set_manual_port(std::uint16_t port, const std::string&) override {
    calls.push_back("set_manual_port");
    if (!next_.connection.manual_port_changeable) return;
    next_.connection.manual_port_problem = port_problem;
    if (port_problem != ManualPortProblem::none) return;  // the old one stays
    next_.connection.manual_port = port;
    if (port != 0) next_.connection.reach = Reach::open;
    next_.lobby.invite.direct_same_network_only = !next_.lobby.invite.direct.empty() && port == 0;
  }
  void claim_seat() override {
    calls.push_back("claim_seat");
    if (!next_.lobby.can_claim) return;
    for (SeatView& s : next_.lobby.seats) {
      if (s.kind != SeatKind::open) continue;
      s = {.kind = SeatKind::player, .player = me(), .here = true};
      break;
    }
    settle();
  }
  void release_seat() override {
    calls.push_back("release_seat");
    if (!next_.lobby.can_release) return;
    const auto last = std::find_if(next_.lobby.seats.rbegin(), next_.lobby.seats.rend(), [](const SeatView& s) { return s.here; });
    *last = {};
    settle();
  }
  void set_controller(std::size_t seat, input::DeviceId device) override {
    calls.push_back("set_controller");
    if (!seats_free() || seat >= next_.lobby.seats.size() || !next_.lobby.seats[seat].here) return;
    take_out(device);
    next_.lobby.seats[seat].devices.push_back(device);
    settle();
  }
  void clear_controller(input::DeviceId device) override {
    calls.push_back("clear_controller");
    if (!seats_free()) return;
    take_out(device);
    settle();
  }
  void set_ready(bool ready) override {
    calls.push_back(ready ? "ready" : "not ready");
    if (next_.phase != OnlinePhase::lobby || next_.lobby.host) return;
    wants_ready_ = ready;
  }
  void rename_room(const std::string& name) override {
    calls.push_back("rename_room");
    if (!hosting()) return;
    next_.lobby.room_name = name;
    publish_again_();
  }
  void publish_again() override {
    calls.push_back("publish_again");
    if (hosting()) publish_again_();
  }
  void set_ruleset(const std::optional<rules::Ruleset>& ruleset) override {
    calls.push_back("set_ruleset");
    if (!hosting()) return;
    settings.ruleset = ruleset;
    if (next_.lobby.invite.problem == InviteProblem::ruleset_name_refused) publish_again_();
    ++next_.lobby.rules_number;
    clear_ready();
    settle();
  }
  void set_computer(std::size_t seat, bool computer) override {
    calls.push_back("set_computer");
    if (!hosting() || seat >= next_.lobby.seats.size() || next_.lobby.seats[seat].kind == SeatKind::player) return;
    next_.lobby.seats[seat].kind = computer ? SeatKind::computer : SeatKind::open;
    settle();
  }
  void set_button_delay(std::optional<std::uint8_t> frames) override {
    calls.push_back("set_button_delay");
    if (!hosting()) return;
    next_.lobby.button_delay = frames.value_or(2);
    next_.lobby.button_delay_auto = !frames;
  }
  void start() override {
    calls.push_back("start");
    wants_start_ = hosting();
  }
  void kick(PlayerId player, bool ban) override {
    calls.push_back(ban ? "ban" : "kick");
    if (in_room() && next_.lobby.host && player != kHostPlayer) player_leaves(player, false);
  }
  void cancel_start() override {
    calls.push_back("cancel_start");
    if (next_.phase != OnlinePhase::starting) return;
    if (next_.lobby.start.cancel_leaves_room) {
      next_.phase = OnlinePhase::menu;
    } else {
      start_ends(StartProblem::stopped_here);
    }
  }

  // ---- The world ----
  ManualPortProblem port_problem = ManualPortProblem::none;  // of every set_manual_port() from now on
  void unplugged(input::DeviceId device) {
    for (std::size_t i = 0; i < next_.lobby.seats.size(); ++i) {
      if (std::erase(next_.lobby.seats[i].devices, device) != 0) gone_ = i;
    }
    settle();
  }
  // The device that was unplugged last, under the new id it comes back with.
  void plugged_in_again(input::DeviceId device) {
    if (gone_ && next_.lobby.seats[*gone_].here) next_.lobby.seats[*gone_].devices.push_back(device);
    gone_.reset();
    settle();
  }
  void connection_checked(Reach reach) {
    next_.connection.reach = reach;
    if (next_.lobby.invite.state == InviteState::checking) next_.lobby.invite.state = InviteState::publishing;
    if (next_.phase != OnlinePhase::lobby || !next_.lobby.host) return;
    next_.lobby.invite.direct = "SYNTHETIC-DIRECT-INVITE-0123456789";
    next_.lobby.invite.direct_same_network_only = next_.connection.manual_port == 0;
  }
  void list_arrives(std::vector<RoomRow> rooms) {
    next_.browse = {.state = BrowseState::ready, .can_refresh = true, .rooms = std::move(rooms)};
  }
  void join_reaches(JoinStep step, bool password_was_wrong = false) {
    next_.join.step = step;
    next_.join.password_was_wrong = password_was_wrong;
  }
  // The host let this PC in: the host has seat 0, this PC seat 1.
  void let_in(PlayerId id, bool host_save) {
    next_.phase = OnlinePhase::lobby;
    LobbyView& l = next_.lobby = {};
    l.host_save = host_save;
    l.players = {{.id = kHostPlayer, .ready = true}, {.id = id, .here = true}};
    l.seats[0] = {.kind = SeatKind::player, .player = kHostPlayer};
    l.seats[1] = {.kind = SeatKind::player, .player = id, .here = true};
    settle();
  }
  void rules_arrive() {
    next_.lobby.rules = std::make_shared<TitledRuleset>();
    ++next_.lobby.rules_number;
    clear_ready();
  }
  void host_confirms() {
    find(me())->ready = asked_ready_;
    next_.lobby.answer_due = false;
  }
  void host_starts() { begin_start(); }
  void save_arrives() { find(me())->load = LoadState::loading; }
  // This PC's boot is over.
  void boot_ends(bool ok) {
    if (shown_.phase != OnlinePhase::starting) throw std::logic_error("the boot blocks before `starting` was in the snapshot");
    if (!ok) return start_ends(StartProblem::failed_here, {}, "synthetic error");
    find(me())->load = LoadState::ready;
    next_.lobby.start.cancel_leaves_room = !next_.lobby.host;
  }
  void everybody_loaded() { next_.phase = OnlinePhase::in_game; }
  void host_calls_off() { start_ends(StartProblem::called_off); }
  void game_ends() { next_.phase = OnlinePhase::menu; }
  void ends(RoomEnd why, Difference difference = {}) {
    next_.ended = Ended{.why = why, .was_in_room = in_room(), .difference = std::move(difference)};
    next_.phase = OnlinePhase::ended;
  }

  void published(std::string code) {
    next_.lobby.invite.state = InviteState::open;
    next_.lobby.invite.problem = InviteProblem::none;
    next_.lobby.invite.code = std::move(code);
  }
  void publish_refused(InviteProblem why) {
    InviteView& invite = next_.lobby.invite;
    invite.state = InviteState::refused;
    invite.problem = why;
    invite.code.clear();
  }
  void player_joins(PlayerId id) {
    const auto free = std::find_if(next_.lobby.seats.begin(), next_.lobby.seats.end(), [](const SeatView& s) { return s.kind == SeatKind::open; });
    *free = {.kind = SeatKind::player, .player = id};
    next_.lobby.players.push_back({.id = id, .ping_ms = 30});
    next_.connection.manual_port_changeable = false;
    settle();
  }
  void player_ready(PlayerId id) {
    find(id)->ready = true;
    settle();
  }
  void player_loaded(PlayerId id) { find(id)->load = LoadState::ready; }
  void player_fails(PlayerId id, StartProblem how) {
    ++find(id)->blocked_starts;
    start_ends(how, {id});
  }
  void player_leaves(PlayerId id, bool by_itself = true) {
    const std::uint8_t seats = seats_of(id);
    for (SeatView& s : next_.lobby.seats)
      if (s.kind == SeatKind::player && s.player == id) s = {};
    std::erase_if(next_.lobby.players, [&](const PlayerView& p) { return p.id == id; });
    next_.connection.manual_port_changeable = next_.lobby.players.size() == 1;
    if (next_.phase == OnlinePhase::starting) {
      start_ends(by_itself ? StartProblem::player_left : StartProblem::stopped_here);
      if (by_itself) next_.lobby.start.problem_seats = seats;
    }
    settle();
  }

 private:
  bool in_room() const { return next_.phase == OnlinePhase::lobby || next_.phase == OnlinePhase::starting; }
  bool hosting() const { return next_.phase == OnlinePhase::lobby && next_.lobby.host; }
  bool own_seat_empty() const {
    return std::any_of(next_.lobby.seats.begin(), next_.lobby.seats.end(), [](const SeatView& s) { return s.here && s.devices.empty(); });
  }
  bool seats_free() const { return next_.phase == OnlinePhase::lobby && !next_.lobby.seats_locked; }
  PlayerView* find(PlayerId id) {
    return &*std::find_if(next_.lobby.players.begin(), next_.lobby.players.end(), [&](const PlayerView& p) { return p.id == id; });
  }
  PlayerId me() const {
    return std::find_if(next_.lobby.players.begin(), next_.lobby.players.end(), [](const PlayerView& p) { return p.here; })->id;
  }
  std::uint8_t seats_of(PlayerId id) const {
    std::uint8_t mask = 0;
    for (std::size_t i = 0; i < next_.lobby.seats.size(); ++i)
      if (next_.lobby.seats[i].kind == SeatKind::player && next_.lobby.seats[i].player == id) mask = static_cast<std::uint8_t>(mask | (1u << i));
    return mask;
  }
  void join(std::string call, JoinWay way) {
    calls.push_back(std::move(call));
    if (next_.phase != OnlinePhase::menu) return;
    next_.phase = OnlinePhase::joining;
    next_.join = {.way = way};
  }
  void publish_again_() {
    InviteView& invite = next_.lobby.invite;
    invite.state = InviteState::publishing;
    invite.problem = InviteProblem::none;
    invite.code.clear();
  }
  void take_out(input::DeviceId device) {
    for (SeatView& s : next_.lobby.seats) std::erase(s.devices, device);
  }
  void clear_ready() {
    for (PlayerView& p : next_.lobby.players) p.ready = p.id == kHostPlayer;
  }
  void begin_start() {
    LobbyView& l = next_.lobby;
    next_.phase = OnlinePhase::starting;
    l.start = {.number = l.start.number + 1};
    for (PlayerView& p : l.players) {
      const bool takes_save = l.host_save && p.id != kHostPlayer;
      p.load = !l.host && !p.here ? LoadState::unknown : takes_save ? LoadState::receiving_save : LoadState::loading;
    }
    settle();
  }
  void start_ends(StartProblem why, std::vector<PlayerId> who = {}, std::string detail = {}) {
    LobbyView& l = next_.lobby;
    next_.phase = OnlinePhase::lobby;
    l.start = {.number = l.start.number, .problem = why, .problem_players = std::move(who), .local_detail = std::move(detail)};
    for (const PlayerId p : l.start.problem_players) l.start.problem_seats = static_cast<std::uint8_t>(l.start.problem_seats | seats_of(p));
    for (PlayerView& p : l.players) p.load = LoadState::none;
    clear_ready();
    settle();
  }
  // What depends on the controllers, after all commands of the tick.
  void judge() {
    const std::optional<bool> ready = std::exchange(wants_ready_, std::nullopt);
    const bool start = std::exchange(wants_start_, false);
    if (next_.phase != OnlinePhase::lobby) return;
    if (next_.lobby.host) {
      if (start && next_.lobby.start_block == StartBlock::none) begin_start();
      return;
    }
    const bool empty = own_seat_empty();
    if (ready && !(*ready && empty)) {
      asked_ready_ = *ready;
      next_.lobby.answer_due = true;
    }
    if (empty) find(me())->ready = asked_ready_ = false;
  }
  // What follows from the seats and the players.
  void settle() {
    LobbyView& l = next_.lobby;
    if (!in_room()) return;
    l.seats_locked = next_.phase == OnlinePhase::starting;
    std::size_t open = 0, own = 0, no_device = 0;
    for (const SeatView& s : l.seats) {
      if (s.kind == SeatKind::open) ++open;
      if (!s.here) continue;
      ++own;
      if (s.devices.empty()) ++no_device;
    }
    // A host alone keeps one seat open for somebody else.
    l.can_claim = !l.seats_locked && open > (l.host && l.players.size() == 1 ? 1u : 0u);
    l.can_release = !l.seats_locked && own > 1;
    if (!l.host) return;
    const bool all_ready = std::all_of(l.players.begin(), l.players.end(), [](const PlayerView& p) { return p.ready; });
    l.start_block = l.players.size() < 2 ? StartBlock::nobody_else
                    : !all_ready         ? StartBlock::not_ready
                    : no_device > 0      ? StartBlock::seat_without_controller
                                         : StartBlock::none;
  }

  OnlineSnapshot shown_{};
  OnlineSnapshot next_{};
  bool asked_ready_ = false;
  std::optional<bool> wants_ready_{};  // the commands of this tick
  bool wants_start_ = false;
  std::optional<std::size_t> gone_{};  // the seat of the device that was unplugged last
};

}  // namespace mpt::ui::test
