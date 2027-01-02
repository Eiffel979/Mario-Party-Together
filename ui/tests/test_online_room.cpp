// The contract of the online screens (online_room.h), walked through with the scripted fake.

#include <doctest/doctest.h>

#include <algorithm>
#include <string>

#include "fake_online_room.h"
#include "mpt/ui/model/online_room.h"
#include "online_room_check.h"

using namespace mpt;
using namespace mpt::ui;
using mpt::ui::test::contract_violation;
using mpt::ui::test::FakeOnlineRoom;

namespace {

constexpr input::DeviceId kPad{input::DeviceKind::gamepad, 3};

const OnlineSnapshot& after_tick(FakeOnlineRoom& room) {
  room.tick();
  CHECK_MESSAGE(contract_violation(room.snapshot()).empty(), contract_violation(room.snapshot()));
  return room.snapshot();
}

const PlayerView& player(const OnlineSnapshot& s, PlayerId id) {
  const auto it = std::find_if(s.lobby.players.begin(), s.lobby.players.end(), [&](const PlayerView& p) { return p.id == id; });
  REQUIRE(it != s.lobby.players.end());
  return *it;
}

// A guest in a room, with the rules, ready.
void enter_as_guest(FakeOnlineRoom& room, bool host_save) {
  room.open({});
  after_tick(room);
  room.join_code("ABCD-EFGH");
  after_tick(room);
  room.let_in(4, host_save);
  room.rules_arrive();
  after_tick(room);
  room.set_controller(1, kPad);
  room.set_ready(true);
  after_tick(room);
  room.host_confirms();
  REQUIRE(player(after_tick(room), 4).ready);
}

// A host with one guest, number 1, who is ready.
void host_with_guest(FakeOnlineRoom& room) {
  room.open({});
  after_tick(room);
  room.host({.name = "Friday", .listed = true});
  room.set_controller(0, input::kKeyboardDevice);
  after_tick(room);
  room.connection_checked(Reach::likely);
  after_tick(room);
  room.published("ABCD-EFGH");
  room.player_joins(1);
  CHECK(after_tick(room).lobby.start_block == StartBlock::not_ready);
  room.player_ready(1);
  REQUIRE(after_tick(room).lobby.start_block == StartBlock::none);
}

}  // namespace

TEST_CASE("online room: browse, join, ready, loading, the game starts") {
  FakeOnlineRoom room;
  CHECK(after_tick(room).phase == OnlinePhase::off);
  room.open({});
  CHECK(room.snapshot().phase == OnlinePhase::off);  // nothing shows before the tick
  CHECK(after_tick(room).phase == OnlinePhase::menu);

  room.browse({});
  CHECK(after_tick(room).browse.state == BrowseState::loading);
  room.list_arrives({{.id = "a", .name = "Friday", .seats = 4, .players = 1, .free = 3},
                     {.id = "b", .name = "Other", .block = RowBlock::other_build, .difference = {"0123456789ab", "ba9876543210"}}});
  CHECK(after_tick(room).browse.rooms.size() == 2);

  room.join_listed("a");
  CHECK(after_tick(room).phase == OnlinePhase::joining);
  room.join_reaches(JoinStep::connecting);
  after_tick(room);
  room.join_reaches(JoinStep::entering);
  CHECK(after_tick(room).join.step == JoinStep::entering);
  room.let_in(1, false);
  const OnlineSnapshot& s = after_tick(room);
  CHECK(s.phase == OnlinePhase::lobby);
  CHECK_FALSE(s.lobby.host);
  CHECK(s.lobby.rules == nullptr);
  CHECK(s.browse.rooms.size() == 2);  // the list is still there

  room.rules_arrive();
  room.set_controller(1, kPad);
  room.set_ready(true);
  after_tick(room);
  CHECK(s.lobby.answer_due);
  CHECK_FALSE(player(s, 1).ready);  // what the host knows, not what was asked
  room.host_confirms();
  CHECK(player(after_tick(room), 1).ready);

  room.host_starts();
  after_tick(room);
  CHECK(s.phase == OnlinePhase::starting);
  CHECK(s.lobby.seats_locked);
  CHECK(player(s, 1).load == LoadState::loading);
  CHECK(player(s, kHostPlayer).load == LoadState::unknown);
  room.claim_seat();  // locked: ignored
  room.clear_controller(kPad);
  after_tick(room);
  CHECK(s.lobby.seats[2].kind == SeatKind::open);
  CHECK(s.lobby.seats[1].devices.size() == 1);

  room.boot_ends(true);
  CHECK(after_tick(room).lobby.start.cancel_leaves_room);
  room.everybody_loaded();
  CHECK(after_tick(room).phase == OnlinePhase::in_game);
  room.game_ends();
  CHECK(after_tick(room).phase == OnlinePhase::menu);
}

