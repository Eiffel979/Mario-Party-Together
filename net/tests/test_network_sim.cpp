#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mpt/net/sim/network_sim.h"

using namespace mpt::net::sim;

namespace {

// A payload that carries its own sequence number in its first four bytes, little-endian, so
// tests can check order and content. The bytes are written explicitly so the pinned trace
// hashes do not depend on the host's byte order.
std::vector<std::byte> numbered(std::uint32_t n, std::size_t size = 16) {
  std::vector<std::byte> p(size, std::byte{0xA5});
  for (std::size_t i = 0; i < 4 && i < size; ++i) p[i] = static_cast<std::byte>((n >> (8 * i)) & 0xFF);
  return p;
}

std::uint32_t numberOf(const Datagram& d) {
  std::uint32_t n = 0;
  for (std::size_t i = 0; i < 4 && i < d.payload.size(); ++i) {
    n |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(d.payload[i])) << (8 * i);
  }
  return n;
}

std::vector<Datagram> drain(NetworkSim& sim, EndpointId ep) {
  std::vector<Datagram> out;
  while (auto d = sim.receive(ep)) out.push_back(std::move(*d));
  return out;
}

// Sends `count` datagrams from a to b, one every `interval` us, then lets everything land.
std::vector<Datagram> stream(NetworkSim& sim, EndpointId a, EndpointId b, std::uint32_t count,
                             SimTime interval = kMillisecond, std::size_t size = 16) {
  std::vector<Datagram> got;
  for (std::uint32_t i = 0; i < count; ++i) {
    REQUIRE(sim.send(a, b, numbered(i, size)));
    sim.advanceBy(interval);
    for (auto& d : drain(sim, b)) got.push_back(std::move(d));
  }
  sim.advanceBy(10 * kSecond);
  for (auto& d : drain(sim, b)) got.push_back(std::move(d));
  return got;
}

}  // namespace

TEST_CASE("perfect link delivers immediately, in order, unchanged") {
  NetworkSim sim(1);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  CHECK(a == 1);
  CHECK(b == 2);
  for (std::uint32_t i = 0; i < 5; ++i) CHECK(sim.send(a, b, numbered(i)));
  CHECK(sim.pending(b) == 0);  // nothing is delivered until time is advanced
  sim.advanceTo(0);
  auto got = drain(sim, b);
  REQUIRE(got.size() == 5);
  for (std::uint32_t i = 0; i < 5; ++i) {
    CHECK(numberOf(got[i]) == i);
    CHECK(got[i].from == a);
    CHECK(got[i].to == b);
    CHECK(got[i].send_index == i);
    CHECK(got[i].delivered_at == 0);
    CHECK(got[i].payload == numbered(i));
  }
  CHECK(sim.receive(a) == std::nullopt);
}

TEST_CASE("send refuses unknown endpoints and self-sends") {
  NetworkSim sim(1);
  const EndpointId a = sim.addEndpoint();
  CHECK_FALSE(sim.send(a, a, numbered(0)));
  CHECK_FALSE(sim.send(a, 7, numbered(0)));
  CHECK_FALSE(sim.send(0, a, numbered(0)));
  CHECK(sim.receive(99) == std::nullopt);
  CHECK(sim.pending(99) == 0);
}

