#include "mpt/net/sim/network_sim.h"

#include <algorithm>

namespace mpt::net::sim {

namespace {

constexpr std::uint64_t kFnvPrime = 0x100000001B3ull;

std::uint64_t fnvWord(std::uint64_t h, std::uint64_t word) {
  for (int i = 0; i < 8; ++i) {
    h ^= (word >> (8 * i)) & 0xFF;
    h *= kFnvPrime;
  }
  return h;
}

// Each link's PRNG depends only on the seed and its endpoints. The three values are chained
// through SplitMix64 one at a time, so distinct (seed, from, to) triples do not collide the way
// a plain XOR of the seed with (from << 32 | to) would.
std::uint64_t linkSeed(std::uint64_t seed, EndpointId from, EndpointId to) {
  std::uint64_t h = SplitMix64(seed).next();
  h = SplitMix64(h ^ from).next();
  return SplitMix64(h ^ (static_cast<std::uint64_t>(to) << 32)).next();
}

bool inWindow(SimTime t, SimTime start, SimTime end) { return t >= start && t < end; }

// Trace event kinds. Values are part of the pinned trace hashes: never renumber.
enum TraceKind : std::uint64_t {
  kTraceDelivered = 1,
  kTraceLostRandom = 2,
  kTraceLostBurst = 3,
  kTraceDroppedMtu = 4,
  kTraceDroppedQueue = 5,
  kTraceDroppedOutage = 6,
  kTraceDroppedUplinkQueue = 7,
};

}  // namespace

std::optional<LinkProfile> profileByName(std::string_view name) {
  LinkProfile p;
  if (name == "perfect") return p;
  p.mtu = 1472;  // UDP payload of a 1500-byte Ethernet frame over IPv4
  if (name == "lan") {
    p.latency_us = 500;
    p.jitter_us = 200;
    return p;
  }
  // Phase-2 plan O2: 100 ms RTT, 20 ms jitter, 2 % loss, reordering and duplication.
  // "20 ms jitter" is a per-direction delay variation, triangular over +/- 20 ms around the
  // base latency (architect ruling on ADR 0015 §8).
  p.latency_us = 50'000;
  p.jitter_us = 20'000;
  p.loss_ppm = 20'000;
  p.reorder_ppm = 10'000;
  p.reorder_extra_us = 20'000;
  p.duplicate_ppm = 5'000;
  if (name == "o2") return p;
  if (name == "o6") {  // phase-2 plan O6: the O2 run at 150 ms RTT; nothing else changes
    p.latency_us = 75'000;
    return p;
  }
  p = LinkProfile{};
  p.mtu = 1472;
  if (name == "bad") {  // worse than any exit criterion: for robustness tests
    p.latency_us = 100'000;
    p.jitter_us = 40'000;
    p.loss_ppm = 50'000;
    p.burst_enter_ppm = 5'000;
    p.burst_exit_ppm = 250'000;
    p.burst_loss_ppm = 800'000;
    p.reorder_ppm = 30'000;
    p.reorder_extra_us = 50'000;
    p.duplicate_ppm = 20'000;
    return p;  // its 2 Mbit/s bottleneck is the endpoint's uplink: uplinkProfileByName
  }
  return std::nullopt;
}

std::optional<UplinkProfile> uplinkProfileByName(std::string_view name) {
  if (!profileByName(name)) return std::nullopt;
  UplinkProfile u;
  if (name == "bad") {
    u.bandwidth_bps = 2'000'000;
    u.queue_limit_us = 200'000;
  }
  return u;
}

NetworkSim::NetworkSim(std::uint64_t seed) : seed_(seed) {}

EndpointId NetworkSim::addEndpoint() {
  endpoints_.emplace_back();
  endpoints_.back().uplink = default_uplink_;
  return static_cast<EndpointId>(endpoints_.size());
}

void NetworkSim::setUplink(EndpointId endpoint, const UplinkProfile& uplink) {
  if (!known(endpoint)) return;
  endpoints_[endpoint - 1].uplink = uplink;
}

NetworkSim::Link& NetworkSim::link(EndpointId from, EndpointId to) {
  const LinkKey key{from, to};
  auto it = links_.find(key);
  if (it == links_.end()) {
    it = links_.try_emplace(key, default_profile_, SimRng(linkSeed(seed_, from, to))).first;
  }
  return it->second;
}

void NetworkSim::setLink(EndpointId from, EndpointId to, const LinkProfile& profile) {
  if (!known(from) || !known(to) || from == to) return;
  link(from, to).profile = profile;
}

void NetworkSim::setLinkBoth(EndpointId a, EndpointId b, const LinkProfile& profile) {
  setLink(a, b, profile);
  setLink(b, a, profile);
}

void NetworkSim::addLinkOutage(EndpointId from, EndpointId to, SimTime start, SimTime end) {
  if (!known(from) || !known(to) || from == to || end <= start) return;
  link(from, to).outages.push_back({start, end});
}

void NetworkSim::addEndpointOutage(EndpointId endpoint, SimTime start, SimTime end) {
  if (!known(endpoint) || end <= start) return;
  endpoints_[endpoint - 1].outages.push_back({start, end});
}

void NetworkSim::addPartition(std::span<const EndpointId> group_a, std::span<const EndpointId> group_b,
                              SimTime start, SimTime end) {
  for (EndpointId a : group_a) {
    for (EndpointId b : group_b) {
      addLinkOutage(a, b, start, end);
      addLinkOutage(b, a, start, end);
    }
  }
}

void NetworkSim::disconnect(EndpointId endpoint) {
  if (!known(endpoint)) return;
  Endpoint& e = endpoints_[endpoint - 1];
  e.connected = false;
  e.inbox = {};
}

void NetworkSim::reconnect(EndpointId endpoint) {
  if (!known(endpoint)) return;
  endpoints_[endpoint - 1].connected = true;
}

bool NetworkSim::endpointDown(EndpointId id, SimTime t) const {
  const Endpoint& e = endpoints_[id - 1];
  if (!e.connected) return true;
  return std::any_of(e.outages.begin(), e.outages.end(),
                     [t](const Window& w) { return inWindow(t, w.start, w.end); });
}

bool NetworkSim::linkDown(const Link& l, EndpointId from, EndpointId to, SimTime t) const {
  if (endpointDown(from, t) || endpointDown(to, t)) return true;
  return std::any_of(l.outages.begin(), l.outages.end(),
                     [t](const Window& w) { return inWindow(t, w.start, w.end); });
}

SimTime NetworkSim::jitteredDelay(Link& l) {
  const std::int64_t j = l.profile.jitter_us;
  std::int64_t delay = l.profile.latency_us;
  if (j > 0) {
    // Sum of two uniform draws: triangular on [-j, +j], mean 0.
    const auto span = static_cast<std::uint64_t>(j) + 1;
    delay += static_cast<std::int64_t>(l.rng.below(span) + l.rng.below(span)) - j;
  }
  return delay < 0 ? 0 : static_cast<SimTime>(delay);
}

void NetworkSim::trace(std::uint64_t kind, const Datagram& d, SimTime t) {
  std::uint64_t h = trace_hash_;
  h = fnvWord(h, kind);
  h = fnvWord(h, (static_cast<std::uint64_t>(d.from) << 32) | d.to);
  h = fnvWord(h, d.send_index);
  h = fnvWord(h, t);
  h = fnvWord(h, d.payload.size());
  for (std::byte b : d.payload) {
    h ^= static_cast<std::uint64_t>(b);
    h *= kFnvPrime;
  }
  trace_hash_ = h;
}

void NetworkSim::schedule(Datagram datagram, SimTime due) {
  in_flight_.push(InFlight{due, next_order_++, std::move(datagram)});
}

bool NetworkSim::send(EndpointId from, EndpointId to, std::span<const std::byte> payload) {
  if (!known(from) || !known(to) || from == to) return false;
  Link& l = link(from, to);
  const LinkProfile& p = l.profile;
  l.stats.sent++;

  Datagram d;
  d.from = from;
  d.to = to;
  d.sent_at = now_;
  d.send_index = l.next_send_index++;
  d.payload.assign(payload.begin(), payload.end());

  if (linkDown(l, from, to, now_)) {
    l.stats.dropped_outage++;
    trace(kTraceDroppedOutage, d, now_);
    return true;
  }
  if (p.mtu != 0 && payload.size() > p.mtu) {
    l.stats.dropped_mtu++;
    trace(kTraceDroppedMtu, d, now_);
    return true;
  }

  // Serialization: first the sender's shared uplink, then the link's own bottleneck. A
  // datagram lost later still used both.
  const std::uint64_t bits = static_cast<std::uint64_t>(payload.size()) * 8;
  auto txTime = [bits](std::uint64_t bps) { return (bits * kSecond + bps - 1) / bps; };
  SimTime depart = now_;
  Endpoint& sender = endpoints_[from - 1];
  if (sender.uplink.bandwidth_bps != 0) {
    const SimTime start = std::max(depart, sender.uplink_next_free);
    if (sender.uplink.queue_limit_us != 0 && start - depart > sender.uplink.queue_limit_us) {
      l.stats.dropped_uplink_queue++;
      trace(kTraceDroppedUplinkQueue, d, now_);
      return true;
    }
    sender.uplink_next_free = start + txTime(sender.uplink.bandwidth_bps);
    depart = sender.uplink_next_free;
  }
  if (p.bandwidth_bps != 0) {
    const SimTime start = std::max(depart, l.next_free);
    if (p.queue_limit_us != 0 && start - depart > p.queue_limit_us) {
      l.stats.dropped_queue++;
      trace(kTraceDroppedQueue, d, now_);
      return true;
    }
    l.next_free = start + txTime(p.bandwidth_bps);
    depart = l.next_free;
  }

  // Burst loss: this datagram's fate follows the current state, then the chain steps.
  if (p.burst_enter_ppm != 0 || p.burst_exit_ppm != 0) {
    const bool lost = l.burst_bad && l.rng.chancePpm(p.burst_loss_ppm);
    l.burst_bad = l.burst_bad ? !l.rng.chancePpm(p.burst_exit_ppm) : l.rng.chancePpm(p.burst_enter_ppm);
    if (lost) {
      l.stats.lost_burst++;
      trace(kTraceLostBurst, d, now_);
      return true;
    }
  }
  if (l.rng.chancePpm(p.loss_ppm)) {
    l.stats.lost_random++;
    trace(kTraceLostRandom, d, now_);
    return true;
  }

  SimTime due = depart + jitteredDelay(l);
  if (l.rng.chancePpm(p.reorder_ppm)) {
    due += 1 + l.rng.below(std::max<std::uint32_t>(p.reorder_extra_us, 1));
  } else if (p.preserve_order) {
    due = std::max(due, l.last_fifo_delivery);
    l.last_fifo_delivery = due;
  }

  const bool duplicate = l.rng.chancePpm(p.duplicate_ppm);
  if (duplicate) {
    SimTime copy_due = depart + jitteredDelay(l);
    if (p.preserve_order) {
      copy_due = std::max(copy_due, l.last_fifo_delivery);
      l.last_fifo_delivery = copy_due;
    }
    l.stats.duplicated++;
    schedule(d, due);
    schedule(std::move(d), copy_due);
  } else {
    schedule(std::move(d), due);
  }
  return true;
}

void NetworkSim::deliver(InFlight&& item) {
  Datagram& d = item.datagram;
  Link& l = link(d.from, d.to);
  if (linkDown(l, d.from, d.to, item.due)) {
    l.stats.dropped_outage++;
    trace(kTraceDroppedOutage, d, item.due);
    return;
  }
  d.delivered_at = item.due;
  l.stats.delivered++;
  l.stats.bytes_delivered += d.payload.size();
  if (l.any_delivered && d.send_index < l.highest_delivered_index) {
    l.stats.reordered++;
  } else {
    l.highest_delivered_index = d.send_index;
    l.any_delivered = true;
  }
  trace(kTraceDelivered, d, item.due);
  endpoints_[d.to - 1].inbox.push(std::move(d));
}

void NetworkSim::advanceTo(SimTime t) {
  if (t < now_) return;
  while (!in_flight_.empty() && in_flight_.top().due <= t) {
    // Move the payload out instead of copying it. The heap's order depends only on due and
    // order, which the move leaves intact, so pop() still works.
    InFlight item = std::move(const_cast<InFlight&>(in_flight_.top()));
    in_flight_.pop();
    now_ = item.due;
    deliver(std::move(item));
  }
  now_ = t;
}

std::optional<SimTime> NetworkSim::nextDeliveryTime() const {
  if (in_flight_.empty()) return std::nullopt;
  return in_flight_.top().due;
}

std::optional<Datagram> NetworkSim::receive(EndpointId endpoint) {
  if (!known(endpoint)) return std::nullopt;
  auto& inbox = endpoints_[endpoint - 1].inbox;
  if (inbox.empty()) return std::nullopt;
  Datagram d = std::move(inbox.front());
  inbox.pop();
  return d;
}

std::size_t NetworkSim::pending(EndpointId endpoint) const {
  return known(endpoint) ? endpoints_[endpoint - 1].inbox.size() : 0;
}

LinkStats NetworkSim::stats(EndpointId from, EndpointId to) const {
  auto it = links_.find(LinkKey{from, to});
  return it == links_.end() ? LinkStats{} : it->second.stats;
}

LinkStats NetworkSim::totalStats() const {
  LinkStats total;
  for (const auto& [key, l] : links_) {
    const LinkStats& s = l.stats;
    total.sent += s.sent;
    total.delivered += s.delivered;
    total.bytes_delivered += s.bytes_delivered;
    total.lost_random += s.lost_random;
    total.lost_burst += s.lost_burst;
    total.dropped_mtu += s.dropped_mtu;
    total.dropped_queue += s.dropped_queue;
    total.dropped_uplink_queue += s.dropped_uplink_queue;
    total.dropped_outage += s.dropped_outage;
    total.duplicated += s.duplicated;
    total.reordered += s.reordered;
  }
  return total;
}

}  // namespace mpt::net::sim
