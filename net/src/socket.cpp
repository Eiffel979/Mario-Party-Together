#include "mpt/net/socket.h"

#include <cstring>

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
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "mpt/net/wire/packet.h"

namespace mpt::net {

namespace {

#if defined(_WIN32)
using NativeSocket = SOCKET;
using IoLen = int;
constexpr NativeSocket kInvalid = INVALID_SOCKET;
void closeNative(NativeSocket s) { closesocket(s); }
bool startNetworking() {
  static const bool started = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  return started;
}
bool setNonBlocking(NativeSocket s) {
  u_long on = 1;
  return ioctlsocket(s, FIONBIO, &on) == 0;
}
#else
using NativeSocket = int;
using IoLen = std::size_t;
constexpr NativeSocket kInvalid = -1;
void closeNative(NativeSocket s) { ::close(s); }
bool startNetworking() { return true; }
bool setNonBlocking(NativeSocket s) {
  const int flags = fcntl(s, F_GETFL, 0);
  return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
#endif

NativeSocket native(std::uintptr_t h) { return static_cast<NativeSocket>(h); }

constexpr std::uint8_t kV4MappedPrefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};

NetAddress fromSockaddr(const sockaddr_storage& ss) {
  NetAddress a;
  if (ss.ss_family == AF_INET) {
    const auto& in = reinterpret_cast<const sockaddr_in&>(ss);
    a.family = NetAddress::Family::ipv4;
    std::memcpy(a.ip.data(), &in.sin_addr, 4);
    a.port = ntohs(in.sin_port);
  } else if (ss.ss_family == AF_INET6) {
    const auto& in6 = reinterpret_cast<const sockaddr_in6&>(ss);
    a.port = ntohs(in6.sin6_port);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&in6.sin6_addr);
    if (std::memcmp(bytes, kV4MappedPrefix, sizeof kV4MappedPrefix) == 0) {
      a.family = NetAddress::Family::ipv4;
      std::memcpy(a.ip.data(), bytes + 12, 4);
    } else {
      a.family = NetAddress::Family::ipv6;
      std::memcpy(a.ip.data(), bytes, 16);
      a.scope_id = in6.sin6_scope_id;  // a link-local peer is answered on its interface (qa A9)
    }
  }
  return a;
}

// Fills ss for `to`; on a dual-stack IPv6 socket IPv4 peers become v4-mapped addresses.
bool toSockaddr(const NetAddress& to, bool v6_socket, sockaddr_storage& ss, socklen_t& len) {
  std::memset(&ss, 0, sizeof ss);
  if (to.family == NetAddress::Family::ipv4 && !v6_socket) {
    auto& in = reinterpret_cast<sockaddr_in&>(ss);
    in.sin_family = AF_INET;
    in.sin_port = htons(to.port);
    std::memcpy(&in.sin_addr, to.ip.data(), 4);
    len = sizeof in;
    return true;
  }
  if (!v6_socket || to.family == NetAddress::Family::sim) return false;
  auto& in6 = reinterpret_cast<sockaddr_in6&>(ss);
  in6.sin6_family = AF_INET6;
  in6.sin6_port = htons(to.port);
  auto* bytes = reinterpret_cast<std::uint8_t*>(&in6.sin6_addr);
  if (to.family == NetAddress::Family::ipv4) {
    std::memcpy(bytes, kV4MappedPrefix, sizeof kV4MappedPrefix);
    std::memcpy(bytes + 12, to.ip.data(), 4);
  } else {
    std::memcpy(bytes, to.ip.data(), 16);
    in6.sin6_scope_id = to.scope_id;
  }
  len = sizeof in6;
  return true;
}

}  // namespace

std::unique_ptr<UdpSocket> UdpSocket::open(std::uint16_t port, std::string* error) { return openOn(port, false, error); }
std::unique_ptr<UdpSocket> UdpSocket::openLoopback(std::string* error) { return openOn(0, true, error); }

