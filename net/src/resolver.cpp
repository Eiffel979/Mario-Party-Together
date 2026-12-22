#include "mpt/net/resolver.h"

#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace mpt::net {

struct Resolver::Shared {
  struct Request {
    RequestId id = 0;
    std::string host;
    std::uint16_t port = 0;
  };
  struct Waiting {
    std::string host;
    std::uint64_t deadline_us = 0;
  };

  Lookup lookup;
  mutable std::mutex mutex;
  std::condition_variable wake;
  std::deque<Request> queue;                // not started
  std::map<RequestId, Waiting> waiting;     // queued or running, by id (main thread's view)
  std::vector<Result> done;                 // finished by the worker, not yet polled
  bool stop = false;
  RequestId next_id = 1;
};

void Resolver::runWorker(std::shared_ptr<Shared> s) {
  std::unique_lock lock(s->mutex);
  for (;;) {
    s->wake.wait(lock, [&] { return s->stop || !s->queue.empty(); });
    if (s->stop) return;
    auto req = std::move(s->queue.front());
    s->queue.pop_front();
    lock.unlock();
    std::vector<NetAddress> addresses = s->lookup(req.host, req.port);  // may block for seconds
    lock.lock();
    if (s->stop) return;
    Resolver::Result r;
    r.id = req.id;
    r.host = std::move(req.host);
    r.addresses = std::move(addresses);
    s->done.push_back(std::move(r));
  }
}

std::vector<NetAddress> Resolver::systemLookup(const std::string& host, std::uint16_t port) {
#if defined(_WIN32)
  // Winsock is reference counted: this start is matched below, whatever the socket layer does.
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return {};
#endif
  std::vector<NetAddress> out;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  hints.ai_protocol = IPPROTO_UDP;
  hints.ai_flags = AI_ADDRCONFIG;
  addrinfo* res = nullptr;
  const std::string service = std::to_string(port);
  if (getaddrinfo(host.c_str(), service.c_str(), &hints, &res) == 0) {
    for (const addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
      NetAddress a;
      if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
        sockaddr_in in;
        std::memcpy(&in, ai->ai_addr, sizeof in);
        a.family = NetAddress::Family::ipv4;
        std::memcpy(a.ip.data(), &in.sin_addr, 4);
        a.port = ntohs(in.sin_port);
      } else if (ai->ai_family == AF_INET6 && ai->ai_addrlen >= sizeof(sockaddr_in6)) {
        sockaddr_in6 in6;
        std::memcpy(&in6, ai->ai_addr, sizeof in6);
        a.family = NetAddress::Family::ipv6;
        std::memcpy(a.ip.data(), &in6.sin6_addr, 16);
        a.port = ntohs(in6.sin6_port);
        a.scope_id = in6.sin6_scope_id;  // a link-local result is only reachable through its interface
      } else {
        continue;
      }
      bool seen = false;
      for (const auto& x : out) seen = seen || x == a;
      if (!seen) out.push_back(a);
    }
    freeaddrinfo(res);
  }
#if defined(_WIN32)
  WSACleanup();
#endif
  return out;
}

Resolver::Resolver(Lookup lookup) : shared_(std::make_shared<Shared>()) {
  shared_->lookup = std::move(lookup);
  std::thread(runWorker, shared_).detach();  // owns a reference; exits on stop
}

Resolver::~Resolver() {
  {
    std::lock_guard lock(shared_->mutex);
    shared_->stop = true;
  }
  shared_->wake.notify_all();
}

Resolver::RequestId Resolver::resolve(const std::string& host, std::uint16_t port, std::uint64_t now_us,
                                      std::uint64_t timeout_us) {
  std::lock_guard lock(shared_->mutex);
  if (shared_->waiting.size() >= kMaxQueued) return 0;
  const RequestId id = shared_->next_id++;
  if (shared_->next_id == 0) shared_->next_id = 1;
  shared_->queue.push_back({id, host, port});
  shared_->waiting[id] = {host, now_us + timeout_us};
  shared_->wake.notify_one();
  return id;
}

std::vector<Resolver::Result> Resolver::poll(std::uint64_t now_us) {
  std::vector<Result> out;
  std::lock_guard lock(shared_->mutex);
  for (auto& r : shared_->done) {
    // A lookup already reported as timed out is dropped.
    if (shared_->waiting.erase(r.id) != 0) out.push_back(std::move(r));
  }
  shared_->done.clear();
  for (auto it = shared_->waiting.begin(); it != shared_->waiting.end();) {
    if (now_us >= it->second.deadline_us) {
      Result r;
      r.id = it->first;
      r.host = it->second.host;
      r.timed_out = true;
      out.push_back(std::move(r));
      // Not started yet: take it off the queue so the worker does not run it.
      for (auto q = shared_->queue.begin(); q != shared_->queue.end(); ++q) {
        if (q->id == it->first) {
          shared_->queue.erase(q);
          break;
        }
      }
      it = shared_->waiting.erase(it);
    } else {
      ++it;
    }
  }
  return out;
}

std::size_t Resolver::pending() const {
  std::lock_guard lock(shared_->mutex);
  return shared_->waiting.size();
}

}  // namespace mpt::net
