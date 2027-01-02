#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mpt/core/title_runtime.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/net/lobby/recent_log.h"
#include "mpt/net/reliable.h"

using namespace mpt::net::lobby;

namespace {

HostIdentity identity() {
  HostIdentity h;
  h.app_version = "1.0.0+abc";
  h.core_contract_version = mpt::kCoreContractVersion;
  h.platform = "windows-x64";
  h.title = mpt::TitleId::mp4;
  h.dump_sha256.fill(0x11);
  h.build_id.fill(0x22);
  h.module_sha256.fill(0x5A);
  return h;
}

Hello helloFor(const HostIdentity& h) {
  Hello x;
  x.app_version = h.app_version;
  x.core_contract_version = h.core_contract_version;
  x.platform = h.platform;
  x.title = h.title;
  x.dump_sha256 = h.dump_sha256;
  x.build_id = h.build_id;
  x.module_sha256 = h.module_sha256;
  x.peer_tag.fill(0x33);
  return x;
}

StartSession validStart() {
  StartSession s;
  s.start_id = 1;
  s.session_mode = 0;
  s.ruleset_hash.fill(0x44);
  s.seed = 99;
  s.seats = {{SeatWire::human, 0, 0}, {SeatWire::human, 1, 0}, {SeatWire::human, 1, 1}, {SeatWire::cpu, 0, 0}};
  s.input_delay = 3;
  s.checkpoint_interval = kCheckpointInterval;
  return s;
}

Sha256 offerOf(const StartSession& s) { return s.ruleset_hash; }

}  // namespace

TEST_CASE("RecentLog keeps the newest N and counts them all") {
  RecentLog<int, 3> log;
  CHECK(log.empty());
  for (int i = 1; i <= 5; ++i) log.push(i);
  CHECK(log.size() == 3);
  CHECK(log.total() == 5);
  CHECK(log[0] == 3);
  CHECK(log.back() == 5);
  int sum = 0;
  for (int v : log) sum += v;
  CHECK(sum == 12);
}

