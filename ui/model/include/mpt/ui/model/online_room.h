#pragma once

// The boundary between the online screens (P2-60) and the code behind them: the room browser,
// joining, hosting, the lobby and the start of a game.
//
// The screens read one plain snapshot and call commands. They own no network object. The other
// side, the "room owner" in core/shell, owns the endpoint, the room service client, the lobby, the
// boot and the handover to the running game.
//
// Rules for both sides
//   - Main thread only. During a boot the main thread blocks, so nobody reads or calls anything.
//   - A command returns at once and answers nothing. Its result is in the snapshot after a later
//     tick. A command that does not apply now is ignored, so a late button press does no harm.
//   - The snapshot changes only in the owner's tick, never inside a command. A reference to it is
//     good until the next tick. The shell ticks the owner in every loop iteration, whatever
//     screen is up; the screens never do.
//   - No text for players comes from here. What happened is an enum, and the screens have the words.
//     Text that other people wrote is marked UNTRUSTED: show it through one_line() and plain_text().
//   - No IP address is in the snapshot, except this player's own, in OwnConnection::own_address and
//     InviteView::direct. Neither goes into a log.
//   - No password is in the snapshot. The owner wipes it when it is done with it.
//   - Players are named by seat (ADR 0015, R15-14), never by a name of their own.
//   - The screens call open() only if encryption started. Otherwise they go to Screen::online_error.
//
// Plain C++: no RmlUi, no SDL, no clock.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "mpt/core/dump.h"
#include "mpt/core/input.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/title_id.h"
#include "mpt/input/device.h"
#include "mpt/rules/ruleset.h"