TEST_CASE("fixed latency delays every datagram by exactly that much") {
  NetworkSim sim(2);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 30'000;
  sim.setLink(a, b, p);
  sim.advanceTo(5'000);
  sim.send(a, b, numbered(0));
  sim.advanceTo(34'999);
  CHECK(sim.pending(b) == 0);
  CHECK(sim.nextDeliveryTime() == SimTime{35'000});
  sim.advanceTo(35'000);
  auto d = sim.receive(b);
  REQUIRE(d);
  CHECK(d->sent_at == 5'000);
  CHECK(d->delivered_at == 35'000);
  CHECK(sim.nextDeliveryTime() == std::nullopt);

  // The reverse direction is a separate link with the default (perfect) profile.
  sim.send(b, a, numbered(1));
  sim.advanceBy(0);
  CHECK(sim.pending(a) == 1);
}

TEST_CASE("advanceTo never moves time backwards") {
  NetworkSim sim(3);
  sim.advanceTo(100);
  sim.advanceTo(50);
  CHECK(sim.now() == 100);
}

TEST_CASE("jitter stays in bounds and keeps FIFO order unless reordering is asked for") {
  LinkProfile p;
  p.latency_us = 50'000;
  p.jitter_us = 10'000;

  SUBCASE("dense traffic: FIFO holds, so jitter only bunches datagrams up") {
    NetworkSim sim(4);
    const EndpointId a = sim.addEndpoint();
    const EndpointId b = sim.addEndpoint();
    sim.setLink(a, b, p);
    auto got = stream(sim, a, b, 5'000);  // 1 ms apart, much less than the jitter span
    REQUIRE(got.size() == 5'000);
    for (std::uint32_t i = 0; i < got.size(); ++i) {
      CHECK(numberOf(got[i]) == i);
      if (i > 0) CHECK(got[i].delivered_at >= got[i - 1].delivered_at);
      CHECK(got[i].delivered_at - got[i].sent_at >= 40'000);
    }
    CHECK(sim.stats(a, b).reordered == 0);
  }

  SUBCASE("sparse traffic: delays follow the jitter distribution") {
    NetworkSim sim(4);
    const EndpointId a = sim.addEndpoint();
    const EndpointId b = sim.addEndpoint();
    sim.setLink(a, b, p);
    auto got = stream(sim, a, b, 5'000, 25'000);  // wider than the jitter span: no clamping
    REQUIRE(got.size() == 5'000);
    std::uint64_t total_delay = 0;
    SimTime min_delay = ~SimTime{0}, max_delay = 0;
    for (const auto& d : got) {
      const SimTime delay = d.delivered_at - d.sent_at;
      CHECK(delay >= 40'000);
      CHECK(delay <= 60'000);
      total_delay += delay;
      min_delay = std::min(min_delay, delay);
      max_delay = std::max(max_delay, delay);
    }
    const double mean = static_cast<double>(total_delay) / static_cast<double>(got.size());
    CHECK(mean > 49'500.0);
    CHECK(mean < 50'500.0);
    CHECK(min_delay < 41'000);
    CHECK(max_delay > 59'000);
  }
}

TEST_CASE("without FIFO, jitter alone reorders and stays within +/- jitter") {
  NetworkSim sim(5);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 50'000;
  p.jitter_us = 10'000;
  p.preserve_order = false;
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 5'000, 500);
  REQUIRE(got.size() == 5'000);
  for (const auto& d : got) {
    const SimTime delay = d.delivered_at - d.sent_at;
    CHECK(delay >= 40'000);
    CHECK(delay <= 60'000);
  }
  CHECK(sim.stats(a, b).reordered > 0);
}

TEST_CASE("jitter larger than latency clamps the delay at zero") {
  NetworkSim sim(6);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 1'000;
  p.jitter_us = 5'000;
  p.preserve_order = false;
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 2'000, 0);
  REQUIRE(got.size() == 2'000);
  bool saw_zero = false;
  for (const auto& d : got) {
    CHECK(d.delivered_at >= d.sent_at);
    saw_zero = saw_zero || d.delivered_at == d.sent_at;
  }
  CHECK(saw_zero);
}

TEST_CASE("random loss matches its rate") {
  NetworkSim sim(7);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.loss_ppm = 20'000;  // 2 %
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 100'000, 10);
  const LinkStats s = sim.stats(a, b);
  CHECK(s.sent == 100'000);
  CHECK(s.lost_random + s.delivered == 100'000);
  CHECK(got.size() == s.delivered);
  CHECK(s.lost_random > 1'700);  // expected 2'000
  CHECK(s.lost_random < 2'300);
  CHECK(s.lost_burst == 0);
}

TEST_CASE("burst loss clusters losses") {
  NetworkSim sim(8);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.burst_enter_ppm = 10'000;   // a burst starts about every 100 datagrams
  p.burst_exit_ppm = 200'000;   // and lasts about 5
  p.burst_loss_ppm = 1'000'000; // everything in a burst is lost
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 100'000, 10);
  const LinkStats s = sim.stats(a, b);
  CHECK(s.lost_random == 0);
  // Stationary share of the bad state: 0.01 / (0.01 + 0.2) = 4.8 %.
  CHECK(s.lost_burst > 3'800);
  CHECK(s.lost_burst < 5'800);
  // Count runs of consecutive missing numbers: the mean run length should be about 5.
  std::uint64_t runs = 0;
  std::uint32_t expected = 0;
  for (const auto& d : got) {
    if (numberOf(d) != expected) runs++;
    expected = numberOf(d) + 1;
  }
  REQUIRE(runs > 0);
  const double mean_run = static_cast<double>(s.lost_burst) / static_cast<double>(runs);
  CHECK(mean_run > 4.0);
  CHECK(mean_run < 6.0);
}

TEST_CASE("reordering delays some datagrams past later ones") {
  NetworkSim sim(9);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 20'000;
  p.reorder_ppm = 50'000;  // 5 %
  p.reorder_extra_us = 10'000;
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 20'000, 1'000);
  REQUIRE(got.size() == 20'000);
  const LinkStats s = sim.stats(a, b);
  // A held-back datagram is overtaken by up to 10 later ones (1 ms apart); each of
  // those is delivered first, then the held-back one counts as reordered.
  CHECK(s.reordered > 700);  // expected about 900: extra delays of 1 ms or less overtake nothing
  CHECK(s.reordered < 1'100);
  for (const auto& d : got) {
    const SimTime delay = d.delivered_at - d.sent_at;
    CHECK(delay >= 20'000);
    CHECK(delay <= 30'000);
  }
}

TEST_CASE("duplication delivers extra copies with the original's send index") {
  NetworkSim sim(10);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 5'000;
  p.duplicate_ppm = 10'000;  // 1 %
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 50'000, 100);
  const LinkStats s = sim.stats(a, b);
  CHECK(s.duplicated > 400);  // expected 500
  CHECK(s.duplicated < 600);
  CHECK(got.size() == 50'000 + s.duplicated);
  std::vector<int> copies(50'000, 0);
  for (const auto& d : got) {
    CHECK(d.send_index == numberOf(d));
    copies[numberOf(d)]++;
  }
  std::uint64_t doubled = 0;
  for (int c : copies) {
    CHECK(c >= 1);
    CHECK(c <= 2);
    doubled += c == 2 ? 1 : 0;
  }
  CHECK(doubled == s.duplicated);
  CHECK(s.reordered == 0);  // FIFO holds for copies too
}

TEST_CASE("datagrams over the MTU are dropped") {
  NetworkSim sim(11);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.mtu = 1200;
  sim.setLink(a, b, p);
  CHECK(sim.send(a, b, numbered(0, 1200)));
  CHECK(sim.send(a, b, numbered(1, 1201)));
  sim.advanceBy(0);
  auto got = drain(sim, b);
  REQUIRE(got.size() == 1);
  CHECK(numberOf(got[0]) == 0);
  CHECK(sim.stats(a, b).dropped_mtu == 1);
}

TEST_CASE("a bandwidth cap serializes datagrams and tail-drops past the queue limit") {
  NetworkSim sim(12);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.bandwidth_bps = 1'000'000;  // 1000 bytes take 8 ms
  p.queue_limit_us = 20'000;
  sim.setLink(a, b, p);
  for (std::uint32_t i = 0; i < 5; ++i) sim.send(a, b, numbered(i, 1000));
  sim.advanceBy(kSecond);
  auto got = drain(sim, b);
  // Waits: 0, 8, 16 ms are within the limit; 24 and 32 ms are not.
  REQUIRE(got.size() == 3);
  CHECK(got[0].delivered_at == 8'000);
  CHECK(got[1].delivered_at == 16'000);
  CHECK(got[2].delivered_at == 24'000);
  CHECK(sim.stats(a, b).dropped_queue == 2);
}

TEST_CASE("an endpoint's uplink is one queue shared by all of its links") {
  NetworkSim sim(18);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  const EndpointId c = sim.addEndpoint();
  sim.setUplink(a, UplinkProfile{1'000'000, 20'000});  // 1000 bytes take 8 ms
  // Alternate between two links. A per-link cap would deliver at 8, 8, 16, 16 ms; the shared
  // uplink serializes all of them.
  sim.send(a, b, numbered(0, 1000));
  sim.send(a, c, numbered(1, 1000));
  sim.send(a, b, numbered(2, 1000));
  sim.send(a, c, numbered(3, 1000));  // would wait 24 ms: over the limit
  sim.send(b, c, numbered(4, 1000));  // b's uplink is unlimited
  sim.advanceBy(kSecond);
  auto to_b = drain(sim, b);
  auto to_c = drain(sim, c);
  REQUIRE(to_b.size() == 2);
  REQUIRE(to_c.size() == 2);
  CHECK(to_b[0].delivered_at == 8'000);
  CHECK(to_c[0].delivered_at == 0);  // from b
  CHECK(to_c[1].delivered_at == 16'000);
  CHECK(to_b[1].delivered_at == 24'000);
  CHECK(sim.stats(a, c).dropped_uplink_queue == 1);
  CHECK(sim.stats(a, b).dropped_uplink_queue == 0);
  CHECK(sim.totalStats().dropped_queue == 0);
}

TEST_CASE("setDefaultUplink applies to endpoints added afterwards") {
  NetworkSim sim(19);
  const EndpointId a = sim.addEndpoint();
  sim.setDefaultUplink(UplinkProfile{1'000'000, 0});
  const EndpointId b = sim.addEndpoint();
  sim.send(a, b, numbered(0, 1000));
  sim.send(b, a, numbered(1, 1000));
  sim.advanceBy(kSecond);
  CHECK(sim.receive(b)->delivered_at == 0);
  CHECK(sim.receive(a)->delivered_at == 8'000);
}

TEST_CASE("a link outage drops what is sent during it and what lands during it") {
  NetworkSim sim(13);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 10'000;
  sim.setLinkBoth(a, b, p);
  sim.addLinkOutage(a, b, 100'000, 200'000);

  sim.advanceTo(95'000);
  sim.send(a, b, numbered(0));  // lands at 105 ms, inside the outage
  sim.advanceTo(150'000);
  sim.send(a, b, numbered(1));  // sent inside the outage
  sim.send(b, a, numbered(2));  // the other direction is up
  sim.advanceTo(200'000);
  sim.send(a, b, numbered(3));  // end is exclusive: link is up again
  sim.advanceTo(300'000);
  auto got = drain(sim, b);
  REQUIRE(got.size() == 1);
  CHECK(numberOf(got[0]) == 3);
  CHECK(sim.pending(a) == 1);
  CHECK(sim.stats(a, b).dropped_outage == 2);
}

TEST_CASE("an endpoint outage cuts all of its links") {
  NetworkSim sim(14);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  const EndpointId c = sim.addEndpoint();
  sim.addEndpointOutage(b, 0, 1'000);
  sim.send(a, b, numbered(0));
  sim.send(b, c, numbered(1));
  sim.send(a, c, numbered(2));
  sim.advanceTo(1'000);
  sim.send(a, b, numbered(3));
  sim.advanceBy(0);
  CHECK(sim.pending(b) == 1);
  CHECK(sim.pending(c) == 1);
  CHECK(sim.totalStats().dropped_outage == 2);
}

TEST_CASE("a partition separates two groups for its window") {
  NetworkSim sim(15);
  const EndpointId host = sim.addEndpoint();
  const EndpointId p1 = sim.addEndpoint();
  const EndpointId p2 = sim.addEndpoint();
  const EndpointId p3 = sim.addEndpoint();
  const std::array<EndpointId, 2> left{host, p1};
  const std::array<EndpointId, 2> right{p2, p3};
  sim.addPartition(left, right, 0, 500);
  sim.send(host, p1, numbered(0));
  sim.send(p2, p3, numbered(1));
  sim.send(host, p2, numbered(2));
  sim.send(p3, p1, numbered(3));
  sim.advanceTo(500);
  sim.send(host, p3, numbered(4));
  sim.advanceBy(0);
  CHECK(sim.pending(p1) == 1);
  CHECK(sim.pending(p3) == 2);
  CHECK(sim.pending(p2) == 0);
  CHECK(sim.totalStats().dropped_outage == 2);
}

TEST_CASE("disconnect drops in-flight traffic and clears the inbox until reconnect") {
  NetworkSim sim(16);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 10'000;
  sim.setLinkBoth(a, b, p);
  sim.send(a, b, numbered(0));
  sim.advanceTo(10'000);
  CHECK(sim.pending(b) == 1);
  sim.send(a, b, numbered(1));
  sim.disconnect(b);
  CHECK(sim.pending(b) == 0);
  sim.advanceTo(30'000);
  CHECK(sim.pending(b) == 0);
  sim.send(b, a, numbered(2));
  sim.reconnect(b);
  sim.send(a, b, numbered(3));
  sim.advanceTo(50'000);
  auto got = drain(sim, b);
  REQUIRE(got.size() == 1);
  CHECK(numberOf(got[0]) == 3);
  CHECK(sim.pending(a) == 0);
  CHECK(sim.stats(a, b).dropped_outage == 1);
  CHECK(sim.stats(b, a).dropped_outage == 1);
}

TEST_CASE("a short disconnect still delivers stale datagrams that were in flight") {
  NetworkSim sim(20);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 50'000;
  sim.setLinkBoth(a, b, p);
  sim.send(a, b, numbered(0));  // due at 50 ms
  sim.advanceTo(10'000);
  sim.disconnect(b);
  sim.advanceTo(20'000);
  sim.reconnect(b);  // back before the datagram is due
  sim.advanceTo(50'000);
  auto got = drain(sim, b);
  REQUIRE(got.size() == 1);
  CHECK(numberOf(got[0]) == 0);
  CHECK(got[0].sent_at == 0);
  CHECK(got[0].delivered_at == 50'000);
  CHECK(sim.stats(a, b).dropped_outage == 0);

  // The same with a scheduled window that ends before the due time.
  sim.addEndpointOutage(b, 60'000, 70'000);
  sim.send(a, b, numbered(1));  // sent at 50 ms, due at 100 ms
  sim.advanceTo(100'000);
  CHECK(sim.pending(b) == 1);
  CHECK(sim.stats(a, b).dropped_outage == 0);
}

TEST_CASE("deliveries are ordered by time, then by the order they were scheduled") {
  NetworkSim sim(17);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  const EndpointId c = sim.addEndpoint();
  LinkProfile slow;
  slow.latency_us = 2'000;
  sim.setLink(a, c, slow);
  sim.send(a, c, numbered(0));  // lands at 2 ms
  sim.advanceTo(1'000);
  LinkProfile fast;
  fast.latency_us = 1'000;
  sim.setLink(b, c, fast);
  sim.send(b, c, numbered(1));  // also lands at 2 ms, scheduled second
  sim.send(b, c, numbered(2));
  sim.advanceTo(2'000);
  auto got = drain(sim, c);
  REQUIRE(got.size() == 3);
  CHECK(numberOf(got[0]) == 0);
  CHECK(numberOf(got[1]) == 1);
  CHECK(numberOf(got[2]) == 2);
}

TEST_CASE("profileByName knows the CI profiles") {
  CHECK(profileByName("nope") == std::nullopt);
  const auto perfect = profileByName("perfect");
  REQUIRE(perfect);
  CHECK(perfect->latency_us == 0);
  CHECK(perfect->mtu == 0);
  const auto o2 = profileByName("o2");
  REQUIRE(o2);
  CHECK(2 * o2->latency_us == 100'000);  // 100 ms RTT
  CHECK(o2->jitter_us == 20'000);        // +/- 20 ms per direction (ADR 0015 §8)
  CHECK(o2->loss_ppm == 20'000);         // 2 %
  CHECK(o2->reorder_ppm > 0);
  CHECK(o2->duplicate_ppm > 0);
  CHECK(uplinkProfileByName("nope") == std::nullopt);
  CHECK(uplinkProfileByName("o2")->bandwidth_bps == 0);
  CHECK(uplinkProfileByName("bad")->bandwidth_bps == 2'000'000);
  CHECK(profileByName("bad")->bandwidth_bps == 0);  // bad's bottleneck is the shared uplink
  const auto o6 = profileByName("o6");
  REQUIRE(o6);
  CHECK(2 * o6->latency_us == 150'000);
  // O6 is the O2 run at a higher RTT: every other field equals o2's.
  LinkProfile o6_at_o2_latency = *o6;
  o6_at_o2_latency.latency_us = o2->latency_us;
  CHECK(o6_at_o2_latency.jitter_us == o2->jitter_us);
  CHECK(o6_at_o2_latency.loss_ppm == o2->loss_ppm);
  CHECK(o6_at_o2_latency.reorder_ppm == o2->reorder_ppm);
  CHECK(o6_at_o2_latency.reorder_extra_us == o2->reorder_extra_us);
  CHECK(o6_at_o2_latency.duplicate_ppm == o2->duplicate_ppm);
  CHECK(o6_at_o2_latency.mtu == o2->mtu);
  CHECK(o6_at_o2_latency.preserve_order == o2->preserve_order);
  CHECK(o6_at_o2_latency.burst_enter_ppm == o2->burst_enter_ppm);
  CHECK(o6_at_o2_latency.bandwidth_bps == o2->bandwidth_bps);
  for (const char* name : {"lan", "o2", "o6", "bad"}) {
    const auto p = profileByName(name);
    REQUIRE(p);
    CHECK(p->mtu >= 1200);  // ADR 0015 §1.4: datagrams are at most 1200 bytes
  }
}

namespace {

// Four peers in a star around a host, all links on one profile, traffic in both directions:
// the shape of the O2 run.
std::uint64_t starTrace(std::uint64_t seed, const char* profile) {
  NetworkSim sim(seed);
  sim.setDefaultProfile(*profileByName(profile));
  sim.setDefaultUplink(*uplinkProfileByName(profile));
  const EndpointId host = sim.addEndpoint();
  std::array<EndpointId, 3> peers{sim.addEndpoint(), sim.addEndpoint(), sim.addEndpoint()};
  for (std::uint32_t frame = 0; frame < 2'000; ++frame) {
    for (EndpointId p : peers) {
      sim.send(p, host, numbered(frame, 64));
      sim.send(host, p, numbered(frame, 200));
    }
    sim.advanceBy(16'683);  // one frame at 60000/1001 Hz, rounded
    for (EndpointId p : peers) drain(sim, p);
    drain(sim, host);
  }
  sim.advanceBy(kSecond);
  std::uint64_t h = 0;
  for (EndpointId p : peers) {
    for (const auto& [from, to] : {std::pair{p, host}, std::pair{host, p}}) {
      const LinkStats s = sim.stats(from, to);
      for (std::uint64_t v : {s.delivered, s.lost_random, s.lost_burst, s.dropped_queue, s.dropped_uplink_queue,
                              s.duplicated, s.reordered}) {
        h = h * 0x100000001B3ull ^ v;
      }
    }
  }
  return h ^ sim.traceHash();
}

}  // namespace

TEST_CASE("the same seed gives the same trace; another seed does not") {
  for (const char* profile : {"lan", "o2", "o6", "bad"}) {
    CAPTURE(profile);
    CHECK(starTrace(1234, profile) == starTrace(1234, profile));
    CHECK(starTrace(1234, profile) != starTrace(1235, profile));
  }
}

TEST_CASE("traffic on one link does not change what happens on another") {
  // Same seed, extra traffic on another link into the same receiver: every datagram on link
  // 1->2 has the same fate and the same delivery time.
  NetworkSim quiet(99), busy(99);
  for (NetworkSim* sim : {&quiet, &busy}) {
    sim->setDefaultProfile(*profileByName("bad"));
    sim->addEndpoint();
    sim->addEndpoint();
    sim->addEndpoint();
  }
  std::vector<std::pair<std::uint32_t, SimTime>> quiet_got, busy_got;
  auto collect = [](NetworkSim& sim, std::vector<std::pair<std::uint32_t, SimTime>>& out) {
    for (const auto& d : drain(sim, 2)) {
      if (d.from == 1) out.emplace_back(numberOf(d), d.delivered_at);
    }
  };
  for (std::uint32_t i = 0; i < 5'000; ++i) {
    quiet.send(1, 2, numbered(i, 300));
    busy.send(1, 2, numbered(i, 300));
    busy.send(3, 2, numbered(i, 300));
    quiet.advanceBy(1'000);
    busy.advanceBy(1'000);
    collect(quiet, quiet_got);
    collect(busy, busy_got);
  }
  quiet.advanceBy(10 * kSecond);
  busy.advanceBy(10 * kSecond);
  collect(quiet, quiet_got);
  collect(busy, busy_got);
  REQUIRE(quiet_got.size() > 4'000);
  CHECK(quiet_got == busy_got);
  CHECK(busy.stats(3, 2).delivered > 4'000);
  const LinkStats q = quiet.stats(1, 2), b = busy.stats(1, 2);
  CHECK(q.delivered == b.delivered);
  CHECK(q.lost_random == b.lost_random);
  CHECK(q.lost_burst == b.lost_burst);
  CHECK(q.dropped_queue == b.dropped_queue);
  CHECK(q.duplicated == b.duplicated);
  CHECK(q.reordered == b.reordered);
}

TEST_CASE("link seeds do not collide across seeds and endpoint pairs") {
  // With seed ^ (from << 32 | to), seed 0 on link 1->2 and this seed on link 2->1 drew the
  // same PRNG stream.
  const std::uint64_t other_seed = ((1ull << 32) | 2) ^ ((2ull << 32) | 1);
  LinkProfile p;
  p.latency_us = 50'000;
  p.jitter_us = 20'000;
  p.preserve_order = false;
  auto delays = [&](std::uint64_t seed, bool reverse) {
    NetworkSim sim(seed);
    const EndpointId a = sim.addEndpoint();
    const EndpointId b = sim.addEndpoint();
    const EndpointId from = reverse ? b : a;
    const EndpointId to = reverse ? a : b;
    sim.setLink(from, to, p);
    std::vector<SimTime> out;
    for (const auto& d : stream(sim, from, to, 200, 30'000)) out.push_back(d.delivered_at - d.sent_at);
    return out;
  };
  CHECK(delays(0, false) != delays(other_seed, true));
}

TEST_CASE("pinned traces: the o2 and bad star runs are identical on every platform") {
  // If these change, the simulator's behaviour changed: every seeded netplay test result
  // changes with it. Update the values only together with a note in the commit message.
  CHECK(starTrace(20261213, "o2") == 0xA9DC0FD17D1D4A6Eull);
  CHECK(starTrace(20261213, "bad") == 0x1F5E59CF79DD6B42ull);
}

TEST_CASE("setLink keeps the link's PRNG, burst state, queue and statistics") {
  const LinkProfile p = *profileByName("bad");
  auto run = [&](bool reset_midway) {
    NetworkSim sim(31);
    const EndpointId a = sim.addEndpoint();
    const EndpointId b = sim.addEndpoint();
    sim.setLink(a, b, p);
    std::vector<std::pair<std::uint32_t, SimTime>> got;
    for (std::uint32_t i = 0; i < 4'000; ++i) {
      if (reset_midway && i == 2'000) sim.setLink(a, b, p);
      sim.send(a, b, numbered(i, 200));
      sim.advanceBy(1'000);
      for (const auto& d : drain(sim, b)) got.emplace_back(numberOf(d), d.delivered_at);
    }
    sim.advanceBy(10 * kSecond);
    for (const auto& d : drain(sim, b)) got.emplace_back(numberOf(d), d.delivered_at);
    CHECK(sim.stats(a, b).sent == 4'000);
    return got;
  };
  CHECK(run(false) == run(true));
}

TEST_CASE("setDefaultProfile leaves existing links alone") {
  NetworkSim sim(32);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  const EndpointId c = sim.addEndpoint();
  sim.send(a, b, numbered(0));  // creates a->b with the perfect default
  LinkProfile slow;
  slow.latency_us = 10'000;
  sim.setDefaultProfile(slow);
  sim.send(a, b, numbered(1));
  sim.send(a, c, numbered(2));  // a new link: gets the new default
  sim.advanceTo(0);
  CHECK(sim.pending(b) == 2);
  CHECK(sim.pending(c) == 0);
  sim.advanceTo(10'000);
  CHECK(sim.pending(c) == 1);
}

TEST_CASE("a duplicated, reordered datagram arrives twice: the copy in order, the original late") {
  NetworkSim sim(33);
  const EndpointId a = sim.addEndpoint();
  const EndpointId b = sim.addEndpoint();
  LinkProfile p;
  p.latency_us = 10'000;
  p.reorder_ppm = kPpm;       // every original is held back by 1..5 ms
  p.reorder_extra_us = 5'000;
  p.duplicate_ppm = kPpm;     // every datagram is copied; the copy keeps FIFO order
  sim.setLink(a, b, p);
  auto got = stream(sim, a, b, 1'000, 20'000);  // far apart: no overtaking between datagrams
  REQUIRE(got.size() == 2'000);
  const LinkStats s = sim.stats(a, b);
  CHECK(s.duplicated == 1'000);
  CHECK(s.delivered == 2'000);
  CHECK(s.reordered == 0);  // a copy never counts as overtaken by its own original
  for (std::size_t i = 0; i < got.size(); i += 2) {
    const Datagram& copy = got[i];
    const Datagram& original = got[i + 1];
    CHECK(copy.send_index == original.send_index);
    CHECK(numberOf(copy) == numberOf(original));
    CHECK(copy.delivered_at - copy.sent_at == 10'000);
    const SimTime late = original.delivered_at - original.sent_at;
    CHECK(late > 10'000);
    CHECK(late <= 15'000);
  }
}
