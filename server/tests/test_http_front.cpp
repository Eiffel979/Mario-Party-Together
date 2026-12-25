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
    if (thread.joinable()) thread.join();
  }
  int list(const httplib::Headers& headers = {}) {
    httplib::Client client("127.0.0.1", port);
    const auto r = client.Get("/v1/rooms", headers);
    return r ? r->status : 0;
  }
};

// A room in a session, so that its long poll sleeps through its whole time.
struct Hosted {
  std::string path;
  httplib::Headers token;
  explicit Hosted(int port) {
    httplib::Client client("127.0.0.1", port);
    const std::string h(64, 'a');
    const auto made = client.Post("/v1/rooms", R"({"name":"x","visibility":"public","title":"mp4","ruleset_summary":{"preset":"x","options":[]},)"
        R"("seats":{"total":4,"humans":1,"cpus":0,"free":3},"app_version":"1","protocol_version":"1.0","platform":"p","dump_sha256":")" + h +
        R"(","build_id":"mp4-0123456789abcdef","module_sha256":")" + h + R"(","region":"eu","nat":"unknown","host_key":")" + h +
        R"(","password":null,"candidates":[]})", "application/json");
    REQUIRE(made);
    REQUIRE(made->status == 201);
    const auto room = nlohmann::json::parse(made->body);
    path = "/v1/rooms/" + room.at("room_id").get<std::string>();
    token = {{"Authorization", "Bearer " + room.at("host_token").get<std::string>()}};
    const auto running = client.Patch(path, token, R"({"state":"running"})", "application/json");
    REQUIRE(running);
    REQUIRE(running->status == 204);
  }
};

// A connection that sends exactly what it is told.
struct RawClient {
  socket_t sock = socket(AF_INET, SOCK_STREAM, 0);
  std::string got;
  bool open = false;
  explicit RawClient(int port) {
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(static_cast<std::uint16_t>(port));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    open = connect(sock, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == 0;
  }
  ~RawClient() { httplib::detail::close_socket(sock); }
  RawClient(const RawClient&) = delete;
  RawClient& operator=(const RawClient&) = delete;

  void send(const std::string& text) {
    if (httplib::detail::send_socket(sock, text.data(), text.size(), CPPHTTPLIB_SEND_FLAGS) < 0) open = false;
  }
  // Reads for `ms`, or until the server hangs up.
  void read(int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (open && std::chrono::steady_clock::now() < end) {
      if (httplib::detail::select_read(sock, 0, 10'000) == 0) continue;
      char buffer[4096];
      const auto n = httplib::detail::read_socket(sock, buffer, sizeof(buffer), 0);
      if (n <= 0) open = false;
      else got.append(buffer, static_cast<std::size_t>(n));
    }
  }
  int answers() const {
    int n = 0;
    for (std::size_t at = got.find("HTTP/1.1 "); at != std::string::npos; at = got.find("HTTP/1.1 ", at + 1)) ++n;
    return n;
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

TEST_CASE("http front: header lines that trickle in, or stop, end the connection at the deadline") {
  HttpFront::Options options;
  options.read_deadline_ms = 400;
  Running<> s(options);
  REQUIRE(s.port > 0);
  for (const bool silent : {false, true}) {
    RawClient client(s.port);
    REQUIRE(client.open);
    client.send("GET /v1/rooms HTTP/1.1\r\nX-A: b\r\n");
    const double took = secondsOf([&] {
      for (int i = 0; i < 100 && client.open; ++i) {
        client.read(100);
        if (!silent && client.open) client.send("X-A: b\r\n");
      }
    });
    CHECK_FALSE(client.open);
    CHECK(took > 0.3);
    CHECK(took < 3);  // an idle connection is only closed after 5 s
    CHECK(client.answers() <= 1);
  }
}

TEST_CASE("http front: a connection serves many requests, refused ones too, each with its own deadline") {
  HttpFront::Options options;
  options.read_deadline_ms = 400;
  Running<> s(options);
  REQUIRE(s.port > 0);
  RawClient client(s.port);
  const std::string rest = " HTTP/1.1\r\nHost: x\r\n";
  int sent = 0;
  for (const char* request : {"GET /v1/rooms", "GET /nothing", "DELETE /v1/rooms", "GET /v1/rooms", "OPTIONS /v1/rooms"}) {
    for (const std::string& next : {request + rest + "\r\n", "POST /v1/attest" + rest + "Content-Length: 2\r\n\r\n{}"}) {
      client.send(next);
      ++sent;
      for (int i = 0; i < 100 && client.open && client.answers() < sent; ++i) client.read(50);
      client.read(50);  // so that all of them take longer than one deadline
      CHECK(client.answers() == sent);
    }
  }
  CHECK(client.open);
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
  const Hosted host(s.port);  // its poll takes 2.5 s with this clock
  std::atomic<int> ended{0};
  double first_took = 0, last_took = 0;
  const auto poll = [&](double& took) {
    httplib::Client c("127.0.0.1", s.port);
    took = secondsOf([&] {
      const auto r = c.Get(host.path + "/events", host.token);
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

TEST_CASE("http front: stop does not wait for long polls, nor start new ones") {
  // Real time: a poll in a session would sleep for 25 s.
  for (const bool arrives_late : {false, true}) {
    std::atomic<bool> held{false}, release{!arrives_late};
    HttpFront::Options options;
    options.on_request = [&](bool starts) {
      if (!starts || !held) return;
      while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    };
    Running<SteadyClock> s(options);
    REQUIRE(s.port > 0);
    const Hosted host(s.port);
    held = true;
    int status = 0;
    std::string body;
    std::thread poll([&] {
      httplib::Client c("127.0.0.1", s.port);
      const auto r = c.Get(host.path + "/events", host.token);
      if (r) status = r->status, body = r->body;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::thread later([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      release = true;
    });
    const double took = secondsOf([&] {
      s.front.stop();
      s.thread.join();
    });
    later.join();
    poll.join();
    CHECK(took < 5);
    CHECK(status == 200);  // the host learns that nobody joined
    CHECK(body == R"({"api_version":1,"events":[]})");
  }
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
