#pragma once

// Deterministic network simulator (ADR 0015 §8, P2-32). Used by every netplay test in public
// CI and by the dump-lane runs (O2, O3, O6).
//
// - Virtual time in microseconds. The caller advances it; nothing reads a wall clock and
//   nothing runs on another thread.
// - Endpoints exchange datagrams over directed links. Each link has its own LinkProfile and
//   its own PRNG, derived from the simulator seed and the link's endpoints, so traffic on one
//   link never changes what happens on another, unless the two links share a capped uplink
//   (UplinkProfile): then they share one send queue and delay each other.
// - The same seed and the same sequence of calls give the same deliveries on every platform.
//   traceHash() summarizes them so tests can pin a trace.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <queue>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "mpt/net/sim/sim_rng.h"

namespace mpt::net::sim {

using SimTime = std::uint64_t;     // microseconds since the simulator started
using EndpointId = std::uint32_t;  // returned by NetworkSim::addEndpoint, starting at 1

inline constexpr SimTime kMillisecond = 1000;
inline constexpr SimTime kSecond = 1000 * kMillisecond;
inline constexpr std::uint32_t kPpm = 1'000'000;  // probabilities are parts per million

// Behaviour of one direction of a link. All probabilities are per datagram, in ppm.
struct LinkProfile {
  std::uint32_t latency_us = 0;  // base one-way delay
  // Each datagram's delay is latency_us plus an offset in [-jitter_us, +jitter_us]
  // (triangular distribution), clamped at 0.
  std::uint32_t jitter_us = 0;
  // With preserve_order, a datagram is never delivered before one sent earlier on the same
  // link (jitter then only bunches datagrams up, as on a real FIFO path). Reordering then
  // comes only from reorder_ppm.
  bool preserve_order = true;
  std::uint32_t loss_ppm = 0;  // independent random loss
  // Gilbert-Elliott burst loss: a two-state chain stepped once per datagram. In the bad
  // state a datagram is lost with burst_loss_ppm. All three 0: no burst loss.
  std::uint32_t burst_enter_ppm = 0;  // good -> bad
  std::uint32_t burst_exit_ppm = 0;   // bad -> good
  std::uint32_t burst_loss_ppm = 0;
  // A reordered datagram gets an extra delay in [1, reorder_extra_us] and skips the FIFO
  // clamp, so later datagrams can overtake it.
  std::uint32_t reorder_ppm = 0;
  std::uint32_t reorder_extra_us = 0;
  // A duplicated datagram is delivered twice; the copy gets its own jitter.
  std::uint32_t duplicate_ppm = 0;
  std::uint32_t mtu = 0;  // largest payload in bytes; larger datagrams are dropped. 0: no limit
  // A bottleneck on this path only: serialization at bandwidth_bps bits per second, with its
  // own queue per link. For the sender's access link, shared by all of its links, use the
  // endpoint's UplinkProfile instead. 0: unlimited.
  std::uint64_t bandwidth_bps = 0;
  // With a bandwidth cap: drop a datagram that would wait longer than this in the link's
  // queue (tail drop). 0: unlimited queue.
  std::uint32_t queue_limit_us = 0;
};

// An endpoint's uplink: one send queue shared by every link from that endpoint, like a home
// upload. A datagram is serialized here first, then by its link's own bandwidth_bps, if any.
struct UplinkProfile {
  std::uint64_t bandwidth_bps = 0;   // 0: unlimited
  std::uint32_t queue_limit_us = 0;  // tail drop past this wait; 0: unlimited queue
};

// Named profiles for CI (ADR 0015 §8): "perfect", "lan", "o2", "o6", "bad". The values are
// per direction. "o2" (100 ms RTT, 20 ms jitter) is 50 ms each way with a triangular
// variation of +/- 20 ms per direction; "o6" is "o2" at 75 ms each way (150 ms RTT).
std::optional<LinkProfile> profileByName(std::string_view name);
// The uplink that goes with each named profile: unlimited except "bad" (2 Mbit/s, 200 ms queue).
std::optional<UplinkProfile> uplinkProfileByName(std::string_view name);

struct Datagram {
  EndpointId from = 0;
  EndpointId to = 0;
  SimTime sent_at = 0;
  SimTime delivered_at = 0;
  std::uint64_t send_index = 0;  // per-link send order, starting at 0; a duplicate keeps its original's
  std::vector<std::byte> payload;
};

struct LinkStats {
  std::uint64_t sent = 0;         // datagrams handed to send()
  std::uint64_t delivered = 0;    // datagrams placed in the receiver's inbox (copies included)
  std::uint64_t bytes_delivered = 0;
  std::uint64_t lost_random = 0;  // loss_ppm
  std::uint64_t lost_burst = 0;   // Gilbert-Elliott bad state
  std::uint64_t dropped_mtu = 0;
  std::uint64_t dropped_queue = 0;         // the link's own queue (LinkProfile::queue_limit_us)
  std::uint64_t dropped_uplink_queue = 0;  // the sender's shared uplink queue
  std::uint64_t dropped_outage = 0;  // link or endpoint down at send or delivery time
  std::uint64_t duplicated = 0;      // extra copies created
  std::uint64_t reordered = 0;       // delivered after a datagram sent later on this link
};

class NetworkSim {
 public:
  explicit NetworkSim(std::uint64_t seed);