namespace mpt::ui {

// ---- Where the player is ----------------------------------------------------------------

enum class OnlinePhase : std::uint8_t {
  off,       // open() was not called, or close() was
  menu,      // no room: browse, join or host
  joining,   // on the way into a room (JoinView)
  lobby,     // in a room, as host or guest (LobbyView)
  // In a room whose game is starting (LobbyView::start). In the snapshot for at least one update of
  // the launcher before the boot blocks the main thread, so that the player sees it.
  starting,
  // The game runs: NetOverlay shows it. Then `menu`, as the room does not outlive its game.
  // SessionStatus::running is true only from here on, never while `starting`.
  in_game,
  ended,     // a join failed, or the room is over for this player (Ended). dismiss_end() goes to `menu`
};

// The game that open() brought.
enum class GameState : std::uint8_t {
  none,
  ready,
  cannot_load,     // its built files do not load
  not_online,      // this version of the app cannot play the title online
  custom_build,    // built from changed sources ("unpinned"): it can never match another PC
};

// ---- Ends -------------------------------------------------------------------------------

// Every way a join fails or a room ends. In brackets: where it comes from.
enum class RoomEnd : std::uint8_t {
  // The room service.
  service_not_configured,  // this app has no room service: only a direct invite works
  service_unreachable,     // [RoomError unreachable, bad_answer, and `unavailable`]
  service_too_busy,        // [rate_limited]: try again after Ended::retry_after_s
  no_such_room,            // wrong code, or the room has closed [no_such_room]
  // Finding the host.
  invite_not_valid,        // the typed code or direct invite cannot be one. Nothing was sent
  address_not_yours,       // the player's own typed address is on another connection, e.g. a VPN's
  networks_block,          // both networks are strict [nat_blocked, directPathPossible()]
  no_answer,               // nobody answered [EvPunchFailed, ConnectFailure::timeout]. A direct invite
                           // with a wrong or old key ends like this too
  cannot_open_connection,  // this PC could not open its own socket. Never because of the manual port:
                           // see ManualPortProblem
  // The host's "no" [RefuseReason].
  other_app_version,       // [protocol, app_version, core_contract, version_refused]
  other_system,            // [platform]
  other_title,             // [title]
  other_game_copy,         // another disc image [dump]
  other_build,             // [build_id]
  other_build_files,       // the same build ID, other bytes [module]: offer "rebuild from scratch"
  custom_build,            // [unpinned]
  wrong_password,          // only when the player gave up: otherwise JoinStep::needs_password
  room_full,
  game_running,            // started, or starting [in_session]
  banned,                  // at the door, or while in the room [banned, Kicked banned]
  // In the room.
  kicked,
  host_closed,             // the host left [close reason normal, host_ending]
  connection_lost,         // [close reason timeout]
  host_not_acceptable,     // the host asked for something this app refuses [HostRefused, ruleset_hash,
                           // save_media_hash]
  connection_error,        // everything else: malformed, protocol, role, a tick that threw
  game_did_not_start,      // after Go the game could not run here [start_online failed]
};
inline constexpr RoomEnd kLastRoomEnd = RoomEnd::game_did_not_start;

// Two values that should be equal, for a bug report: app versions, or the first 12 digits of two
// hashes. The owner lets only [0-9A-Za-z.+_-] through. Empty when there is nothing to compare.
struct Difference {
  std::string here{};
  std::string there{};
};

struct Ended {
  RoomEnd why = RoomEnd::connection_error;
  bool was_in_room = false;  // false: the join failed
  Difference difference{};
  std::uint32_t retry_after_s = 0;  // service_too_busy
};

// ---- Browsing ---------------------------------------------------------------------------

enum class Region : std::uint8_t { europe, north_america, south_america, asia, oceania, africa };

// Why a listed room cannot be joined from here; the first that applies, in this order.
enum class RowBlock : std::uint8_t {
  none,
  other_app_version,
  other_system,
  other_game_copy,
  other_build,
  other_build_files,
  game_running,
  full,
};

struct RoomRow {
  std::string id{};    // for join_listed(); no two rows have the same. Means nothing to the player
  std::string name{};  // UNTRUSTED
  std::string ruleset_name{};           // UNTRUSTED
  std::vector<std::string> ruleset{};   // UNTRUSTED, short lines
  TitleId title = TitleId::mp4;
  Region region = Region::europe;
  std::uint8_t seats = 0, players = 0, computers = 0, free = 0;
  bool needs_password = false;
  std::uint32_t age_s = 0;
  RowBlock block = RowBlock::none;
  Difference difference{};
};

struct RoomFilter {
  std::optional<Region> region{};
  bool open_only = false;  // leave out what cannot be joined; the owner filters its list itself
};

enum class BrowseState : std::uint8_t {
  idle,            // browse() was not called
  not_configured,  // no room service in this app
  loading,         // the first list is on its way
  ready,
  unreachable,     // `rows` keeps the last good list. The owner goes on trying
  too_busy,        // as above; wait for retry_after_s
};

struct BrowseView {
  BrowseState state = BrowseState::idle;
  bool refreshing = false;   // a new list is on its way while `rows` shows the old one
  bool can_refresh = false;  // false for a moment after each list, to spare the service
  std::uint32_t retry_after_s = 0;
  std::vector<RoomRow> rooms{};  // newest first, of the title given to open()
  bool more = false;             // the service has more rooms than it sent
};

// ---- Joining ----------------------------------------------------------------------------

enum class JoinWay : std::uint8_t { listed, code, direct };
enum class JoinStep : std::uint8_t {
  asking,          // the room service
  needs_password,  // waits for enter_password() or leave()
  connecting,      // trying to reach the host, for up to about 20 s
  entering,        // connected: the host checks this PC
};

struct JoinView {
  JoinWay way = JoinWay::listed;
  JoinStep step = JoinStep::asking;
  bool password_was_wrong = false;  // with needs_password: one was tried
};

// ---- This PC's own connection -----------------------------------------------------------

enum class Reach : std::uint8_t {
  checking,
  open,     // a port is open: the router opened it, or the player says so (`manual_port`)
  likely,   // others can usually connect
  strict,   // works only with players whose network is not strict too: offer the manual port
  unknown,  // the check got no answer; it may still work
};

// Why the last set_manual_port() was not carried out. The old socket and port stay in use, and no
// room ends because of it. Cleared by the next set_manual_port().
enum class ManualPortProblem : std::uint8_t {
  none,
  port_in_use,        // by another program
  address_not_found,  // the typed address is not valid, or the typed name has no address [Resolver]
};

struct OwnConnection {
  Reach reach = Reach::checking;
  bool router_refused = false;  // the router did not open a port by itself
  // The UDP port the player forwards to this PC, and the same number outside. 0: none. This is the
  // one really in use, which is not always the last one asked for.
  std::uint16_t manual_port = 0;
  ManualPortProblem manual_port_problem = ManualPortProblem::none;
  bool manual_port_changeable = true;  // false while others are connected: the socket has to move
  // This PC's public address without a port. For the manual port screen only, and only after the
  // player asks to see it. Empty if not known.
  std::string own_address{};
};

// ---- The lobby --------------------------------------------------------------------------

// One PC in the room. Valid as long as it is in LobbyView::players, never used twice in a room.
using PlayerId = std::uint32_t;
inline constexpr PlayerId kHostPlayer = 0;

// How far a PC is with the start.
enum class LoadState : std::uint8_t {
  none,            // no start runs
  unknown,         // a guest is not told about the other guests
  receiving_save,  // the host's save data is on its way. It has no time limit
  loading,         // at most two minutes, then the start is called off
  ready,
};

struct PlayerView {  // a player here is one PC, with one or more seats
  PlayerId id = kHostPlayer;
  bool here = false;  // this PC
  // What the host knows. Always true for the host, who has the start button. In the lobby the owner
  // takes this PC's back while one of its seats has no controller; not while the seats are locked.
  bool ready = false;
  std::optional<std::uint16_t> ping_ms{};  // none for the host, and until measured
  LoadState load = LoadState::none;
  // Host: starts that this player stopped, by failing, being too slow or leaving the others
  // waiting until the host called it off. From kOfferBanAfter on, the host is offered the ban too.
  std::uint8_t blocked_starts = 0;
};
inline constexpr std::uint8_t kOfferBanAfter = 2;

enum class SeatKind : std::uint8_t { open, computer, player };

struct SeatView {
  SeatKind kind = SeatKind::open;
  PlayerId player = kHostPlayer;  // with SeatKind::player
  bool here = false;              // played on this PC
  // The connected devices that play a seat of this PC; names are in input::PortAssigner::devices().
  // Empty for a seat of this PC: it has no controller. Always empty for the others.
  // The owner takes an unplugged device out, and gives it its seat back, by its persistent key, when
  // it returns. That goes on while the seats are locked.
  std::vector<input::DeviceId> devices{};
};

enum class InviteState : std::uint8_t {
  none,        // no room service in this app
  checking,    // waits for the connection check
  publishing,
  open,        // `code` works
  retrying,    // the service cannot be reached. The owner goes on trying; who is in stays in
  // See `problem`. It stays so until rename_room(), set_manual_port() or publish_again(), and with
  // ruleset_name_refused also until set_ruleset(). Each of them publishes again.
  refused,
};
enum class InviteProblem : std::uint8_t {
  none,
  name_refused,       // ask for another name [name_rejected, name]
  ruleset_name_refused,  // [name_rejected, ruleset_summary]
  address_not_yours,  // the manual port's address is on another connection, e.g. a VPN's
  address_changed,    // the public address changed while the room was open [EvPublishFailed]
  too_many_rooms,     // from this connection
  service_full,
  too_busy,           // [rate_limited]
  development_build,  // may not be listed publicly [dirty_build]
  other,
};

// Characters of a direct invite.
inline constexpr std::size_t kMaxDirectInvite = 200;

struct InviteView {
  InviteState state = InviteState::none;
  InviteProblem problem = InviteProblem::none;
  std::string code{};    // "ABCD-EFGH". It can change while `retrying`, so always show this one
  // The text another player pastes to join without the room service. It holds this PC's addresses,
  // so it is shown and copied only when the host asks. Empty while this PC has no address to offer.
  // At most kMaxDirectInvite characters, and only numeric addresses: the owner resolves a typed name
  // first.
  std::string direct{};
  // No port is open, so `direct` works only for PCs in the same home network.
  bool direct_same_network_only = false;
};

enum class StartBlock : std::uint8_t {  // why the host cannot start; the first that applies
  none,
  nobody_else,     // a room needs a second PC
  sending_rules,   // for a moment after a change
  not_ready,       // somebody
  seat_without_controller,  // on this PC: a seat without any connected device
};

enum class StartProblem : std::uint8_t {
  none,
  player_failed,     // the game did not load there
  player_too_slow,   // over two minutes
  player_left,
  failed_here,       // StartView::local_detail
  too_slow_here,
  stopped_here,      // this player called it off. Nothing to explain
  called_off,        // guest: the host's side ended it. Why is not known
};

struct StartView {
  // The start that runs, or the latest. Goes up with every try; 0 before the first.
  std::uint32_t number = 0;
  // What cancel_start() does now. True: a guest whose game is loaded can only leave the room.
  // Ask before that.
  bool cancel_leaves_room = false;
  // Why start `number` ended; cleared by the next one.
  StartProblem problem = StartProblem::none;
  std::uint8_t problem_seats = 0;           // whose, as a mask of the seats they had then
  std::vector<PlayerId> problem_players{};  // those of them who are still here: kick or ban
  // failed_here only: the shell's own error text, like SessionStatus::last_error. It can hold a
  // local path: for this player's eyes only.
  std::string local_detail{};
};

struct LobbyView {
  bool host = false;
  // UNTRUSTED for a guest, and empty for one that came by a direct invite.
  std::string room_name{};
  bool listed = false;  // fixed when the room is made

