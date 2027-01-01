// The room client over a fake HTTP client: what it sends, when it sends it, and what it makes of
// the answers. server/tests/test_client.cpp runs it against the real server.

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "mpt/net/rooms/room_client.h"

using namespace mpt::net;
using namespace mpt::net::rooms;
using nlohmann::json;

namespace {

constexpr std::uint64_t kSecond = 1'000'000;
const std::string kRoomId(32, 'a');
const std::string kToken(64, 'b');

struct FakeHttp : IHttpClient {
  struct Sent {
    RequestId id;
    HttpRequest request;
  };
  std::vector<Sent> open;  // not answered yet
  std::map<RequestId, HttpResponse> answers;
  RequestId next = 1;

  RequestId start(const HttpRequest& r) override {
    open.push_back({next, r});
    return next++;
  }
  std::optional<HttpResponse> poll(RequestId id) override {
    const auto it = answers.find(id);
    if (it == answers.end()) return std::nullopt;
    auto out = it->second;
    answers.erase(it);
    return out;
  }
  void cancel(RequestId id) override {
    std::erase_if(open, [&](const Sent& s) { return s.id == id; });
    answers.erase(id);
  }

  // The open request whose method and target start like this.
  const Sent* find(std::string_view start) const {
    for (const Sent& s : open) {
      if ((s.request.method + " " + s.request.target).starts_with(start)) return &s;
    }
    return nullptr;
  }
  json body(std::string_view start) const {
    const Sent* s = find(start);
    REQUIRE(s != nullptr);
    return json::parse(s->request.body);
  }
  void answer(std::string_view start, HttpResponse r) {
    const Sent* s = find(start);
    REQUIRE_MESSAGE(s != nullptr, std::string(start));
    const RequestId id = s->id;
    std::erase_if(open, [&](const Sent& x) { return x.id == id; });
    answers[id] = std::move(r);
  }
  void answer(std::string_view start, int status, json body = nullptr, std::uint32_t retry = 0) {
    if (body.is_object()) body["api_version"] = 1;
    answer(start, HttpResponse{HttpResponse::Failure::none, status, body.is_null() ? "" : body.dump(), retry});
  }
  void fail(std::string_view start) { answer(start, HttpResponse{HttpResponse::Failure::unreachable, 0, {}, 0}); }
};

NetAddress ip(std::string_view s, std::uint16_t port = 0) {
  auto a = parseIpLiteral(s);
  REQUIRE(a);
  a->port = port;
  return *a;
}

RoomIdentity identity() {
  return {"mp4", "1.0+abc", "1.0", "windows-x64", std::string(64, '1'), "mp4-0123456789abcdef", std::string(64, '2')};
}

RoomDescription description() {
  RoomDescription d;
  d.name = "Friday";
  d.listed = true;
  d.preset = "Star Market";
  d.options = {"20 turns"};
  d.identity = identity();
  d.region = "eu";
  d.host_key.fill(0xCD);
  return d;
}

const Reachability kHere{NatMapping::endpoint_independent, {{CandidateKind::manual, [] {
  NetAddress a;
  a.family = NetAddress::Family::ipv4;
  a.ip = {192, 0, 2, 1};
  a.port = 4000;
  return a;
}()}}};

json listed() {
  return {{"room_id", kRoomId}, {"name", "Friday"}, {"title", "mp4"},
          {"ruleset_summary", {{"preset", "Star Market"}, {"options", {"20 turns"}}}},
          {"seats", {{"total", 4}, {"humans", 1}, {"cpus", 2}, {"free", 1}}}, {"state", "lobby"}, {"region", "eu"},
          {"app_version", "1.0+abc"}, {"protocol_version", "1.0"}, {"platform", "windows-x64"},
          {"dump_sha256", std::string(64, '1')}, {"build_id", "mp4-0123456789abcdef"},
          {"module_sha256", std::string(64, '2')}, {"password_required", false}, {"age_s", 7}};
}

json published() {
  return {{"room_id", kRoomId}, {"invite_code", "ABCD-EFGH"}, {"host_token", kToken}, {"heartbeat_s", 25}, {"ttl_s", 45}};
}

struct Host {
  FakeHttp http;
  RoomHost host{RoomService{&http, {}, {}}};
  std::uint64_t now = kSecond;

  template <class T>
  std::vector<T> poll() {
    std::vector<T> out;
    for (auto& e : host.poll(now)) {
      if (auto* t = std::get_if<T>(&e)) out.push_back(std::move(*t));
    }
    return out;
  }
  void opened() {
    host.open(description(), {4, 1, 2, 1}, kHere);
    host.poll(now);
    http.answer("POST /v1/rooms", 201, published());
    REQUIRE(poll<EvPublished>().size() == 1);
  }
};

struct Browser {
  FakeHttp http;
  RoomBrowser browser{RoomService{&http, {}, {}}};
  std::uint64_t now = kSecond;
  decltype(RoomBrowser::Result::value) result() {
    auto r = browser.poll(now);
    REQUIRE(r.size() == 1);
    return r[0].value;
  }
};

}  // namespace

TEST_CASE("room host: publishes, listens, and hands over each joiner once") {
  Host h;
  h.host.open(description(), {4, 1, 2, 1}, kHere);
  h.host.poll(h.now);
  const json b = h.http.body("POST /v1/rooms");
  CHECK(b["visibility"] == "public");
  CHECK(b["build_id"] == "mp4-0123456789abcdef");
  CHECK(b["module_sha256"] == std::string(64, '2'));
  CHECK(b["nat"] == "endpoint_independent");
  CHECK(b["password"].is_null());
  CHECK(b["candidates"] == json::parse(R"([{"kind":"manual","ip":"192.0.2.1","port":4000}])"));
  h.http.answer("POST /v1/rooms", 201, published());
  const auto p = h.poll<EvPublished>();
  REQUIRE(p.size() == 1);
  CHECK(p[0].invite_code == "ABCD-EFGH");

  const auto* poll = h.http.find("GET /v1/rooms/" + kRoomId + "/events?after=0");
  REQUIRE(poll != nullptr);
  CHECK(poll->request.bearer == kToken);
  CHECK(poll->request.max_body == kMaxAnswerBytes);
  const json event = {{"seq", 3}, {"join_id", std::string(16, 'c')}, {"punch_token", std::string(32, 'e')},
                      {"candidates", {{{"kind", "upnp"}, {"ip", "2001:db8::5"}, {"port", 9}}}}};
  h.http.answer("GET /v1/rooms/", 200, {{"events", {event}}});
  auto j = h.poll<EvJoiner>();
  REQUIRE(j.size() == 1);
  CHECK(j[0].candidates == std::vector<Candidate>{{CandidateKind::upnp, ip("2001:db8::5", 9)}});
  CHECK(j[0].punch_token[0] == 0xEE);

  h.now += kSecond;  // the next request acknowledges it, and a repeat is dropped
  h.host.poll(h.now);
  h.http.answer("GET /v1/rooms/" + kRoomId + "/events?after=3", 200, {{"events", {event}}});
  CHECK(h.poll<EvJoiner>().empty());
}