TEST_CASE("online room: host, a player joins, the start fails, start again") {
  FakeOnlineRoom room;
  room.open({});
  after_tick(room);
  room.host({.name = "Friday", .password = "secret"});
  const OnlineSnapshot& s = after_tick(room);
  CHECK(s.phase == OnlinePhase::lobby);  // at once, before there is a code
  CHECK(s.lobby.invite.state == InviteState::checking);
  CHECK(s.lobby.start_block == StartBlock::nobody_else);
  room.start();
  CHECK(after_tick(room).phase == OnlinePhase::lobby);

  room.connection_checked(Reach::strict);
  after_tick(room);
  room.publish_refused(InviteProblem::name_refused);
  CHECK(after_tick(room).lobby.invite.problem == InviteProblem::name_refused);
  room.rename_room("Saturday");
  CHECK(after_tick(room).lobby.invite.state == InviteState::publishing);
  room.published("ABCD-EFGH");
  room.player_joins(1);
  after_tick(room);
  CHECK_FALSE(s.connection.manual_port_changeable);
  room.player_ready(1);
  CHECK(after_tick(room).lobby.start_block == StartBlock::seat_without_controller);
  room.set_controller(0, input::kKeyboardDevice);
  CHECK(after_tick(room).lobby.start_block == StartBlock::none);

  for (std::uint32_t attempt = 1; attempt <= 2; ++attempt) {
    room.start();
    CHECK(after_tick(room).lobby.start.number == attempt);
    CHECK(s.lobby.start.problem == StartProblem::none);
    room.boot_ends(true);
    after_tick(room);
    CHECK_FALSE(s.lobby.start.cancel_leaves_room);
    room.player_fails(1, attempt == 1 ? StartProblem::player_failed : StartProblem::player_too_slow);
    after_tick(room);
    CHECK(s.phase == OnlinePhase::lobby);
    CHECK(s.lobby.start.problem_seats == 0b0010);
    CHECK(s.lobby.start.problem_players == std::vector<PlayerId>{1});
    CHECK((player(s, 1).blocked_starts >= kOfferBanAfter) == (attempt == 2));
    CHECK(s.lobby.start_block == StartBlock::not_ready);  // everybody says "ready" again
    room.player_ready(1);
    after_tick(room);
  }

  room.start();
  after_tick(room);
  CHECK(s.lobby.start.number == 3);
  CHECK(s.lobby.start.problem == StartProblem::none);
  room.player_loaded(1);
  room.boot_ends(true);
  after_tick(room);
  room.everybody_loaded();
  CHECK(after_tick(room).phase == OnlinePhase::in_game);
}

TEST_CASE("online room: calling a start off") {
  SUBCASE("a guest stays in the room while its game is not loaded") {
    FakeOnlineRoom room;
    enter_as_guest(room, true);
    room.host_starts();
    CHECK(player(after_tick(room), 4).load == LoadState::receiving_save);
    room.save_arrives();
    CHECK(player(after_tick(room), 4).load == LoadState::loading);
    room.cancel_start();
    const OnlineSnapshot& s = after_tick(room);
    CHECK(s.phase == OnlinePhase::lobby);
    CHECK(s.lobby.start.problem == StartProblem::stopped_here);
  }
  SUBCASE("a guest that is loaded can only leave") {
    FakeOnlineRoom room;
    enter_as_guest(room, false);
    room.host_starts();
    after_tick(room);
    room.boot_ends(true);
    CHECK(after_tick(room).lobby.start.cancel_leaves_room);
    room.cancel_start();
    CHECK(after_tick(room).phase == OnlinePhase::menu);
  }
  SUBCASE("the game does not load here") {
    FakeOnlineRoom room;
    enter_as_guest(room, false);
    room.host_starts();
    after_tick(room);
    room.boot_ends(false);
    CHECK(after_tick(room).lobby.start.problem == StartProblem::failed_here);
  }
  SUBCASE("a host that bans ends the start") {
    FakeOnlineRoom room;
    host_with_guest(room);
    room.start();
    after_tick(room);
    room.kick(1, true);
    const OnlineSnapshot& s = after_tick(room);
    CHECK(s.phase == OnlinePhase::lobby);
    CHECK(s.lobby.players.size() == 1);
    CHECK(s.lobby.start_block == StartBlock::nobody_else);
  }
}

