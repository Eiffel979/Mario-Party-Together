#include "mpt/server/http_front.h"

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <httplib.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace mpt::server {

namespace {

// The client's address, with an IPv4-mapped one in its IPv4 form.
std::optional<net::NetAddress> parseSource(std::string_view text) {
  constexpr std::string_view kMapped = "::ffff:";
  if (text.starts_with(kMapped) && text.find('.') != std::string_view::npos) text.remove_prefix(kMapped.size());
  return net::parseIpLiteral(text);
}

bool isLoopback(const net::NetAddress& a) {
  if (a.family == net::NetAddress::Family::ipv4) return a.ip[0] == 127;
  net::NetAddress one;
  one.family = net::NetAddress::Family::ipv6;
  one.ip[15] = 1;
  return a == one;
}

std::string_view lastEntry(std::string_view list) {
  list = list.substr(list.rfind(',') + 1);  // the whole list if there is no comma
  while (!list.empty() && list.front() == ' ') list.remove_prefix(1);
  while (!list.empty() && list.back() == ' ') list.remove_suffix(1);
  return list;
}

void write(const ApiResponse& from, httplib::Response& to) {
  to.status = from.status;
  to.set_header("Cache-Control", "no-store");
  to.set_header("X-Api-Version", std::to_string(kApiVersion));
  if (from.retry_after_s > 0) to.set_header("Retry-After", std::to_string(from.retry_after_s));
  if (!from.body.empty()) to.set_content(from.body, "application/json");
}

struct Target {
  std::string_view path, query;
};
Target split(std::string_view target) {
  const std::size_t mark = target.find('?');
  if (mark == std::string_view::npos) return {target, {}};
  return {target.substr(0, mark), target.substr(mark + 1)};
}

// httplib with two limits it lacks. A request has to arrive within a deadline; httplib only limits
// the pause between two bytes. And one client holds a bounded number of connections, each a thread.
class LimitedServer : public httplib::Server {
 public:
  explicit LimitedServer(const HttpFront::Options& o) : options_(o) {}

 private:
  // httplib::Server's own, plus the limits. It builds on httplib's internals, which vcpkg's
  // baseline pins.
  bool process_and_close_socket(socket_t sock) override {
    std::string remote, local;
    int remote_port = 0, local_port = 0;
    httplib::detail::get_remote_ip_and_port(sock, remote, remote_port);
    httplib::detail::get_local_ip_and_port(sock, local, local_port);
    bool ok = false;
    if (const auto held = Held(*this, remote); held.allowed) {
      ok = httplib::detail::process_server_socket_core(
          svr_sock_, sock, keep_alive_max_count_, keep_alive_timeout_sec_, [&](bool last, bool& closed) {
            httplib::detail::SocketStream stream(sock, read_timeout_sec_, read_timeout_usec_, write_timeout_sec_,
                                                 write_timeout_usec_, static_cast<time_t>(options_.read_deadline_ms),
                                                 std::chrono::steady_clock::now());
            return process_request(stream, remote, remote_port, local, local_port, last, closed, nullptr);
          });
    }
    httplib::detail::shutdown_socket(sock);
    httplib::detail::close_socket(sock);
    return ok;
  }

  // A connection's place in the count of its client.
  struct Held {
    LimitedServer& server;
    std::optional<net::NetAddress> client;  // nothing: not counted
    bool allowed = true;
    Held(LimitedServer& s, const std::string& remote) : server(s) {
      client = parseSource(remote);
      if (!client || (isLoopback(*client) && !server.options_.source_header.empty())) {
        client.reset();
        return;
      }
      client = client->source();
      const std::lock_guard lock(server.mutex_);
      std::size_t& n = server.connections_[client->bytes()];
      allowed = n < server.options_.max_connections;
      ++n;
    }
    ~Held() {
      if (!client) return;
      const std::lock_guard lock(server.mutex_);
      const auto it = server.connections_.find(client->bytes());
      if (--it->second == 0) server.connections_.erase(it);
    }
    Held(const Held&) = delete;
    Held& operator=(const Held&) = delete;
  };

  const HttpFront::Options& options_;
  std::mutex mutex_;
  std::map<decltype(net::NetAddress{}.bytes()), std::size_t> connections_;  // by source
};

}  // namespace

std::int64_t SteadyClock::nowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void SteadyClock::sleep(Nap& nap, std::int64_t ms) {
  std::unique_lock lock(nap.mutex);
  nap.changed.wait_for(lock, std::chrono::milliseconds(ms), [&] { return nap.ended; });
}

void SteadyClock::end(Nap& nap) {
  const std::lock_guard lock(nap.mutex);
  nap.ended = true;
  nap.changed.notify_all();
}

struct HttpFront::Impl {
  std::atomic<bool> entered{false}, left{false}, stopped{false};  // run() and stop()
  RoomService& service;
  Clock& clock;
  Options options;
  std::mutex mutex;  // around service and naps
  std::map<std::string, std::shared_ptr<Nap>, std::less<>> naps;  // the waiting long poll of each room, by path
  LimitedServer server{options};

  Impl(RoomService& s, Clock& c, Options o) : service(s), clock(c), options(std::move(o)) {}

  // `nap`: set to this request's when it is a long poll that has to wait.
  ApiResponse ask(const ApiRequest& r, std::shared_ptr<Nap>& nap) {
    const std::lock_guard lock(mutex);
    ApiResponse out = service.handle(r, clock.nowMs());
    if (r.poll != 0 || out.poll == 0) return out;
    // A new poll of a room ends the older one now, so that a room never holds two threads.
    if (const auto older = naps.find(r.path); older != naps.end()) {
      clock.end(*older->second);
      naps.erase(older);
    }
    if (out.wait != ApiResponse::Wait::none) {
      nap = std::make_shared<Nap>();
      naps.emplace(r.path, nap);
    }
    return out;
  }

  void forget(std::string_view path, const std::shared_ptr<Nap>& nap) {
    const std::lock_guard lock(mutex);
    if (const auto it = naps.find(path); it != naps.end() && it->second == nap) naps.erase(it);
  }

  ApiResponse answer(const httplib::Request& req) {
    if (options.intercept) {
      if (auto out = options.intercept(req.target)) return *std::move(out);
    }
    const Target target = split(req.target);
    if (auto early = precheck(req.method, target.path, target.query, req.body.size())) return *std::move(early);
    auto source = parseSource(req.remote_addr);
    if (source && isLoopback(*source) && !options.source_header.empty() && req.has_header(options.source_header)) {
      // Twice: the proxy appended a line of its own to one the client sent, and which is which is unknown.
      if (req.get_header_value_count(options.source_header) != 1) return errorResponse(400, "no_source_address");
      source = parseSource(lastEntry(req.get_header_value(options.source_header)));
    }
    if (!source) return errorResponse(400, "no_source_address");

    const std::string content_type = req.get_header_value("Content-Type");
    const std::string authorization = req.get_header_value("Authorization");
    ApiRequest r;
    r.method = req.method;
    r.path = target.path;
    r.query = target.query;
    r.content_type = content_type;
    r.authorization = authorization;
    r.body = req.body;
    r.source = *source;
    std::shared_ptr<Nap> nap;
    ApiResponse out = ask(r, nap);
    if (!nap) return out;
    // The long poll, as the Worker runs it (server/worker/src/index.ts).
    constexpr std::int64_t kHoldMs = kHeartbeatS * 1000;
    r.poll = out.poll;
    for (std::int64_t waited = 0; out.wait != ApiResponse::Wait::none && waited < kHoldMs;) {
      const bool lobby = out.wait == ApiResponse::Wait::lobby;
      const std::int64_t pause = lobby ? kLookEveryMs : kHoldMs - waited;
      clock.sleep(*nap, pause);
      waited += pause;
      if (lobby && waited < kHoldMs) out = ask(r, nap);
    }
    forget(target.path, nap);
    return out;
  }
};

HttpFront::HttpFront(RoomService& service, Clock& clock, Options options)
    : impl_(std::make_unique<Impl>(service, clock, std::move(options))) {
  httplib::Server& s = impl_->server;
  // A waiting events request holds a thread, so allow one per room and some for everyone else.
  s.new_task_queue = [] { return new httplib::ThreadPool(16, kMaxRooms + 64); };
  // Enough for a reverse proxy to reuse its connections. An idle one holds a thread, so not long.
  s.set_keep_alive_max_count(100);
  s.set_keep_alive_timeout(5);
  s.set_read_timeout(10);
  s.set_write_timeout(10);
  // Above kMaxBody, so that our own check answers a body that is only somewhat too large.
  s.set_payload_max_length(64 * 1024);
  const auto handler = [this](const httplib::Request& req, httplib::Response& res) {
    const auto& notify = impl_->options.on_request;
    if (notify) notify(true);
    write(impl_->answer(req), res);
    if (notify) notify(false);
  };
  for (auto add : {&httplib::Server::Get, &httplib::Server::Put, &httplib::Server::Post, &httplib::Server::Patch,
                   &httplib::Server::Delete}) {
    (s.*add)(".*", httplib::Server::Handler(handler));
  }
  s.Options(".*", handler);
  // What httplib refuses before a handler runs, in the API's error format.
  s.set_error_handler([](const httplib::Request& req, httplib::Response& res) {
    if (!res.body.empty()) return httplib::Server::HandlerResponse::Unhandled;
    const Target target = split(req.target);
    if (res.status == 413) {
      write(*precheck(req.method, target.path, target.query, kMaxBody + 1), res);
    } else if (res.status == 414) {
      write(errorResponse(414, "uri_too_long"), res);
    } else if (res.status >= 400) {
      write(errorResponse(res.status, "bad_request"), res);
    }
    return httplib::Server::HandlerResponse::Handled;
  });
  s.set_exception_handler([](const httplib::Request&, httplib::Response& res, std::exception_ptr) {
    write(errorResponse(500, "internal"), res);
  });
}

HttpFront::~HttpFront() = default;

std::optional<int> HttpFront::bind(const std::string& address, int port) {
  if (port != 0) return impl_->server.bind_to_port(address, port) ? std::optional(port) : std::nullopt;
  const int bound = impl_->server.bind_to_any_port(address);
  return bound > 0 ? std::optional(bound) : std::nullopt;
}

void HttpFront::run() {
  impl_->entered = true;
  if (!impl_->stopped) impl_->server.listen_after_bind();
  impl_->left = true;
}

void HttpFront::stop() {
  impl_->stopped = true;
  // httplib ignores a stop() before it listens, so a run() on its way there would never return.
  while (impl_->entered && !impl_->left && !impl_->server.is_running()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  impl_->server.stop();
}

void HttpFront::tick() {
  const std::lock_guard lock(impl_->mutex);
  impl_->service.expire(impl_->clock.nowMs());
}

}  // namespace mpt::server
