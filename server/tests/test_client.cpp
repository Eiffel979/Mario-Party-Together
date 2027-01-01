// The app's room client over the system's HTTP client (WinHTTP) against the real server, on
// loopback. Where there is no system client yet (Linux, R15-3) this has nothing to run.

#include <doctest/doctest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <httplib.h>

#ifdef _WIN32
#include <psapi.h>  // after httplib.h, which includes windows.h
#endif

#include "mpt/net/rooms/room_client.h"
#include "mpt/server/http_front.h"
#include "seeded_random.h"

using namespace mpt::net;
using namespace mpt::net::rooms;

namespace {

std::uint64_t nowUs() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Real time, but a long poll looks again every 50 ms instead of every 5 s.
struct FastClock : mpt::server::SteadyClock {
  void sleep(mpt::server::Nap& nap, std::int64_t ms) override { SteadyClock::sleep(nap, ms / 100); }
};

struct Server {
  FastClock clock;
  mpt::server::RoomService& service;
  mpt::server::HttpFront front;
  std::optional<int> port;
  std::thread thread;
  Server(mpt::server::RoomService& s, const std::string& address, int wanted)
      : service(s), front(s, clock, {}), port(front.bind(address, wanted)) {
    if (port) thread = std::thread([this] { front.run(); });
  }
  ~Server() {
    front.stop();
    if (thread.joinable()) thread.join();
  }
};

template <class F>
auto wait(F f, std::uint64_t seconds = 10) {
  const auto end = nowUs() + seconds * 1'000'000;
  auto r = f();
  while (!r && nowUs() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    r = f();
  }
  REQUIRE(r);
  return *r;
}

template <class T>
T next(RoomHost& host) {
  return wait([&]() -> std::optional<T> {
    for (auto& e : host.poll(nowUs())) {
      if (auto* t = std::get_if<T>(&e)) return *t;
    }
    return std::nullopt;
  });
}

template <class T>
T result(RoomBrowser& b) {
  const auto value = wait([&]() -> std::optional<decltype(RoomBrowser::Result::value)> {
    auto r = b.poll(nowUs());
    if (r.empty()) return std::nullopt;
    return r[0].value;
  });
  std::string error;
  if (const auto* e = std::get_if<RoomError>(&value)) error = std::to_string(static_cast<int>(e->kind)) + " " + e->code;
  CAPTURE(error);
  REQUIRE(std::holds_alternative<T>(value));
  return std::get<T>(value);
}

RoomDescription description() {
  RoomDescription d;
  d.name = "Friday \xF0\x9F\x8E\xB2";
  d.listed = true;
  d.preset = "Star Market";
  d.identity = {"mp4", "1.0+abc", "1.0", "windows-x64", std::string(64, '1'), "mp4-0123456789abcdef", std::string(64, '2')};
  d.region = "eu";
  d.host_key.fill(7);
  d.password = "sesame";
  return d;
}

// What this process holds; zeros where there is no system client to test.
struct Usage {
  std::size_t handles = 0, bytes = 0;
};
Usage usage() {
  Usage u;
#ifdef _WIN32
  DWORD handles = 0;
  PROCESS_MEMORY_COUNTERS memory{};
  REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &handles));
  REQUIRE(GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof memory));
  u = {handles, memory.PagefileUsage};
#endif
  return u;
}

Candidate reflexive(const char* ip, std::uint16_t port) {
  NetAddress a = *parseIpLiteral(ip);
  a.port = port;
  return {CandidateKind::server_reflexive, a};
}

}  // namespace

