// The real IUpnpBackend on miniupnpc 2.3.x (BSD-3-Clause, ADR 0012). Runs only on
// UpnpPortMapper's worker thread: every call here blocks on the network (SSDP discovery waits up
// to kDiscoverMs for answers, then each SOAP request waits for the router).
//
// It only maps on a gateway that is connected and has a public external address: behind a
// second NAT (UPNP_PRIVATEIP_IGD, or a private, shared or loopback external address) a mapping
// on the first router would not make us reachable, so none is made.

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#endif

#include <miniupnpc/miniupnpc.h>
#include <miniupnpc/upnpcommands.h>
#include <miniupnpc/upnperrors.h>

#include "mpt/net/candidates.h"
#include "mpt/net/upnp.h"

namespace mpt::net {

namespace {

constexpr int kDiscoverMs = 2000;
constexpr const char* kDescription = "Mario Party Together netplay";
constexpr int kConflictInMappingEntry = 718;
constexpr int kOnlyPermanentLeasesSupported = 725;
constexpr int kExternalPortTries = 4;

// Addresses a mapping would not make reachable from the internet.
bool publicIpv4(const NetAddress& a) {
  if (a.family != NetAddress::Family::ipv4) return false;
  const auto& ip = a.ip;
  if (ip[0] == 0 || ip[0] == 10 || ip[0] == 127 || ip[0] >= 224) return false;
  if (ip[0] == 100 && (ip[1] & 0xC0) == 64) return false;  // 100.64/10, carrier-grade NAT
  if (ip[0] == 169 && ip[1] == 254) return false;
  if (ip[0] == 172 && (ip[1] & 0xF0) == 16) return false;
  if (ip[0] == 192 && ip[1] == 168) return false;
  return true;
}

// Holds Winsock started for the lifetime of one call (Windows counts starts and cleanups).
struct NetworkingScope {
#if defined(_WIN32)
  bool ok = false;
  NetworkingScope() {
    WSADATA wsa;
    ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  }
  ~NetworkingScope() {
    if (ok) WSACleanup();
  }
#else
  bool ok = true;
#endif
};

// A discovered, connected gateway with a public address. Frees miniupnpc's allocations.
struct Gateway {
  UPNPUrls urls{};
  IGDdatas data{};
  std::array<char, 64> lan{};
  std::array<char, 64> wan{};
  bool valid = false;
  ~Gateway() {
    if (valid) FreeUPNPUrls(&urls);
  }
};

std::unique_ptr<Gateway> discover() {
  int error = 0;
  UPNPDev* devices = upnpDiscover(kDiscoverMs, nullptr, nullptr, UPNP_LOCAL_PORT_ANY, 0, 2, &error);
  if (devices == nullptr) return nullptr;
  auto g = std::make_unique<Gateway>();
  const int r = UPNP_GetValidIGD(devices, &g->urls, &g->data, g->lan.data(), static_cast<int>(g->lan.size()),
                                 g->wan.data(), static_cast<int>(g->wan.size()));
  freeUPNPDevlist(devices);
  // 0: none found; -1: error. The URLs are filled in for any other answer.
  if (r != UPNP_NO_IGD && r != -1) g->valid = true;
  if (r != UPNP_CONNECTED_IGD) return nullptr;  // not connected, or a private address (double NAT)
  return g;
}

class MiniupnpcBackend final : public IUpnpBackend {
 public:
  std::optional<Mapping> add(std::uint16_t internal_port, std::uint32_t lease_s) override {
    NetworkingScope net;
    if (!net.ok) return std::nullopt;
    const auto g = discover();
    if (!g) return std::nullopt;
    const char* control = g->urls.controlURL;
    const char* service = g->data.first.servicetype;

    std::array<char, 40> ext_ip{};
    if (UPNP_GetExternalIPAddress(control, service, ext_ip.data()) != UPNPCOMMAND_SUCCESS) return std::nullopt;
    auto external = parseIpLiteral(ext_ip.data());
    if (!external || !publicIpv4(*external)) return std::nullopt;

    const std::string in_port = std::to_string(internal_port);
    std::string lease = std::to_string(lease_s);
    // The same external port as the game socket's first, then a few others if it is taken.
    for (int k = 0; k < kExternalPortTries; ++k) {
      const auto ext_port = static_cast<std::uint16_t>(
          k == 0 ? internal_port : 49152 + (internal_port + static_cast<unsigned>(k) * 7919u) % 16383u);
      const std::string ext = std::to_string(ext_port);
      int r = UPNP_AddPortMapping(control, service, ext.c_str(), in_port.c_str(), g->lan.data(), kDescription, "UDP",
                                  nullptr, lease.c_str());
      if (r == kOnlyPermanentLeasesSupported && lease != "0") {
        lease = "0";
        r = UPNP_AddPortMapping(control, service, ext.c_str(), in_port.c_str(), g->lan.data(), kDescription, "UDP",
                                nullptr, lease.c_str());
      }
      if (r == kConflictInMappingEntry) continue;
      if (r != UPNPCOMMAND_SUCCESS) return std::nullopt;
      Mapping m;
      m.external = *external;
      m.external.port = ext_port;
      m.internal_port = internal_port;
      m.lease_s = lease == "0" ? 0 : lease_s;
      m.gateway = std::string(control) + '\n' + service;
      return m;
    }
    return std::nullopt;
  }

  void remove(const Mapping& m) override {
    const auto split = m.gateway.find('\n');
    if (split == std::string::npos) return;
    NetworkingScope net;
    if (!net.ok) return;
    const std::string control = m.gateway.substr(0, split);
    const std::string service = m.gateway.substr(split + 1);
    const std::string ext = std::to_string(m.external.port);
    UPNP_DeletePortMapping(control.c_str(), service.c_str(), ext.c_str(), "UDP", nullptr);
  }
};

}  // namespace

std::shared_ptr<IUpnpBackend> makeMiniupnpcBackend() { return std::make_shared<MiniupnpcBackend>(); }

}  // namespace mpt::net