TEST_CASE("online room: a join that asks for a password, and one that is refused") {
  FakeOnlineRoom room;
  room.open({});
  after_tick(room);
  room.join_code("abcdefgh");
  after_tick(room);
  room.join_reaches(JoinStep::needs_password);
  after_tick(room);
  room.enter_password("wrong");
  CHECK(after_tick(room).join.step == JoinStep::asking);
  room.join_reaches(JoinStep::needs_password, true);
  CHECK(after_tick(room).join.password_was_wrong);

  room.ends(RoomEnd::other_build_files, {"0123456789ab", "ba9876543210"});
  const OnlineSnapshot& s = after_tick(room);
  REQUIRE(s.ended);
  CHECK_FALSE(s.ended->was_in_room);
  CHECK(s.game_in_use);  // a rebuild needs a restart
  room.join_code("abcdefgh");  // not before the end was read
  CHECK(after_tick(room).phase == OnlinePhase::ended);
  room.dismiss_end();
  CHECK(after_tick(room).phase == OnlinePhase::menu);
}

TEST_CASE("online room: seats, and the ways out") {
  FakeOnlineRoom room;
  enter_as_guest(room, false);
  const OnlineSnapshot& s = room.snapshot();
  CHECK_FALSE(s.lobby.can_release);
  room.claim_seat();
  after_tick(room);
  CHECK(s.lobby.seats[2].here);
  room.set_controller(2, kPad);  // from seat 1 to seat 2
  after_tick(room);
  CHECK(s.lobby.seats[1].devices.empty());
  room.release_seat();
  after_tick(room);
  CHECK(s.lobby.seats[2].kind == SeatKind::open);

  SUBCASE("kicked") {
    room.ends(RoomEnd::kicked);
    CHECK(after_tick(room).ended->was_in_room);
  }
  SUBCASE("left") {
    room.leave();
    CHECK(after_tick(room).phase == OnlinePhase::menu);
  }
  SUBCASE("closed") {
    room.close();
    CHECK(after_tick(room).phase == OnlinePhase::off);
    CHECK(s.game_in_use);
  }
}

TEST_CASE("online room: the check finds a broken snapshot") {
  FakeOnlineRoom room;
  host_with_guest(room);
  const OnlineSnapshot good = room.snapshot();
  OnlineSnapshot s = good;
  s.lobby.players.pop_back();
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.phase = OnlinePhase::starting;
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.lobby.seats[1].devices.push_back(kPad);
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.browse.rooms.push_back({.id = "a", .difference = {"<b>", ""}});
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.browse.rooms = {{.id = "a"}, {.id = "b"}, {.id = "a"}};
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.connection.manual_port_changeable = true;  // with a guest connected
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.lobby.seats[0].devices.clear();
  CHECK_FALSE(contract_violation(s).empty());
  s = good;
  s.lobby.invite.direct = std::string(kMaxDirectInvite, 'x');
  CHECK(contract_violation(s).empty());
  s.lobby.invite.direct += 'x';
  CHECK_FALSE(contract_violation(s).empty());
  CHECK(contract_violation(good, false).empty());
  CHECK_FALSE(contract_violation(good, true).empty());

  FakeOnlineRoom guest;
  enter_as_guest(guest, false);
  s = guest.snapshot();
  s.lobby.seats[1].devices.clear();
  CHECK_FALSE(contract_violation(s).empty());
  s.lobby.answer_due = true;
  CHECK(contract_violation(s).empty());
}

