#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "mpt/net/reliable.h"
#include "mpt/net/sim/network_sim.h"
#include "mpt/net/wire/byte_io.h"

using namespace mpt::net;

namespace {

constexpr std::uint64_t kMs = 1000;
constexpr std::uint16_t kAppType = 0x0201;

std::vector<std::byte> numbered(std::uint32_t n, std::size_t size = 8) {
  std::vector<std::byte> b(size, std::byte{0});
  for (std::size_t i = 0; i < size; ++i) b[i] = static_cast<std::byte>((n >> (8 * (i % 4))) + i);
  return b;
}

struct Side {
  explicit Side(std::uint64_t now) : link(now) {}
  ReliableLink link;
  std::uint64_t next_seq = 1;
  std::vector<DeliveredMessage> got;

  void collect() {
    for (auto& d : link.takeDelivered()) got.push_back(std::move(d));
  }
};

// Sends everything `from` has to `to` at once; drop(seq) decides losses.
void pump(Side& from, Side& to, std::uint64_t now, const std::function<bool(std::uint64_t)>& drop = {}) {
  for (auto& payload : from.link.flush(now, from.next_seq)) {
    const std::uint64_t seq = from.next_seq++;
    if (drop && drop(seq)) continue;
    to.link.onPacket(seq, payload, now);
  }
  to.collect();
}

// A crafted payload with the given ack prefix and messages.
std::vector<std::byte> craft(std::uint64_t ack, const std::vector<wire::MessageView>& messages) {
  wire::DataPrefix p;
  p.ack = ack;
  wire::MessageStreamWriter w(p);
  for (const auto& m : messages) REQUIRE(w.add(m));
  return w.payload();
}

}  // namespace

TEST_CASE("reliable messages arrive once and in order, and acks empty the send queue") {
  Side a(0), b(0);
  for (std::uint32_t i = 0; i < 100; ++i) REQUIRE(a.link.sendReliable(kAppType, numbered(i)));
  std::uint64_t now = 0;
  for (int round = 0; round < 10; ++round, now += 16 * kMs) {
    pump(a, b, now);
    pump(b, a, now);
  }
  REQUIRE(b.got.size() == 100);
  for (std::uint32_t i = 0; i < 100; ++i) {
    CHECK(b.got[i].type == kAppType);
    CHECK(b.got[i].reliable);
    CHECK(b.got[i].body == numbered(i));
  }
  CHECK(a.link.reliableInFlight() == 0);
  CHECK(a.link.queuedBytes() == 0);
  CHECK(a.link.retransmissions() == 0);
}

TEST_CASE("reliable delivery survives heavy loss in both directions") {
  Side a(0), b(0);
  for (std::uint32_t i = 0; i < 400; ++i) {
    REQUIRE(a.link.sendReliable(kAppType, numbered(i, 1 + (i * 37) % 900)));
    REQUIRE(b.link.sendReliable(kAppType, numbered(i + 1000, 3)));
  }
  // Loses 40 % of the packets, in a fixed pattern.
  auto lossy = [](std::uint64_t seq) { return (seq * 2654435761u) % 10 < 4; };
  std::uint64_t now = 0;
  for (int round = 0; round < 1500 && (a.got.size() < 400 || b.got.size() < 400); ++round, now += 16 * kMs) {
    pump(a, b, now, lossy);
    pump(b, a, now, lossy);
  }
  REQUIRE(b.got.size() == 400);
  REQUIRE(a.got.size() == 400);
  for (std::uint32_t i = 0; i < 400; ++i) {
    CHECK(b.got[i].body == numbered(i, 1 + (i * 37) % 900));
    CHECK(a.got[i].body == numbered(i + 1000, 3));
  }
  CHECK(a.link.retransmissions() > 0);
  CHECK_FALSE(a.link.closed());
  CHECK_FALSE(b.link.closed());
}

TEST_CASE("large reliable messages are fragmented and put back together") {
  Side a(0), b(0);
  std::vector<std::byte> big(ReliableLink::kMaxMessage);
  for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::byte>(i * 7 + (i >> 9));
  std::vector<std::byte> medium(ReliableLink::maxReliableBody() + 1, std::byte{0x33});
  REQUIRE(a.link.sendReliable(kAppType, big));
  REQUIRE(a.link.sendReliable(kAppType + 1, medium, true));
  REQUIRE(a.link.sendReliable(kAppType + 2, numbered(5)));
  CHECK_FALSE(a.link.sendReliable(kAppType, std::vector<std::byte>(ReliableLink::kMaxMessage + 1)));

  auto lossy = [](std::uint64_t seq) { return seq % 3 == 0; };
  std::uint64_t now = 0;
  for (int round = 0; round < 500 && b.got.size() < 3; ++round, now += 16 * kMs) {
    pump(a, b, now, lossy);
    pump(b, a, now, lossy);
  }
  REQUIRE(b.got.size() == 3);
  CHECK(b.got[0].body == big);
  CHECK(b.got[1].type == kAppType + 1);
  CHECK(b.got[1].critical);
  CHECK(b.got[1].body == medium);
  CHECK(b.got[2].body == numbered(5));
}

