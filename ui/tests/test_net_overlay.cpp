// The online game's texts and buttons (P2-62): made-up driver states in, player text out.

#include <doctest/doctest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "mpt/net/lobby/messages.h"
#include "mpt/ui/model/net_overlay.h"
#include "net_words.h"

using namespace mpt::ui;
using mpt::net::lockstep::EndReason;
using mpt::net::lockstep::PauseCause;
using mpt::net::lockstep::SessionState;

namespace {

constexpr std::uint64_t kSecond = 1'000'000;

NetStatus running(NetRole role) {
  NetStatus s;
  s.role = role;
  s.input_delay = 4;
  s.next_frame = 100;
  if (role == NetRole::host) {
    s.links = {{0b0010, 40, 0}, {0b1100, 85, 0}};
  } else {
    s.links = {{0b0001, 40, 0}};
  }
  return s;
}
NetStatus paused(NetRole role, PauseCause cause, std::uint8_t lost = 0) {
  NetStatus s = running(role);
  s.state = SessionState::paused;
  s.cause = cause;
  s.lost_seats = lost;
  return s;
}
NetStatus ended(NetRole role, EndReason reason) {
  NetStatus s = running(role);
  s.state = SessionState::ended;
  s.end = reason;
  return s;
}

std::string all_text(const NetView& v) {
  std::string out = v.strip + "\n" + v.note + "\n" + v.heading;
  for (const std::string& l : v.lines) out += "\n" + l;
  for (const std::string& f : v.facts) out += "\n" + f;
  for (const NetButton& b : v.buttons) out += "\n" + b.label;
  return out;
}

struct Game {
  NetOverlay overlay;
  std::uint64_t now = 10 * kSecond;
  std::optional<NetCommand> show(const NetStatus& s, std::uint64_t later = kSecond) {
    now += later;
    const auto command = overlay.update(s, now);
    const std::string text = all_text(overlay.view());
    INFO(text);
    CHECK(mpt::ui::test::developer_word(text) == "");
    return command;
  }
  bool says(const std::string& needle) const { return all_text(overlay.view()).find(needle) != std::string::npos; }
  std::optional<NetCommand> press(const std::string& label) {
    const std::vector<NetButton>& buttons = overlay.view().buttons;
    for (std::size_t i = 0; i < buttons.size(); ++i)
      if (buttons[i].label == label) return overlay.press(i);
    FAIL("no such button: " << label << " in " << all_text(overlay.view()));
    return std::nullopt;
  }
};

}  // namespace

TEST_CASE("net overlay: nothing without an online session") {
  NetOverlay o;
  CHECK_FALSE(o.update(std::nullopt, 5));
  CHECK_FALSE(o.active());
  CHECK_FALSE(o.view().panel);
  CHECK(o.view().strip.empty());
  o.open_menu();
  CHECK_FALSE(o.view().panel);
  CHECK_FALSE(o.press(0));
}

