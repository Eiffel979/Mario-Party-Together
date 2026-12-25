#include "mpt/server/clients.h"

#include "mpt/net/candidates.h"

namespace mpt::server {

namespace {

// With an IPv4-mapped address in its IPv4 form.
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

}  // namespace

std::optional<net::NetAddress> clientAddress(std::string_view peer, std::span<const std::string> header) {
  const auto source = parseSource(peer);
  if (!source || !isLoopback(*source) || header.empty()) return source;
  // Twice: the proxy appended a line of its own to one the client sent, and which is which is unknown.
  if (header.size() != 1) return std::nullopt;
  return parseSource(lastEntry(header[0]));
}

std::optional<ConnectionLimit::Key> ConnectionLimit::keyOf(std::string_view peer) const {
  const auto source = parseSource(peer);
  if (!source || (proxied_ && isLoopback(*source))) return std::nullopt;
  return source->source().bytes();
}

bool ConnectionLimit::enter(std::string_view peer) {
  const auto key = keyOf(peer);
  if (!key) return true;
  const std::lock_guard lock(mutex_);
  return ++connections_[*key] <= max_;
}

void ConnectionLimit::leave(std::string_view peer) {
  const auto key = keyOf(peer);
  if (!key) return;
  const std::lock_guard lock(mutex_);
  const auto it = connections_.find(*key);
  if (it != connections_.end() && --it->second == 0) connections_.erase(it);
}

}  // namespace mpt::server
