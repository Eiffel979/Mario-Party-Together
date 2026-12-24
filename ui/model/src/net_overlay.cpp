#include "mpt/ui/model/net_overlay.h"

#include <algorithm>

#include "mpt/net/lobby/messages.h"

namespace mpt::ui {
namespace {

using net::lockstep::EndReason;
using net::lockstep::PauseCause;
using net::lockstep::SessionState;

std::string clock_text(std::uint64_t seconds) {
  const std::string rest = std::to_string(seconds % 60);
  return std::to_string(seconds / 60) + ":" + (rest.size() < 2 ? "0" : "") + rest;
}

std::string ping_text(const std::optional<std::uint32_t>& ms) { return ms ? std::to_string(*ms) + " ms" : "not measured yet"; }

bool one_seat(std::uint8_t seats) { return (seats & (seats - 1)) == 0; }

}  // namespace

std::string seat_names(std::uint8_t seats) {
  std::vector<std::string> names;
  for (int seat = 0; seat < 8; ++seat)
    if ((seats >> seat) & 1) names.push_back("Player " + std::to_string(seat + 1));
  std::string out;
  for (std::size_t i = 0; i < names.size(); ++i) {
    if (i > 0) out += i + 1 == names.size() ? " and " : ", ";
    out += names[i];
  }
  return out;
}

std::string delay_text(std::uint8_t frames, std::uint64_t frame_period_us) {
  const std::uint64_t ms = (frames * frame_period_us + 500) / 1000;
  const char* size = ms <= 70 ? "short" : ms <= 135 ? "medium" : "long";
  return std::string("Button delay: ") + size + " (" + std::to_string(ms) + " ms)";
}

void NetOverlay::reset() {
  const std::size_t page = view_.page;  // goes on counting: no two panels share a number
  *this = NetOverlay();
  view_.page = page;
}

std::optional<NetCommand> NetOverlay::update(const std::optional<NetStatus>& status, std::uint64_t now_us) {
  now_us_ = now_us;
  if (!status) {
    reset();
    now_us_ = now_us;
    return std::nullopt;
  }
  // A driver that runs again after an end is another session.
  if (status_ && status_->state == SessionState::ended && status->state != SessionState::ended) reset();
  const bool first = !status_;
  status_ = status;
  if (first || status->state != SessionState::running || status->next_frame != last_frame_) progress_us_ = now_us;
  last_frame_ = status->next_frame;
  if (status->state == SessionState::running) {
    settled_lost_ = status->lost_seats;
    sync_total_ = 0;
  }
  sync_total_ = std::max(sync_total_, status->syncing);

  const Page page = page_for_state();
  if (page != state_page_) {  // what the menu or a question was about is over
    state_page_ = page;
    menu_ = false;
    asking_ = false;
  }
  std::optional<NetCommand> command;
  if (status->state == SessionState::ended && asked_at_us_) {  // the player knows why
    asked_at_us_.reset();
    done_ = true;
    command = NetCommand::to_library;
  }
  rebuild();
  return command;
}

NetOverlay::Page NetOverlay::page_for_state() const {
  switch (status_->state) {
    case SessionState::ended: return Page::ended;
    case SessionState::running: return Page::none;
    case SessionState::paused: break;
  }
  if (status_->rejoining) return Page::coming_back;
  return status_->cause == PauseCause::desync ? Page::out_of_step : Page::missing;
}

std::uint8_t NetOverlay::missing_seats() const {
  if (status_->role == NetRole::host) return status_->lost_seats;
  return static_cast<std::uint8_t>(status_->lost_seats & ~settled_lost_);
}

NetButton NetOverlay::way_out() const {
  if (status_->role == NetRole::host) return {NetAction::end_for_everyone, "End the game for everyone"};
  return {NetAction::leave, "Leave the game"};
}

std::vector<std::string> NetOverlay::facts() const {
  std::vector<std::string> out = {delay_text(status_->input_delay, status_->frame_period_us)};
  for (const NetLink& link : status_->links) {
    std::string who = status_->role == NetRole::peer ? "the host" : seat_names(link.seats);
    if (who.empty()) who = "a watching PC";
    out.push_back("Ping to " + who + ": " + ping_text(link.ping_ms));
  }
  return out;
}

std::string NetOverlay::waiting_note() const {
  std::uint8_t late = 0;
  bool host_late = false;
  for (const NetLink& link : status_->links) {
    if (link.silent_us < kLateUs) continue;
    late = static_cast<std::uint8_t>(late | link.seats);
    host_late = status_->role == NetRole::peer;
  }
  // Only the host knows which player is late; a peer sees that the game stands still.
  std::string who;
  if (host_late) {
    who = "the host";
  } else if (late != 0) {
    who = seat_names(late);
  } else if (now_us_ - progress_us_ >= kLateUs) {
    who = "the other players";
  }
  if (who.empty()) return {};
  return "Waiting for " + who + ". The Esc key or the Guide button opens the menu.";
}

void NetOverlay::add_sync_progress(NetView& v) const {
  if (status_->role != NetRole::host || status_->syncing == 0) return;
  const std::size_t ready = sync_total_ - status_->syncing;
  v.lines.push_back(std::to_string(ready) + " of " + std::to_string(sync_total_) + (sync_total_ == 1 ? " PC is ready." : " PCs are ready."));
  v.progress = static_cast<double>(ready) / static_cast<double>(sync_total_);
}

void NetOverlay::build_missing(NetView& v) const {
  const std::uint8_t seats = missing_seats();
  const bool host = status_->role == NetRole::host;
  const std::string who = seats ? seat_names(seats) : "A player";
  const bool one = one_seat(seats);  // also for "A player"
  if (host && status_->syncing > 0) {
    std::uint8_t linked = 0;
    for (const NetLink& link : status_->links) linked = static_cast<std::uint8_t>(linked | link.seats);
    const std::uint8_t back = seats & linked;
    const std::uint8_t away = static_cast<std::uint8_t>(seats & ~linked);
    v.heading = "Catching up";
    v.lines = {(back ? seat_names(back) : "A player") + (one_seat(back) ? " is" : " are") +
               " back. The party so far is on its way to them. This can take a few minutes."};
    add_sync_progress(v);
    if (away) v.lines.push_back(seat_names(away) + (one_seat(away) ? " is" : " are") + " still away.");
    v.lines.push_back("You can wait, or end the game for everyone.");
    return;
  }
  v.heading = who + (one ? " is" : " are") + " no longer connected";
  if (status_->recovery) {
    v.lines = {std::string("The game is paused. It goes on if ") + (one ? "this player comes" : "these players come") + " back.",
               host ? "You can wait, or end the game for everyone." : "You can wait, or leave the game."};
  } else {
    v.lines = {"The party can't go on without them.",
               host ? "Please end the game for everyone." : "The host can end the game for everyone. You can also leave now."};
  }
}

void NetOverlay::build_out_of_step(NetView& v) const {
  const bool host = status_->role == NetRole::host;
  if (!status_->recovery) {
    v.heading = "This party can't go on";
    v.lines = {"The game no longer runs the same on every player's PC.",
               host ? "Please end the game for everyone." : "The host can end the game for everyone. You can also leave now."};
    return;
  }
  v.heading = "Matching the players' games";
  v.lines = {"The game no longer ran the same on every player's PC, so it is paused."};
  if (host) {
    if (status_->syncing > 0) v.lines.push_back("The other PCs are getting the party as it is on yours.");
    add_sync_progress(v);
    if (status_->syncing == 0 && status_->lost_seats != 0) {
      const std::string who = seat_names(status_->lost_seats);
      const bool one = one_seat(status_->lost_seats);
      v.lines.push_back(who + (one ? " is" : " are") + " no longer connected. The game goes on if they come back.");
    }
    v.lines.push_back("You can wait, or end the game for everyone.");
  } else if (status_->synced) {
    v.lines.push_back("Your PC is ready. Waiting for the other players.");
  } else {
    // The host may still have to give up, so this says what is tried, not that it will work.
    v.lines.push_back("The host tries to bring all PCs to the same point. You can wait, or leave the game.");
  }
}

void NetOverlay::build_coming_back(NetView& v) const {
  v.heading = "Coming back to the party";
  if (status_->synced) {
    v.lines = {"Your PC is ready. Waiting for the other players."};
  } else if (status_->next_frame > 0) {
    v.lines = {"Your PC plays through the party so far. This can take a few minutes.",
               "Done so far: " + clock_text(status_->next_frame * status_->frame_period_us / 1'000'000) + " of play."};
  } else {
    v.lines = {"Getting the party so far from the host."};
  }
}

void NetOverlay::build_ended(NetView& v) const {
  switch (status_->end) {
    case EndReason::host_ended:
      v.heading = "The game was ended";
      v.lines = {status_->role == NetRole::host ? "The game is over for all players." : "The host ended the game for everyone."};
      break;
    case EndReason::desync:
      v.heading = "This party can't go on";
      v.lines = {"The game no longer ran the same on every player's PC, so it was ended."};
      break;
    case EndReason::host_lost:
      v.heading = "The connection to the host is lost";
      v.lines = {"The host closed the game, or one of the internet connections failed.", "Check your connection, and ask the host to open a new game."};
      break;
    case EndReason::host_values:
      v.heading = "Your PC left the game";
      v.lines = {"The host sent something that this version can't use.",
                 "Check that everyone has the same version of Mario Party Together and of the game."};
      break;
    case EndReason::malformed:
      v.heading = "The connection was closed";
      v.lines = {"Your PC could not understand what the host sent.", "Check that everyone has the same version of Mario Party Together."};
      break;
    case EndReason::halted:
      v.heading = "The game stopped";
      v.lines = {status_->role == NetRole::host ? "The game on your PC ran into an error, so the party is over for everyone."
                                                : "The game ran into an error, on your PC or on the host's."};
      break;
    case EndReason::resim_failed:
      v.heading = "Coming back did not work";
      v.lines = {"The party so far came out differently on your PC, so you can't join it again."};
      break;
    case EndReason::refused: build_refused(v); break;
    case EndReason::left:
      v.heading = "You left the game";
      break;
    case EndReason::none:
      v.heading = "The game is over";
      break;
  }
}

// Only a player who tried to come back to a running game gets here.
void NetOverlay::build_refused(NetView& v) const {
  using net::lobby::RefuseReason;
  // 0 is no reason. The byte comes from the host's PC, which may be newer than this list.
  switch (static_cast<RefuseReason>(status_->refusal.value_or(0))) {
    case RefuseReason::in_session:
      // Either the host has not noticed yet that this player was gone, or it does not know the
      // player. It does not say which (ADR 0015 amendment item 17), so neither does this.
      v.heading = "You could not come back yet";
      v.lines = {"The host's game did not let you in this time.", "You can try again in a moment."};
      return;
    case RefuseReason::banned:
      v.heading = "You can't come back to this game";
      v.lines = {"The host does not let you back in.", "If you think this is a mistake, talk to the host."};
      return;
    case RefuseReason::password:
      v.heading = "The room password is needed";
      v.lines = {"The password was missing or wrong, so you could not come back.", "Ask the host for the password, then try again."};
      return;
    case RefuseReason::protocol:
    case RefuseReason::app_version:
    case RefuseReason::core_contract:
    case RefuseReason::platform:
    case RefuseReason::title:
    case RefuseReason::dump:
    case RefuseReason::build_id:
    case RefuseReason::unpinned:
      v.heading = "Your version is not the same as the host's";
      v.lines = {"You could not come back to the game.",
                 "Check that you and the host have the same version of Mario Party Together and of the game."};
      return;
    default:
      v.heading = "You could not come back";
      v.lines = {"The host's game did not let you in.", "Ask the host if you can still join."};
      return;
  }
}

void NetOverlay::rebuild() {
  if (!status_) return;
  Page page = state_page_;
  if (done_) {
    page = Page::none;
  } else if (page != Page::ended && asked_at_us_) {
    page = Page::closing;
  } else if (page != Page::ended && asking_) {
    page = Page::ask;
  } else if (page != Page::ended && menu_) {
    page = Page::menu;
  }
  NetView v;
  v.page = view_.page;
  if (page != shown_) {
    shown_ = page;
    shown_since_us_ = now_us_;
    ++v.page;
  }
  if (page == Page::none && !done_) {
    v.strip = delay_text(status_->input_delay, status_->frame_period_us);
    std::optional<std::uint32_t> worst;
    for (const NetLink& link : status_->links)
      if (link.ping_ms) worst = std::max(worst.value_or(0), *link.ping_ms);
    if (worst) v.strip = "Ping: " + std::to_string(*worst) + " ms | " + v.strip;
    v.note = waiting_note();
  }
  v.panel = page != Page::none;
  const bool host = status_->role == NetRole::host;
  switch (page) {
    case Page::none: break;
    case Page::menu:
      v.heading = "Online game";
      v.lines = {"The game goes on while this menu is open."};
      v.facts = facts();
      v.facts.push_back("The button delay is the time from a press to the move in the game. It is the same for everyone.");
      v.buttons = {{NetAction::back_to_game, "Back to the game"}, way_out()};
      break;
    case Page::ask:
      v.heading = host ? "End the game for everyone?" : "Leave the game?";
      v.lines = {host ? "The party is then over for all players."
                      : (status_->recovery ? "The other players can then only go on if you come back." : "The other players then can't go on with this party.")};
      v.buttons = {{NetAction::cancel, "No, stay"}, {NetAction::confirm, host ? "Yes, end it" : "Yes, leave"}};
      break;
    case Page::closing:
      v.heading = host ? "Ending the game..." : "Leaving the game...";
      if (now_us_ - *asked_at_us_ >= kClosingUs) v.buttons = {{NetAction::to_library, "Stop waiting"}};
      break;
    case Page::missing: build_missing(v); break;
    case Page::out_of_step: build_out_of_step(v); break;
    case Page::coming_back: build_coming_back(v); break;
    case Page::ended: build_ended(v); break;
  }
  if (page == Page::missing || page == Page::out_of_step || page == Page::coming_back) v.buttons = {way_out()};
  if (page == Page::ended) v.buttons = {{NetAction::to_library, "Continue"}};
  view_ = std::move(v);
}

void NetOverlay::open_menu() {
  if (!status_ || done_ || state_page_ != Page::none) return;
  menu_ = true;
  rebuild();
}

void NetOverlay::back() {
  if (asking_) {
    asking_ = false;
  } else {
    menu_ = false;
  }
  rebuild();
}

std::optional<NetCommand> NetOverlay::press(std::size_t button) {
  if (!view_.panel || button >= view_.buttons.size()) return std::nullopt;
  const bool by_itself = shown_ == Page::missing || shown_ == Page::out_of_step || shown_ == Page::coming_back || shown_ == Page::ended;
  const NetAction action = view_.buttons[button].action;
  // "Yes" too: the second click of a double click must not answer the question the first one asked.
  if ((by_itself || action == NetAction::confirm) && now_us_ - shown_since_us_ < kGuardUs) return std::nullopt;
  std::optional<NetCommand> command;
  switch (action) {
    case NetAction::back_to_game: menu_ = false; break;
    case NetAction::leave:
    case NetAction::end_for_everyone: asking_ = true; break;
    case NetAction::cancel: asking_ = false; break;
    case NetAction::confirm:
      asking_ = false;
      menu_ = false;
      asked_at_us_ = now_us_;
      command = status_->role == NetRole::host ? NetCommand::end_for_everyone : NetCommand::leave;
      break;
    case NetAction::to_library:
      asked_at_us_.reset();
      done_ = true;
      command = NetCommand::to_library;
      break;
  }
  rebuild();
  return command;
}

}  // namespace mpt::ui