  std::array<SeatView, kMaxPlayers> seats{};
  std::vector<PlayerView> players{};  // the host first
  // No command changes a seat or a controller: from the start until it ends, also while this PC
  // waits. Only a device that returns gets its seat back.
  bool seats_locked = false;
  bool can_claim = false;    // claim_seat() can work
  bool can_release = false;  // release_seat() can work: a guest keeps at least one seat
  bool answer_due = false;   // guest: the last ready or seat change is not confirmed yet

  // The rules as the game will get them. Null: a guest has not got them yet. ui/ makes the text.
  std::shared_ptr<const TitledRuleset> rules{};
  std::uint32_t rules_number = 0;  // goes up with every change, which also takes back every "ready"
  bool rules_refused = false;      // host: the last set_ruleset() could not be used; the old rules stay
  bool host_save = false;          // the game runs on the host's save data, otherwise on empty data
  std::uint8_t button_delay = 2;   // in frames, for delay_text()
  bool button_delay_auto = true;

  InviteView invite{};                        // host only
  StartBlock start_block = StartBlock::none;  // host only
  StartView start{};
};

// ---- The snapshot -----------------------------------------------------------------------

struct OnlineSnapshot {
  OnlinePhase phase = OnlinePhase::off;
  GameState game = GameState::none;
  // The game's files are in use until the app closes, so "rebuild from scratch" needs a restart.
  bool game_in_use = false;
  OwnConnection connection{};
  BrowseView browse{};           // kept through a join, so that the list is still there after it
  JoinView join{};               // phase joining
  LobbyView lobby{};             // phases lobby and starting
  std::optional<Ended> ended{};  // phase ended
};

// ---- Commands --------------------------------------------------------------------------

struct RoomSettings {
  std::string name{};          // up to 32 characters; only the service can refuse a word
  bool listed = false;         // in the public list. Otherwise by invite only
  Region region = Region::europe;
  std::optional<rules::Ruleset> ruleset{};  // none: the game's own rules
  std::string password{};      // 1 to 32 printable ASCII characters; empty: none
  bool use_own_save = false;   // ignored for a listed room (ADR 0015, R15-21)
  std::uint8_t seats_here = 1;  // 1 to 3: one seat stays for somebody else
};

class IOnlineRoom {
 public:
  virtual ~IOnlineRoom() = default;
  virtual const OnlineSnapshot& snapshot() const = 0;

