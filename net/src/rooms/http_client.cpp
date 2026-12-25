#include "mpt/net/rooms/http_client.h"

#include <algorithm>

#include "mpt/net/candidates.h"

namespace mpt::net::rooms {

std::optional<ServiceAddress> parseServiceUrl(std::string_view url, bool allow_plain_http) {
  ServiceAddress out;
  if (url.starts_with("https://")) {
    url.remove_prefix(8);
  } else if (allow_plain_http && url.starts_with("http://")) {
    url.remove_prefix(7);
    out.tls = false;
    out.port = 80;
  } else {
    return std::nullopt;
  }
  if (url.ends_with('/')) url.remove_suffix(1);
  if (url.empty() || url.size() > 253) return std::nullopt;
  const bool plain = std::all_of(url.begin(), url.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           std::string_view("-._[]:").find(c) != std::string_view::npos;
  });
  if (!plain) return std::nullopt;
  std::string with_port(url);
  // A port is there if a colon follows the host (or the bracket that ends an IPv6 literal).
  const auto colon = with_port.rfind(':');
  const auto bracket = with_port.rfind(']');
  if (colon == std::string::npos || (bracket != std::string::npos && colon < bracket)) {
    with_port += ':' + std::to_string(out.port);
  }
  const auto parsed = parseHostPort(with_port);
  if (!parsed) return std::nullopt;
  out.host = parsed->host;
  out.port = parsed->port;
  return out;
}

#if !defined(_WIN32)
std::unique_ptr<IHttpClient> makeSystemHttpClient(const ServiceAddress&) { return nullptr; }
#endif

}  // namespace mpt::net::rooms
