#pragma once

// The HTTPS client behind the room browser (ADR 0015 §5, R15-3). Nothing here blocks: start()
// hands a request over and poll() collects the answer. The platform does the work on its own
// threads. This is outside game logic (CLAUDE.md rule 4).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "mpt/net/address.h"

namespace mpt::net::rooms {

struct HttpRequest {
  std::string method;
  std::string target;        // path and query, already percent-encoded
  std::string body;          // JSON, or empty
  std::string bearer;        // the host token, or empty
  std::size_t max_body = 0;  // a longer answer is dropped while it is read (Failure::too_large)
  // Connect to this address of the service instead of looking its name up, so that the service sees
  // the caller's address of that family (R15-22). TLS still checks the name.
  std::optional<NetAddress> connect_to;
};

struct HttpResponse {
  enum class Failure : std::uint8_t {
    none,
    unreachable,  // the request did not get there
    cut_off,      // it was sent, but no whole answer came back: the service may have acted on it
    too_large,
  };
  Failure failure = Failure::none;
  int status = 0;
  std::string body;
  std::uint32_t retry_after_s = 0;  // 0 if the answer had none
};

class IHttpClient {
 public:
  using RequestId = std::uint32_t;
  virtual ~IHttpClient() = default;
  // Never 0. Never blocks either: whatever may take time, opening the system's client included, is
  // done on another thread. What goes wrong there is an answer (unreachable).
  virtual RequestId start(const HttpRequest& request) = 0;
  // The answer, once. nullopt while the request runs. Never blocks.
  virtual std::optional<HttpResponse> poll(RequestId id) = 0;
  // Drops a request and its answer. Finished and unknown ids are ignored.
  virtual void cancel(RequestId id) = 0;
};

// Where the service is: "https://rooms.example" or "https://rooms.example:8443".
struct ServiceAddress {
  bool tls = true;
  std::string host;  // a name or an IP literal, without brackets
  std::uint16_t port = 443;
};
// nullopt unless `url` is only a scheme, a host and maybe a port. "http://" is accepted only with
// `allow_plain_http`, for tests and a server on this machine: it would show the host token and the
// players' addresses to the network.
std::optional<ServiceAddress> parseServiceUrl(std::string_view url, bool allow_plain_http = false);

// The operating system's client: WinHTTP on Windows. nullptr where there is none yet (Linux gets
// libcurl with the Linux track, R15-3).
std::unique_ptr<IHttpClient> makeSystemHttpClient(const ServiceAddress& service);

}  // namespace mpt::net::rooms