TEST_CASE("room host: a malformed event is skipped and acknowledged") {
  Host h;
  h.opened();
  const auto event = [](int seq) {
    return json{{"seq", seq}, {"join_id", std::string(16, 'c')}, {"punch_token", std::string(32, 'e')},
                {"candidates", {{{"kind", "manual"}, {"ip", "192.0.2.7"}, {"port", seq}}}}};
  };
  json local = event(2), empty = event(4), unnumbered = event(5);
  local["candidates"][0]["ip"] = "192.168.1.1";
  empty.erase("join_id");
  unnumbered["seq"] = "5";
  h.http.answer("GET", 200, {{"events", {event(1), local, event(3), 7, unnumbered, empty}}});
  const auto events = h.host.poll(h.now);
  REQUIRE(events.size() == 2);  // and the service still counts as reachable
  CHECK(std::get<EvJoiner>(events[0]).candidates[0].address.port == 1);
  CHECK(std::get<EvJoiner>(events[1]).candidates[0].address.port == 3);
  h.now += kSecond;
  h.host.poll(h.now);
  CHECK(h.http.find("GET /v1/rooms/" + kRoomId + "/events?after=4") != nullptr);
}

TEST_CASE("room host: an invite code has one form") {
  for (const std::string code : {"0123-WXYZ", "ABCDEFGH", "ABCD-EFG", "ABCD-EFGHJ", "abcd-efgh", "ABCD-EFGU", "ABC-DEFGH", ""}) {
    CAPTURE(code);
    Host h;
    h.host.open(description(), {4, 1, 2, 1}, kHere);
    h.host.poll(h.now);
    json p = published();
    p["invite_code"] = code;
    h.http.answer("POST /v1/rooms", 201, p);
    const bool ok = code == "0123-WXYZ";
    CHECK(h.poll<EvPublished>().size() == (ok ? 1u : 0u));
    h.host.poll(h.now);
    CHECK((h.http.find("DELETE /v1/rooms/" + kRoomId) == nullptr) == ok);  // useless without a code
  }
}

TEST_CASE("room host: an empty answer that comes at once does not make it hurry") {
  Host h;
  h.opened();
  for (int i = 0; i < 3; ++i) {
    h.http.answer("GET", 200, {{"events", json::array()}});
    h.host.poll(h.now);
    CHECK(h.http.open.empty());
    h.now += kSecond - 1;
    h.host.poll(h.now);
    CHECK(h.http.open.empty());
    h.now += 1;
    h.host.poll(h.now);
    CHECK(h.http.open.size() == 1);
  }
  h.now += 25 * kSecond;  // held as long as usual: the next one follows at once
  h.http.answer("GET", 200, {{"events", json::array()}});
  h.host.poll(h.now);
  h.host.poll(h.now);
  CHECK(h.http.open.size() == 1);
}

TEST_CASE("room host: a room the service lost is published again as it is now") {
  Host h;
  h.opened();
  h.host.setSeats({4, 2, 2, 0});
  h.host.setRunning(true);
  h.host.poll(h.now);
  h.http.answer("PATCH", 204);
  h.http.answer("GET", 404, {{"error", "no_such_room"}});
  h.host.poll(h.now);
  h.host.poll(h.now);
  CHECK(h.http.find("POST") == nullptr);  // not at once if it was published a moment ago
  h.now += 5 * kSecond;
  h.host.poll(h.now);
  CHECK(h.http.body("POST /v1/rooms")["seats"]["humans"] == 2);
  json again = published();
  again["room_id"] = std::string(32, 'd');
  h.http.answer("POST /v1/rooms", 201, again);
  CHECK(h.poll<EvPublished>().size() == 1);
  // A new room starts in the lobby, so the running state is sent again.
  CHECK(h.http.body("PATCH /v1/rooms/" + std::string(32, 'd')) == json{{"state", "running"}});
  CHECK(h.http.find("GET /v1/rooms/" + std::string(32, 'd') + "/events?after=0") != nullptr);
}

TEST_CASE("room host: changes are sent together, one request at a time, and again after a failure") {
  Host h;
  h.opened();
  h.host.setSeats({4, 1, 2, 1});  // no change
  h.host.poll(h.now);
  CHECK(h.http.find("PATCH") == nullptr);
  h.host.setSeats({4, 2, 2, 0});
  h.host.setRunning(true);
  h.host.poll(h.now);
  CHECK(h.http.body("PATCH") == json::parse(R"({"seats":{"total":4,"humans":2,"cpus":2,"free":0},"state":"running"})"));
  h.host.setSeats({4, 3, 1, 0});
  h.host.poll(h.now);
  h.http.fail("PATCH");
  h.host.poll(h.now);
  CHECK(h.http.find("PATCH") == nullptr);
  h.now += kSecond;
  h.host.poll(h.now);
  CHECK(h.http.body("PATCH")["seats"]["humans"] == 3);
  CHECK(h.http.body("PATCH")["state"] == "running");
  h.http.answer("PATCH", 422, {{"error", "invalid"}, {"field", "seats"}});  // would only be refused again
  h.host.poll(h.now);
  h.now += 60 * kSecond;
  h.host.poll(h.now);
  CHECK(h.http.find("PATCH") == nullptr);
}

