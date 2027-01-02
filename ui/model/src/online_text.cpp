#include "mpt/ui/model/online_text.h"

#include <algorithm>
#include <cctype>
#include <variant>

#include "mpt/ui/model/net_overlay.h"
#include "mpt/ui/model/ruleset_text.h"
#include "mpt/ui/model/text_entry.h"

namespace mpt::ui {
namespace {

std::string short_name(TitleId title) {
  std::string out(to_string(title));
  std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

const char* const kSameApp = "Install the same version of Mario Party Together on both PCs.";
const char* const kSameDisc = "Both PCs need the same version of the game: the same region and the same revision.";

std::string other_build_help(TitleId title) {
  return "Use the same version of Mario Party Together on both PCs, and install the same Visual Studio update on both: different updates give "
         "different build IDs. Then restart Mario Party Together and rebuild " +
         short_name(title) + " on both.";
}

// The words are ruled: ADR 0015, amendment for #189, item 9.
std::string other_files_help(TitleId title) {
  const std::string game = short_name(title);
  return "Your " + game +
         " build is not identical to the host's, although both have the same build ID. Install the same Visual Studio update on both PCs, "
         "restart Mario Party Together, and rebuild " +
         game + " from scratch on both.";
}

std::string amount(std::int64_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

std::string per_seat(const PerSeat& values) {
  std::string out;
  for (std::size_t i = 0; i < values.size(); ++i) out += (i ? ", " : "") + ("Player " + std::to_string(i + 1)) + ": " + std::to_string(values[i]);
  return out;
}

}  // namespace

std::string difference_text(const Difference& d) {
  if (d.here.empty() && d.there.empty()) return {};
  return "This PC: " + (d.here.empty() ? std::string("unknown") : one_line(d.here, 40)) +
         ". The host's PC: " + (d.there.empty() ? std::string("unknown") : one_line(d.there, 40)) + ".";
}

OnlineText end_text(const Ended& ended, TitleId title) {
  OnlineText t;
  switch (ended.why) {
    case RoomEnd::service_not_configured:
      t = {"There is no room list in this version", {"This version of Mario Party Together has no room service, so invite codes don't work.", "Ask the host for a direct invite instead."}};
      break;
    case RoomEnd::service_unreachable:
      t = {"The room service can't be reached", {"Check your internet connection and try again.", "A direct invite from the host works without the service."}};
      break;
    case RoomEnd::service_too_busy:
      t = {"The room service is busy", {ended.retry_after_s > 0 ? "Try again in " + amount(ended.retry_after_s, "second.", "seconds.") : "Try again in a minute."}};
      break;
    case RoomEnd::no_such_room:
      t = {"There is no such room", {"The code is wrong, the room was closed, or its game has started.", "Ask the host for the code again."}};
      break;
    case RoomEnd::invite_not_valid:
      t = {"This is not a valid invite", {"A code has 8 letters and digits, like ABCD-EFGH. A direct invite is longer: copy all of it."}};
      break;
    case RoomEnd::address_not_yours:
      t = {"The address you typed is not this connection's",
           {"In \"My connection\" you typed an address that belongs to another connection. This happens behind a VPN, for example.", "Turn the VPN off, or clear the address in \"My connection\"."}};
      break;
    case RoomEnd::networks_block:
      t = {"Both networks block direct connections", {"Neither PC can reach the other.", "One of you has to forward a port in the router. Set it up in \"My connection\"."}};
      break;
    case RoomEnd::no_answer:
      t = {"The host did not answer", {"The room may be closed, or a network or firewall blocks the connection.", "If you used a direct invite, ask for a new one: an old one stops working."}};
      break;
    case RoomEnd::cannot_open_connection:
      t = {"This PC could not open a connection", {"Another program, such as a firewall, may be blocking it. Restart your PC, then try again."}};
      break;
    case RoomEnd::other_app_version:
      t = {"The host has another version of Mario Party Together", {kSameApp}};
      break;
    case RoomEnd::other_system:
      t = {"The host's PC has another system", {"For now, PCs with different operating systems can't play together."}};
      break;
    case RoomEnd::other_title:
      t = {"This room plays another game", {"Choose that game in your library first, then join again."}};
      break;
    case RoomEnd::other_game_copy:
      t = {"The host has another version of the game", {kSameDisc}};
      break;
    case RoomEnd::other_build:
      t = {"Your game build is not the same as the host's", {other_build_help(title)}};
      break;
    case RoomEnd::other_build_files:
      t = {"Your game build is not identical to the host's", {other_files_help(title)}};
      break;
    case RoomEnd::custom_build:
      t = {"This game was built from changed sources", {"Such a build can't be used in online rooms. Build the game again without the changes."}};
      break;
    case RoomEnd::wrong_password:
      t = {"The password is wrong", {"Ask the host for the password, then join again."}};
      break;
    case RoomEnd::room_full:
      t = {"The room is full", {"Ask the host to free a seat, or look for another room."}};
      break;
    case RoomEnd::game_running:
      t = {"The game has already started", {"You can join when the host opens a new room."}};
      break;
    case RoomEnd::banned:
      t = ended.was_in_room ? OnlineText{"The host banned you from the room", {"You can't come back to this room."}}
                            : OnlineText{"You can't join this room", {"The host does not let you in.", "If you think this is a mistake, talk to the host."}};
      break;
    case RoomEnd::kicked:
      t = {"The host removed you from the room", {"You can still join other rooms."}};
      break;
    case RoomEnd::host_closed:
      t = {"The host closed the room", {"Nothing is wrong on your PC."}};
      break;
    case RoomEnd::connection_lost:
      t = {"The connection was lost", {"Nothing came from the other PC for a while. Check your internet connection, then try again."}};
      break;
    case RoomEnd::host_not_acceptable:
      t = {"Your PC did not accept the room's settings", {"The host's PC asked for something that this version does not allow, so you left the room.", kSameApp}};
      break;
    case RoomEnd::connection_error:
      t = {"The connection broke", {"The two PCs did not understand each other, so the connection was closed.", "Try again. If it happens every time, check that both PCs have the same version of Mario Party Together."}};
      break;
    case RoomEnd::game_did_not_start:
      t = {"The game could not start", {"Everybody was ready, but the game did not start on this PC. Try it in a new room."}};
      break;
  }
  if (std::string codes = difference_text(ended.difference); !codes.empty()) t.lines.push_back(std::move(codes));
  return t;
}

std::string row_block_text(RowBlock block) {
  switch (block) {
    case RowBlock::none: return "Open";
    case RowBlock::other_app_version: return "Another version of Mario Party Together";
    case RowBlock::other_system: return "Another operating system";
    case RowBlock::other_game_copy: return "Another version of the game";
    case RowBlock::other_build: return "Another game build";
    case RowBlock::other_build_files: return "A game build that is not identical";
    case RowBlock::game_running: return "Already playing";
    case RowBlock::full: return "Full";
  }
  return {};
}

std::string row_block_help(RowBlock block, TitleId title) {
  switch (block) {
    case RowBlock::none: return {};
    case RowBlock::other_app_version: return std::string("You can't join: the host has another version. ") + kSameApp;
    case RowBlock::other_system: return "You can't join: for now, PCs with different operating systems can't play together.";
    case RowBlock::other_game_copy: return std::string("You can't join. ") + kSameDisc;
    case RowBlock::other_build: return "You can't join: your game build is not the same as the host's. " + other_build_help(title);
    case RowBlock::other_build_files: return "You can't join. " + other_files_help(title);
    case RowBlock::game_running: return "You can't join: the game in this room has already started.";
    case RowBlock::full: return "You can't join: every seat in this room is taken.";
  }
  return {};
}

std::string invite_problem_text(InviteProblem problem) {
  switch (problem) {
    case InviteProblem::none: return {};
    case InviteProblem::name_refused: return "The room service does not accept this room name. Choose another one.";
    case InviteProblem::ruleset_name_refused: return "The room service does not accept the name of your ruleset. Rename the ruleset, or pick another one.";
    case InviteProblem::address_not_yours: return "The address in \"My connection\" belongs to another connection, for example a VPN's. Turn the VPN off, or clear the address.";
    case InviteProblem::address_changed: return "Your public address has changed, so the old invite no longer works. Get a new code. Whoever is in the room stays.";
    case InviteProblem::too_many_rooms: return "Too many rooms are open from your connection. Close one of them, then try again.";
    case InviteProblem::service_full: return "The room service has no space for another room now. Try again later.";
    case InviteProblem::too_busy: return "The room service is busy. Try again in a minute.";
    case InviteProblem::development_build: return "This is a test version, which can't put rooms in the public list. Open a room by invite only instead.";
    case InviteProblem::other: return "The room service did not accept the room. Try again.";
  }
  return {};
}

OnlineText start_problem_text(const StartView& start) {
  const std::string who = start.problem_seats ? seat_names(start.problem_seats) : std::string("Another player");
  const char* const again = "Everybody is back in the room. To try again, all guests have to say that they are ready.";
  switch (start.problem) {
    case StartProblem::none: return {};
    case StartProblem::player_failed: return {"The game did not start", {"It could not be loaded on the PC of " + who + ".", again}};
    case StartProblem::player_too_slow: return {"The game did not start", {"Loading took more than two minutes on the PC of " + who + ".", again}};
    case StartProblem::player_left: return {"The game did not start", {who + " left the room.", again}};
    case StartProblem::failed_here: return {"The game did not start", {"It could not be loaded on this PC.", again}};
    case StartProblem::too_slow_here: return {"The game did not start", {"Loading took more than two minutes on this PC.", "Close other programs, then try again. The second time is often faster."}};
    case StartProblem::stopped_here: return {"You called the start off", {again}};
    case StartProblem::called_off: return {"The start was called off", {"The host stopped it, or the game did not load on another PC.", again}};
  }
  return {};
}

std::string game_state_text(GameState state) {
  switch (state) {
    case GameState::none:
    case GameState::ready: return {};
    case GameState::cannot_load: return "The game's built files can't be loaded, so you can't play it online. Restart Mario Party Together. If that does not help, add the game again.";
    case GameState::not_online: return "This version of Mario Party Together can't play this game online.";
    case GameState::custom_build: return "This game was built from changed sources, so it can't be used in online rooms.";
  }
  return {};
}

std::string start_block_text(StartBlock block) {
  switch (block) {
    case StartBlock::none: return "Everybody is ready. You can start the game.";
    case StartBlock::nobody_else: return "Waiting for somebody to join. Give them your invite code.";
    case StartBlock::sending_rules: return "Sending the rules to the other players.";
    case StartBlock::not_ready: return "Waiting until everybody is ready.";
    case StartBlock::seat_without_controller: return "One of your seats has no controller. Press a button on a free one, or select the seat.";
  }
  return {};
}

std::string reach_text(Reach reach) {
  switch (reach) {
    case Reach::checking: return "Checking your connection...";
    case Reach::open: return "Your connection is open: everybody can reach this PC.";
    case Reach::likely: return "Your connection is good: most players can reach this PC.";
    case Reach::strict: return "Your network is strict. You can only play with people whose network is not strict too, unless you open a port.";
    case Reach::unknown: return "Your connection could not be checked. Online play may still work.";
  }
  return {};
}

std::string manual_port_problem_text(ManualPortProblem problem) {
  switch (problem) {
    case ManualPortProblem::none: return {};
    case ManualPortProblem::port_in_use: return "Another program uses the port you chose. Close that program, or choose another port. Until then your connection stays as it was.";
    case ManualPortProblem::address_not_found: return "The address you typed is not valid, or was not found. Check it, or clear it. Until then your connection stays as it was.";
  }
  return {};
}

std::string region_name(Region region) {
  switch (region) {
    case Region::europe: return "Europe";
    case Region::north_america: return "North America";
    case Region::south_america: return "South America";
    case Region::asia: return "Asia";
    case Region::oceania: return "Oceania";
    case Region::africa: return "Africa";
  }
  return {};
}

std::string join_step_text(JoinStep step) {
  switch (step) {
    case JoinStep::asking: return "Looking for the room...";
    case JoinStep::needs_password: return "This room needs a password.";
    case JoinStep::connecting: return "Connecting to the host. This can take 20 seconds...";
    case JoinStep::entering: return "Connected. Checking that both PCs have the same game...";
  }
  return {};
}

std::vector<std::string> rules_lines(const TitledRuleset& titled, const rules::TitleRules* title) {
  const ResolvedRuleset& r = titled.rules;
  std::vector<std::string> out;
  const auto value = [&](const char* label, const auto& v) {
    if (v) out.push_back(std::string(label) + ": " + std::to_string(*v));
  };
  if (r.board) out.push_back("Board: " + content_name(r.board->str(), title));
  if (r.turn_count) out.push_back((title && title->length.unit == "rounds" ? "Rounds: " : "Turns: ") + std::to_string(*r.turn_count));
  value("Starting coins", r.starting_coins);
  if (r.starting_coins_per_seat) out.push_back("Starting coins: " + per_seat(*r.starting_coins_per_seat));
  value("Star cost", r.star_cost);
  value("Starting stars", r.starting_stars);
  if (r.starting_stars_per_seat) out.push_back("Starting stars: " + per_seat(*r.starting_stars_per_seat));
  if (r.bonus_stars) out.push_back(std::string("Bonus stars: ") + (*r.bonus_stars ? "on" : "off"));
  if (r.minigame_time_limit_frames) {
    const std::int64_t rate = title && title->frame_rate > 0 ? title->frame_rate : 60;
    out.push_back("Minigame time limit: " + amount((*r.minigame_time_limit_frames + rate / 2) / rate, "second", "seconds"));
  }
  if (!r.minigame_pool.empty()) out.push_back("Minigames: only " + std::to_string(r.minigame_pool.size()) + " of them");
  for (const TitleOption& o : r.title_options) {
    std::string text;
    if (const bool* on = std::get_if<bool>(&o.value)) text = *on ? "on" : "off";
    else if (const std::int64_t* n = std::get_if<std::int64_t>(&o.value)) text = std::to_string(*n);
    else text = content_name(std::get<std::string>(o.value), title);
    out.push_back(content_name(o.key, title) + ": " + text);
  }
  if (out.empty()) out.push_back("Everything as the game has it.");
  return out;
}

bool password_characters(std::string_view text) {
  return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c < 0x7F; });
}

}  // namespace mpt::ui