  // Online play with this game: loads its module, which then stays in use until the app closes, and
  // checks the connection. off -> menu; `game` says whether it can be played. May follow close() at
  // once.
  virtual void open(const VerifiedDump& dump) = 0;
  // Leaves whatever there is. -> off. Goodbyes and the removal from the list go on by themselves.
  virtual void close() = 0;

  // The list, now and every 30 s until stop_browsing(). Again with another filter: at once.
  virtual void browse(const RoomFilter& filter) = 0;
  virtual void refresh() = 0;
  virtual void stop_browsing() = 0;

  // menu -> joining. Joining from the list is public, the other two are private (R15-21).
  virtual void join_listed(const std::string& room_id) = 0;
  virtual void join_code(const std::string& code) = 0;      // as typed
  virtual void join_direct(const std::string& invite) = 0;  // as typed or pasted: InviteView::direct
  virtual void enter_password(const std::string& password) = 0;  // as RoomSettings::password

  // menu -> lobby, before the room has a code.
  virtual void host(const RoomSettings& settings) = 0;

  // joining -> menu. A room: leaves it; a host closes it for everyone. -> menu.
  virtual void leave() = 0;
  virtual void dismiss_end() = 0;  // ended -> menu

  // In the menu, and in the lobby while manual_port_changeable; otherwise ignored. 0: none.
  // `address` is as typed, a name or a number, for a PC whose public address is not found by
  // itself; empty: use the one that was found. The result: OwnConnection::manual_port, and
  // manual_port_problem. Kept until the app closes; the screens store it.
  virtual void set_manual_port(std::uint16_t port, const std::string& address) = 0;