TEST_CASE("client: a whole party over the system's HTTP client") {
  mpt::server::RoomService rooms(mpt::server::test::SeededRandom(1));
  Server server(rooms, "127.0.0.1", 0);
  REQUIRE(server.port);
  const auto address = parseServiceUrl("http://127.0.0.1:" + std::to_string(*server.port), true);
  REQUIRE(address);
  const auto http = makeSystemHttpClient(*address);
  if (!http) return;  // no system client on this platform yet
  const RoomService service{http.get(), *address, Resolver::systemLookup, true};

  RoomHost host(service);
  host.open(description(), {4, 1, 2, 1}, {NatMapping::endpoint_independent, {reflexive("127.0.0.1", 4000)}});
  const auto published = next<EvPublished>(host);

  RoomBrowser browser(service);
  browser.list({"mp4", "eu", "1.0+abc"});
  const auto list = result<RoomList>(browser);
  REQUIRE(list.rooms.size() == 1);
  CHECK(list.rooms[0].name == description().name);
  CHECK(list.rooms[0].identity == description().identity);
  browser.lookUp(published.invite_code);
  const auto found = result<RoomInfo>(browser);
  CHECK(found.room_id == published.room_id);
  REQUIRE(found.password_salt);

  const Reachability guest{NatMapping::unknown, {reflexive("127.0.0.1", 5000)}};
  browser.join(found.room_id, guest, passwordVerifier(*found.password_salt, "wrong"));
  CHECK(result<RoomError>(browser).code == "wrong_password");
  browser.join(found.room_id, guest, passwordVerifier(*found.password_salt, "sesame"));
  const auto grant = result<JoinGrant>(browser);
  CHECK(grant.host_key == description().host_key);
  CHECK(grant.candidates == std::vector{reflexive("127.0.0.1", 4000)});
  Candidate foreign = reflexive("192.0.2.1", 5000);
  foreign.kind = CandidateKind::manual;
  browser.join(found.room_id, {NatMapping::unknown, {foreign}}, passwordVerifier(*found.password_salt, "sesame"));
  CHECK(result<RoomError>(browser).kind == RoomError::Kind::address_not_yours);
  const auto joiner = next<EvJoiner>(host);
  CHECK(joiner.join_id == grant.join_id);
  CHECK(joiner.punch_token == grant.punch_token);
  CHECK(joiner.candidates == guest.candidates);

  host.setReachability({NatMapping::unknown, {foreign}});
  host.setRunning(true);
  next<EvAddressRefused>(host);
  wait([&]() -> std::optional<bool> {
    host.poll(nowUs());
    browser.lookUp(published.invite_code);
    return result<RoomInfo>(browser).running ? std::optional(true) : std::nullopt;
  });
  host.close();
  wait([&]() -> std::optional<bool> {
    host.poll(nowUs());
    return host.closed() ? std::optional(true) : std::nullopt;
  });
  browser.lookUp(published.invite_code);
  CHECK(result<RoomError>(browser).code == "no_such_room");
}

TEST_CASE("client: opening and closing quickly leaves no room behind") {
  mpt::server::RoomService rooms(mpt::server::test::SeededRandom(3));
  Server server(rooms, "127.0.0.1", 0);
  REQUIRE(server.port);
  const auto address = parseServiceUrl("http://127.0.0.1:" + std::to_string(*server.port), true);
  const auto http = makeSystemHttpClient(*address);
  if (!http) return;
  RoomHost host(RoomService{http.get(), *address});
  const auto open = [&] { host.open(description(), {4, 1, 2, 1}, {NatMapping::unknown, {}}); };
  for (int i = 0; i < 4; ++i) {  // 3 rooms are allowed at once
    open();
    host.poll(nowUs());
    if (i % 2 == 0) continue;  // replaced by the next open()
    host.close();
    wait([&]() -> std::optional<bool> {
      host.poll(nowUs());
      return host.closed() ? std::optional(true) : std::nullopt;
    });
  }
  open();
  next<EvPublished>(host);
  CHECK(rooms.roomCount() == 1);
}

