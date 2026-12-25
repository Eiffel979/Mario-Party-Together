// The HTTP front's own behaviour over real loopback connections (127.0.0.1, any free port). The
// API itself is covered by test_room_service.cpp and server/tests/conformance.
#include <doctest/doctest.h>

#include <string>
#include <thread>

#include <httplib.h>

#include "mpt/server/http_front.h"
#include "seeded_random.h"

using namespace mpt::server;

namespace {

struct NoWaitClock : Clock {
  std::int64_t nowMs() override { return 1'000'000; }
  void sleepMs(std::int64_t) override {}
};

struct Running {
  RoomService service{test::SeededRandom(3)};
  NoWaitClock clock;
  HttpFront front;
  int port = 0;
  std::thread thread;
  explicit Running(const std::string& source_header) : front(service, clock, {source_header, {}, {}}) {
    port = front.bind("127.0.0.1", 0).value_or(0);
    thread = std::thread([this] { front.run(); });
  }
  ~Running() {
    front.stop();
    thread.join();
  }
  int list(const httplib::Headers& headers = {}) {
    httplib::Client client("127.0.0.1", port);
    const auto r = client.Get("/v1/rooms", headers);
    return r ? r->status : 0;
  }
};

}  // namespace

TEST_CASE("http front: the proxy's header names the client, and only its last entry counts") {
  Running s("X-Forwarded-For");
  REQUIRE(s.port > 0);
  for (int i = 0; i < 60; ++i) {
    // The client sends its own entry first to look like someone else each time.
    CHECK(s.list({{"X-Forwarded-For", "198.51.100." + std::to_string(i) + ", 192.0.2.1"}}) == 200);
  }
  CHECK(s.list({{"X-Forwarded-For", "192.0.2.1"}}) == 429);
  CHECK(s.list({{"X-Forwarded-For", "::ffff:192.0.2.1"}}) == 429);  // one address, one counter
  CHECK(s.list({{"X-Forwarded-For", "192.0.2.2"}}) == 200);
  CHECK(s.list({{"X-Forwarded-For", "unknown"}}) == 400);
}

TEST_CASE("http front: without the option the header is ignored") {
  Running s("");
  REQUIRE(s.port > 0);
  for (int i = 0; i < 60; ++i) CHECK(s.list({{"X-Forwarded-For", "192.0.2." + std::to_string(i + 1)}}) == 200);
  CHECK(s.list({{"X-Forwarded-For", "192.0.2.200"}}) == 429);
}

TEST_CASE("http front: refusals httplib makes itself use the API's error format") {
  Running s("");
  REQUIRE(s.port > 0);
  httplib::Client client("127.0.0.1", s.port);
  auto r = client.Post("/v1/rooms", std::string(100'000, ' '), "application/json");
  if (r) {  // the server may close the connection before the whole body is sent
    CHECK(r->status == 413);
    CHECK(r->body.find("too_large") != std::string::npos);
  }
  r = client.Get("/" + std::string(9000, 'a'));
  REQUIRE(r);
  CHECK(r->status == 414);
  CHECK(r->body.find("uri_too_long") != std::string::npos);
}

TEST_CASE("http front: stop works at any moment around run") {
  for (int i = 0; i < 200; ++i) {
    Running s("");
    REQUIRE(s.port > 0);
    if (i % 2 == 0) std::this_thread::yield();
  }  // stops at once: its thread may not have started
}
