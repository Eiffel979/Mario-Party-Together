#pragma once

// UPnP-IGD port mapping for a netplay candidate (ADR 0015 §4.1, P2-37). The router is asked to
// forward a UDP port on its public address to the game socket's port; the result is a `upnp`
// candidate, which also lets a join go ahead when both NATs are symmetric (§4.3).
//
// Router calls block (SSDP discovery alone waits for answers), so they run on the mapper's own
// worker thread and poll(now) collects what finished, as with Resolver. The router side is an
// IUpnpBackend: the miniupnpc one (BSD-3-Clause, ADR 0012) or a fake in tests.
//
// All router calls run in order on that one thread. An add cancelled while it runs (stop, a
// timeout, the mapper destroyed) is undone by the worker as soon as the router answers, before
// the next call, so the undo cannot close a port a newer add got.
//
// Exit limit: the worker is detached, so a removal still queued or running when the process
// exits is cut off. Call stop() and then flush() at exit; it waits at most 2 s. A router slower
// than that (or one that never answers) keeps the mapping until its lease ends: up to kLeaseS
// (1 h), or until the router restarts or the user removes it, on routers that only grant
// permanent leases.

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "mpt/net/address.h"
#include "mpt/net/candidates.h"

namespace mpt::net {

class IUpnpBackend {
 public:
  struct Mapping {
    NetAddress external;            // the router's public address and the mapped port
    std::uint16_t internal_port = 0;
    std::uint32_t lease_s = 0;      // the lease the backend asked for and the router took; 0 = until removed (#166)
    std::string gateway;            // the backend's own handle for remove()
  };
  virtual ~IUpnpBackend() = default;
  // Finds a gateway and maps a UDP port to `internal_port` on this host. Blocking. nullopt if
  // there is no gateway or it refused.
  virtual std::optional<Mapping> add(std::uint16_t internal_port, std::uint32_t lease_s) = 0;
  // Removes a mapping this backend made. Blocking, best effort.
  virtual void remove(const Mapping& mapping) = 0;
};

// The miniupnpc backend (net/src/upnp_miniupnpc.cpp): SSDP discovery, then a UDP mapping on a
// connected gateway with a public IPv4 address. Not exercised in CI (no router there); tests use
// a fake backend.
std::shared_ptr<IUpnpBackend> makeMiniupnpcBackend();

class UpnpPortMapper {
 public:
  static constexpr std::uint32_t kLeaseS = 3600;            // asked for; renewed at half
  static constexpr std::uint64_t kTimeoutUs = 10'000'000;   // for one add, discovery included
  static constexpr std::chrono::milliseconds kMaxFlush{2000};  // flush() never waits longer

  enum class State : std::uint8_t { idle, mapping, mapped, failed };

  explicit UpnpPortMapper(std::shared_ptr<IUpnpBackend> backend);
  // Removes the mapping, and any add still running or not yet collected, on the worker; never
  // waits for the router (see the exit limit above).
  ~UpnpPortMapper();
  UpnpPortMapper(const UpnpPortMapper&) = delete;
  UpnpPortMapper& operator=(const UpnpPortMapper&) = delete;

  // Maps `internal_port` (the game socket's). Ignored while mapping or mapped.
  void start(std::uint16_t internal_port, std::uint64_t now_us);
  // Collects results, renews the lease at half time and times out. Never blocks.
  void poll(std::uint64_t now_us);
  // Removes the mapping (on the worker) and goes idle.
  void stop();
  // Waits, in real time, until every queued router call has finished, at most min(limit,
  // kMaxFlush). For the shell at exit, after stop(). False if the router took longer.
  bool flush(std::chrono::milliseconds limit = kMaxFlush);

  State state() const { return state_; }
  // The upnp candidate while mapped.
  std::optional<Candidate> candidate() const;
  // True once after the candidate appeared, changed or went away.
  bool takeChanged();

 private:
  struct Shared;
  static void runWorker(std::shared_ptr<Shared> shared);
  void submitAdd(std::uint64_t now_us);
  void submitRemove(const IUpnpBackend::Mapping& m);
  // Makes every earlier add stale. Locked: the caller holds shared_->mutex.
  void cancelLocked();
  void cancel();

  std::shared_ptr<Shared> shared_;
  State state_ = State::idle;
  std::uint16_t internal_port_ = 0;
  std::optional<IUpnpBackend::Mapping> mapping_;
  std::uint64_t attempt_ = 0;        // the add whose answer counts
  std::uint64_t deadline_us_ = 0;
  std::uint64_t renew_at_us_ = 0;
  bool renewing_ = false;
  bool changed_ = false;
};

}  // namespace mpt::net