TEST_CASE("lobby messages round-trip and reject anything else") {
  Hello h = helloFor(identity());
  h.room_password = std::string("p\xC3\xA4ss");
  auto body = encodeHello(h);
  const auto back = decodeHello(body);
  REQUIRE(back);
  CHECK(back->room_password == h.room_password);
  CHECK(back->peer_tag == h.peer_tag);
  // Trailing bytes, a truncation, an unknown flag.
  auto longer = body;
  longer.push_back(std::byte{0});
  CHECK_FALSE(decodeHello(longer));
  CHECK_FALSE(decodeHello(std::span(body).first(body.size() - 1)));
  const std::size_t flags_at = 2 + 2 + 1 + h.app_version.size() + 4 + 1 + h.platform.size() + 1 + 32 + 32 + 32;
  auto flagged = body;
  flagged[flags_at] = std::byte{0x0A};  // password and an unknown flag
  CHECK_FALSE(decodeHello(flagged));

  // A returning player's claim (#168): after the password, peer then key; peer 0 is the host.
  Hello j = helloFor(identity());
  j.room_password = std::string("pw");
  j.rejoin = HelloRejoin{513, {}};
  j.rejoin->key[0] = 1;
  j.rejoin->key[31] = 0xFE;
  const auto jb = encodeHello(j);
  REQUIRE(jb.size() == encodeHello(helloFor(identity())).size() + 1 + 2 + 2 + 32);
  const auto jback = decodeHello(jb);
  REQUIRE(jback);
  CHECK(jback->rejoin == j.rejoin);
  CHECK(jback->room_password == j.room_password);
  CHECK_FALSE(decodeHello(std::span(jb).first(jb.size() - 1)));
  j.rejoin->peer = 0;
  CHECK_FALSE(decodeHello(encodeHello(j)));
  j.room_password.reset();
  j.rejoin->peer = 1;
  const auto jn = decodeHello(encodeHello(j));
  REQUIRE(jn);
  CHECK(jn->rejoin == j.rejoin);
  CHECK_FALSE(jn->room_password);

  RejoinKey key{};
  key[7] = 7;
  CHECK(decodeRejoinKey(encodeRejoinKey(key)) == key);
  auto kb = encodeRejoinKey(key);
  CHECK(kb.size() == 32);
  kb.push_back(std::byte{0});
  CHECK_FALSE(decodeRejoinKey(kb));
  CHECK_FALSE(decodeRejoinKey(std::span(kb).first(31)));

  // Invalid UTF-8 in the password, an app version outside its alphabet, an unknown title.
  Hello bad = helloFor(identity());
  bad.room_password = std::string("\xC0\xAF");  // overlong '/'
  CHECK_FALSE(decodeHello(encodeHello(bad)));
  bad.room_password = std::string("\xED\xA0\x80");  // a surrogate
  CHECK_FALSE(decodeHello(encodeHello(bad)));
  bad.room_password = std::string("\xE2\x82");  // cut short
  CHECK_FALSE(decodeHello(encodeHello(bad)));
  bad.room_password = std::string(65, 'x');
  CHECK_FALSE(decodeHello(encodeHello(bad)));
  bad.room_password.reset();
  bad.app_version = "1.0 beta";
  CHECK_FALSE(decodeHello(encodeHello(bad)));
  bad.app_version = std::string(256, '1');  // too long for a str8: nothing is encoded
  CHECK(encodeHello(bad).empty());

  CHECK(decodeWelcome(encodeWelcome(65535)) == PeerId{65535});
  CHECK_FALSE(decodeWelcome(encodeWelcome(0)));
  CHECK(decodeClaimSeats(encodeClaimSeats(4)) == std::uint8_t{4});
  CHECK_FALSE(decodeClaimSeats(encodeClaimSeats(0)));
  CHECK_FALSE(decodeClaimSeats(encodeClaimSeats(5)));
  CHECK(decodeKicked(encodeKicked(KickReason::banned)) == KickReason::banned);
  CHECK_FALSE(decodeKicked(std::vector<std::byte>{std::byte{3}}));
  CHECK(decodeGo(encodeGo(Go{7, 0}))->start_id == 7);
  CHECK_FALSE(decodeGo(encodeGo(Go{7, 1})));
  CHECK_FALSE(decodeGo(encodeGo(Go{0, 0})));
  CHECK(decodeStartCancelled(encodeStartCancelled(65535)) == StartId{65535});
  CHECK_FALSE(decodeStartCancelled(encodeStartCancelled(0)));
  const auto failed = encodeStartFailed(StartFailed{513, StartFailReason::boot_failed});
  CHECK(failed == std::vector<std::byte>{std::byte{1}, std::byte{2}, std::byte{1}});  // little-endian id, reason
  REQUIRE(decodeStartFailed(failed));
  CHECK(decodeStartFailed(failed)->start_id == 513);
  CHECK_FALSE(decodeStartFailed(encodeStartFailed(StartFailed{0, StartFailReason::boot_failed})));
  CHECK_FALSE(decodeStartFailed(encodeStartFailed(StartFailed{1, StartFailReason{0}})));
  CHECK_FALSE(decodeStartFailed(encodeStartFailed(StartFailed{1, StartFailReason{2}})));
  auto failed_long = failed;
  failed_long.push_back(std::byte{0});
  CHECK_FALSE(decodeStartFailed(failed_long));
  for (std::size_t n = 0; n < failed.size(); ++n) CHECK_FALSE(decodeStartFailed(std::span(failed).first(n)));
  CHECK(decodeReady(encodeReady(Ready{2, {}, {}}))->start_id == 2);
  CHECK_FALSE(decodeReady(encodeReady(Ready{0, {}, {}})));
  CHECK_FALSE(decodeSetReady(std::vector<std::byte>(33, std::byte{2})));
  CHECK_FALSE(decodeHostRefused(encodeHostRefused(HostRefused{RefuseReason::dump, StartField::seats})));
  CHECK_FALSE(decodeRulesetOffer({}));
  CHECK(decodeRulesetOffer(std::vector<std::byte>(mpt::kMaxCanonicalRulesetBytes)));
  CHECK_FALSE(decodeRulesetOffer(std::vector<std::byte>(mpt::kMaxCanonicalRulesetBytes + 1)));

  // Refuse: only reasons that compare something carry the host's value.
  CHECK(decodeRefuse(encodeRefuse(Refuse{RefuseReason::dump, "ab"})));
  CHECK_FALSE(decodeRefuse(encodeRefuse(Refuse{RefuseReason::password, "hunter2"})));
  CHECK_FALSE(decodeRefuse(encodeRefuse(Refuse{RefuseReason::dump, std::string(129, 'a')})));
  CHECK_FALSE(decodeRefuse(encodeRefuse(Refuse{RefuseReason::dump, "a\nb"})));
  CHECK_FALSE(decodeRefuse(encodeRefuse(Refuse{static_cast<RefuseReason>(0), {}})));
  CHECK(decodeRefuse(encodeRefuse(Refuse{RefuseReason::in_session, {}})));
  CHECK_FALSE(decodeRefuse(encodeRefuse(Refuse{RefuseReason::in_session, "x"})));
  CHECK_FALSE(decodeRefuse(encodeRefuse(Refuse{static_cast<RefuseReason>(22), {}})));
  CHECK(kMaxRefuseReason == 21);
  CHECK(decodeRefuse(encodeRefuse(Refuse{RefuseReason::module, std::string(64, 'a')})));

  // StartSession: blank media carries no size or digest; seat entries are bounded and well formed.
  StartSession s = validStart();
  CHECK(decodeStartSession(encodeStartSession(s)));
  s.start_id = 0;
  CHECK_FALSE(decodeStartSession(encodeStartSession(s)));
  s = validStart();
  s.save_media_size = 1;
  CHECK_FALSE(decodeStartSession(encodeStartSession(s)));
  s = validStart();
  s.seats.assign(kMaxSeatsOnWire + 1, SeatEntry{});
  CHECK(encodeStartSession(s).empty());
  s = validStart();
  s.seats[3] = SeatEntry{SeatWire::cpu, 2, 0};  // a cpu seat naming a peer
  CHECK_FALSE(decodeStartSession(encodeStartSession(s)));

  LobbyState st;
  st.seats = validStart().seats;
  st.peers = {{1, true, 10}, {2, false, 0xFFFF}};
  CHECK(decodeLobbyState(encodeLobbyState(st)));
  st.peers = {{2, true, 10}, {1, false, 0}};  // not ascending
  CHECK_FALSE(decodeLobbyState(encodeLobbyState(st)));
}