  // Adds an endpoint and returns its id (1, 2, 3, ...).
  EndpointId addEndpoint();

  // The profile for links without their own. Applies to links used afterwards; a link that
  // already exists keeps its profile.
  void setDefaultProfile(const LinkProfile& profile) { default_profile_ = profile; }
  // Sets one direction. Keeps the link's PRNG, burst state and statistics.
  void setLink(EndpointId from, EndpointId to, const LinkProfile& profile);
  void setLinkBoth(EndpointId a, EndpointId b, const LinkProfile& profile);
  // The uplink for endpoints added afterwards; existing endpoints keep theirs.
  void setDefaultUplink(const UplinkProfile& uplink) { default_uplink_ = uplink; }
  // Sets one endpoint's uplink. Keeps what is already queued on it.
  void setUplink(EndpointId endpoint, const UplinkProfile& uplink);

  // Outages: a datagram is dropped if its link or either endpoint is down at the moment it
  // is sent or at the moment it is due. Only those two instants count: an outage that starts
  // and ends while a datagram is in flight does not touch it, so after a short disconnect
  // stale datagrams still arrive, as on a real path. Windows are half-open: [start, end).
  void addLinkOutage(EndpointId from, EndpointId to, SimTime start, SimTime end);
  void addEndpointOutage(EndpointId endpoint, SimTime start, SimTime end);
  // Cuts every link between the two groups, both directions, for [start, end).
  void addPartition(std::span<const EndpointId> group_a, std::span<const EndpointId> group_b,
                    SimTime start, SimTime end);
  // Takes an endpoint down until reconnect(). Its inbox is cleared. Datagrams due while it is
  // down are dropped; datagrams still in flight at reconnect() are delivered when due.
  void disconnect(EndpointId endpoint);
  void reconnect(EndpointId endpoint);

  // Sends a datagram at now(). Returns false only if an endpoint id is unknown or from == to;
  // a datagram the network drops still returns true, as a real socket would.
  bool send(EndpointId from, EndpointId to, std::span<const std::byte> payload);

  // Moves time forward and delivers everything due up to and including t. t < now() is
  // ignored.
  void advanceTo(SimTime t);
  void advanceBy(SimTime dt) { advanceTo(now_ + dt); }
  SimTime now() const { return now_; }

  // The earliest delivery still in flight, if any.
  std::optional<SimTime> nextDeliveryTime() const;

  // The oldest delivered datagram for the endpoint, in delivery order (ties: send order).
  std::optional<Datagram> receive(EndpointId endpoint);
  std::size_t pending(EndpointId endpoint) const;

  // Statistics of one direction. A link that was never used reads as all zeros.
  LinkStats stats(EndpointId from, EndpointId to) const;
  LinkStats totalStats() const;

  // A 64-bit summary of every delivery and drop so far, in event order.
  std::uint64_t traceHash() const { return trace_hash_; }

 private:
  struct Window {
    SimTime start;
    SimTime end;
  };
  struct Link {
    Link(const LinkProfile& p, SimRng r) : profile(p), rng(r) {}
    LinkProfile profile;
    SimRng rng;
    bool burst_bad = false;
    SimTime next_free = 0;         // bandwidth: when the sender's queue is empty again
    SimTime last_fifo_delivery = 0;
    std::uint64_t next_send_index = 0;
    std::uint64_t highest_delivered_index = 0;
    bool any_delivered = false;
    std::vector<Window> outages{};
    LinkStats stats{};
  };
  struct Endpoint {
    UplinkProfile uplink{};
    SimTime uplink_next_free = 0;  // when the shared send queue is empty again
    bool connected = true;
    std::vector<Window> outages;
    std::queue<Datagram> inbox;
  };
  struct InFlight {
    SimTime due;
    std::uint64_t order;  // global tie-break: the order the copies were scheduled
    Datagram datagram;
  };
  struct LaterFirst {
    bool operator()(const InFlight& a, const InFlight& b) const {
      return a.due != b.due ? a.due > b.due : a.order > b.order;
    }
  };

  using LinkKey = std::pair<EndpointId, EndpointId>;

  bool known(EndpointId id) const { return id >= 1 && id <= endpoints_.size(); }
  Link& link(EndpointId from, EndpointId to);
  bool endpointDown(EndpointId id, SimTime t) const;
  bool linkDown(const Link& l, EndpointId from, EndpointId to, SimTime t) const;
  SimTime jitteredDelay(Link& l);
  void schedule(Datagram datagram, SimTime due);
  void deliver(InFlight&& item);
  void trace(std::uint64_t kind, const Datagram& d, SimTime t);

  std::uint64_t seed_;
  SimTime now_ = 0;
  LinkProfile default_profile_{};
  UplinkProfile default_uplink_{};
  std::vector<Endpoint> endpoints_;  // index id - 1
  std::map<LinkKey, Link> links_;
  std::priority_queue<InFlight, std::vector<InFlight>, LaterFirst> in_flight_;
  std::uint64_t next_order_ = 0;
  std::uint64_t trace_hash_ = 0xCBF29CE484222325ull;
};

}  // namespace mpt::net::sim
