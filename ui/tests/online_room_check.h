#pragma once

// What every snapshot of an IOnlineRoom must satisfy (online_room.h). For the fake, and for the
// tests of the real room owner: check it after every tick.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <set>
#include <string>

#include "mpt/ui/model/online_room.h"

namespace mpt::ui::test {

inline bool plain_code(const std::string& text) {
  return std::all_of(text.begin(), text.end(), [](unsigned char c) {
    return c < 0x80 && (std::isalnum(c) != 0 || c == '.' || c == '+' || c == '_' || c == '-');
  });
}

// The first broken rule, or empty.
inline std::string contract_violation(const OnlineSnapshot& s) {
  if (s.ended.has_value() != (s.phase == OnlinePhase::ended)) return "`ended` is set in phase ended, and only there";
  if (s.ended && !(plain_code(s.ended->difference.here) && plain_code(s.ended->difference.there))) return "a difference is not a plain code";
  for (const RoomRow& r : s.browse.rooms) {
    if (r.id.empty()) return "a listed room has no id";
    if (!plain_code(r.difference.here) || !plain_code(r.difference.there)) return "a difference is not a plain code";
  }
  if (s.phase != OnlinePhase::off && s.phase != OnlinePhase::menu && s.phase != OnlinePhase::ended && s.game != GameState::ready)
    return "a room without a game that can be played";

  const bool starting = s.phase == OnlinePhase::starting;
  if (s.phase != OnlinePhase::lobby && !starting) return {};
  const LobbyView& l = s.lobby;

  if (l.players.empty() || l.players.front().id != kHostPlayer) return "the host is not the first player";
  std::set<PlayerId> ids, seated;
  std::size_t here = 0;
  PlayerId me = kHostPlayer;
  for (const PlayerView& p : l.players) {
    if (!ids.insert(p.id).second) return "a player is listed twice";
    if (p.here) {
      ++here;
      me = p.id;
    }
    if (starting == (p.load == LoadState::none)) return "load is set while starting, and only then";
  }
  if (here != 1) return "not exactly one player is this PC";
  if (l.host != (me == kHostPlayer)) return "`host` and the players disagree";

  std::size_t own_seats = 0;
  std::set<input::DeviceId> devices;
  for (const SeatView& seat : l.seats) {
    const bool player = seat.kind == SeatKind::player;
    if (player) {
      if (!ids.contains(seat.player)) return "a seat belongs to nobody in the list";
      seated.insert(seat.player);
    }
    if (seat.here != (player && seat.player == me)) return "`here` of a seat is wrong";
    if (seat.here) ++own_seats;
    if (!seat.here && !seat.devices.empty()) return "a device on somebody else's seat";
    for (const input::DeviceId& d : seat.devices)
      if (!devices.insert(d).second) return "a device on two seats";
  }
  if (seated != ids) return "a player without a seat";
  if (starting && !l.seats_locked) return "the seats are not locked while starting";
  if (l.seats_locked && (l.can_claim || l.can_release)) return "locked seats that can change";
  if (l.can_release && own_seats < 2) return "the last seat cannot be given back";
  if (l.listed && l.host_save) return "a listed room on the host's save data";

  if ((l.invite.state == InviteState::refused) != (l.invite.problem != InviteProblem::none)) return "`refused` and its problem disagree";
  if (l.invite.state == InviteState::open && l.invite.code.empty()) return "an open invite without a code";
  if (!l.host && (l.invite.state != InviteState::none || !l.invite.direct.empty() || l.start_block != StartBlock::none)) return "host data for a guest";

  if (l.invite.direct_same_network_only && l.invite.direct.empty()) return "a limit on a direct invite that is not there";

  const StartView& st = l.start;
  if (starting && (st.number == 0 || st.problem != StartProblem::none)) return "a running start without a number, or with a problem";
  if (l.host && st.cancel_leaves_room) return "a host never has to leave to call a start off";
  if (!st.local_detail.empty() && st.problem != StartProblem::failed_here) return "an error text of another problem";
  for (const PlayerId p : st.problem_players)
    if (!ids.contains(p)) return "a problem player who is gone";
  return {};
}

}  // namespace mpt::ui::test