TEST_CASE("unreliable messages go once, and their tags are reported when acknowledged") {
  Side a(0), b(0);
  REQUIRE(a.link.sendUnreliable(kAppType, numbered(1), false, 11));
  pump(a, b, 0);  // delivered
  REQUIRE(a.link.sendUnreliable(kAppType, numbered(2), false, 22));
  pump(a, b, 1 * kMs, [](std::uint64_t) { return true; });  // lost
  REQUIRE(b.got.size() == 1);
  CHECK_FALSE(b.got[0].reliable);
  CHECK(b.got[0].body == numbered(1));
  pump(b, a, 2 * kMs);
  CHECK(a.link.takeAckedTags() == std::vector<std::uint64_t>{11});
  pump(a, b, 3 * kMs);  // nothing queued: the lost message is not resent
  CHECK(b.got.size() == 1);
  CHECK_FALSE(a.link.sendUnreliable(kAppType, std::vector<std::byte>(ReliableLink::maxUnreliableBody() + 1)));
}

TEST_CASE("a reliable tag is reported once the peer holds that message and every one before it") {
  Side a(0), b(0);
  REQUIRE(a.link.sendReliable(kAppType, numbered(1)));
  pump(a, b, 0, [](std::uint64_t) { return true; });  // lost
  REQUIRE(a.link.sendReliable(kAppType, numbered(2), false, 7));
  pump(a, b, 1 * kMs);  // the tagged one arrives, but b cannot deliver it yet
  CHECK(b.got.empty());
  pump(b, a, 2 * kMs);
  CHECK(a.link.takeDeliveredTags().empty());  // acked, but message 1 is still missing
  CHECK(a.link.takeAckedTags().empty());      // reliable tags never show up as unreliable ones
  pump(a, b, 3'000 * kMs);  // message 1 is resent
  REQUIRE(b.got.size() == 2);
  CHECK(b.got[1].body == numbered(2));
  pump(b, a, 3'001 * kMs);
  CHECK(a.link.takeDeliveredTags() == std::vector<std::uint64_t>{7});
  CHECK(a.link.takeDeliveredTags().empty());
  // A fragmented message reports once, when its last piece is acknowledged.
  REQUIRE(a.link.sendReliable(kAppType, std::vector<std::byte>(3 * ReliableLink::maxFragmentBody()), false, 8));
  for (std::uint64_t t = 3'002; t < 3'010; ++t) {
    pump(a, b, t * kMs);
    pump(b, a, t * kMs);
  }
  CHECK(a.link.takeDeliveredTags() == std::vector<std::uint64_t>{8});
}

TEST_CASE("transport message types are reserved and the send queue is bounded") {
  ReliableLink link(0);
  CHECK_FALSE(link.sendReliable(0x0001, numbered(1)));
  CHECK_FALSE(link.sendUnreliable(0x00FF, numbered(1)));
  CHECK_FALSE(link.sendReliable(0x0000, numbered(1)));
  const std::vector<std::byte> chunk(60'000);
  std::size_t queued = 0;
  while (link.sendReliable(kAppType, chunk)) queued++;
  CHECK(queued == ReliableLink::kMaxQueuedBytes / chunk.size());
  CHECK(link.queuedBytes() <= ReliableLink::kMaxQueuedBytes);
}

TEST_CASE("an idle link sends keep-alives every 250 ms and does not ping-pong acks") {
  Side a(0), b(0);
  pump(a, b, 0);  // first packets: pings
  pump(b, a, 0);
  pump(a, b, 0);
  pump(b, a, 0);
  // Everything is acknowledged: nothing is due until the keep-alive or the next ping.
  CHECK(a.link.flush(100 * kMs, a.next_seq).empty());
  CHECK(b.link.flush(100 * kMs, b.next_seq).empty());
  auto keepalive = a.link.flush(260 * kMs, a.next_seq);
  REQUIRE(keepalive.size() == 1);
  CHECK(keepalive[0].size() == wire::kDataPrefixSize);  // the ack prefix alone
  b.link.onPacket(a.next_seq++, keepalive[0], 260 * kMs);
  CHECK(b.link.lastReceiveUs() == 260 * kMs);
  // b's own keep-alive is due too (it last sent at 0); a bare keep-alive needs no ack, so a,
  // which sent at 260 ms, has nothing to answer with.
  auto b_keepalive = b.link.flush(261 * kMs, b.next_seq);
  REQUIRE(b_keepalive.size() == 1);
  CHECK(b_keepalive[0].size() == wire::kDataPrefixSize);
  a.link.onPacket(b.next_seq++, b_keepalive[0], 261 * kMs);
  CHECK(a.link.flush(262 * kMs, a.next_seq).empty());
}

TEST_CASE("RTT comes from ping and pong and sets the retransmission timeout") {
  Side a(0), b(0);
  CHECK(a.link.rtoUs() == ReliableLink::kInitialRtoUs);
  // a pings at 0; b receives it at 40 ms and answers; a receives the pong at 80 ms.
  auto ping = a.link.flush(0, a.next_seq);
  b.link.onPacket(a.next_seq++, ping[0], 40 * kMs);
  auto pong = b.link.flush(40 * kMs, b.next_seq);
  a.link.onPacket(b.next_seq++, pong[0], 80 * kMs);
  REQUIRE(a.link.smoothedRttUs());
  CHECK(*a.link.smoothedRttUs() == 80 * kMs);
  CHECK(a.link.rttSamples().size() == 1);
  CHECK(a.link.rtoUs() == 80 * kMs + 4 * 40 * kMs);
  // A replayed or forged pong adds no sample.
  a.link.onPacket(b.next_seq++, pong[0], 90 * kMs);
  CHECK(a.link.rttSamples().size() == 1);
}

TEST_CASE("Ping tokens count from the link's creation, not the machine's clock (qa A8)") {
  const std::uint64_t uptime = 9'000'000'000;  // the link is made 2.5 hours after boot
  Side a(uptime), b(uptime);
  auto ping = a.link.flush(uptime + 30 * kMs, a.next_seq);
  REQUIRE(ping.size() == 1);
  wire::MessageStreamReader reader(ping[0]);
  wire::MessageView m;
  REQUIRE(reader.next(m) == wire::MessageStreamReader::Next::message);
  REQUIRE(m.type == static_cast<std::uint16_t>(TransportMsg::ping));
  wire::ByteReader r(m.body);
  CHECK(r.u64() == 30 * kMs);
  // The RTT still comes out right.
  b.link.onPacket(a.next_seq++, ping[0], uptime + 50 * kMs);
  auto pong = b.link.flush(uptime + 50 * kMs, b.next_seq);
  a.link.onPacket(b.next_seq++, pong[0], uptime + 70 * kMs);
  REQUIRE(a.link.smoothedRttUs());
  CHECK(*a.link.smoothedRttUs() == 40 * kMs);
}

TEST_CASE("closing sends one Close and the peer sees the reason") {
  Side a(0), b(0);
  pump(a, b, 0);
  pump(b, a, 0);
  REQUIRE(a.link.sendReliable(kAppType, numbered(1)));
  a.link.close(CloseReason::normal);
  CHECK(a.link.closed());
  CHECK_FALSE(a.link.sendReliable(kAppType, numbered(1)));
  auto out = a.link.flush(1 * kMs, a.next_seq);
  REQUIRE(out.size() == 1);
  b.link.onPacket(a.next_seq++, out[0], 1 * kMs);
  CHECK(b.link.closed());
  CHECK(b.link.closedByPeer());
  CHECK(b.link.closeReason() == CloseReason::normal);
  CHECK(a.link.flush(2 * kMs, a.next_seq).empty());
  CHECK(b.link.flush(2 * kMs, b.next_seq).empty());
}

TEST_CASE("protocol violations close the link with malformed or protocol") {
  ReliableLink link(0);
  std::vector<std::byte> body(8);

  SUBCASE("a payload shorter than the ack prefix") {
    link.onPacket(1, std::vector<std::byte>(5), 0);
    CHECK(link.closeReason() == CloseReason::malformed);
  }
  SUBCASE("an ack for a packet never sent") {
    link.onPacket(1, craft(7, {}), 0);
    CHECK(link.closeReason() == CloseReason::malformed);
  }
  SUBCASE("a reliable message beyond the window") {
    wire::MessageView m;
    m.type = kAppType;
    m.flags = wire::kFlagReliable;
    m.rel_seq = static_cast<std::uint16_t>(ReliableLink::kSendWindow);
    m.body = body;
    link.onPacket(1, craft(0, {m}), 0);
    CHECK(link.closeReason() == CloseReason::malformed);
  }
  SUBCASE("a ping with the wrong size") {
    wire::MessageView m;
    m.type = static_cast<std::uint16_t>(TransportMsg::ping);
    m.body = std::span(body).first(3);
    link.onPacket(1, craft(0, {m}), 0);
    CHECK(link.closeReason() == CloseReason::malformed);
  }
  SUBCASE("an unknown critical transport message") {
    wire::MessageView m;
    m.type = 0x0042;
    m.flags = wire::kFlagCritical;
    link.onPacket(1, craft(0, {m}), 0);
    CHECK(link.closeReason() == CloseReason::protocol);
  }
  SUBCASE("an unknown transport message without the critical flag is skipped") {
    wire::MessageView skip;
    skip.type = 0x0042;
    wire::MessageView app;
    app.type = kAppType;
    app.body = body;
    link.onPacket(1, craft(0, {skip, app}), 0);
    CHECK_FALSE(link.closed());
    CHECK(link.takeDelivered().size() == 1);
  }
  SUBCASE("a bad fragment") {
    wire::MessageView f;
    f.type = kAppType;
    f.flags = wire::kFlagReliable | wire::kFlagFragment;
    f.frag_count = 1;  // fewer than 2
    f.body = body;
    link.onPacket(1, craft(0, {f}), 0);
    CHECK(link.closeReason() == CloseReason::malformed);
  }
}

TEST_CASE("a stalled reassembly and a silent peer close the link with timeout") {
  SUBCASE("10 s after the last fragment, even while keep-alives arrive") {
    ReliableLink link(0);
    std::vector<std::byte> body(100);
    wire::MessageView f;
    f.type = kAppType;
    f.flags = wire::kFlagReliable | wire::kFlagFragment;
    f.frag_count = 2;
    f.body = body;
    link.onPacket(1, craft(0, {f}), 0);
    link.onPacket(2, craft(0, {}), 9'000 * kMs);
    link.update(9'999 * kMs);
    CHECK_FALSE(link.closed());
    link.update(10'000 * kMs);
    CHECK(link.closeReason() == CloseReason::timeout);
  }
  SUBCASE("nothing received for 10 s") {
    ReliableLink link(0);
    link.onPacket(1, craft(0, {}), 1'000 * kMs);
    link.update(10'999 * kMs);
    CHECK_FALSE(link.closed());
    link.update(11'000 * kMs);
    CHECK(link.closeReason() == CloseReason::timeout);
  }
}

TEST_CASE("duplicated and reordered packets deliver each reliable message once") {
  Side a(0), b(0);
  for (std::uint32_t i = 0; i < 20; ++i) REQUIRE(a.link.sendReliable(kAppType, numbered(i, 400)));
  auto out = a.link.flush(0, a.next_seq);
  REQUIRE(out.size() > 2);
  // Deliver in reverse, then everything again.
  for (std::size_t i = out.size(); i-- > 0;) b.link.onPacket(a.next_seq + i, out[i], 0);
  for (std::size_t i = 0; i < out.size(); ++i) b.link.onPacket(a.next_seq + i, out[i], 0);
  b.collect();
  REQUIRE(b.got.size() == 20);
  for (std::uint32_t i = 0; i < 20; ++i) CHECK(b.got[i].body == numbered(i, 400));
}

TEST_CASE("two links exchange messages over the bad network profile") {
  using namespace mpt::net::sim;
  NetworkSim net(77);
  net.setDefaultProfile(*profileByName("bad"));
  const EndpointId ea = net.addEndpoint();
  const EndpointId eb = net.addEndpoint();
  Side a(0), b(0);
  std::vector<std::byte> blob(30'000);
  for (std::size_t i = 0; i < blob.size(); ++i) blob[i] = static_cast<std::byte>(i % 251);
  for (std::uint32_t i = 0; i < 200; ++i) REQUIRE(a.link.sendReliable(kAppType, numbered(i, 50)));
  REQUIRE(a.link.sendReliable(kAppType + 1, blob));
  for (std::uint32_t i = 0; i < 200; ++i) REQUIRE(b.link.sendReliable(kAppType, numbered(i, 20)));

  // Each datagram is the 8-byte packet seq, then the payload (no encryption in this test).
  auto sendAll = [&](Side& s, EndpointId from, EndpointId to) {
    for (auto& p : s.link.flush(net.now(), s.next_seq)) {
      std::vector<std::byte> d;
      wire::ByteWriter w(d, 8 + p.size());
      w.u64(s.next_seq++);
      w.bytes(p);
      net.send(from, to, d);
    }
  };
  auto receiveAll = [&](Side& s, EndpointId at) {
    while (auto d = net.receive(at)) {
      wire::ByteReader r(d->payload);
      const std::uint64_t seq = r.u64();
      s.link.onPacket(seq, r.rest(), net.now());
    }
    s.collect();
  };
  for (int tick = 0; tick < 60 * 120 && (a.got.size() < 200 || b.got.size() < 201); ++tick) {
    sendAll(a, ea, eb);
    sendAll(b, eb, ea);
    net.advanceBy(16 * kMillisecond);
    receiveAll(a, ea);
    receiveAll(b, eb);
    a.link.update(net.now());
    b.link.update(net.now());
  }
  REQUIRE(b.got.size() == 201);
  REQUIRE(a.got.size() == 200);
  for (std::uint32_t i = 0; i < 200; ++i) {
    CHECK(b.got[i].body == numbered(i, 50));
    CHECK(a.got[i].body == numbered(i, 20));
  }
  CHECK(b.got[200].body == blob);
  CHECK_FALSE(a.link.closed());
  CHECK_FALSE(b.link.closed());
}

TEST_CASE("ack bits reach back exactly 32 packets (qa B1)") {
  // The sender has sent 34 packets so the acks are legal; only 1 and 34 arrive.
  ReliableLink sender(0);
  for (std::uint64_t seq = 1; seq <= 34; ++seq) {
    REQUIRE(sender.sendReliable(kAppType, numbered(static_cast<std::uint32_t>(seq))));
    (void)sender.flush(seq * kMs, seq);
  }
  auto ackOf = [](ReliableLink& link, std::uint64_t now, std::uint64_t seq) {
    auto out = link.flush(now, seq);
    REQUIRE_FALSE(out.empty());
    wire::ByteReader r(out[0]);
    wire::DataPrefix p;
    p.ack = r.u64();
    p.ack_bits = r.u32();
    return p;
  };
  SUBCASE("1 then 34: packet 1 is 33 back and cannot be acknowledged") {
    ReliableLink link(0);
    link.onPacket(1, craft(0, {}), 0);
    link.onPacket(34, craft(0, {}), 0);
    const auto p = ackOf(link, 1 * kMs, 1);
    CHECK(p.ack == 34);
    CHECK(p.ack_bits == 0);
  }
  SUBCASE("2 then 34: packet 2 is 32 back, bit 31") {
    ReliableLink link(0);
    link.onPacket(2, craft(0, {}), 0);
    link.onPacket(34, craft(0, {}), 0);
    const auto p = ackOf(link, 1 * kMs, 1);
    CHECK(p.ack == 34);
    CHECK(p.ack_bits == 0x80000000u);
  }
}

TEST_CASE("a stream that loses 32 packets in a row recovers once the loss stops (qa B1)") {
  Side a(0), b(0);
  pump(a, b, 0);  // packet 1: the first ping, delivered
  // Full-size messages: one per packet, so message i travels in packet i + 2.
  const std::size_t size = ReliableLink::maxReliableBody();
  for (std::uint32_t i = 0; i < 34; ++i) REQUIRE(a.link.sendReliable(kAppType, numbered(i, size)));
  std::uint64_t now = 0;
  while (a.next_seq <= 35) {
    for (auto& payload : a.link.flush(now, a.next_seq)) {
      const std::uint64_t seq = a.next_seq++;
      if (seq == 2 || seq == 35) b.link.onPacket(seq, payload, now);  // 3..34 are lost
    }
  }
  b.collect();
  REQUIRE(b.got.size() == 1);  // message 0; message 33 waits for 1..32
  // b acknowledges what it has. Packet 2 is 33 back and cannot be acknowledged yet; before the
  // fix, bit 31 claimed packet 3 (35 - 32), so message 1 was never resent and the stream stalled.
  pump(b, a, now);
  CHECK(a.link.reliableInFlight() == 34);
  // Now the loss stops: everything arrives, in order, exactly once.
  for (int round = 0; round < 400 && (b.got.size() < 34 || a.link.reliableInFlight() > 0); ++round) {
    now += 16 * kMs;
    pump(a, b, now);
    pump(b, a, now);
  }
  REQUIRE(b.got.size() == 34);
  for (std::uint32_t i = 0; i < 34; ++i) CHECK(b.got[i].body == numbered(i, size));
  CHECK(a.link.reliableInFlight() == 0);
}
