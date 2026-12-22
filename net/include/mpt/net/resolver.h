#pragma once

// Host name lookups off the game path (P2-37, coordinator ruling 2026-12-16). getaddrinfo blocks
// for as long as DNS takes, so it runs on the resolver's own worker thread; the caller hands in
// requests and drains finished ones with poll(now), which never blocks. Endpoint, StunClient and
// lockstep never resolve. This is outside game logic (CLAUDE.md rule 4): its timing only decides
// when a STUN server or a typed host name becomes usable, never anything a Session sees.
//
// A request that has not finished by its deadline is reported as timed out at once; the lookup
// itself cannot be cancelled and its late answer is dropped. Destroying the resolver never waits
// for a lookup in progress: the worker owns the shared state and exits after its current lookup.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "mpt/net/address.h"

namespace mpt::net {

class Resolver {
 public:
  // Lookup: name and port in, addresses out (empty on failure). Runs on the worker thread.
  using Lookup = std::function<std::vector<NetAddress>(const std::string& host, std::uint16_t port)>;
  using RequestId = std::uint32_t;

  static constexpr std::uint64_t kDefaultTimeoutUs = 5'000'000;
  static constexpr std::size_t kMaxQueued = 32;

  struct Result {
    RequestId id = 0;
    std::string host;
    std::vector<NetAddress> addresses;  // IPv4 and IPv6, in the system's preference order
    bool timed_out = false;
  };

  // The system lookup: getaddrinfo for UDP, both families, AI_ADDRCONFIG.
  static std::vector<NetAddress> systemLookup(const std::string& host, std::uint16_t port);

  explicit Resolver(Lookup lookup = systemLookup);
  ~Resolver();
  Resolver(const Resolver&) = delete;
  Resolver& operator=(const Resolver&) = delete;

  // Queues a lookup; it must finish by now_us + timeout_us. 0 if kMaxQueued are waiting.
  RequestId resolve(const std::string& host, std::uint16_t port, std::uint64_t now_us,
                    std::uint64_t timeout_us = kDefaultTimeoutUs);
  // Finished lookups, and those past their deadline (timed_out, no addresses). Never blocks.
  std::vector<Result> poll(std::uint64_t now_us);
  std::size_t pending() const;

 private:
  struct Shared;
  static void runWorker(std::shared_ptr<Shared> shared);
  std::shared_ptr<Shared> shared_;
};

}  // namespace mpt::net