TEST_CASE("every Hello refusal has its own reason, in the ruled order (O4)") {
  const HostIdentity host = identity();
  const RoomRules open{};
  CHECK_FALSE(checkHello(helloFor(host), host, open));

  struct Case {
    const char* name;
    void (*change)(Hello&);
    RefuseReason reason;
    bool carries;
  };
  const Case cases[] = {
      {"protocol", [](Hello& h) { h.protocol_major = 2; }, RefuseReason::protocol, true},
      {"role", [](Hello& h) { h.role = Role::spectator; }, RefuseReason::role, false},
      {"app_version", [](Hello& h) { h.app_version = "1.0.1"; }, RefuseReason::app_version, true},
      {"core_contract", [](Hello& h) { h.core_contract_version = 2; }, RefuseReason::core_contract, true},
      {"platform", [](Hello& h) { h.platform = "linux-x64"; }, RefuseReason::platform, true},
      {"title", [](Hello& h) { h.title = mpt::TitleId::mp5; }, RefuseReason::title, true},
      {"dump", [](Hello& h) { h.dump_sha256[0] ^= 1; }, RefuseReason::dump, true},
      {"build_id", [](Hello& h) { h.build_id[31] ^= 1; }, RefuseReason::build_id, true},
      {"module", [](Hello& h) { h.module_sha256[31] ^= 1; }, RefuseReason::module, true},
      {"unpinned", [](Hello& h) { h.unpinned = true; }, RefuseReason::unpinned, true},
  };
  for (const Case& c : cases) {
    CAPTURE(c.name);
    Hello h = helloFor(host);
    c.change(h);
    const auto r = checkHello(h, host, open);
    REQUIRE(r);
    CHECK(r->reason == c.reason);
    CHECK(refuseCarriesValue(r->reason) == c.carries);
    CHECK(r->host_value.empty() != c.carries);
    // Every refusal fits its message and decodes.
    CHECK(decodeRefuse(encodeRefuse(*r)));
  }
  // The host's value, not the joiner's: hashes in lowercase hex.
  Hello dump = helloFor(host);
  dump.dump_sha256[0] = 0;
  CHECK(checkHello(dump, host, open)->host_value == std::string(64, '1'));
  CHECK(checkHello(dump, host, open)->host_value == toHex(host.dump_sha256));
  Hello title = helloFor(host);
  title.title = mpt::TitleId::mp1;
  CHECK(checkHello(title, host, open)->host_value == "mp4");

  RoomRules full;
  full.full = true;
  CHECK(checkHello(helloFor(host), host, full)->reason == RefuseReason::room_full);
  RoomRules banned;
  banned.banned = true;
  CHECK(checkHello(helloFor(host), host, banned)->reason == RefuseReason::banned);

  // Order: protocol, banned, password, role, the compared fields, then room_full.
  RoomRules all;
  all.full = true;
  all.banned = true;
  all.password = std::string("pw");
  Hello h = helloFor(host);
  h.protocol_major = 9;
  h.role = Role::spectator;
  h.dump_sha256[0] ^= 1;
  CHECK(checkHello(h, host, all)->reason == RefuseReason::protocol);
  h.protocol_major = kProtocolMajor;
  CHECK(checkHello(h, host, all)->reason == RefuseReason::banned);
  all.banned = false;
  CHECK(checkHello(h, host, all)->reason == RefuseReason::password);
  h.room_password = std::string("pw");
  CHECK(checkHello(h, host, all)->reason == RefuseReason::role);
  h.role = Role::player;
  CHECK(checkHello(h, host, all)->reason == RefuseReason::dump);
  h.dump_sha256 = host.dump_sha256;
  CHECK(checkHello(h, host, all)->reason == RefuseReason::room_full);
  all.full = false;
  CHECK_FALSE(checkHello(h, host, all));
}