TEST_CASE("net overlay: names and button delay") {
  CHECK(seat_names(0) == "");
  CHECK(seat_names(0b0010) == "Player 2");
  CHECK(seat_names(0b1010) == "Player 2 and Player 4");
  CHECK(seat_names(0b1110) == "Player 2, Player 3 and Player 4");
  CHECK(delay_text(2, 16'667) == "Button delay: short (33 ms)");
  CHECK(delay_text(4, 16'667) == "Button delay: short (67 ms)");
  CHECK(delay_text(8, 16'667) == "Button delay: medium (133 ms)");
  CHECK(delay_text(15, 16'667) == "Button delay: long (250 ms)");
  CHECK(delay_text(4, 20'000) == "Button delay: medium (80 ms)");  // a 50 Hz game
}

TEST_CASE("net overlay: a running game shows one line with the worst ping") {
  Game g;
  g.show(running(NetRole::host));
  CHECK(g.overlay.view().strip == "Ping: 85 ms | Button delay: short (67 ms)");
  CHECK(g.overlay.view().note.empty());
  CHECK_FALSE(g.overlay.view().panel);
  NetStatus s = running(NetRole::peer);
  s.links[0].ping_ms.reset();
  Game p;
  p.show(s);
  CHECK(p.overlay.view().strip == "Button delay: short (67 ms)");
}

TEST_CASE("net overlay: who everybody waits for") {
  Game host;
  NetStatus s = running(NetRole::host);
  s.links[1].silent_us = NetOverlay::kLateUs - 1;
  host.show(s);
  CHECK(host.overlay.view().note.empty());
  s.links[1].silent_us = NetOverlay::kLateUs;
  host.show(s);
  CHECK(host.says("Waiting for Player 3 and Player 4."));
  CHECK_FALSE(host.overlay.view().panel);  // the game may go on by itself at any moment

  // A peer cannot know which other player is late, only that the game stands still.
  Game peer;
  NetStatus p = running(NetRole::peer);
  peer.show(p);
  peer.show(p, NetOverlay::kLateUs - 1);
  CHECK(peer.overlay.view().note.empty());
  peer.show(p, 1);
  CHECK(peer.says("Waiting for the other players."));
  p.next_frame++;
  peer.show(p);
  CHECK(peer.overlay.view().note.empty());
  p.links[0].silent_us = 3 * kSecond;
  peer.show(p);
  CHECK(peer.says("Waiting for the host."));
}

TEST_CASE("net overlay: the menu, and leaving is asked first") {
  Game g;
  NetStatus s = running(NetRole::peer);
  g.show(s);
  g.overlay.open_menu();
  CHECK(g.overlay.view().panel);
  CHECK(g.says("Ping to the host: 40 ms"));
  CHECK(g.says("Button delay: short (67 ms)"));
  CHECK_FALSE(g.press("Back to the game"));
  CHECK_FALSE(g.overlay.view().panel);

  g.overlay.open_menu();
  CHECK_FALSE(g.press("Leave the game"));
  CHECK(g.overlay.view().heading == "Leave the game?");
  CHECK(g.overlay.view().buttons[0].label == "No, stay");  // has the focus
  g.overlay.back();
  CHECK(g.overlay.view().heading == "Online game");
  g.press("Leave the game");
  CHECK_FALSE(g.press("Yes, leave"));  // too soon: the question was not read
  CHECK(g.overlay.view().heading == "Leave the game?");
  g.press("No, stay");  // may answer at once
  CHECK(g.overlay.view().heading == "Online game");
  g.press("Leave the game");
  g.show(s, NetOverlay::kGuardUs - 1);
  CHECK_FALSE(g.press("Yes, leave"));
  g.show(s, 1);
  CHECK(g.press("Yes, leave") == NetCommand::leave);
  CHECK(g.says("Leaving the game..."));
  CHECK(g.overlay.view().buttons.empty());
  g.overlay.open_menu();
  CHECK(g.says("Leaving the game..."));
  // The player knows why it ended: no panel says it again.
  CHECK(g.show(ended(NetRole::peer, EndReason::left)) == NetCommand::to_library);
  CHECK_FALSE(g.overlay.view().panel);
  CHECK_FALSE(g.show(ended(NetRole::peer, EndReason::left)));

  // The next session starts clean, with or without a gap.
  g.show(running(NetRole::host));
  CHECK_FALSE(g.overlay.view().panel);
  CHECK_FALSE(g.overlay.view().strip.empty());
}

TEST_CASE("net overlay: the host ends the game for everyone") {
  Game g;
  g.show(running(NetRole::host));
  g.overlay.open_menu();
  CHECK(g.says("Ping to Player 2: 40 ms"));
  CHECK(g.says("Ping to Player 3 and Player 4: 85 ms"));
  g.press("End the game for everyone");
  CHECK(g.says("over for all players"));
  CHECK_FALSE(g.press("Yes, end it"));
  g.show(running(NetRole::host));
  CHECK(g.press("Yes, end it") == NetCommand::end_for_everyone);
  // Should the end not come, the player is not stuck.
  g.show(running(NetRole::host), NetOverlay::kClosingUs - 1);
  CHECK(g.overlay.view().buttons.empty());
  g.show(running(NetRole::host), 1);
  CHECK(g.press("Stop waiting") == NetCommand::to_library);
  g.show(running(NetRole::host));
  CHECK_FALSE(g.overlay.view().panel);
}

TEST_CASE("net overlay: a lost player, without a promise to come back") {
  Game host;
  host.show(running(NetRole::host));
  host.show(paused(NetRole::host, PauseCause::peer_lost, 0b0010));
  CHECK(host.overlay.view().heading == "Player 2 is no longer connected");
  CHECK(host.says("Please end the game for everyone."));
  CHECK_FALSE(host.says("come back"));
  CHECK_FALSE(host.says("comes back"));
  CHECK_FALSE(host.says("You can wait"));

  Game peer;
  peer.show(running(NetRole::peer));
  peer.show(paused(NetRole::peer, PauseCause::peer_lost, 0b1100));
  CHECK(peer.overlay.view().heading == "Player 3 and Player 4 are no longer connected");
  CHECK(peer.says("The host can end the game for everyone. You can also leave now."));
  CHECK(peer.overlay.view().buttons.size() == 1);
  CHECK(peer.overlay.view().buttons[0].label == "Leave the game");
}

TEST_CASE("net overlay: with recovery on, a lost player may come back") {
  Game host;
  NetStatus s = paused(NetRole::host, PauseCause::peer_lost, 0b0110);
  s.recovery = true;
  s.links = {{0b1000, 40, 0}};
  host.show(s);
  CHECK(host.overlay.view().heading == "Player 2 and Player 3 are no longer connected");
  CHECK(host.says("It goes on if these players come back."));
  s.links.push_back({0b0010, 50, 0});
  s.syncing = 1;
  host.show(s);
  CHECK(host.overlay.view().heading == "Catching up");
  CHECK(host.says("Player 2 is back."));
  CHECK(host.says("Player 3 is still away."));
  CHECK(host.says("0 of 1 PC is ready."));

  Game peer;
  NetStatus p = paused(NetRole::peer, PauseCause::peer_lost, 0b0100);
  p.recovery = true;
  peer.show(p);
  CHECK(peer.says("It goes on if this player comes back."));
  // A peer hears of every seat ever lost: only a new one is named.
  p.state = SessionState::running;
  p.next_frame++;
  peer.show(p);
  p = paused(NetRole::peer, PauseCause::peer_lost, 0b0110);
  p.recovery = true;
  peer.show(p);
  CHECK(peer.overlay.view().heading == "Player 2 is no longer connected");
  p.state = SessionState::running;
  peer.show(p);
  p.state = SessionState::paused;  // one of the same seats again: which one is not known
  peer.show(p);
  CHECK(peer.overlay.view().heading == "A player is no longer connected");
}

TEST_CASE("net overlay: games that no longer match") {
  for (const NetRole role : {NetRole::host, NetRole::peer}) {
    Game g;
    g.show(paused(role, PauseCause::desync));
    CHECK(g.overlay.view().heading == "This party can't go on");
    CHECK_FALSE(g.says("wait"));
    CHECK_FALSE(g.overlay.view().progress);
  }
  Game host;
  NetStatus s = paused(NetRole::host, PauseCause::desync);
  s.recovery = true;
  s.syncing = 3;
  host.show(s);
  CHECK(host.overlay.view().heading == "Matching the players' games");
  CHECK(host.overlay.view().progress == 0.0);
  s.syncing = 1;
  host.show(s);
  CHECK(host.says("2 of 3 PCs are ready."));
  CHECK(*host.overlay.view().progress == doctest::Approx(2.0 / 3.0));
  host.show(running(NetRole::host));
  s.syncing = 1;  // the next pause counts anew
  host.show(s);
  CHECK(host.says("0 of 1 PC is ready."));

  Game peer;
  NetStatus p = paused(NetRole::peer, PauseCause::desync);
  p.recovery = true;
  peer.show(p);
  CHECK(peer.says("The host tries to bring all PCs to the same point."));
  p.synced = true;
  peer.show(p);
  CHECK(peer.says("Your PC is ready. Waiting for the other players."));
}

TEST_CASE("net overlay: coming back to a party") {
  Game g;
  NetStatus s = paused(NetRole::peer, PauseCause::peer_lost);
  s.recovery = true;
  s.rejoining = true;
  s.next_frame = 0;
  g.show(s);
  CHECK(g.overlay.view().heading == "Coming back to the party");
  CHECK(g.says("Getting the party so far from the host."));
  s.next_frame = 60 * 125;
  g.show(s);
  CHECK(g.says("Done so far: 2:05 of play."));
  s.synced = true;
  g.show(s);
  CHECK(g.says("Your PC is ready."));
}

TEST_CASE("net overlay: every end says why, and Continue leads on") {
  for (const NetRole role : {NetRole::host, NetRole::peer}) {
    for (const EndReason reason : {EndReason::none, EndReason::host_ended, EndReason::desync, EndReason::host_lost, EndReason::host_values,
                                   EndReason::malformed, EndReason::halted, EndReason::left, EndReason::resim_failed,
                                   EndReason::refused}) {
      Game g;
      g.show(running(role));
      CHECK_FALSE(g.show(ended(role, reason)));
      CHECK(g.overlay.view().panel);
      CHECK_FALSE(g.overlay.view().heading.empty());
      if (reason != EndReason::none && reason != EndReason::left) CHECK_FALSE(g.overlay.view().lines.empty());
      CHECK_FALSE(g.press("Continue"));  // too soon after it came up
      g.show(ended(role, reason));
      CHECK(g.press("Continue") == NetCommand::to_library);
      g.show(ended(role, reason));
      CHECK_FALSE(g.overlay.view().panel);
    }
  }
  Game g;
  g.show(ended(NetRole::peer, EndReason::host_ended));
  CHECK(g.says("The host ended the game for everyone."));
  Game l;
  l.show(ended(NetRole::peer, EndReason::host_lost));
  CHECK(l.says("The connection to the host is lost"));
}

TEST_CASE("net overlay: a player who could not come back learns what to do") {
  using mpt::net::lobby::kMaxRefuseReason;
  using mpt::net::lobby::RefuseReason;
  const auto heading = [](std::optional<std::uint8_t> reason) {
    Game g;
    NetStatus s = ended(NetRole::peer, EndReason::refused);
    s.refusal = reason;
    g.show(s);  // checks the words
    CHECK(g.overlay.view().lines.size() == 2);
    REQUIRE(g.overlay.view().buttons.size() == 1);
    CHECK(g.overlay.view().buttons[0].label == "Continue");
    return g.overlay.view().heading;
  };
  const auto of = [&](RefuseReason r) { return heading(static_cast<std::uint8_t>(r)); };
  const std::string version = "Your version is not the same as the host's";
  const std::string general = "You could not come back";
  CHECK(of(RefuseReason::in_session) == "You could not come back yet");
  CHECK(of(RefuseReason::banned) == "You can't come back to this game");
  CHECK(of(RefuseReason::password) == "The room password is needed");
  for (const RefuseReason r : {RefuseReason::protocol, RefuseReason::app_version, RefuseReason::core_contract, RefuseReason::platform,
                               RefuseReason::title, RefuseReason::dump, RefuseReason::build_id, RefuseReason::unpinned}) {
    CAPTURE(static_cast<int>(r));
    CHECK(of(r) == version);
  }
  for (const RefuseReason r : {RefuseReason::ruleset_hash, RefuseReason::save_media_hash, RefuseReason::room_full, RefuseReason::kicked,
                               RefuseReason::host_ending, RefuseReason::malformed, RefuseReason::timeout, RefuseReason::host_values,
                               RefuseReason::role}) {
    CAPTURE(static_cast<int>(r));
    CHECK(of(r) == general);
  }
  CHECK(heading(std::nullopt) == general);
  CHECK(heading(std::uint8_t{0}) == general);
  CHECK(heading(static_cast<std::uint8_t>(kMaxRefuseReason + 1)) == general);
  CHECK(heading(std::uint8_t{255}) == general);
}

TEST_CASE("net overlay: a change of state drops the menu or question it overtakes") {
  Game g;
  g.show(running(NetRole::peer));
  g.overlay.open_menu();
  g.press("Leave the game");
  const std::size_t page = g.overlay.view().page;
  g.show(paused(NetRole::peer, PauseCause::peer_lost, 0b0100));
  CHECK(g.overlay.view().heading == "Player 3 is no longer connected");
  CHECK(g.overlay.view().page != page);
  CHECK_FALSE(g.press("Leave the game"));  // a press meant for the question before
  CHECK(g.overlay.view().heading == "Player 3 is no longer connected");
  g.show(paused(NetRole::peer, PauseCause::peer_lost, 0b0100));
  g.press("Leave the game");
  CHECK(g.overlay.view().heading == "Leave the game?");
}
