// IHttpClient on WinHTTP in asynchronous mode (R15-3). WinHTTP calls back on its own threads; an
// operation lives until its last callback, so cancelling or destroying the client never waits.
// Requests are made and sent on a worker thread, because those calls can block after all.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "api_call.h"
#include "mpt/net/rooms/http_client.h"

namespace mpt::net::rooms {

namespace {

struct Handle {
  HINTERNET h = nullptr;
  Handle() = default;
  explicit Handle(HINTERNET handle) : h(handle) {}
  Handle(Handle&& o) noexcept : h(std::exchange(o.h, nullptr)) {}
  Handle& operator=(Handle&& o) noexcept {
    std::swap(h, o.h);
    return *this;
  }
  ~Handle() {
    if (h != nullptr) WinHttpCloseHandle(h);
  }
};

// ASCII only: hosts, targets and tokens are checked or encoded before they get here.
std::wstring wide(std::string_view s) { return {s.begin(), s.end()}; }

struct Operation {
  // Set before the request is sent, then used by its callbacks only, which come one at a time.
  std::string request_body;
  std::size_t max_body = 0;
  HttpResponse response;
  std::array<char, 8192> buffer{};
  std::atomic<bool> sent{false};  // some of the request may have reached the service

  Handle connection;
  std::mutex mutex;
  // Guarded by mutex. response does not change after finished is set.
  bool finished = false;
  HINTERNET request = nullptr;
  bool in_use = false;   // the worker is in a call with `request`: it closes it afterwards
  bool unwanted = false;