  // In the lobby, host and guest. Ignored while the seats are locked.
  // One more seat for this PC: the owner takes the first open one. Which seat cannot be chosen.
  virtual void claim_seat() = 0;
  // Gives back the seat that was claimed last. The others keep their controllers.
  virtual void release_seat() = 0;
  // This device plays this seat of this PC, and no other. Several devices can play one seat.
  virtual void set_controller(std::size_t seat, input::DeviceId device) = 0;
  virtual void clear_controller(input::DeviceId device) = 0;
  // Whether a seat has a controller is judged once per tick, after all commands of that tick, never
  // in the middle of a change: a seat that is cleared and set again in one tick always had one. That
  // goes for `ready`, for set_ready() and start(), and for StartBlock::seat_without_controller.

  // Guest. "Ready" is ignored while a seat of this PC has no controller.
  virtual void set_ready(bool ready) = 0;

  // Host, in the lobby.
  virtual void rename_room(const std::string& name) = 0;
  virtual void publish_again() = 0;  // after InviteState::refused
  // Also clears a refusal with ruleset_name_refused, and publishes again.
  virtual void set_ruleset(const std::optional<rules::Ruleset>& ruleset) = 0;
  virtual void set_computer(std::size_t seat, bool computer) = 0;  // an open seat, and back
  virtual void set_button_delay(std::optional<std::uint8_t> frames) = 0;  // 2 to 15; none: automatic
  virtual void start() = 0;

  // Host, in the lobby or while starting (which ends the start). A ban lasts as long as the room, and
  // also keeps out everybody else on that player's connection: say so before it.
  virtual void kick(PlayerId player, bool ban) = 0;

  // The player calls the start off, on purpose. Also right when it is called from an event that
  // waited for the boot: the owner drops the boot inside this call, and never boots again for a
  // newer start that came in meanwhile. What it ends: StartView::cancel_leaves_room.
  virtual void cancel_start() = 0;
};

}  // namespace mpt::ui