TEST_CASE("room host: a refused address is reported and holds nothing else back") {
  Host h;
  h.opened();
  Reachability foreign = kHere;
  foreign.candidates[0].address = ip("198.51.100.9", 4000);
  h.host.setReachability(foreign);
  h.host.setSeats({4, 2, 2, 0});
  h.host.setRunning(true);
  h.host.poll(h.now);
  CHECK(h.http.body("PATCH")["candidates"][0]["ip"] == "198.51.100.9");
  h.http.answer("PATCH", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
  CHECK(h.poll<EvAddressRefused>().size() == 1);
  h.host.poll(h.now);
  CHECK(h.http.body("PATCH") == json::parse(R"({"seats":{"total":4,"humans":2,"cpus":2,"free":0},"state":"running"})"));
  h.http.answer("PATCH", 204);
  CHECK(h.poll<EvAddressRefused>().empty());
  h.host.poll(h.now);
  CHECK(h.http.find("PATCH") == nullptr);

  SUBCASE("a lost room comes back with the address that worked") {
    h.now += 10 * kSecond;
    h.http.answer("GET", 404, {{"error", "no_such_room"}});
    h.host.poll(h.now);
    h.host.poll(h.now);
    CHECK(h.http.body("POST /v1/rooms")["candidates"][0]["ip"] == "192.0.2.1");
  }
  SUBCASE("the same address can be tried again") {
    h.host.setReachability(foreign);
    h.host.poll(h.now);
    CHECK(h.http.body("PATCH")["candidates"][0]["ip"] == "198.51.100.9");
    h.host.setReachability(kHere);  // corrected before the answer: that one is sent
    h.http.answer("PATCH", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
    h.host.poll(h.now);
    h.host.poll(h.now);
    CHECK(h.http.body("PATCH")["candidates"][0]["ip"] == "192.0.2.1");
  }
  SUBCASE("a first room is not published") {
    Host other;
    other.host.open(description(), {4, 1, 2, 1}, foreign);
    other.host.poll(other.now);
    other.http.answer("POST", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
    const auto e = other.poll<EvPublishFailed>();
    REQUIRE(e.size() == 1);
    CHECK(e[0].error.kind == RoomError::Kind::address_not_yours);
    other.now += 100 * kSecond;
    other.host.poll(other.now);
    CHECK(other.http.open.empty());
  }
}

TEST_CASE("room host: a candidate change that did not get through is sent again") {
  Host h;
  h.opened();
  Reachability moved = kHere;
  moved.candidates[0].address = ip("192.0.2.1", 4001);
  h.host.setReachability(moved);
  h.host.poll(h.now);
  std::uint64_t wait = kSecond;
  SUBCASE("no answer") { h.http.fail("PATCH"); }
  SUBCASE("rate limited") {
    h.http.answer("PATCH", 429, {{"error", "rate_limited"}}, 30);
    wait = 30 * kSecond;
  }
  h.host.poll(h.now);
  h.now += wait - 1;
  h.host.poll(h.now);
  CHECK(h.http.find("PATCH") == nullptr);
  h.now += 1;
  h.host.poll(h.now);
  CHECK(h.http.body("PATCH")["candidates"][0]["port"] == 4001);
  h.http.answer("PATCH", 204);
  h.host.poll(h.now);
  // From here on these are the ones that worked: a refused change goes back to them.
  h.host.setReachability({NatMapping::unknown, {{CandidateKind::manual, ip("198.51.100.9", 1)}}});
  h.host.poll(h.now);
  h.http.answer("PATCH", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
  CHECK(h.poll<EvAddressRefused>().size() == 1);
  h.now += 4 * kSecond;
  h.http.answer("GET", 404, {{"error", "no_such_room"}});
  h.host.poll(h.now);
  h.host.poll(h.now);
  CHECK(h.http.body("POST /v1/rooms")["candidates"][0]["port"] == 4001);
}

TEST_CASE("room host: a token the service no longer accepts is a lost room") {
  Host h;
  h.opened();
  h.now += 10 * kSecond;
  h.http.answer("GET", 403, {{"error", "forbidden"}});
  h.host.poll(h.now);
  h.host.poll(h.now);
  REQUIRE(h.http.find("POST /v1/rooms") != nullptr);
  SUBCASE("published again") {
    h.http.answer("POST", 201, published());
    CHECK(h.poll<EvPublished>().size() == 1);
  }
  SUBCASE("a refusal that will not pass ends it") {
    h.http.answer("POST", 422, {{"error", "name_rejected"}, {"field", "name"}});
    CHECK(h.poll<EvPublishFailed>().size() == 1);
    h.now += 100 * kSecond;
    h.host.poll(h.now);
    CHECK(h.http.open.empty());
  }
}

TEST_CASE("room host: a refusal stops it, an unreachable service does not") {
  Host h;
  h.host.open(description(), {4, 1, 2, 1}, kHere);
  std::uint64_t waited = 0;
  std::vector<std::uint64_t> waits;
  h.host.poll(h.now);
  for (int i = 0; i < 6; ++i) {
    h.http.fail("POST");
    const auto e = h.poll<EvServiceReachable>();
    CHECK(e.size() == (i == 0 ? 1u : 0u));  // said once
    waited = 0;
    while (h.http.open.empty() && waited < 60) {
      h.now += kSecond;
      ++waited;
      h.host.poll(h.now);
    }
    waits.push_back(waited);
  }
  CHECK(waits == std::vector<std::uint64_t>{1, 2, 4, 8, 15, 15});
  h.http.answer("POST", 422, {{"error", "name_rejected"}, {"field", "name"}});
  const auto events = h.host.poll(h.now);
  REQUIRE(events.size() == 2);
  CHECK(std::get<EvServiceReachable>(events[0]).reachable);
  const RoomError& e = std::get<EvPublishFailed>(events[1]).error;
  CHECK(e.kind == RoomError::Kind::refused);
  CHECK(e.code == "name_rejected");
  CHECK(e.field == "name");
  h.now += 100 * kSecond;
  h.host.poll(h.now);
  CHECK(h.http.open.empty());
}

TEST_CASE("room host: rate limited while publishing again waits as long as the service says") {
  Host h;
  h.opened();
  h.now += 10 * kSecond;
  h.http.answer("GET", 404, {{"error", "no_such_room"}});
  h.host.poll(h.now);
  h.host.poll(h.now);
  std::uint32_t asked = 40, waited = 40;
  SUBCASE("as asked") {}
  SUBCASE("but never more than an hour") {
    asked = 1'000'000;
    waited = 3600;
  }
  h.http.answer("POST", 429, {{"error", "rate_limited"}}, asked);
  CHECK(h.poll<EvPublishFailed>().empty());
  h.now += (waited - 1) * kSecond;
  h.host.poll(h.now);
  CHECK(h.http.open.empty());
  h.now += kSecond;
  h.host.poll(h.now);
  CHECK(h.http.find("POST") != nullptr);
}

TEST_CASE("room host: an events request that never answers is given up and repeated") {
  Host h;
  h.opened();
  const auto first = h.http.open.at(0).id;
  h.now += 34 * kSecond;
  h.host.poll(h.now);
  CHECK(h.http.open.at(0).id == first);
  h.now += kSecond;
  const auto e = h.poll<EvServiceReachable>();
  REQUIRE(e.size() == 1);
  CHECK_FALSE(e[0].reachable);
  CHECK(h.http.open.empty());
  h.now += kSecond;
  h.host.poll(h.now);
  CHECK(h.http.open.size() == 1);
}

TEST_CASE("room host: close removes the room and does not wait for long") {
  Host h;
  h.opened();
  h.host.close();
  h.host.poll(h.now);
  REQUIRE(h.http.open.size() == 1);
  CHECK(h.http.find("DELETE /v1/rooms/" + kRoomId)->request.bearer == kToken);
  SUBCASE("answered") { h.http.answer("DELETE", 204); }
  SUBCASE("no answer") { h.now += 3 * kSecond; }
  h.host.poll(h.now);
  CHECK(h.host.closed());
  CHECK(h.http.open.empty());
}

TEST_CASE("room host: closing while a publish request is on its way still removes the room") {
  Host h;
  h.host.open(description(), {4, 1, 2, 1}, kHere);
  SUBCASE("before it was sent") {
    h.host.close();
    h.host.poll(h.now);
    CHECK(h.host.closed());
    CHECK(h.http.next == 1);
  }
  SUBCASE("answered") {
    h.host.poll(h.now);
    h.host.close();
    h.now += 2 * kSecond;
    h.host.poll(h.now);
    CHECK_FALSE(h.host.closed());
    h.http.answer("POST /v1/rooms", 201, published());
    CHECK(h.host.poll(h.now).empty());  // not announced
    CHECK_FALSE(h.host.closed());
    CHECK(h.http.find("DELETE /v1/rooms/" + kRoomId)->request.bearer == kToken);
    CHECK(h.http.open.size() == 1);
    h.http.answer("DELETE", 204);
    h.host.poll(h.now);
    CHECK(h.host.closed());
  }
  SUBCASE("refused") {
    h.host.poll(h.now);
    h.host.close();
    h.http.answer("POST /v1/rooms", 429, {{"error", "rate_limited"}}, 60);
    CHECK(h.host.poll(h.now).empty());
    CHECK(h.host.closed());
  }
  SUBCASE("no answer") {
    h.host.poll(h.now);
    h.host.close();
    h.host.poll(h.now);
    h.now += 3 * kSecond - 1;
    h.host.poll(h.now);
    CHECK_FALSE(h.host.closed());
    h.now += 1;
    h.host.poll(h.now);
    CHECK(h.host.closed());
    CHECK(h.http.open.empty());
  }
}

TEST_CASE("room host: opening another room first removes the one before") {
  RoomDescription other = description();
  other.name = "Saturday";
  for (const std::string before : {"published", "being published", "being closed"}) {
    for (const bool answered : {true, false}) {
      CAPTURE(before);
      CAPTURE(answered);
      Host h;
      if (before == "being published") {
        h.host.open(description(), {4, 1, 2, 1}, kHere);
        h.host.poll(h.now);
      } else {
        h.opened();
        h.host.setRunning(true);
      }
      if (before == "being closed") {
        h.host.close();
        h.host.poll(h.now);
      }
      h.host.open(other, {4, 1, 0, 3}, kHere);
      CHECK(h.host.poll(h.now).empty());
      REQUIRE(h.http.open.size() == 1);
      if (before == "being published") {
        h.http.answer("POST /v1/rooms", 201, published());
        CHECK(h.host.poll(h.now).empty());
        REQUIRE(h.http.open.size() == 1);
      }
      CHECK(h.http.find("DELETE /v1/rooms/" + kRoomId)->request.bearer == kToken);
      if (answered) h.http.answer("DELETE", 204);
      else h.now += 3 * kSecond;
      h.host.poll(h.now);
      REQUIRE(h.http.open.size() == 1);
      CHECK(h.http.body("POST /v1/rooms")["name"] == "Saturday");
      h.http.answer("POST /v1/rooms", 201, published());
      CHECK(h.poll<EvPublished>().size() == 1);
      CHECK(h.http.find("PATCH") == nullptr);  // the new room is in the lobby, whatever the old one was
      CHECK_FALSE(h.host.closed());
    }
  }
}

TEST_CASE("room host: the password is sent as a salt and a verifier only") {
  Host h;
  RoomDescription d = description();
  d.password = "open sesame";
  h.host.open(d, {4, 1, 2, 1}, kHere);
  h.host.poll(h.now);
  const json b = h.http.body("POST");
  CHECK(b.dump().find("sesame") == std::string::npos);
  const std::string salt = b["password"]["salt"];
  REQUIRE(salt.size() == 32);
  PasswordSalt raw{};
  for (std::size_t i = 0; i < 16; ++i) raw[i] = static_cast<std::uint8_t>(std::stoi(salt.substr(2 * i, 2), nullptr, 16));
  std::string expected;
  for (const auto v : passwordVerifier(raw, "open sesame")) {
    char two[3];
    std::snprintf(two, sizeof two, "%02x", static_cast<unsigned>(v));
    expected += two;
  }
  CHECK(b["password"]["verifier"] == expected);
}

TEST_CASE("room browser: password verifier is BLAKE2b-256 of the salt, then the password") {
  // Python: hashlib.blake2b(bytes(range(16)) + b"caf\xc3\xa9", digest_size=32).hexdigest()
  PasswordSalt salt{};
  for (std::size_t i = 0; i < salt.size(); ++i) salt[i] = static_cast<std::uint8_t>(i);
  const auto v = passwordVerifier(salt, "caf\xC3\xA9");
  std::string got;
  for (const auto b : v) {
    char two[3];
    std::snprintf(two, sizeof two, "%02x", static_cast<unsigned>(b));
    got += two;
  }
  CHECK(got == "113c0c9fbaae2a543052c4efdaf0718207006c2819edb228e96bfbfc84062ed5");
}

TEST_CASE("room browser: lists rooms and says which field keeps a player out") {
  Browser b;
  b.browser.list({"mp4", "eu", "1.0+a b"});
  b.browser.poll(b.now);
  REQUIRE(b.http.open.size() == 1);
  CHECK(b.http.open[0].request.target == "/v1/rooms?title=mp4&region=eu&app_version=1.0%2Ba%20b");
  CHECK(b.http.open[0].request.max_body == 65'536);
  json locked = listed();
  locked["password_required"] = true;
  locked["password_salt"] = std::string(32, '7');
  locked["module_sha256"] = std::string(64, '3');
  b.http.answer("GET", 200, {{"rooms", {listed(), locked}}, {"truncated", true}});
  const auto r = b.result();
  const auto& list = std::get<RoomList>(r);
  REQUIRE(list.rooms.size() == 2);
  CHECK(list.truncated);
  CHECK(list.rooms[0].name == "Friday");
  CHECK(list.rooms[0].seats == RoomSeats{4, 1, 2, 1});
  CHECK_FALSE(list.rooms[0].password_salt);
  CHECK(list.rooms[1].password_salt->at(0) == 0x77);
  CHECK_FALSE(firstDifference(identity(), list.rooms[0].identity));
  CHECK(firstDifference(identity(), list.rooms[1].identity) == IdentityField::module);
  RoomIdentity other = list.rooms[1].identity;
  other.build_id = "mp4-0000000000000000";
  CHECK(firstDifference(identity(), other) == IdentityField::build_id);
  other.protocol_version = "1.1";
  CHECK(firstDifference(identity(), other) == IdentityField::protocol_version);
}

TEST_CASE("room browser: an answer that breaks the format is an error, never data") {
  const auto broken = [](auto change) {
    json r = listed();
    change(r);
    return json{{"api_version", 1}, {"rooms", {listed(), r}}, {"truncated", false}}.dump();
  };
  json many = {{"api_version", 1}, {"rooms", json::array()}, {"truncated", false}};
  for (int i = 0; i < 51; ++i) many["rooms"].push_back(listed());
  const std::vector<std::string> bodies = {
      "", "null", "[]", "{", "{}", R"({"api_version":2,"rooms":[],"truncated":false})", R"({"api_version":1,"rooms":[]})",
      R"({"api_version":1,"rooms":{},"truncated":false})", R"({"api_version":1,"rooms":[1],"truncated":false})", many.dump(),
      std::string(20'000, '['),
      broken([](json& r) { r.erase("module_sha256"); }), broken([](json& r) { r["room_id"] = "../x"; }),
      broken([](json& r) { r["name"] = std::string(129, 'x'); }), broken([](json& r) { r["name"] = "a\nb"; }),
      broken([](json& r) { r["name"] = "a\xC2\x9B" "b"; }),          // U+009B, a C1 control
      broken([](json& r) { r["name"] = "a\xE2\x80\xAE" "b"; }),      // U+202E, right-to-left override
      broken([](json& r) { r["name"] = "a\xE2\x81\xA6" "b"; }),      // U+2066, left-to-right isolate
      broken([](json& r) { r["name"] = "a\xE2\x80\x8B" "b"; }),      // U+200B, zero-width space
      broken([](json& r) { r["name"] = "a\xF3\xA0\x81\x81" "b"; }),  // U+E0041, a tag
      broken([](json& r) { r["ruleset_summary"]["preset"] = "\xE2\x80\xAE"; }),
      broken([](json& r) { r["ruleset_summary"]["options"][0] = "\xE2\x80\xAE"; }),
      broken([](json& r) { r["seats"]["free"] = 9; }), broken([](json& r) { r["seats"]["free"] = -1; }),
      broken([](json& r) { r["seats"]["free"] = 18'446'744'073'709'551'615u; }), broken([](json& r) { r["seats"] = 4; }),
      broken([](json& r) { r["age_s"] = 1.5; }), broken([](json& r) { r["password_required"] = true; }),
      broken([](json& r) { r["ruleset_summary"]["options"] = json::array_t(9, "x"); }),
  };
  for (const auto& body : bodies) {
    CAPTURE(body.substr(0, 200));
    Browser b;
    b.browser.list({});
    b.browser.poll(b.now);
    b.http.answer("GET", HttpResponse{HttpResponse::Failure::none, 200, body, 0});
    const auto r = b.result();
    REQUIRE(std::holds_alternative<RoomError>(r));
    CHECK(std::get<RoomError>(r).kind == RoomError::Kind::bad_answer);
  }
}

TEST_CASE("room browser: kinds of failure") {
  struct Case {
    HttpResponse response;
    RoomError::Kind kind;
    std::string code;
  };
  using F = HttpResponse::Failure;
  const std::vector<Case> cases = {
      {{F::unreachable, 0, "", 0}, RoomError::Kind::unreachable, ""},
      {{F::too_large, 200, "", 0}, RoomError::Kind::bad_answer, ""},
      {{F::none, 404, R"({"api_version":1,"error":"no_such_room"})", 0}, RoomError::Kind::refused, "no_such_room"},
      {{F::none, 404, "<html>", 0}, RoomError::Kind::bad_answer, ""},
      {{F::none, 404, R"({"api_version":1,"error":"<b>"})", 0}, RoomError::Kind::bad_answer, ""},
      {{F::none, 302, "", 0}, RoomError::Kind::bad_answer, ""},
      {{F::none, 503, "<html>", 0}, RoomError::Kind::unreachable, ""},
      {{F::none, 503, R"({"api_version":1,"error":"unavailable"})", 0}, RoomError::Kind::unreachable, ""},
      {{F::none, 503, R"({"api_version":1,"error":"service_full"})", 0}, RoomError::Kind::refused, "service_full"},
  };
  for (const auto& c : cases) {
    Browser b;
    b.browser.lookUp("abcd efgh");
    b.browser.poll(b.now);
    b.http.answer("GET /v1/invites/abcdefgh", c.response);
    const auto r = b.result();
    CHECK(std::get<RoomError>(r).kind == c.kind);
    CHECK(std::get<RoomError>(r).code == c.code);
  }
  for (const char* typed : {"", " ", "ABCD/EFG", "?x=1", "ABCD-EFGHJ", "..%2f"}) {
    Browser b;  // never becomes part of a URL
    b.browser.lookUp(typed);
    CHECK(std::get<RoomError>(b.result()).code == "no_such_room");
    CHECK(b.http.open.empty());
  }
  Browser b;
  const auto id = b.browser.list({});
  b.browser.list({});
  b.browser.poll(b.now);
  b.browser.cancel(id);
  CHECK(b.http.open.size() == 1);
  b.now += 10 * kSecond;
  CHECK(std::get<RoomError>(b.result()).kind == RoomError::Kind::unreachable);
  CHECK(b.http.open.empty());
}

TEST_CASE("room browser: join and report") {
  Browser b;
  PasswordVerifier v{};
  v.fill(0x11);
  b.browser.join(kRoomId, kHere, v);
  b.browser.poll(b.now);
  const json sent = b.http.body("POST /v1/join");
  CHECK(sent["room_id"] == kRoomId);
  CHECK(sent["verifier"] == std::string(64, '1'));
  b.http.answer("POST /v1/join", 200, {{"join_id", std::string(16, 'c')}, {"host_key", std::string(64, 'd')},
      {"punch_token", std::string(32, 'e')}, {"candidates", {{{"kind", "manual"}, {"ip", "198.51.100.2"}, {"port", 5}}}}});
  const auto r = b.result();
  const auto& grant = std::get<JoinGrant>(r);
  CHECK(grant.host_key[31] == 0xDD);
  CHECK(grant.candidates == std::vector<Candidate>{{CandidateKind::manual, ip("198.51.100.2", 5)}});

  b.browser.report(kRoomId, RoomBrowser::ReportReason::cheating);
  b.browser.poll(b.now);
  CHECK(b.http.body("POST /v1/rooms/" + kRoomId + "/report") == json{{"reason", "cheating"}});
  b.http.answer("POST", 204);
  CHECK(std::holds_alternative<ReportSent>(b.result()));
}

TEST_CASE("room browser: a host's candidates follow the service's address rule") {
  struct Case {
    const char *kind, *ip;
    int port;
    bool ok;
  };
  const std::vector<Case> cases = {
      {"manual", "192.0.2.1", 1, true},         {"lan", "192.168.1.1", 1, true},
      {"lan", "fe80::1", 1, true},              {"server_reflexive", "2001:db8::1", 1, true},
      {"manual", "192.168.1.1", 1, false},      {"server_reflexive", "127.0.0.1", 1, false},
      {"upnp", "fe80::1", 1, false},            {"lan", "192.0.2.1", 1, false},
      {"lan", "2001:db8::1", 1, false},         {"manual", "192.0.2.1", 0, false},
      {"manual", "192.0.2.1", 65536, false},    {"manual", "239.255.255.250", 1, false},
      {"lan", "255.255.255.255", 1, false},     {"manual", "0.0.0.0", 1, false},
      {"manual", "::ffff:c000:201", 1, false},  {"relay", "192.0.2.1", 1, false},
  };
  for (const Case& c : cases) {
    CAPTURE(c.kind);
    CAPTURE(c.ip);
    CAPTURE(c.port);
    Browser b;
    b.browser.join(kRoomId, kHere);
    b.browser.poll(b.now);
    b.http.answer("POST /v1/join", 200, {{"join_id", std::string(16, 'c')}, {"host_key", std::string(64, 'd')},
        {"punch_token", std::string(32, 'e')}, {"candidates", {{{"kind", c.kind}, {"ip", c.ip}, {"port", c.port}}}}});
    CHECK(std::holds_alternative<JoinGrant>(b.result()) == c.ok);
  }
}

TEST_CASE("room client: picks the address family its candidates need, and attests the other") {
  FakeHttp http;
  const auto lookup = [](std::vector<NetAddress> found) {
    return [found](const std::string&, std::uint16_t) { return found; };
  };
  const NetAddress four = ip("203.0.113.9", 443);
  const NetAddress six = ip("2001:db8::9", 443);
  const Candidate mine4{CandidateKind::server_reflexive, ip("192.0.2.1", 1)};
  const Candidate mine6{CandidateKind::server_reflexive, ip("2001:db8:1::1", 2)};
  // Until a request goes out: the lookup runs on its own thread.
  const auto sent = [&](RoomBrowser& b, std::uint64_t now) {
    for (int i = 0; i < 2000 && http.open.empty(); ++i) {
      b.poll(now);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(http.open.size() == 1);
    return http.open[0].request;
  };

  SUBCASE("both families") {
    RoomBrowser b(RoomService{&http, {true, "rooms.example", 443}, lookup({six, four})});
    b.join(kRoomId, {NatMapping::unknown, {mine4, mine6}});
    const HttpRequest attest = sent(b, kSecond);
    CHECK(attest.target == "/v1/attest");
    CHECK(attest.connect_to == six);
    SUBCASE("attested") {
      http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
      CHECK(json::parse(sent(b, kSecond).body)["attest_tokens"] == json::array({std::string(64, 'f')}));
    }
    SUBCASE("refused") {
      http.answer("POST /v1/attest", 429, {{"error", "rate_limited"}}, 60);
      CHECK_FALSE(json::parse(sent(b, kSecond).body).contains("attest_tokens"));
    }
    SUBCASE("no answer") {
      b.poll(kSecond);  // the 4 s start here
      b.poll(5 * kSecond);
      CHECK_FALSE(json::parse(sent(b, 5 * kSecond).body).contains("attest_tokens"));
    }
    CHECK(http.open[0].request.target == "/v1/join");
    CHECK(http.open[0].request.connect_to == four);
  }
  SUBCASE("a manual candidate of the other family") {
    RoomBrowser b(RoomService{&http, {true, "rooms.example", 443}, lookup({six, four})});
    const Candidate typed6{CandidateKind::manual, ip("2001:db8:1::1", 7)};
    b.join(kRoomId, {NatMapping::unknown, {mine4, typed6}});
    CHECK(sent(b, kSecond).connect_to == six);
    SUBCASE("attested") {
      http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
      const HttpRequest join = sent(b, kSecond);
      CHECK(join.connect_to == four);
      CHECK(json::parse(join.body)["attest_tokens"] == json::array({std::string(64, 'f')}));
    }
    SUBCASE("no way out over IPv6: the service says whose address it is not") {
      http.fail("POST /v1/attest");
      CHECK_FALSE(json::parse(sent(b, kSecond).body).contains("attest_tokens"));
      http.answer("POST /v1/join", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
      const auto r = b.poll(kSecond);
      REQUIRE(r.size() == 1);
      CHECK(std::get<RoomError>(r[0].value).kind == RoomError::Kind::address_not_yours);
    }
    SUBCASE("too many requests is not a wrong address") {
      http.answer("POST /v1/attest", 429, {{"error", "rate_limited"}}, 60);
      const auto r = b.poll(kSecond);
      REQUIRE(r.size() == 1);
      CHECK(std::get<RoomError>(r[0].value).code == "rate_limited");
      CHECK(std::get<RoomError>(r[0].value).retry_after_s == 60);
      CHECK(http.open.empty());
    }
  }
  SUBCASE("one manual candidate goes out over its own family") {
    RoomBrowser b(RoomService{&http, {true, "rooms.example", 443}, lookup({four, six})});
    b.join(kRoomId, {NatMapping::unknown, {{CandidateKind::manual, ip("2001:db8:1::1", 7)}}});
    CHECK(sent(b, kSecond).target == "/v1/join");
    CHECK(http.open[0].request.connect_to == six);
  }
  SUBCASE("one family") {
    RoomBrowser b(RoomService{&http, {true, "rooms.example", 443}, lookup({four, six})});
    b.join(kRoomId, {NatMapping::unknown, {mine6}});
    const HttpRequest join = sent(b, kSecond);
    CHECK(join.target == "/v1/join");
    CHECK(join.connect_to == six);
  }
  SUBCASE("the service has only the other one, or is not found") {
    std::vector<NetAddress> found;
    SUBCASE("other") { found = {four}; }
    SUBCASE("none") {}
    RoomBrowser b(RoomService{&http, {true, "rooms.example", 443}, lookup(found)});
    b.join(kRoomId, {NatMapping::unknown, {mine6}});
    const HttpRequest join = sent(b, kSecond);
    CHECK(join.target == "/v1/join");
    CHECK_FALSE(join.connect_to);
  }
}

TEST_CASE("room client: goes on to the next address, then the other family, then the system's choice") {
  FakeHttp http;
  const NetAddress four[] = {ip("203.0.113.8", 443), ip("203.0.113.9", 443), ip("203.0.113.10", 443)};
  const NetAddress six[] = {ip("2001:db8::8", 443), ip("2001:db8::9", 443)};
  const std::vector<NetAddress> found{six[0], four[0], four[1], six[1], four[2]};
  const RoomService service{&http, {true, "rooms.example", 443}, [&](const std::string&, std::uint16_t) { return found; }};
  const Candidate mine4{CandidateKind::server_reflexive, ip("192.0.2.1", 1)};
  const Candidate mine6{CandidateKind::server_reflexive, ip("2001:db8:1::1", 2)};
  RoomBrowser browser(service);
  std::optional<RoomBrowser::Result> got;
  // The request that is on its way now; the lookup runs on its own thread.
  const auto next = [&] {
    for (int i = 0; i < 2000 && http.open.empty(); ++i) {
      auto r = browser.poll(kSecond);
      if (!r.empty()) got = r[0];
      if (got) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return http.open.empty() ? HttpRequest{} : http.open[0].request;
  };
  using To = std::vector<std::optional<NetAddress>>;

  SUBCASE("IPv4 first") {
    browser.join(kRoomId, {NatMapping::unknown, {mine4}});
    To tried;
    while (next().target == "/v1/join") {
      tried.push_back(http.open[0].request.connect_to);
      http.fail("POST /v1/join");
    }
    CHECK(tried == To{four[0], four[1], six[0], six[1], std::nullopt});
    CHECK(std::get<RoomError>(got->value).kind == RoomError::Kind::unreachable);
  }
  SUBCASE("IPv6 first") {
    browser.join(kRoomId, {NatMapping::unknown, {mine6}});
    To tried;
    while (next().target == "/v1/join") {
      tried.push_back(http.open[0].request.connect_to);
      http.fail("POST /v1/join");
    }
    CHECK(tried == To{six[0], six[1], four[0], four[1], std::nullopt});
  }
  SUBCASE("the token for the other family is kept") {
    browser.join(kRoomId, {NatMapping::unknown, {mine4, mine6}});
    CHECK(next().target == "/v1/attest");
    CHECK(http.open[0].request.connect_to == six[0]);
    http.fail("POST /v1/attest");
    CHECK(next().target == "/v1/attest");
    CHECK(http.open[0].request.connect_to == six[1]);
    http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
    for (const auto& to : {four[0], four[1], six[0]}) {
      CHECK(next().connect_to == to);
      CHECK(http.body("POST /v1/join")["attest_tokens"] == json::array({std::string(64, 'f')}));
      if (to != six[0]) http.fail("POST /v1/join");
    }
    // Over IPv6 the service cannot know the IPv4 address: that does not make it a wrong one.
    http.answer("POST /v1/join", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
    next();
    REQUIRE(got);
    CHECK(std::get<RoomError>(got->value).kind == RoomError::Kind::unreachable);
  }
  SUBCASE("a request the service may have acted on is not repeated") {
    browser.join(kRoomId, {NatMapping::unknown, {mine4}});
    next();
    http.answer("POST /v1/join", HttpResponse{HttpResponse::Failure::cut_off, 0, {}, 0});
    CHECK(next().target.empty());
    REQUIRE(got);
    CHECK(std::get<RoomError>(got->value).kind == RoomError::Kind::unreachable);
  }
  SUBCASE("a room published over the other family offers its candidates again") {
    RoomHost host(service);
    std::uint64_t now = kSecond;
    host.open(description(), {4, 1, 2, 1}, {NatMapping::unknown, {mine4}});
    const auto until = [&](const char* start) {
      for (int i = 0; i < 2000 && http.find(start) == nullptr; ++i) {
        host.poll(now);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      REQUIRE(http.find(start) != nullptr);
      return http.find(start)->request.connect_to;
    };
    for (const auto& to : {four[0], four[1]}) {
      CHECK(until("POST /v1/rooms") == to);
      http.fail("POST /v1/rooms");
    }
    CHECK(until("POST /v1/rooms") == six[0]);
    http.answer("POST /v1/rooms", 201, published());
    host.poll(now);
    now += 15 * kSecond - 1;
    host.poll(now);
    CHECK(http.find("PATCH") == nullptr);
    now += 1;
    CHECK(until("PATCH") == four[0]);
    CHECK(http.body("PATCH")["candidates"].size() == 1);
    // Again over IPv6 only: once more after another 15 s.
    http.fail("PATCH");
    CHECK(until("PATCH") == four[1]);
    http.fail("PATCH");
    CHECK(until("PATCH") == six[0]);
    http.answer("PATCH", 204);
    host.poll(now);
    now += 15 * kSecond - 1;
    host.poll(now);
    CHECK(http.find("PATCH") == nullptr);
    now += 1;
    CHECK(until("PATCH") == four[0]);
    CHECK(http.body("PATCH")["candidates"].size() == 1);
    http.answer("PATCH", 204);
    host.poll(now);
    for (int i = 0; i < 2; ++i) {  // (an events request lasts 35 s)
      now += 15 * kSecond;
      host.poll(now);
      CHECK(http.find("PATCH") == nullptr);
    }
  }
}

TEST_CASE("room host: candidates that cannot be vouched for now do not hold seats and state back") {
  FakeHttp http;
  const NetAddress four = ip("203.0.113.8", 443), six = ip("2001:db8::8", 443);
  const RoomService service{&http, {true, "rooms.example", 443}, [&](const std::string&, std::uint16_t) {
    return std::vector<NetAddress>{four, six};
  }};
  RoomHost host(service);
  std::uint64_t now = kSecond;
  // Polls until a request that starts like this is on its way; the lookup runs on its own thread.
  const auto until = [&](const char* start) {
    for (int i = 0; i < 2000 && http.find(start) == nullptr; ++i) {
      host.poll(now);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(http.find(start) != nullptr);
    return http.find(start)->request.connect_to;
  };
  const auto none = [&] {
    host.poll(now);
    return http.find("PATCH") == nullptr && http.find("POST") == nullptr;
  };
  host.open(description(), {4, 1, 2, 1}, {});
  until("POST /v1/rooms");
  http.answer("POST /v1/rooms", 201, published());
  host.poll(now);
  Reachability moved{NatMapping::unknown, {{CandidateKind::manual, ip("192.0.2.1", 7)}}};

  // Offers the candidates and sees that nobody can vouch for them.
  std::function<void()> offer = [&] {
    CHECK(until("PATCH") == four);
    http.fail("PATCH");
    CHECK(until("PATCH") == six);
    CHECK(http.body("PATCH").contains("candidates"));
    http.answer("PATCH", 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
  };
  SUBCASE("the service is only reached over the other family") {}
  SUBCASE("attesting gets no answer") {
    moved.candidates.push_back({CandidateKind::manual, ip("2001:db8:1::1", 7)});
    offer = [&] {
      CHECK(until("POST /v1/attest") == six);
      host.poll(now);
      now += 4 * kSecond;
    };
  }
  host.setReachability(moved);
  host.setSeats({4, 2, 2, 0});
  host.setRunning(true);
  offer();
  for (const auto& e : host.poll(now)) CHECK_FALSE(std::holds_alternative<EvAddressRefused>(e));
  const std::uint64_t refused = now;
  until("PATCH");  // at once
  CHECK(http.body("PATCH") == json::parse(R"({"seats":{"total":4,"humans":2,"cpus":2,"free":0},"state":"running"})"));
  http.answer("PATCH", 204);
  host.setSeats({4, 3, 1, 0});
  until("PATCH");  // and what changes in the meantime too
  CHECK_FALSE(http.body("PATCH").contains("candidates"));
  http.answer("PATCH", 204);
  CHECK(none());
  now = refused + 15 * kSecond - 1;
  CHECK(none());
  now += 1;
  offer();
  CHECK(none());  // nothing else to send
  now += 15 * kSecond;
  host.poll(now);
  offer();
}

TEST_CASE("room host: a candidate dropped because attesting got no answer is offered again") {
  FakeHttp http;
  const NetAddress four = ip("203.0.113.8", 443), six = ip("2001:db8::8", 443);
  RoomHost host(RoomService{&http, {true, "rooms.example", 443}, [&](const std::string&, std::uint16_t) {
    return std::vector<NetAddress>{four, six};
  }});
  std::uint64_t now = kSecond;
  const auto until = [&](const char* start) {  // the lookup runs on its own thread
    for (int i = 0; i < 2000 && http.find(start) == nullptr; ++i) {
      host.poll(now);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(http.find(start) != nullptr);
  };
  host.open(description(), {4, 1, 2, 1}, {NatMapping::unknown, {{CandidateKind::server_reflexive, ip("192.0.2.1", 1)},
                                                                {CandidateKind::server_reflexive, ip("2001:db8:1::1", 2)}}});
  until("POST /v1/attest");
  host.poll(now);
  now += 4 * kSecond;  // as when the system's HTTP client is still starting
  until("POST /v1/rooms");
  CHECK_FALSE(http.body("POST /v1/rooms").contains("attest_tokens"));
  http.answer("POST /v1/rooms", 201, published());
  host.poll(now);
  now += 15 * kSecond - 1;
  host.poll(now);
  CHECK(http.find("POST") == nullptr);
  now += 1;
  until("POST /v1/attest");
  SUBCASE("it works the second time") {
    http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
    until("PATCH");
    CHECK(http.body("PATCH")["candidates"].size() == 2);
    CHECK(http.body("PATCH")["attest_tokens"] == json::array({std::string(64, 'f')}));
    http.answer("PATCH", 204);
    for (int i = 0; i < 30; ++i) {
      host.poll(now);
      CHECK(http.find("POST") == nullptr);
      CHECK(http.find("PATCH") == nullptr);
      now += 10 * kSecond;
    }
  }
  SUBCASE("it never works: 4 offers after 15 s each, then one every 2 minutes") {
    for (const std::uint64_t wait : {15, 15, 15, 120, 120, 120}) {
      http.fail("POST /v1/attest");
      until("PATCH");
      http.answer("PATCH", 204);
      host.poll(now);
      now += wait * kSecond - 1;
      for (int i = 0; i < 20; ++i) {  // time for a lookup
        host.poll(now);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      CHECK(http.find("POST") == nullptr);
      now += 1;
      until("POST /v1/attest");
    }
  }
}

TEST_CASE("room host: a lost room comes back without the candidates nobody can vouch for now") {
  FakeHttp http;
  const NetAddress four = ip("203.0.113.8", 443), six = ip("2001:db8::8", 443);
  RoomHost host(RoomService{&http, {true, "rooms.example", 443}, [&](const std::string&, std::uint16_t) {
    return std::vector<NetAddress>{four, six};
  }});
  std::uint64_t now = kSecond;
  const auto until = [&](const char* start) {  // the lookup runs on its own thread
    for (int i = 0; i < 2000 && http.find(start) == nullptr; ++i) {
      host.poll(now);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(http.find(start) != nullptr);
  };
  host.open(description(), {4, 1, 2, 1}, {});
  until("POST /v1/rooms");
  http.answer("POST /v1/rooms", 201, published());
  host.poll(now);
  Reachability mine{NatMapping::unknown, {{CandidateKind::manual, ip("192.0.2.1", 7)}}};
  json left = json::array();
  bool attests = false;
  SUBCASE("the service is only reached over the other family") {}
  SUBCASE("attesting gets no answer") {
    attests = true;
    mine.candidates.push_back({CandidateKind::manual, ip("2001:db8:1::1", 7)});
    left = json::parse(R"([{"kind":"manual","ip":"192.0.2.1","port":7}])");
  }
  // Offers all of it with this request and sees that nobody can vouch for it.
  const auto offer = [&](const char* request) {
    if (attests) {
      until("POST /v1/attest");
      host.poll(now);
      now += 4 * kSecond;
      return;
    }
    until(request);
    http.fail(request);
    until(request);
    CHECK(http.find(request)->request.connect_to == six);
    http.answer(request, 422, {{"error", "address_not_yours"}, {"field", "candidates"}});
  };
  http.answer("GET", 404, {{"error", "no_such_room"}});
  host.setReachability(mine);
  host.poll(now);
  now += 5 * kSecond;
  offer("POST /v1/rooms");
  for (const auto& e : host.poll(now)) CHECK_FALSE(std::holds_alternative<EvPublishFailed>(e));
  until("POST /v1/rooms");  // at once
  CHECK(http.body("POST /v1/rooms")["candidates"] == left);
  http.answer("POST /v1/rooms", 201, published());
  const auto events = host.poll(now);
  REQUIRE(events.size() == 1);
  CHECK(std::holds_alternative<EvPublished>(events[0]));
  now += 15 * kSecond - 1;
  host.poll(now);
  CHECK(http.find("PATCH") == nullptr);
  CHECK(http.find("POST") == nullptr);
  now += 1;
  if (attests) {
    until("POST /v1/attest");
    http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
  }
  until("PATCH");
  CHECK(http.body("PATCH")["candidates"].size() == mine.candidates.size());
  http.answer("PATCH", 204);
  // Lost once more: all of them are in the first request again.
  http.answer("GET", 404, {{"error", "no_such_room"}});
  host.poll(now);
  now += 5 * kSecond;
  if (attests) {
    until("POST /v1/attest");
    http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
  }
  until("POST /v1/rooms");
  CHECK(http.body("POST /v1/rooms")["candidates"].size() == mine.candidates.size());
}

TEST_CASE("room client: an attest is given 4 s from when it was started") {
  FakeHttp http;
  RoomBrowser b(RoomService{&http, {true, "rooms.example", 443}, [](const std::string&, std::uint16_t) {
    return std::vector<NetAddress>{ip("203.0.113.9", 443), ip("2001:db8::9", 443)};
  }});
  CandidateKind kind = CandidateKind::manual;
  SUBCASE("a manual candidate: trying again will tell") {}
  SUBCASE("a reflexive one is not worth waiting for") { kind = CandidateKind::server_reflexive; }
  b.join(kRoomId, {NatMapping::unknown, {{CandidateKind::server_reflexive, ip("192.0.2.1", 1)}, {kind, ip("2001:db8:1::1", 2)}}});
  for (int i = 0; i < 2000 && http.open.empty(); ++i) {
    b.poll(kSecond);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(http.find("POST /v1/attest") != nullptr);
  // That poll() came back 5 s later.
  CHECK(b.poll(6 * kSecond).empty());
  CHECK(b.poll(10 * kSecond - 1).empty());
  REQUIRE(http.find("POST /v1/attest") != nullptr);
  const auto r = b.poll(10 * kSecond);
  CHECK(http.find("POST /v1/attest") == nullptr);
  if (kind == CandidateKind::manual) {
    REQUIRE(r.size() == 1);
    CHECK(std::get<RoomError>(r[0].value).kind == RoomError::Kind::unreachable);
    CHECK(http.open.empty());
  } else {
    CHECK(r.empty());
    CHECK_FALSE(http.body("POST /v1/join").contains("attest_tokens"));
  }
}

TEST_CASE("room host: IPv6 that swallows everything costs time, not the answer") {
  // Two IPv6 addresses of the service that take 3 s each to fail, after a lookup of 4 s.
  FakeHttp http;
  const NetAddress four = ip("203.0.113.8", 443);
  const NetAddress six[] = {ip("2001:db8::8", 443), ip("2001:db8::9", 443)};
  const auto found = std::make_shared<std::atomic<bool>>(false);  // the lookup thread may outlive this test
  RoomHost host(RoomService{&http, {true, "rooms.example", 443}, [=](const std::string&, std::uint16_t) {
    for (int i = 0; i < 5000 && !*found; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return std::vector<NetAddress>{six[0], six[1], four};
  }});
  std::uint64_t now = kSecond;
  std::vector<RoomHostEvent> events;
  const auto poll = [&] {
    for (auto& e : host.poll(now)) events.push_back(std::move(e));
  };
  const auto until = [&](const char* start) {
    for (int i = 0; i < 2000 && http.find(start) == nullptr; ++i) {
      poll();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(http.find(start) != nullptr);
    return http.find(start)->request.connect_to;
  };
  const auto wait = [&](int seconds) {  // polled all the time, as the app does
    for (int i = 0; i < 2 * seconds; ++i) {
      poll();
      now += kSecond / 2;
    }
  };
  const auto bothFail = [&] {
    poll();
    wait(4);
    *found = true;
    for (const NetAddress& a : six) {
      CHECK(until("POST /v1/attest") == a);
      wait(3);
      REQUIRE(http.find("POST /v1/attest") != nullptr);
      http.fail("POST /v1/attest");
      poll();
    }
  };
  const Reachability mine{NatMapping::unknown, {{CandidateKind::server_reflexive, ip("192.0.2.1", 1)},
                                                {CandidateKind::manual, ip("2001:db8:1::1", 2)}}};
  const json refusal = {{"error", "address_not_yours"}, {"field", "candidates"}};

  SUBCASE("publishing says whose address it is not") {
    host.open(description(), {4, 1, 2, 1}, mine);
    bothFail();
    CHECK(until("POST /v1/rooms") == four);
    CHECK_FALSE(http.body("POST /v1/rooms").contains("attest_tokens"));
    wait(9);  // the request still has its own 10 s
    http.answer("POST /v1/rooms", 422, refusal);
    events.clear();
    poll();
    REQUIRE(events.size() == 1);
    CHECK(std::get<EvPublishFailed>(events[0]).error.kind == RoomError::Kind::address_not_yours);
  }
  SUBCASE("a change says so too, and the rest of it gets through") {
    host.open(description(), {4, 1, 2, 1}, {});
    until("POST /v1/rooms");
    http.answer("POST /v1/rooms", 201, published());
    poll();
    host.setReachability(mine);
    host.setSeats({4, 2, 2, 0});
    bothFail();
    CHECK(until("PATCH") == four);
    CHECK(http.body("PATCH").contains("candidates"));
    http.answer("PATCH", 422, refusal);
    events.clear();
    poll();
    REQUIRE(events.size() == 1);
    CHECK(std::holds_alternative<EvAddressRefused>(events[0]));
    until("PATCH");
    CHECK(http.body("PATCH") == json::parse(R"({"seats":{"total":4,"humans":2,"cpus":2,"free":0}})"));
  }
  SUBCASE("the second address answers after 3 s") {
    *found = true;
    host.open(description(), {4, 1, 2, 1}, mine);
    CHECK(until("POST /v1/attest") == six[0]);
    wait(3);
    http.fail("POST /v1/attest");
    poll();
    CHECK(until("POST /v1/attest") == six[1]);
    wait(3);
    REQUIRE(http.find("POST /v1/attest") != nullptr);
    http.answer("POST /v1/attest", 200, {{"attest_token", std::string(64, 'f')}, {"ttl_s", 60}});
    poll();
    CHECK(until("POST /v1/rooms") == four);
    CHECK(http.body("POST /v1/rooms")["attest_tokens"] == json::array({std::string(64, 'f')}));
  }
}

TEST_CASE("room client: service addresses") {
  const auto a = parseServiceUrl("https://rooms.example/");
  REQUIRE(a);
  CHECK(a->host == "rooms.example");
  CHECK(a->port == 443);
  CHECK(a->tls);
  CHECK(parseServiceUrl("https://[2001:db8::1]:8443")->port == 8443);
  CHECK(parseServiceUrl("https://[2001:db8::1]")->host == "2001:db8::1");
  CHECK(parseServiceUrl("http://127.0.0.1:8080", true)->port == 8080);
  for (const char* bad : {"", "rooms.example", "http://rooms.example", "https://", "https://a/b", "https://a?b", "https://u@a",
                          "https://a:0", "https://a:70000", "https://a b", "ftp://a"}) {
    CAPTURE(bad);
    CHECK_FALSE(parseServiceUrl(bad));
  }
}
