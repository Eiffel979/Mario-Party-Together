#include "mpt/net/lan_addresses.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <utility>

#include "mpt/net/candidates.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
// clang-format on
#else
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#endif

namespace mpt::net {

namespace {

// Nothing for a family that is not IP.
void addAddress(LocalInterface& to, const sockaddr* sa) {
  if (sa == nullptr) return;
  NetAddress a;
  if (sa->sa_family == AF_INET) {
    sockaddr_in in{};
    std::memcpy(&in, sa, sizeof in);
    a.family = NetAddress::Family::ipv4;
    std::memcpy(a.ip.data(), &in.sin_addr, 4);
  } else if (sa->sa_family == AF_INET6) {
    sockaddr_in6 in{};
    std::memcpy(&in, sa, sizeof in);
    a.family = NetAddress::Family::ipv6;
    std::memcpy(a.ip.data(), &in.sin6_addr, 16);
  } else {
    return;
  }
  to.addresses.push_back(a);
}

#ifdef _WIN32

std::vector<LocalInterface> systemInterfaces() {
  constexpr ULONG kFlags =
      GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
  std::vector<std::uint64_t> buffer;  // aligned for the structures in it
  ULONG size = 16 * 1024;
  ULONG r = ERROR_BUFFER_OVERFLOW;
  // The list may grow between two calls.
  for (int tries = 0; tries < 4 && r == ERROR_BUFFER_OVERFLOW; ++tries) {
    buffer.assign(size / sizeof(std::uint64_t) + 1, 0);
    size = static_cast<ULONG>(buffer.size() * sizeof(std::uint64_t));
    r = GetAdaptersAddresses(AF_UNSPEC, kFlags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
  }
  std::vector<LocalInterface> out;
  if (r != NO_ERROR) return out;
  for (const auto* a = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data()); a != nullptr; a = a->Next) {
    LocalInterface i;
    i.up = a->OperStatus == IfOperStatusUp;
    i.loopback = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
    i.has_gateway = a->FirstGatewayAddress != nullptr;
    i.metric = a->Ipv4Enabled ? a->Ipv4Metric : a->Ipv6Metric;
    MIB_IF_ROW2 row{};
    row.InterfaceLuid = a->Luid;
    i.physical = GetIfEntry2(&row) == NO_ERROR && row.InterfaceAndOperStatusFlags.HardwareInterface;
    for (const auto* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
      if (u->DadState == IpDadStatePreferred) addAddress(i, u->Address.lpSockaddr);
    }
    out.push_back(std::move(i));
  }
  return out;
}

#else

std::vector<LocalInterface> systemInterfaces() {
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) != 0) return {};
  std::map<std::string, LocalInterface> found;
  for (const ifaddrs* a = list; a != nullptr; a = a->ifa_next) {
    if (a->ifa_name == nullptr) continue;
    LocalInterface& i = found[a->ifa_name];
    i.up = (a->ifa_flags & IFF_UP) != 0 && (a->ifa_flags & IFF_RUNNING) != 0;
    i.loopback = (a->ifa_flags & IFF_LOOPBACK) != 0;
    addAddress(i, a->ifa_addr);
  }
  freeifaddrs(list);
  for (auto& [name, i] : found) {
    std::error_code ec;
    i.physical = std::filesystem::exists("/sys/class/net/" + name + "/device", ec);
  }
  // The IPv4 default routes: interface, destination 0, gateway, flags, two counts, metric, ...
  std::ifstream routes("/proc/net/route");
  std::string line;
  while (std::getline(routes, line)) {
    std::istringstream in(line);
    std::string name, destination, gateway, flags, refs, uses;
    std::uint32_t metric = 0;
    if (!(in >> name >> destination >> gateway >> flags >> refs >> uses >> metric)) continue;
    const auto i = found.find(name);
    if (i == found.end() || destination != "00000000" || gateway == "00000000") continue;
    i->second.has_gateway = true;
    i->second.metric = metric;
  }
  std::vector<LocalInterface> out;
  for (auto& [name, i] : found) out.push_back(std::move(i));
  return out;
}

#endif

}  // namespace

std::vector<NetAddress> orderLanAddresses(std::span<const LocalInterface> interfaces) {
  struct Ranked {
    int rank;
    bool v6;
    std::uint32_t metric;
    NetAddress address;
  };
  std::vector<Ranked> all;
  for (const LocalInterface& i : interfaces) {
    if (!i.up || i.loopback) continue;
    for (NetAddress a : i.addresses) {
      a.port = 0;
      a.scope_id = 0;
      if (!isHostAddress(a)) continue;
      all.push_back({(i.has_gateway ? 0 : 2) + (i.physical ? 0 : 1), a.family == NetAddress::Family::ipv6, i.metric, a});
    }
  }
  std::stable_sort(all.begin(), all.end(), [](const Ranked& x, const Ranked& y) {
    if (x.rank != y.rank) return x.rank < y.rank;
    if (x.v6 != y.v6) return !x.v6;
    return x.metric < y.metric;
  });
  std::vector<NetAddress> out;
  for (const Ranked& r : all) {
    if (std::find(out.begin(), out.end(), r.address) == out.end()) out.push_back(r.address);
  }
  return out;
}

std::vector<NetAddress> listLanAddresses() { return orderLanAddresses(systemInterfaces()); }

}  // namespace mpt::net
