#pragma once

// The HTTP front of the reference server: a thin shell over RoomService (cpp-httplib). It reads
// requests, waits in long polls and writes responses; every rule is in RoomService. Plain HTTP:
// a reverse proxy in front of it ends TLS (ADR 0015 §5.1). It logs nothing about requests.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "mpt/server/room_service.h"

namespace mpt::server {

// The front's time. Real for a server, moved by hand in tests.
class Clock {
 public:
  virtual ~Clock() = default;
  virtual std::int64_t nowMs() = 0;
  virtual void sleepMs(std::int64_t ms) = 0;
};

class HttpFront {
 public:
  struct Options {
    // The header in which a reverse proxy on this machine names the client, e.g. X-Forwarded-For
    // (its last entry counts). Empty: the TCP peer is the client. Trusted from loopback peers
    // only, so a client that reaches the port directly cannot choose its address.
    std::string source_header;
    // Tests only: a request starts (true) or its answer is ready (false).
    std::function<void(bool starts)> on_request;
    // Tests only: answers a target before anything else does.
    std::function<std::optional<ApiResponse>(std::string_view target)> intercept;
  };

  HttpFront(RoomService& service, Clock& clock, Options options);
  ~HttpFront();
  HttpFront(const HttpFront&) = delete;
  HttpFront& operator=(const HttpFront&) = delete;

  // Binds; port 0 picks a free one. The bound port, or nothing on failure.
  std::optional<int> bind(const std::string& address, int port);
  void run();   // serves until stop(); once
  void stop();  // from any thread, also before run()

  // Expires rooms while no request comes.
  void tick();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mpt::server