TEST_CASE("Hello carries the module's SHA-256 right after build_id, and never all zero (#189)") {
  const Hello h = helloFor(identity());
  const auto body = encodeHello(h);
  const std::size_t build_at = 2 + 2 + 1 + h.app_version.size() + 4 + 1 + h.platform.size() + 1 + 32;
  for (std::size_t i = 0; i < 32; ++i) {
    CHECK(body[build_at + i] == std::byte{0x22});
    CHECK(body[build_at + 32 + i] == std::byte{0x5A});
  }
  const auto back = decodeHello(body);
  REQUIRE(back);
  CHECK(back->module_sha256 == h.module_sha256);
  CHECK(back->build_id == h.build_id);
  for (std::size_t n = 0; n < body.size(); ++n) {
    CAPTURE(n);
    CHECK_FALSE(decodeHello(std::span(body).first(n)));
  }

  Hello none = h;
  none.module_sha256 = {};
  CHECK_FALSE(decodeHello(encodeHello(none)));
  for (const std::size_t at : {std::size_t{0}, std::size_t{31}}) {  // one byte set is enough
    Hello one = none;
    one.module_sha256[at] = 1;
    CHECK(decodeHello(encodeHello(one)));
  }
}

TEST_CASE("the module is compared right after build_id and refused with the host's hash (#189)") {
  const HostIdentity host = identity();
  const RoomRules open{};
  Hello h = helloFor(host);
  h.module_sha256[7] ^= 1;
  auto r = checkHello(h, host, open);
  REQUIRE(r);
  CHECK(static_cast<int>(r->reason) == 21);
  std::string hex;
  for (int i = 0; i < 32; ++i) hex += "5a";  // the host's value, in lowercase
  CHECK(r->host_value == hex);

  // Another build has other bytes too, and is still reported as another build.
  Hello both = h;
  both.build_id[0] ^= 1;
  r = checkHello(both, host, open);
  REQUIRE(r);
  CHECK(r->reason == RefuseReason::build_id);
  CHECK(r->host_value == toHex(host.build_id));

  // The fields after it are not reached.
  Hello later = h;
  later.unpinned = true;
  RoomRules full;
  full.full = true;
  CHECK(checkHello(later, host, full)->reason == RefuseReason::module);

  // A host that never set its own hash lets nobody in.
  HostIdentity unset = host;
  unset.module_sha256 = {};
  CHECK(checkHello(helloFor(host), unset, open)->reason == RefuseReason::module);
}

TEST_CASE("a missing or wrong password is refused the same way and never echoed") {
  const HostIdentity host = identity();
  RoomRules room;
  room.password = std::string("correct horse");
  for (const std::optional<std::string>& given :
       {std::optional<std::string>{}, std::optional<std::string>{"correct hors"}, std::optional<std::string>{"correct horse!"},
        std::optional<std::string>{"Correct horse"}, std::optional<std::string>{std::string(64, 'c')}}) {
    Hello h = helloFor(host);
    h.room_password = given;
    const auto r = checkHello(h, host, room);
    REQUIRE(r);
    CHECK(r->reason == RefuseReason::password);
    CHECK(r->host_value.empty());
  }
  Hello h = helloFor(host);
  h.room_password = std::string("correct horse");
  CHECK_FALSE(checkHello(h, host, room));
  // A password the room does not have is ignored.
  CHECK_FALSE(checkHello(h, host, RoomRules{}));
}