std::unique_ptr<UdpSocket> UdpSocket::openOn(std::uint16_t port, bool loopback, std::string* error) {
  auto fail = [&](const char* what) -> std::unique_ptr<UdpSocket> {
    if (error) *error = what;
    return nullptr;
  };
  if (!startNetworking()) return fail("networking could not be started");

  std::unique_ptr<UdpSocket> sock(new UdpSocket());
  sock->buffer_.resize(2048);  // larger than any datagram we accept, so oversize ones are seen whole

  NativeSocket s = loopback ? kInvalid : ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (s != kInvalid) {
    int off = 0;
    if (setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off) == 0) {
      sockaddr_in6 any{};
      any.sin6_family = AF_INET6;
      any.sin6_port = htons(port);
      any.sin6_addr = in6addr_any;
      if (::bind(s, reinterpret_cast<const sockaddr*>(&any), sizeof any) == 0) {
        sock->dual_stack_ = true;
      }
    }
    if (!sock->dual_stack_) {
      closeNative(s);
      s = kInvalid;
    }
  }
  if (s == kInvalid) {
    s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalid) return fail("no UDP socket could be created");
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_port = htons(port);
    any.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (::bind(s, reinterpret_cast<const sockaddr*>(&any), sizeof any) != 0) {
      closeNative(s);
      return fail("the UDP port is in use or not allowed");
    }
  }
  if (!setNonBlocking(s)) {
    closeNative(s);
    return fail("the UDP socket could not be made non-blocking");
  }
  sockaddr_storage local{};
  socklen_t len = sizeof local;
  if (::getsockname(s, reinterpret_cast<sockaddr*>(&local), &len) == 0) sock->port_ = fromSockaddr(local).port;
  sock->handle_ = static_cast<std::uintptr_t>(s);
  return sock;
}

UdpSocket::~UdpSocket() {
  if (handle_ != 0) closeNative(native(handle_));
}

bool UdpSocket::send(const NetAddress& to, std::span<const std::byte> payload) {
  if (payload.size() > wire::kMaxDatagram) return false;
  sockaddr_storage ss;
  socklen_t len = 0;
  if (!toSockaddr(to, dual_stack_, ss, len)) return false;
  const auto sent = ::sendto(native(handle_), reinterpret_cast<const char*>(payload.data()),
                             static_cast<IoLen>(payload.size()), 0, reinterpret_cast<const sockaddr*>(&ss), len);
  return sent >= 0 && static_cast<std::size_t>(sent) == payload.size();
}

std::optional<ReceivedDatagram> UdpSocket::receive() {
  for (;;) {
    sockaddr_storage from{};
    socklen_t len = sizeof from;
    const auto got = ::recvfrom(native(handle_), reinterpret_cast<char*>(buffer_.data()),
                                static_cast<IoLen>(buffer_.size()), 0, reinterpret_cast<sockaddr*>(&from), &len);
    if (got < 0) {
#if defined(_WIN32)
      // A previous send to a closed port shows up here as WSAECONNRESET: skip it and read on.
      // A datagram larger than the buffer is cut off and reported as WSAEMSGSIZE: drop it.
      const int err = WSAGetLastError();
      if (err == WSAECONNRESET || err == WSAEMSGSIZE) continue;
#else
      if (errno == EINTR || errno == ECONNREFUSED) continue;
#endif
      return std::nullopt;  // would block, or an error: nothing to read now
    }
    ReceivedDatagram d;
    d.from = fromSockaddr(from);
    d.payload.assign(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(got));
    return d;
  }
}

bool SimSocket::send(const NetAddress& to, std::span<const std::byte> payload) {
  if (to.family != NetAddress::Family::sim) return false;
  return net_.send(self_, to.simEndpoint(), payload);
}

std::optional<ReceivedDatagram> SimSocket::receive() {
  auto d = net_.receive(self_);
  if (!d) return std::nullopt;
  ReceivedDatagram r;
  r.from = NetAddress::sim(d->from);
  r.payload = std::move(d->payload);
  return r;
}

}  // namespace mpt::net