TEST_CASE("client: both address families are vouched for through one name") {
  mpt::server::RoomService rooms(mpt::server::test::SeededRandom(2));
  Server four(rooms, "127.0.0.1", 0);
  REQUIRE(four.port);
  Server six(rooms, "::1", *four.port);
  if (!six.port) return;  // no IPv6 loopback here
  // A name nobody can look up: the requests only arrive if the client uses the addresses given to it.
  const auto address = parseServiceUrl("http://rooms.invalid:" + std::to_string(*four.port), true);
  REQUIRE(address);
  const auto http = makeSystemHttpClient(*address);
  if (!http) return;
  // The system's client can take 10 s to come up on a starved PC. That is not what is tested here.
  HttpRequest warm_up;
  warm_up.method = "GET";
  warm_up.target = "/v1/rooms";
  warm_up.max_body = kMaxListBytes;
  warm_up.connect_to = parseIpLiteral("127.0.0.1");
  const auto first = http->start(warm_up);
  CHECK(wait([&] { return http->poll(first); }, 30).status == 200);
  const RoomService service{http.get(), *address, [](const std::string& host, std::uint16_t) {
    CHECK(host == "rooms.invalid");
    return std::vector{*parseIpLiteral("::1"), *parseIpLiteral("127.0.0.1")};
  }, true};
  const auto manual = [](const char* ip, std::uint16_t port) {
    return Candidate{CandidateKind::manual, reflexive(ip, port).address};
  };
  const std::vector mine{reflexive("127.0.0.1", 4000), manual("::1", 4001)};
  RoomHost host(service);
  RoomDescription d = description();
  d.password.clear();
  host.open(d, {4, 1, 2, 1}, {NatMapping::unknown, mine});
  const auto published = next<EvPublished>(host);
  RoomBrowser browser(service);
  const auto offered = [&] {
    browser.join(published.room_id, {NatMapping::unknown, mine});
    return result<JoinGrant>(browser).candidates;
  };
  CHECK(offered() == mine);
  // ::2 is in the /64 of ::1, the address the service sees. A change is attested again.
  const std::vector moved{manual("127.0.0.1", 4002), manual("::2", 4003)};
  host.setReachability({NatMapping::unknown, moved});
  wait([&]() -> std::optional<bool> {
    for (int i = 0; i < 100; ++i) {  // time for the change: joins are limited to 20 a minute
      host.poll(nowUs());
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return offered() == moved ? std::optional(true) : std::nullopt;
  });
}

TEST_CASE("client: an open connection is not used for the other address family") {
  const auto who = [](const httplib::Request& q, httplib::Response& r) { r.set_content(q.remote_addr, "text/plain"); };
  httplib::Server four, six;
  four.Get("/", who);
  six.Get("/", who);
  const int port = four.bind_to_any_port("127.0.0.1");
  REQUIRE(port > 0);
  if (!six.bind_to_port("::1", port)) return;  // no IPv6 loopback here
  std::thread one([&] { four.listen_after_bind(); });
  std::thread two([&] { six.listen_after_bind(); });
  four.wait_until_ready();
  six.wait_until_ready();
  if (const auto http = makeSystemHttpClient({false, "rooms.invalid", static_cast<std::uint16_t>(port)})) {
    for (const char* ip : {"127.0.0.1", "::1", "127.0.0.1", "::1"}) {
      HttpRequest r;
      r.method = "GET";
      r.target = "/";
      r.max_body = 100;
      r.connect_to = parseIpLiteral(ip);
      const auto id = http->start(r);
      CHECK(wait([&] { return http->poll(id); }).body == ip);
    }
  }
  four.stop();
  six.stop();
  one.join();
  two.join();
}

TEST_CASE("client: a request that did not get there is told from one that was not answered") {
  // Reads what comes first on each connection and hangs up; a TLS greeting gets a plain answer.
  struct Rude : httplib::Server {
    std::atomic<int> requests{0};
    bool process_and_close_socket(socket_t s) override {
      std::array<char, 4096> in{};
      const auto n = ::recv(s, in.data(), static_cast<int>(in.size()), 0);
      constexpr std::string_view kPlain = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
      if (n > 0 && in[0] == 0x16) ::send(s, kPlain.data(), static_cast<int>(kPlain.size()), 0);
      else ++requests;
      httplib::detail::close_socket(s);
      return true;
    }
  } server;
  const int port = server.bind_to_any_port("127.0.0.1");
  REQUIRE(port > 0);
  std::thread thread([&] { server.listen_after_bind(); });
  server.wait_until_ready();
  const auto post = [&](bool tls, std::size_t body = 2) -> std::optional<HttpResponse> {
    const auto http = makeSystemHttpClient({tls, "127.0.0.1", static_cast<std::uint16_t>(port)});
    if (!http) return std::nullopt;
    HttpRequest r;
    r.method = "POST";
    r.target = "/v1/rooms";
    r.body = std::string(body, ' ');
    r.bearer = std::string(64, 'a');
    r.max_body = 100;
    const auto id = http->start(r);
    return wait([&] { return http->poll(id); });
  };
  if (const auto secure = post(true)) {
    CHECK(secure->failure == HttpResponse::Failure::unreachable);
    CHECK(secure->status == 0);
    CHECK(server.requests == 0);  // nothing was sent in the clear, the host token least of all
    CHECK(post(false)->failure == HttpResponse::Failure::cut_off);
    // More than the connection's buffers hold: the server is gone before all of it is sent.
    CHECK(post(false, 32u << 20)->failure == HttpResponse::Failure::cut_off);
    CHECK(server.requests > 0);
  }
  server.stop();
  thread.join();
}

TEST_CASE("client: requests are cancelled and clients destroyed at any moment") {
  httplib::Server server;
  server.Post("/", [](const httplib::Request&, httplib::Response& r) { r.set_content("ok", "text/plain"); });
  std::atomic<int> held{0};
  server.Post("/hold", [&](const httplib::Request& q, httplib::Response&) {  // for 10 s, or until the client goes
    ++held;
    for (int i = 0; i < 1000 && !q.is_connection_closed(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    --held;
  });
  const int port = server.bind_to_any_port("127.0.0.1");
  REQUIRE(port > 0);
  std::thread thread([&] { server.listen_after_bind(); });
  server.wait_until_ready();
  const ServiceAddress address{false, "127.0.0.1", static_cast<std::uint16_t>(port)};
  HttpRequest r;
  r.method = "POST";
  r.target = "/";
  r.body = "{}";
  r.max_body = 100;
  // Shorter than any sleep: from still queued, through being sent, to answered.
  const auto pause = [](int i) {
    const auto end = nowUs() + static_cast<std::uint64_t>(i % 16) * 50;
    while (nowUs() < end) std::this_thread::yield();
  };
  const auto works = [&](IHttpClient& http) {
    const auto id = http.start(r);
    CHECK(wait([&] { return http.poll(id); }).body == "ok");
  };
  if (const auto http = makeSystemHttpClient(address)) {
    works(*http);
    for (int i = 0; i < 300; ++i) {
      const auto a = http->start(r), b = http->start(r);
      pause(i);
      http->cancel(a);
      CHECK_FALSE(http->poll(a));
      if (i % 3 == 0) {
        CHECK(wait([&] { return http->poll(b); }).body == "ok");  // not touched by the other's end
      } else {
        http->cancel(b);
      }
      http->cancel(a);  // once more does nothing
    }
    const auto soon = [](auto done) {
      const auto end = nowUs() + 3'000'000;
      while (!done() && nowUs() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));
      return done();
    };
    // Dropped requests and clients must not add up. A leaked request costs a system handle if it was sent,
    // and always its buffer of 8 KiB; a worker that does not stop costs 9 handles. Short of CPU time
    // WinHTTP itself holds up to 300 handles more for some seconds, however many requests there were. So
    // the limits are about half of what 200 workers or 3000 requests would leave, or less.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    const Usage before = usage();
    for (int i = 0; i < 200; ++i) {
      auto other = makeSystemHttpClient(address);
      if (i % 2 == 0) works(*other);  // else its sessions may still be opening
      const auto a = other->start(r);
      other->start(r);
      other->start(r);
      pause(i / 2);
      if (i % 3 == 0) other->cancel(a);
      other.reset();
    }
    works(*http);
    // Cancelled while they wait for an answer that does not come: the connections are closed.
    HttpRequest hold = r;
    hold.target = "/hold";
    for (int i = 0; i < 100; ++i) {
      const auto id = http->start(hold);
      pause(i);
      http->cancel(id);
    }
    works(*http);
    CHECK(soon([&] { return held == 0; }));
    for (int i = 0; i < 3000; ++i) http->cancel(http->start(r));
    works(*http);
    CHECK(soon([&] { return usage().handles <= before.handles + 1000; }));
    CHECK(soon([&] { return usage().bytes <= before.bytes + 3000 * 4096; }));
    const Usage after = usage();
    MESSAGE("handles ", before.handles, " -> ", after.handles, ", KiB ", before.bytes / 1024, " -> ", after.bytes / 1024);
  }
  server.stop();
  thread.join();
}

TEST_CASE("client: the system's HTTP client stops at the size limit, on refusal and on cancel") {
  httplib::Server server;
  server.Get("/big", [](const httplib::Request&, httplib::Response& r) { r.set_content(std::string(70'000, 'x'), "text/plain"); });
  server.Get("/endless", [](const httplib::Request&, httplib::Response& r) {
    r.set_chunked_content_provider("text/plain", [](std::size_t, httplib::DataSink& sink) {
      const std::string block(4096, 'x');
      return sink.write(block.data(), block.size());
    });
  });
  server.Get("/moved", [](const httplib::Request&, httplib::Response& r) { r.set_redirect("/big"); });
  server.Get("/busy", [](const httplib::Request&, httplib::Response& r) {
    r.status = 429;
    r.set_header("Retry-After", "60");
  });
  server.Get("/slow", [](const httplib::Request&, httplib::Response&) { std::this_thread::sleep_for(std::chrono::milliseconds(300)); });
  const int port = server.bind_to_any_port("127.0.0.1");
  REQUIRE(port > 0);
  std::thread thread([&] { server.listen_after_bind(); });
  server.wait_until_ready();
  const ServiceAddress address{false, "127.0.0.1", static_cast<std::uint16_t>(port)};
  if (auto http = makeSystemHttpClient(address)) {
    const auto get = [&](const char* target, std::size_t max) {
      HttpRequest r;
      r.method = "GET";
      r.target = target;
      r.max_body = max;
      const auto id = http->start(r);
      return wait([&] { return http->poll(id); });
    };
    CHECK(get("/big", 70'000).body.size() == 70'000);
    for (const char* target : {"/big", "/endless"}) {
      const auto r = get(target, 65'536);
      CHECK(r.failure == HttpResponse::Failure::too_large);
      CHECK(r.body.empty());
    }
    CHECK(get("/moved", 100'000).status == 302);  // not followed
    CHECK(get("/busy", 100).retry_after_s == 60);
    HttpRequest slow;
    slow.method = "GET";
    slow.target = "/slow";
    const auto id = http->start(slow);
    http->cancel(id);
    CHECK_FALSE(http->poll(id));
    http->start(slow);  // still running when the client goes away
    http.reset();
    server.stop();
    thread.join();
    http = makeSystemHttpClient(address);
    CHECK(get("/big", 100).failure == HttpResponse::Failure::unreachable);
    return;
  }
  server.stop();
  thread.join();
}
