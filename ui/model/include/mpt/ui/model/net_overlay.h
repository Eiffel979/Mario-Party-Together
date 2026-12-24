#pragma once

// What the player sees of an online game while it runs (P2-62): button delay, ping, who
// everybody waits for, pauses, catching up, and why it ended. State in, player text out.
//
// Read-only: the only things that reach the session are the two commands a player chooses and
// confirms, "leave" and "end for everyone". Nothing here is read by game logic (ADR 0015 §3.8).
//
// Texts name players by seat (R15-14) and use no developer words. They promise a player's
// return or a repair only when NetStatus::recovery says that this build can do it.
//
// Plain C++: no RmlUi, no SDL, no clock (the caller passes the time).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mpt/net/lockstep/session.h"

namespace mpt::ui {

enum class NetRole { host, peer };

// The connection to one other PC. A peer has one, to the host.
struct NetLink {
  std::uint8_t seats = 0;                  // the seats played there, as a mask
  std::optional<std::uint32_t> ping_ms{};  // empty until measured
  std::uint64_t silent_us = 0;             // since anything arrived
};

// A copy of what a driver says (net_status.h reads it).
struct NetStatus {
  NetRole role = NetRole::peer;
  net::lockstep::SessionState state = net::lockstep::SessionState::running;
  net::lockstep::PauseCause cause = net::lockstep::PauseCause::none;
  net::lockstep::EndReason end = net::lockstep::EndReason::none;
  std::uint8_t input_delay = 0;           // in frames
  std::uint64_t frame_period_us = 16'667;
  std::uint64_t next_frame = 0;
  std::vector<NetLink> links{};
  // Host: the seats missing now. Peer: every seat ever lost, which is all that the host tells it.
  std::uint8_t lost_seats = 0;
  bool recovery = false;    // recovery and rejoin are on
  bool rejoining = false;   // peer: it came back and is catching up
  std::size_t syncing = 0;  // host: PCs that are being brought up to date
  bool synced = false;      // peer: up to date, waiting for the others
  std::optional<std::uint8_t> refusal{};  // peer, ended as `refused`: the host's lobby::RefuseReason
};

enum class NetAction { back_to_game, leave, end_for_everyone, confirm, cancel, to_library };
// What the launcher has to do.
enum class NetCommand { leave, end_for_everyone, to_library };

struct NetButton {
  NetAction action = NetAction::back_to_game;
  std::string label{};
};

struct NetView {
  std::string strip{};  // one small line over the running game
  std::string note{};   // a line under it while the game waits
  // A panel over the game, which takes the input. The first button has the focus.
  bool panel = false;
  std::size_t page = 0;  // another number: another panel, whose focus starts anew
  std::string heading{};
  std::vector<std::string> lines{};
  std::vector<std::string> facts{};  // button delay and pings
  std::optional<double> progress{};  // 0 to 1
  std::vector<NetButton> buttons{};
};

class NetOverlay {
 public:
  static constexpr std::uint64_t kLateUs = 2'000'000;  // ADR 0015 §3.6
  // A panel that opens by itself takes no press for this long (the player was playing), and
  // neither does the "Yes" of a question (a double click).
  static constexpr std::uint64_t kGuardUs = 700'000;
  // A leave that takes longer than this offers the way to the library.
  static constexpr std::uint64_t kClosingUs = 10'000'000;

  // Once per update; empty while there is no online session. Returns to_library when the player
  // asked to leave or end, and that is done.
  std::optional<NetCommand> update(const std::optional<NetStatus>& status, std::uint64_t now_us);

  const NetView& view() const { return view_; }
  bool active() const { return status_.has_value(); }

  void open_menu();  // the pause action: the game goes on
  void back();       // closes the menu or a question, else nothing
  // A button of the panel. The command to carry out, if any.
  std::optional<NetCommand> press(std::size_t button);

 private:
  enum class Page { none, menu, ask, closing, missing, out_of_step, coming_back, ended };

  void reset();
  Page page_for_state() const;
  void rebuild();
  void build_missing(NetView& v) const;
  void build_out_of_step(NetView& v) const;
  void build_coming_back(NetView& v) const;
  void build_ended(NetView& v) const;
  void build_refused(NetView& v) const;
  void add_sync_progress(NetView& v) const;
  std::vector<std::string> facts() const;
  std::string waiting_note() const;
  NetButton way_out() const;
  std::uint8_t missing_seats() const;

  std::optional<NetStatus> status_;
  std::uint64_t now_us_ = 0;
  std::uint64_t last_frame_ = 0;
  std::uint64_t progress_us_ = 0;     // when a frame was last stepped, or the game did not run
  std::uint8_t settled_lost_ = 0;     // peer: seats lost before the game last ran
  std::size_t sync_total_ = 0;        // the most PCs being brought up to date in this pause
  Page state_page_ = Page::none;      // what the session's state asks for
  bool menu_ = false;
  bool asking_ = false;
  std::optional<std::uint64_t> asked_at_us_;  // the player confirmed leaving or ending
  bool done_ = false;                 // the player is through with this session: nothing more to show
  Page shown_ = Page::none;
  std::uint64_t shown_since_us_ = 0;
  NetView view_;
};

// "Player 2", "Player 2 and Player 3"; empty for no seat.
std::string seat_names(std::uint8_t seats);
// "Button delay: short (67 ms)".
std::string delay_text(std::uint8_t frames, std::uint64_t frame_period_us);

}  // namespace mpt::ui