TEST_CASE("a peer names the host value it refuses (§3.2.4, O4)") {
  const StartSession good = validStart();
  PeerLimits pub;
  PeerLimits priv;
  priv.joined = JoinKind::private_room;
  CHECK_FALSE(checkStartSession(good, pub, offerOf(good), 1));

  auto check = [&](StartSession s, StartField want, const PeerLimits& limits) {
    CHECK(checkStartSession(s, limits, offerOf(good), 1) == want);
  };
  StartSession s = good;
  s.session_mode = 1;
  check(s, StartField::session_mode, pub);
  s = good;
  s.ruleset_hash[0] ^= 1;  // not the latest offer
  check(s, StartField::ruleset, pub);
  CHECK(checkStartSession(good, pub, std::nullopt, 1) == StartField::ruleset);  // no offer yet
  s = good;
  s.seats.push_back(SeatEntry{});  // five seats
  check(s, StartField::seats, pub);
  s = good;
  s.seats[2].local_pad = 2;  // peer 1's pads are 0 and 2
  check(s, StartField::seats, pub);
  s = good;
  s.seats[2] = SeatEntry{SeatWire::human, 1, 0};  // pad 0 twice
  check(s, StartField::seats, pub);
  CHECK(checkStartSession(good, pub, offerOf(good), 7) == StartField::seats);  // no seat for this peer
  for (const std::uint8_t d : {std::uint8_t{0}, std::uint8_t{1}, std::uint8_t{16}, std::uint8_t{255}}) {
    s = good;
    s.input_delay = d;
    check(s, StartField::input_delay, pub);
  }
  s = good;
  s.checkpoint_interval = 30;
  check(s, StartField::checkpoint_interval, pub);
  s = good;
  s.save_media_mode = 2;
  check(s, StartField::save_media_mode, pub);
  s = good;
  s.save_media_mode = 1;
  s.save_media_size = 1024;
  check(s, StartField::save_media_mode, pub);  // a public join takes blank media only (R15-21)
  CHECK_FALSE(checkStartSession(s, priv, offerOf(good), 1));
  s.save_media_size = kMaxSaveMediaBytes + 1;
  check(s, StartField::save_media_size, priv);
  s.save_media_size = 0;
  check(s, StartField::save_media_size, priv);
  PeerLimits small = priv;
  small.save_media_cap = 512;
  s.save_media_size = 1024;
  check(s, StartField::save_media_size, small);

  // Each field's refusal goes on the wire as HostRefused{host_values, field}.
  for (std::uint8_t f = 1; f <= kMaxStartField; ++f) {
    const HostRefused r{RefuseReason::host_values, static_cast<StartField>(f)};
    const auto back = decodeHostRefused(encodeHostRefused(r));
    REQUIRE(back);
    CHECK(back->field == r.field);
  }
}

TEST_CASE("the lobby's largest messages fit their caps") {
  // A full-length Hello, LobbyState and StartSession fit the 4 KiB lobby cap.
  Hello h = helloFor(identity());
  h.app_version = std::string(kMaxAppVersion, '9');
  h.platform = std::string(kMaxPlatform, 'x');
  h.room_password = std::string(kMaxPassword, 'p');
  CHECK(decodeHello(encodeHello(h)));
  LobbyState st;
  st.seats.assign(kMaxSeatsOnWire, SeatEntry{SeatWire::human, 65535, 3});
  for (std::uint16_t i = 0; i < kMaxSeatsOnWire; ++i) st.peers.push_back({static_cast<PeerId>(i + 1), true, 0xFFFF});
  CHECK(encodeLobbyState(st).size() <= kMaxLobbyMessage);
  CHECK(decodeLobbyState(encodeLobbyState(st)));
  StartSession s = validStart();
  s.seats.assign(kMaxSeatsOnWire, SeatEntry{});
  CHECK(decodeStartSession(encodeStartSession(s)));
  // RulesetOffer is the canonical bytes alone: the largest is exactly one reassembled message.
  CHECK(mpt::kMaxCanonicalRulesetBytes <= mpt::net::ReliableLink::kMaxMessage);
}