TEST_CASE("online room: an unplugged controller takes \"ready\" back, and gets its seat again") {
  constexpr input::DeviceId kPadAgain{input::DeviceKind::gamepad, 9};
  FakeOnlineRoom room;
  enter_as_guest(room, false);
  const OnlineSnapshot& s = room.snapshot();
  SUBCASE("in the lobby") {
    room.unplugged(kPad);
    after_tick(room);
    CHECK(s.lobby.seats[1].devices.empty());
    CHECK_FALSE(player(s, 4).ready);
    room.set_ready(true);  // ignored
    CHECK_FALSE(after_tick(room).lobby.answer_due);
    room.plugged_in_again(kPadAgain);
    after_tick(room);
    CHECK(s.lobby.seats[1].devices == std::vector<input::DeviceId>{kPadAgain});
    CHECK_FALSE(player(s, 4).ready);  // the player says it again
  }
  SUBCASE("while the seats are locked only the device comes back") {
    room.host_starts();
    after_tick(room);
    room.unplugged(kPad);
    after_tick(room);
    CHECK(player(s, 4).ready);
    CHECK(s.phase == OnlinePhase::starting);
    room.plugged_in_again(kPadAgain);
    after_tick(room);
    CHECK(s.lobby.seats[1].devices == std::vector<input::DeviceId>{kPadAgain});
  }
}

TEST_CASE("online room: a manual port that is not to be had changes nothing") {
  FakeOnlineRoom room;
  room.open({});
  room.set_manual_port(40000, "");
  const OnlineSnapshot& s = after_tick(room);
  CHECK(s.connection.manual_port == 40000);
  for (const ManualPortProblem why : {ManualPortProblem::port_in_use, ManualPortProblem::address_not_found}) {
    room.port_problem = why;
    room.set_manual_port(50000, "nowhere.invalid");
    after_tick(room);
    CHECK(s.phase == OnlinePhase::menu);
    CHECK(s.connection.manual_port == 40000);
    CHECK(s.connection.manual_port_problem == why);
  }
  room.port_problem = ManualPortProblem::none;
  room.set_manual_port(50000, "");
  after_tick(room);
  CHECK(s.connection.manual_port == 50000);
  CHECK(s.connection.manual_port_problem == ManualPortProblem::none);
}

TEST_CASE("online room: another ruleset clears the refusal of its name, and of nothing else") {
  FakeOnlineRoom room;
  host_with_guest(room);
  const OnlineSnapshot& s = room.snapshot();
  room.publish_refused(InviteProblem::service_full);
  room.set_ruleset(std::nullopt);
  CHECK(after_tick(room).lobby.invite.state == InviteState::refused);
  room.publish_refused(InviteProblem::ruleset_name_refused);
  room.set_ruleset(std::nullopt);
  after_tick(room);
  CHECK(s.lobby.invite.state == InviteState::publishing);
  CHECK(s.lobby.invite.problem == InviteProblem::none);
}

TEST_CASE("online room: `starting` shows before the boot blocks") {
  FakeOnlineRoom room;
  enter_as_guest(room, false);
  room.host_starts();
  CHECK_THROWS(room.boot_ends(true));
  after_tick(room);
  CHECK_NOTHROW(room.boot_ends(true));
}

TEST_CASE("online room: controllers are judged once per tick, after its commands") {
  constexpr input::DeviceId kOther{input::DeviceKind::gamepad, 9};
  FakeOnlineRoom room;
  const OnlineSnapshot& s = room.snapshot();
  SUBCASE("a guest who changes the controller stays ready") {
    enter_as_guest(room, false);
    room.clear_controller(kPad);
    room.set_controller(1, kOther);
    CHECK(player(after_tick(room), 4).ready);
    CHECK(s.lobby.seats[1].devices == std::vector<input::DeviceId>{kOther});
  }
  SUBCASE("ready in the middle of a change counts") {
    enter_as_guest(room, false);
    room.set_ready(false);
    after_tick(room);
    room.host_confirms();
    REQUIRE_FALSE(player(after_tick(room), 4).ready);
    room.clear_controller(kPad);
    room.set_ready(true);
    room.set_controller(1, kOther);
    CHECK(after_tick(room).lobby.answer_due);
    room.host_confirms();
    CHECK(player(after_tick(room), 4).ready);
  }
  SUBCASE("so does a start, and one without a controller at the end does not") {
    host_with_guest(room);
    room.start();
    room.clear_controller(input::kKeyboardDevice);
    CHECK(after_tick(room).phase == OnlinePhase::lobby);
    CHECK(s.lobby.start_block == StartBlock::seat_without_controller);
    room.start();
    room.set_controller(0, kOther);
    CHECK(after_tick(room).phase == OnlinePhase::starting);
  }
}
