// The HTTP front's own behaviour over real loopback connections (127.0.0.1, any free port). The
// API itself is covered by test_room_service.cpp and server/tests/conformance.
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "mpt/server/http_front.h"
#include "seeded_random.h"

using namespace mpt::server;

namespace {

struct NoWaitClock : Clock {
  std::int64_t nowMs() override { return 1'000'000; }
  void sleep(Nap&, std::int64_t) override {}
  void end(Nap&) override {}
};

// Real waits, ten times as fast.
struct FastClock : SteadyClock {
  void sleep(Nap& nap, std::int64_t ms) override { SteadyClock::sleep(nap, ms / 10); }
};

double secondsOf(const std::function<void()>& f) {
  const auto start = std::chrono::steady_clock::now();
  f();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

template <class ClockType = NoWaitClock>
struct Running {
  RoomService service{test::SeededRandom(3)};
  ClockType clock;
  HttpFront front;
  int port = 0;
  std::thread thread;
  static HttpFront::Options named(const std::string& source_header) {
    HttpFront::Options o;
    o.source_header = source_header;
    return o;
  }
  explicit Running(const std::string& source_header) : Running(named(source_header)) {}
  explicit Running(const HttpFront::Options& options) : front(service, clock, options) {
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
  Running<> s("X-Forwarded-For");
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

TEST_CASE("http front: the client's header next to the proxy's is refused") {
  Running<> s("X-Forwarded-For");
  REQUIRE(s.port > 0);
  CHECK(s.list({{"X-Forwarded-For", "198.51.100.1"}, {"X-Forwarded-For", "192.0.2.1"}}) == 400);
  CHECK(s.list({{"X-Forwarded-For", "192.0.2.1"}, {"x-forwarded-for", "192.0.2.1"}}) == 400);
  CHECK(s.list({{"X-Forwarded-For", "192.0.2.1"}}) == 200);
}

TEST_CASE("http front: a request has to arrive within the deadline, however steadily it trickles") {
  HttpFront::Options options;
  options.read_deadline_ms = 300;
  Running<> s(options);
  REQUIRE(s.port > 0);
  httplib::Client client("127.0.0.1", s.port);
  int status = 0;
  const double took = secondsOf([&] {
    const auto r = client.Post(
        "/v1/join", 400,
        [](std::size_t, std::size_t, httplib::DataSink& sink) {
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
          return sink.write(" ", 1);
        },
        "application/json");
    if (r) status = r->status;
  });
  CHECK(took < 10);  // the whole body would take 20 s
  CHECK((status == 0 || status == 400));
  CHECK(s.list() == 200);
}

TEST_CASE("http front: a client holds a bounded number of connections, a proxy does not count") {
  for (const bool proxied : {false, true}) {
    HttpFront::Options options;
    options.max_connections = 2;
    if (proxied) options.source_header = "X-Forwarded-For";
    Running<> s(options);
    REQUIRE(s.port > 0);
    const httplib::Headers headers = {{"X-Forwarded-For", "192.0.2.1"}};
    const auto keep = [&](httplib::Client& c) {
      c.set_keep_alive(true);
      const auto r = c.Get("/v1/rooms", headers);
      return r && r->status == 200;
    };
    httplib::Client first("127.0.0.1", s.port), third("127.0.0.1", s.port);
    CHECK(keep(first));
    {
      httplib::Client second("127.0.0.1", s.port);
      CHECK(keep(second));
      CHECK(keep(third) == proxied);
    }
    // The second has hung up; the server notices soon.
    bool again = false;
    for (int i = 0; i < 200 && !again; ++i) {
      again = keep(third);
      if (!again) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(again);
  }
}

TEST_CASE("http front: a new long poll of a room ends the older one at once") {
  Running<FastClock> s("");
  REQUIRE(s.port > 0);
  httplib::Client client("127.0.0.1", s.port);
  const std::string h(64, 'a');
  const auto made = client.Post("/v1/rooms", R"({"name":"x","visibility":"public","title":"mp4","ruleset_summary":{"preset":"x","options":[]},)"
      R"("seats":{"total":4,"humans":1,"cpus":0,"free":3},"app_version":"1","protocol_version":"1.0","platform":"p","dump_sha256":")" + h +
      R"(","build_id":"mp4-0123456789abcdef","module_sha256":")" + h + R"(","region":"eu","nat":"unknown","host_key":")" + h +
      R"(","password":null,"candidates":[]})", "application/json");
  REQUIRE(made);
  REQUIRE(made->status == 201);
  const auto room = nlohmann::json::parse(made->body);
  const std::string path = "/v1/rooms/" + room.at("room_id").get<std::string>();
  const httplib::Headers token = {{"Authorization", "Bearer " + room.at("host_token").get<std::string>()}};
  // In a session a poll sleeps through its whole time, 2.5 s with this clock.
  const auto running = client.Patch(path, token, R"({"state":"running"})", "application/json");
  REQUIRE(running);
  REQUIRE(running->status == 204);
  std::atomic<int> ended{0};
  double first_took = 0, last_took = 0;
  const auto poll = [&](double& took) {
    httplib::Client c("127.0.0.1", s.port);
    took = secondsOf([&] {
      const auto r = c.Get(path + "/events", token);
      if (r && r->status == 200 && r->body == R"({"api_version":1,"events":[]})") ++ended;
    });
  };
  std::thread first([&] { poll(first_took); });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  std::thread last([&] { poll(last_took); });
  first.join();
  last.join();
  CHECK(ended == 2);
  CHECK(first_took < 2);
  CHECK(last_took > 2);
}

TEST_CASE("http front: without the option the header is ignored") {
  Running<> s("");
  REQUIRE(s.port > 0);
  for (int i = 0; i < 60; ++i) CHECK(s.list({{"X-Forwarded-For", "192.0.2." + std::to_string(i + 1)}}) == 200);
  CHECK(s.list({{"X-Forwarded-For", "192.0.2.200"}}) == 429);
}

TEST_CASE("http front: refusals httplib makes itself use the API's error format") {
  Running<> s("");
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
    Running<> s("");
    REQUIRE(s.port > 0);
    if (i % 2 == 0) std::this_thread::yield();
  }  // stops at once: its thread may not have started
}
