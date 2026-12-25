// What the HTTP conformance suite (server/tests/conformance) cannot reach: internal bounds, a
// request with a body where HTTP clients send none, and a full service. The API's behaviour is
// tested there, against both implementations.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "mpt/server/room_service.h"
#include "seeded_random.h"

using namespace mpt::server;
using nlohmann::json;

namespace {

mpt::net::NetAddress ip(std::uint32_t n) {  // 2001:db8:<n>::1: any number of distinct sources
  mpt::net::NetAddress a;
  a.family = mpt::net::NetAddress::Family::ipv6;
  a.ip = {0x20, 0x01, 0x0D, 0xB8, static_cast<std::uint8_t>(n >> 24), static_cast<std::uint8_t>(n >> 16),
          static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n)};
  a.ip[15] = 1;
  return a;
}

struct Api {
  RoomService service{test::SeededRandom(5)};
  std::int64_t now = 1'000'000;

  ApiResponse send(std::string_view method, const std::string& path, const mpt::net::NetAddress& from,
                   const std::string& body = {}, const std::string& token = {}, std::int64_t poll = 0) {
    const std::string authorization = "Bearer " + token;
    ApiRequest r;
    r.method = method;
    r.path = path;
    r.content_type = "application/json";
    r.authorization = authorization;
    r.body = body;
    r.source = from;
    r.poll = poll;
    return service.handle(r, now);
  }
  json publish(std::uint32_t from) {
    const std::string h(64, 'a');
    const json b = {{"name", "x"}, {"visibility", "public"}, {"title", "mp4"},
                    {"ruleset_summary", {{"preset", "x"}, {"options", json::array()}}},
                    {"seats", {{"total", 4}, {"humans", 1}, {"cpus", 0}, {"free", 3}}},
                    {"app_version", "1"}, {"protocol_version", "1.0"}, {"platform", "p"}, {"dump_sha256", h},
                    {"build_id", "mp4-0123456789abcdef"}, {"module_sha256", h}, {"region", "eu"}, {"nat", "unknown"}, {"host_key", h},
                    {"password", nullptr}, {"candidates", json::array()}};
    const auto r = send("POST", "/v1/rooms", ip(from), b.dump());
    json out = json::parse(r.body);
    out["status"] = r.status;
    return out;
  }
};

}  // namespace

TEST_CASE("service: full at 1000 rooms, and free again when they expire") {
  Api api;
  for (std::uint32_t i = 0; i < kMaxRooms; ++i) REQUIRE(api.publish(i)["status"] == 201);
  CHECK(api.publish(5000) == json{{"api_version", 1}, {"error", "service_full"}, {"status", 503}});
  api.now += kTtlMs;
  CHECK(api.publish(5000)["status"] == 201);
  CHECK(api.service.roomCount() == 1);
}

TEST_CASE("service: the room id, the code and the host token are separate random draws") {
  std::vector<std::size_t> draws;
  Api api;
  api.service = RoomService([&draws](std::span<std::uint8_t> out) {
    draws.push_back(out.size());
    std::fill(out.begin(), out.end(), static_cast<std::uint8_t>(draws.size()));
  });
  const json room = api.publish(1);
  CHECK(draws == std::vector<std::size_t>{32, 16, 5, 32});  // the counters' key, then the room's
  const auto repeated = [](const char* digits, int n) {
    std::string s;
    while (n-- > 0) s += digits;
    return s;
  };
  CHECK(room["room_id"] == repeated("02", 16));
  CHECK(room["host_token"] == repeated("04", 32));
}

TEST_CASE("service: attest tokens and counters are bounded and run out") {
  Api api;
  for (std::uint32_t i = 0; i < RateLimiter::kMaxKeys + 50; ++i) {
    REQUIRE(api.send("POST", "/v1/attest", ip(i)).status == 200);
  }
  CHECK(api.service.attestationCount() == kMaxAttestations);
  CHECK(api.service.counterCount() == RateLimiter::kMaxKeys);
  api.service.expire(api.now + 60'000);
  CHECK(api.service.attestationCount() == 0);
  CHECK(api.service.counterCount() == 0);
}

TEST_CASE("service: a recheck of a long poll does not keep the room") {
  Api api;
  const json room = api.publish(1);
  const std::string events = "/v1/rooms/" + room["room_id"].get<std::string>() + "/events";
  const std::string token = room["host_token"];
  CHECK(api.send("GET", events, ip(1), {}, token).poll == 1);
  api.now += 44'000;
  CHECK(api.send("GET", events, ip(1), {}, token, 1).status == 200);
  api.now += 1'000;
  CHECK(api.send("GET", events, ip(1), {}, token, 1).status == 404);
}

TEST_CASE("service: a body where none belongs is refused") {
  Api api;
  CHECK(api.send("GET", "/v1/rooms", ip(1), "{}").status == 400);
  CHECK(api.send("GET", "/v1/invites/ABCD-EFGH", ip(1), " ").status == 400);
}