  // The worker has made the request handle and is about to send. False: nobody wants it any more.
  // Sent all the same, a publish request that timed out in the queue would make a room whose token
  // nobody has: it stays for up to 45 s and counts towards this player's 3 open rooms.
  bool begin(HINTERNET h) {
    const std::lock_guard lock(mutex);
    if (unwanted) return false;
    request = h;
    in_use = true;
    return true;
  }
  void sendReturned() {
    bool now = false;
    {
      const std::lock_guard lock(mutex);
      in_use = false;
      now = unwanted;
    }
    if (now) close();
  }
  // Safe from any thread and more than once. The last callback, HANDLE_CLOSING, follows.
  void close() {
    HINTERNET h = nullptr;
    {
      const std::lock_guard lock(mutex);
      unwanted = true;
      if (!in_use) h = std::exchange(request, nullptr);
    }
    if (h != nullptr) WinHttpCloseHandle(h);
  }
  void finish(HttpResponse::Failure failure) {
    {
      const std::lock_guard lock(mutex);
      if (!finished) {
        response.failure = failure;
        if (failure != HttpResponse::Failure::none) response.body.clear();
        finished = true;
      }
    }
    close();
  }
};

using Shared = std::shared_ptr<Operation>;

// A header's value if it is a decimal number of at most 9 digits, else 0. Read as text: WinHTTP's own
// number conversion fails for Retry-After.
std::uint32_t numericHeader(HINTERNET request, DWORD which) {
  std::array<wchar_t, 10> value{};
  DWORD size = sizeof value;
  if (!WinHttpQueryHeaders(request, which, WINHTTP_HEADER_NAME_BY_INDEX, value.data(), &size, WINHTTP_NO_HEADER_INDEX)) {
    return 0;
  }
  std::uint32_t n = 0;
  for (std::size_t i = 0; i < size / sizeof(wchar_t); ++i) {
    if (value[i] < L'0' || value[i] > L'9') return 0;
    n = n * 10 + static_cast<std::uint32_t>(value[i] - L'0');
  }
  return n;
}

void CALLBACK onStatus(HINTERNET h, DWORD_PTR context, DWORD status, LPVOID info, DWORD length) {
  if (context == 0) return;
  auto* holder = reinterpret_cast<Shared*>(context);
  Operation& op = **holder;
  using Failure = HttpResponse::Failure;
  switch (status) {
    case WINHTTP_CALLBACK_STATUS_SENDING_REQUEST:
      // Before each write, headers and body apart, and not for the TLS handshake. Waiting for
      // SENDREQUEST_COMPLETE would be too late: the service can have acted, or hung up, before it.
      // Where this comes early (a proxy's tunnel, an open connection that turns out to be dead) a
      // request that never arrived counts as cut off, which is the safe mistake.
      op.sent = true;
      break;
    case WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE:
      op.sent = true;
      if (!WinHttpReceiveResponse(h, nullptr)) op.finish(Failure::cut_off);
      break;
    case WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE:
      op.response.status = static_cast<int>(numericHeader(h, WINHTTP_QUERY_STATUS_CODE));
      op.response.retry_after_s = numericHeader(h, WINHTTP_QUERY_RETRY_AFTER);
      if (!WinHttpReadData(h, op.buffer.data(), static_cast<DWORD>(op.buffer.size()), nullptr)) op.finish(Failure::cut_off);
      break;
    case WINHTTP_CALLBACK_STATUS_READ_COMPLETE:
      if (length == 0) {
        op.finish(Failure::none);
      } else if (op.response.body.size() + length > op.max_body) {
        op.finish(Failure::too_large);
      } else {
        op.response.body.append(static_cast<const char*>(info), length);
        if (!WinHttpReadData(h, op.buffer.data(), static_cast<DWORD>(op.buffer.size()), nullptr)) op.finish(Failure::cut_off);
      }
      break;
    case WINHTTP_CALLBACK_STATUS_REQUEST_ERROR:
      op.finish(op.sent ? Failure::cut_off : Failure::unreachable);
      break;
    case WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING:
      delete holder;
      break;
    default:
      break;
  }
}

Handle openSession() {
  Handle s(WinHttpOpen(L"MarioPartyTogether", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                       WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
  if (s.h == nullptr) return s;
  // Resolve, connect, send, receive. ApiCall has the deadline: a short connect timeout leaves it time
  // for another address, and an events request is held for 25 s.
  if (!WinHttpSetTimeouts(s.h, 5'000, 3'000, 5'000, 40'000)) return {};
  DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
  if (!WinHttpSetOption(s.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols)) {
    protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;  // Windows without TLS 1.3
    if (!WinHttpSetOption(s.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols)) return {};
  }
  // Without callbacks a request would never end.
  constexpr DWORD kEvents =
      WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_SEND_REQUEST | WINHTTP_CALLBACK_FLAG_HANDLES;
  if (WinHttpSetStatusCallback(s.h, onStatus, kEvents, 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
    return {};
  }
  return s;
}

// The calls that make and send a request, on a thread of their own: WinHTTP is asynchronous, but on a
// PC without spare CPU time its first WinHttpOpen was measured at 5 to 6.5 s, and WinHttpSendRequest at
// up to 0.4 s (#206). Like Resolver's, the thread owns this state and nobody waits for it.
struct Sender {
  std::wstring host;
  INTERNET_PORT port = 0;
  bool tls = true;

  std::mutex mutex;
  std::condition_variable wake;
  std::deque<std::pair<Shared, HttpRequest>> queue;  // guarded by mutex
  bool stop = false;                                 // guarded by mutex

  // One session per way to pick the address: a session reuses open connections by host name, and
  // would send an IPv6 request over an open IPv4 connection. Used by the thread only.
  std::map<NetAddress::Family, Handle> sessions;

  static void run(std::shared_ptr<Sender> s) {
    using Family = NetAddress::Family;
    for (const Family f : {Family::sim, Family::ipv4, Family::ipv6}) s->sessions[f] = openSession();  // before they are needed
    std::unique_lock lock(s->mutex);
    for (;;) {
      s->wake.wait(lock, [&] { return s->stop || !s->queue.empty(); });
      if (s->stop) return;
      const auto [op, request] = std::move(s->queue.front());
      s->queue.pop_front();
      lock.unlock();
      if (!s->send(op, request)) op->finish(HttpResponse::Failure::unreachable);
      lock.lock();
    }
  }

  bool send(const Shared& op, const HttpRequest& r) {
    Handle& session = sessions[r.connect_to ? r.connect_to->family : NetAddress::Family::sim];
    if (session.h == nullptr) session = openSession();
    if (session.h == nullptr) return false;
    op->connection = Handle(WinHttpConnect(session.h, host.c_str(), port, 0));
    if (op->connection.h == nullptr) return false;
    const HINTERNET h = WinHttpOpenRequest(op->connection.h, wide(r.method).c_str(), wide(r.target).c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           (tls ? WINHTTP_FLAG_SECURE : 0u) | WINHTTP_FLAG_ESCAPE_DISABLE);
    if (h == nullptr) return false;
    // From here on closing the handle runs HANDLE_CLOSING, which frees the holder.
    auto* holder = new Shared(op);
    auto context = reinterpret_cast<DWORD_PTR>(holder);
    if (!WinHttpSetOption(h, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof context)) {
      delete holder;
      WinHttpCloseHandle(h);
      return false;
    }
    // The host token must not follow a redirect, and nothing here uses cookies or Windows log-ins.
    DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(h, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off)) {
      WinHttpCloseHandle(h);
      return false;
    }
    if (r.connect_to) {
      // Windows 10 21H1 and later. Older ones look the name up themselves: the service may then see
      // the other family and drop a candidate, which costs a route but breaks nothing. So a failure
      // here is no reason to give up.
      std::wstring ip = wide(formatIp(*r.connect_to));
      WinHttpSetOption(h, WINHTTP_OPTION_RESOLUTION_HOSTNAME, ip.data(), static_cast<DWORD>(ip.size()));
    }
    std::wstring headers;
    if (!r.body.empty()) headers += L"Content-Type: application/json\r\n";
    if (!r.bearer.empty()) headers += L"Authorization: Bearer " + wide(r.bearer) + L"\r\n";
    if (!headers.empty() &&
        !WinHttpAddRequestHeaders(h, headers.c_str(), static_cast<DWORD>(headers.size()), WINHTTP_ADDREQ_FLAG_ADD)) {
      WinHttpCloseHandle(h);
      return false;
    }
    const auto size = static_cast<DWORD>(op->request_body.size());
    if (!op->begin(h)) {
      WinHttpCloseHandle(h);
      return true;
    }
    const bool ok = WinHttpSendRequest(h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, size == 0 ? nullptr : op->request_body.data(),
                                       size, size, context) != FALSE;
    op->sendReturned();
    return ok;
  }
};

class WinHttpClient : public IHttpClient {
 public:
  explicit WinHttpClient(const ServiceAddress& service) : sender_(std::make_shared<Sender>()) {
    sender_->host = wide(service.host.find(':') == std::string::npos ? service.host : "[" + service.host + "]");
    sender_->port = service.port;
    sender_->tls = service.tls;
    std::thread(Sender::run, sender_).detach();
  }

  ~WinHttpClient() override {
    for (auto& [id, op] : running_) op->close();
    {
      const std::lock_guard lock(sender_->mutex);
      sender_->stop = true;
    }
    sender_->wake.notify_all();
  }

  RequestId start(const HttpRequest& r) override {
    auto op = std::make_shared<Operation>();
    op->max_body = r.max_body;
    op->request_body = r.body;
    const RequestId id = next_id_++;
    running_[id] = op;
    {
      const std::lock_guard lock(sender_->mutex);
      sender_->queue.emplace_back(std::move(op), r);
    }
    sender_->wake.notify_one();
    return id;
  }

  std::optional<HttpResponse> poll(RequestId id) override {
    const auto it = running_.find(id);
    if (it == running_.end()) return std::nullopt;
    HttpResponse out;
    {
      const std::lock_guard lock(it->second->mutex);
      if (!it->second->finished) return std::nullopt;
      out = std::move(it->second->response);
    }
    running_.erase(it);
    return out;
  }

  void cancel(RequestId id) override {
    const auto it = running_.find(id);
    if (it == running_.end()) return;
    it->second->close();
    running_.erase(it);
  }

 private:
  std::shared_ptr<Sender> sender_;
  std::map<RequestId, Shared> running_;
  RequestId next_id_ = 1;
};

}  // namespace

std::unique_ptr<IHttpClient> makeSystemHttpClient(const ServiceAddress& service) {
  return std::make_unique<WinHttpClient>(service);
}

}  // namespace mpt::net::rooms
