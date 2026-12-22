#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "mpt/net/handshake.h"
#include "mpt/net/sim/network_sim.h"

using namespace mpt::net;
using mpt::net::wire::PacketType;
using mpt::net::wire::parseDatagram;

namespace {

constexpr std::uint64_t kSecondUs = 1'000'000;

crypto::Key32 key(int first) {
  crypto::Key32 k{};
  for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(first + static_cast<int>(i));
  return k;
}

NetAddress v4(std::uint8_t last, std::uint16_t port = 5000) {
  NetAddress a;
  a.family = NetAddress::Family::ipv4;
  a.ip[0] = 203;
  a.ip[1] = 0;
  a.ip[2] = 113;
  a.ip[3] = last;
  a.port = port;
  return a;
}

// A data payload: the ack prefix and one unreliable message carrying the text.
std::vector<std::byte> payload(std::string_view s) {
  wire::MessageStreamWriter w(wire::DataPrefix{});
  wire::MessageView m;
  m.type = 0x0001;
  m.body = std::as_bytes(std::span(s.data(), s.size()));
  REQUIRE(w.add(m));
  return w.payload();
}

std::vector<std::byte> concat(std::vector<std::byte> a, const std::vector<std::byte>& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

struct Fixture {
  Fixture() : host_keys(crypto::generateKeyPair()), responder(host_keys, {}, key(7)) { REQUIRE(crypto::initialize()); }
  crypto::KeyPair host_keys;
  HandshakeResponder responder;
};

// Runs init -> cookie -> init+cookie -> resp. Returns both sides' sessions.
std::pair<Established, Established> handshake(Fixture& f, HandshakeInitiator& joiner, const NetAddress& from,
                                              std::uint64_t now = 0) {
  auto first = f.responder.onInit(from, *parseDatagram(joiner.initDatagram()), now);
  REQUIRE(first);
  auto cookie = parseDatagram(first->datagram);
  REQUIRE(cookie);
  REQUIRE(cookie->header.type == PacketType::hs_cookie);
  auto retry = joiner.onCookie(*cookie);
  REQUIRE(retry);
  auto second = f.responder.onInit(from, *parseDatagram(*retry), now);
  REQUIRE(second);
  REQUIRE(second->half_open_conn_id);
  auto resp = parseDatagram(second->datagram);
  REQUIRE(resp);
  REQUIRE(resp->header.type == PacketType::hs_resp);
  auto joined = joiner.onResponse(*resp);
  REQUIRE(joined);
  const Established* host_side = f.responder.halfOpen(*second->half_open_conn_id);
  REQUIRE(host_side);
  return {*joined, *host_side};
}

}  // namespace

TEST_CASE("a full handshake gives both sides matching sessions and a working channel") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 0xA1B2C3D4);
  auto [j, h] = handshake(f, joiner, v4(1));
  CHECK(joiner.done());
  CHECK(j.local_conn_id == 0xA1B2C3D4);
  CHECK(h.remote_conn_id == 0xA1B2C3D4);
  CHECK(j.remote_conn_id == h.local_conn_id);
  CHECK(h.local_conn_id != 0);
  CHECK(j.keys.send == h.keys.recv);
  CHECK(j.keys.recv == h.keys.send);
  CHECK(j.keys.handshake_hash == h.keys.handshake_hash);

  SecureChannel joiner_ch(j);
  SecureChannel host_ch(h);
  const auto d = joiner_ch.seal(payload("hello host"));
  auto parsed = parseDatagram(d);
  REQUIRE(parsed);
  CHECK(parsed->header.type == PacketType::data);
  CHECK(parsed->header.conn_id == h.local_conn_id);
  std::vector<std::byte> pt;
  REQUIRE(host_ch.open(*parsed, pt) == SecureChannel::OpenResult::ok);
  CHECK(pt == payload("hello host"));
  // The first authenticated data packet confirms the half-open session.
  REQUIRE(f.responder.confirm(h.local_conn_id));
  CHECK(f.responder.halfOpenCount() == 0);
  CHECK_FALSE(f.responder.confirm(h.local_conn_id));

  pt.clear();
  REQUIRE(joiner_ch.open(*parseDatagram(host_ch.seal(payload("hello joiner"))), pt) == SecureChannel::OpenResult::ok);
  CHECK(pt == payload("hello joiner"));
}

TEST_CASE("handshake datagrams have their fixed sizes and no reply outgrows its request") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 5);
  const auto init = joiner.initDatagram();
  CHECK(init.size() == wire::kOuterHeaderSize + wire::kHsInitBody);
  auto cookie = f.responder.onInit(v4(1), *parseDatagram(init), 0);
  REQUIRE(cookie);
  CHECK(cookie->datagram.size() <= init.size());
  CHECK_FALSE(cookie->half_open_conn_id);
  CHECK(f.responder.halfOpenCount() == 0);  // nothing allocated before a valid cookie
  auto resp = f.responder.onInit(v4(1), *parseDatagram(*joiner.onCookie(*parseDatagram(cookie->datagram))), 0);
  REQUIRE(resp);
  CHECK(resp->datagram.size() <= init.size());
}

TEST_CASE("cookies are bound to the address and accepted for the current and previous bucket") {
  CookieJar jar(key(3));
  const auto c = jar.make(v4(1), 10 * kSecondUs);
  CHECK(jar.check(v4(1), c, 10 * kSecondUs));
  CHECK_FALSE(jar.check(v4(2), c, 10 * kSecondUs));        // another host
  CHECK_FALSE(jar.check(v4(1, 5001), c, 10 * kSecondUs));  // another port
  CHECK(jar.check(v4(1), c, CookieJar::kBucketUs + 5 * kSecondUs));       // next bucket: previous accepted
  CHECK_FALSE(jar.check(v4(1), c, 2 * CookieJar::kBucketUs + kSecondUs));  // two buckets later
  CookieJar other(key(4));
  CHECK_FALSE(other.check(v4(1), c, 10 * kSecondUs));
}

TEST_CASE("a cookie from another address gets a new cookie, not a session") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 5);
  auto cookie = f.responder.onInit(v4(1), *parseDatagram(joiner.initDatagram()), 0);
  const auto retry = *joiner.onCookie(*parseDatagram(cookie->datagram));
  auto reply = f.responder.onInit(v4(9), *parseDatagram(retry), 0);  // spoofed or moved
  REQUIRE(reply);
  CHECK(parseDatagram(reply->datagram)->header.type == PacketType::hs_cookie);
  CHECK(f.responder.halfOpenCount() == 0);
}

TEST_CASE("the joiner ignores a cookie for another attempt") {
  Fixture f;
  HandshakeInitiator a(f.host_keys.public_key, 5);
  HandshakeInitiator b(f.host_keys.public_key, 6);
  auto cookie_for_a = f.responder.onInit(v4(1), *parseDatagram(a.initDatagram()), 0);
  CHECK_FALSE(b.onCookie(*parseDatagram(cookie_for_a->datagram)));
  CHECK(a.onCookie(*parseDatagram(cookie_for_a->datagram)));
}

TEST_CASE("another wire version is refused only after a valid cookie") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 5);
  auto other_version = [](std::vector<std::byte> d) {
    d[2] = std::byte{9};
    return d;
  };
  auto first = f.responder.onInit(v4(1), *parseDatagram(other_version(joiner.initDatagram())), 0);
  REQUIRE(first);
  CHECK(parseDatagram(first->datagram)->header.type == PacketType::hs_cookie);
  const auto retry = other_version(*joiner.onCookie(*parseDatagram(first->datagram)));
  auto refused = f.responder.onInit(v4(1), *parseDatagram(retry), 0);
  REQUIRE(refused);
  auto p = parseDatagram(refused->datagram);
  REQUIRE(p);
  CHECK(p->header.type == PacketType::version_refused);
  CHECK(p->body[0] == std::byte{wire::kWireVersion});
  CHECK(refused->datagram.size() <= retry.size());
  CHECK(f.responder.halfOpenCount() == 0);
}

TEST_CASE("the host drops malformed hs_init bodies") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 5);
  auto cookie = f.responder.onInit(v4(1), *parseDatagram(joiner.initDatagram()), 0);
  const auto good = *joiner.onCookie(*parseDatagram(cookie->datagram));

  auto unknown_flag = good;
  unknown_flag[wire::kOuterHeaderSize] = std::byte{0x03};
  CHECK_FALSE(f.responder.onInit(v4(1), *parseDatagram(unknown_flag), 0));

  auto nonzero_conn = good;
  nonzero_conn[4] = std::byte{1};
  CHECK_FALSE(f.responder.onInit(v4(1), *parseDatagram(nonzero_conn), 0));

  auto bad_noise = good;
  bad_noise[wire::kOuterHeaderSize + kHsInitNoiseOffset + 40] ^= std::byte{1};
  CHECK_FALSE(f.responder.onInit(v4(1), *parseDatagram(bad_noise), 0));
  CHECK(f.responder.halfOpenCount() == 0);

  // A joiner that announces conn_id 0 is refused.
  HandshakeInitiator zero(f.host_keys.public_key, 0);
  auto c0 = f.responder.onInit(v4(2), *parseDatagram(zero.initDatagram()), 0);
  CHECK_FALSE(f.responder.onInit(v4(2), *parseDatagram(*zero.onCookie(*parseDatagram(c0->datagram))), 0));
}

TEST_CASE("half-open sessions are capped and a full cap evicts the oldest") {
  Fixture f;
  auto open_from = [&](const NetAddress& from, std::uint32_t id, std::uint64_t now) {
    HandshakeInitiator j(f.host_keys.public_key, id);
    auto c = f.responder.onInit(from, *parseDatagram(j.initDatagram()), now);
    auto r = f.responder.onInit(from, *parseDatagram(*j.onCookie(*parseDatagram(c->datagram))), now);
    REQUIRE(r);
    REQUIRE(r->half_open_conn_id);
    return *r->half_open_conn_id;
  };

  SUBCASE("per address: the third evicts that address's oldest") {
    const auto a1 = open_from(v4(1), 1, 0);
    const auto a2 = open_from(v4(1), 2, 1);
    const auto b1 = open_from(v4(2), 3, 2);
    const auto a3 = open_from(v4(1), 4, 3);
    CHECK(f.responder.halfOpenCount() == 3);
    CHECK_FALSE(f.responder.halfOpen(a1));
    CHECK(f.responder.halfOpen(a2));
    CHECK(f.responder.halfOpen(a3));
    CHECK(f.responder.halfOpen(b1));
  }
  SUBCASE("globally: the seventeenth evicts the host's oldest") {
    std::vector<std::uint32_t> ids;
    for (std::uint8_t i = 0; i < 16; ++i) ids.push_back(open_from(v4(i), 100u + i, i));
    CHECK(f.responder.halfOpenCount() == HandshakeResponder::kMaxHalfOpen);
    const auto newest = open_from(v4(200), 999, 20);
    CHECK(f.responder.halfOpenCount() == HandshakeResponder::kMaxHalfOpen);
    CHECK_FALSE(f.responder.halfOpen(ids[0]));
    CHECK(f.responder.halfOpen(ids[1]));
    CHECK(f.responder.halfOpen(newest));
  }
  SUBCASE("half-open sessions expire after 5 s") {
    const auto a = open_from(v4(1), 1, 0);
    const auto b = open_from(v4(2), 2, 3 * kSecondUs);
    f.responder.expire(5 * kSecondUs);
    CHECK_FALSE(f.responder.halfOpen(a));
    CHECK(f.responder.halfOpen(b));
  }
}

TEST_CASE("half-open caps: 2 per address and port, 8 per address or /64, 16 in all (#159 B2)") {
  Fixture f;
  std::uint64_t now = 0;
  auto open_from = [&](const NetAddress& from, std::uint32_t id) {
    now += HandshakeResponder::kInitIntervalUs;  // within the source's Noise budget
    HandshakeInitiator j(f.host_keys.public_key, id);
    auto c = f.responder.onInit(from, *parseDatagram(j.initDatagram()), now);
    auto r = f.responder.onInit(from, *parseDatagram(*j.onCookie(*parseDatagram(c->datagram))), now);
    REQUIRE(r);
    REQUIRE(r->half_open_conn_id);
    return *r->half_open_conn_id;
  };
  // One address and port: a third handshake evicts the first (§1.2).
  const auto p1 = open_from(v4(1, 5000), 1);
  const auto p2 = open_from(v4(1, 5000), 2);
  const auto p3 = open_from(v4(1, 5000), 3);
  CHECK_FALSE(f.responder.halfOpen(p1));
  CHECK(f.responder.halfOpen(p2));
  CHECK(f.responder.halfOpen(p3));
  // Joiners behind one router, one port each: up to 8 of that address stay half-open together.
  std::vector<std::uint32_t> nat;
  for (std::uint16_t i = 0; i < 6; ++i) nat.push_back(open_from(v4(1, static_cast<std::uint16_t>(6000 + i)), 10u + i));
  CHECK(f.responder.halfOpenCount() == 8);
  for (auto id : nat) CHECK(f.responder.halfOpen(id));
  const auto ninth = open_from(v4(1, 7000), 20);  // the ninth from that address evicts its oldest
  CHECK(f.responder.halfOpenCount() == 8);
  CHECK_FALSE(f.responder.halfOpen(p2));
  CHECK(f.responder.halfOpen(ninth));

  // The cap counts an IPv6 /64 as one source.
  now += HandshakeResponder::kHalfOpenTimeoutUs;  // clear the table
  f.responder.expire(now);
  NetAddress six;
  six.family = NetAddress::Family::ipv6;
  six.ip = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1};
  six.port = 6000;
  std::vector<std::uint32_t> v6;
  for (std::uint8_t h = 1; h <= 9; ++h) {
    NetAddress a = six;
    a.ip[15] = h;
    v6.push_back(open_from(a, 30u + h));
  }
  CHECK(f.responder.halfOpenCount() == 8);
  CHECK_FALSE(f.responder.halfOpen(v6[0]));
  // Other sources fill the rest, up to 16 in all.
  for (std::uint8_t k = 0; k < 10; ++k) open_from(v4(static_cast<std::uint8_t>(100 + k), 1), 50u + k);
  CHECK(f.responder.halfOpenCount() == HandshakeResponder::kMaxHalfOpen);
}

TEST_CASE("a spoofer cannot spend a victim's Noise budget without its cookie (#159 B1)") {
  Fixture f;
  const NetAddress victim = v4(9, 5000);
  // Hundreds of hs_inits in the victim's name, with no cookie or a made-up one: each gets a
  // cookie reply no larger than itself, and none reaches Noise.
  for (int i = 0; i < 300; ++i) {
    HandshakeInitiator spoof(f.host_keys.public_key, 77);
    auto init = spoof.initDatagram();
    if (i % 2) {
      init[wire::kOuterHeaderSize] = std::byte{1};  // "cookie present", 16 bytes of junk
      init[wire::kOuterHeaderSize + 1] = static_cast<std::byte>(i);
    }
    HandshakeResponder::Drop why = HandshakeResponder::Drop::none;
    const auto r = f.responder.onInit(victim, *parseDatagram(init), 0, &why);
    REQUIRE(r);
    CHECK(why == HandshakeResponder::Drop::none);
    CHECK(r->datagram.size() <= init.size());
    CHECK_FALSE(r->half_open_conn_id);
  }
  CHECK(f.responder.halfOpenCount() == 0);
  // The victim's own handshakes still get their full burst.
  for (std::uint32_t k = 0; k < HandshakeResponder::kInitBurst; ++k) {
    HandshakeInitiator j(f.host_keys.public_key, 100 + k);
    auto c = f.responder.onInit(victim, *parseDatagram(j.initDatagram()), 0);
    auto r = f.responder.onInit(victim, *parseDatagram(*j.onCookie(*parseDatagram(c->datagram))), 0);
    REQUIRE(r);
    CHECK(r->half_open_conn_id);
  }
}

TEST_CASE("new Noise handshakes are rate-limited per source, resends are not (qa A2)") {
  Fixture f;
  HandshakeResponder::Drop why = HandshakeResponder::Drop::none;
  auto attempt = [&](const NetAddress& from, std::uint32_t id, std::uint64_t now) {
    HandshakeInitiator j(f.host_keys.public_key, id);
    auto c = f.responder.onInit(from, *parseDatagram(j.initDatagram()), now, &why);
    REQUIRE(c);  // cookies are stateless and never limited here
    const auto retry = *j.onCookie(*parseDatagram(c->datagram));
    auto r = f.responder.onInit(from, *parseDatagram(retry), now, &why);
    if (r) {
      // The resend of an answered hs_init costs no token.
      CHECK(f.responder.onInit(from, *parseDatagram(retry), now, &why));
      CHECK(why == HandshakeResponder::Drop::none);
    }
    return r.has_value();
  };
  for (std::uint32_t i = 0; i < HandshakeResponder::kInitBurst; ++i) CHECK(attempt(v4(1, 5000), 100 + i, 0));
  CHECK_FALSE(attempt(v4(1, 6000), 200, 0));
  CHECK(why == HandshakeResponder::Drop::rate_limited);
  CHECK(attempt(v4(2, 5000), 300, 0));  // another source is not affected
  CHECK(attempt(v4(1, 5000), 400, HandshakeResponder::kInitIntervalUs));
}

TEST_CASE("onInit says why it dropped an hs_init") {
  Fixture f;
  HandshakeResponder::Drop why = HandshakeResponder::Drop::none;
  HandshakeInitiator j(f.host_keys.public_key, 1);
  auto bad = j.initDatagram();
  bad[wire::kOuterHeaderSize] = std::byte{0x80};  // an unknown flag
  CHECK_FALSE(f.responder.onInit(v4(1), *parseDatagram(bad), 0, &why));
  CHECK(why == HandshakeResponder::Drop::malformed);
  // A valid cookie on a Noise message that does not decrypt.
  auto c = f.responder.onInit(v4(1), *parseDatagram(j.initDatagram()), 0, &why);
  auto retry = *j.onCookie(*parseDatagram(c->datagram));
  retry[wire::kOuterHeaderSize + kHsInitNoiseOffset + 40] ^= std::byte{1};
  CHECK_FALSE(f.responder.onInit(v4(1), *parseDatagram(retry), 0, &why));
  CHECK(why == HandshakeResponder::Drop::auth_failed);
  // A wrong cookie gets a fresh one, flagged.
  auto wrong = *j.onCookie(*parseDatagram(c->datagram));
  wrong[wire::kOuterHeaderSize + 1] ^= std::byte{1};
  auto again = f.responder.onInit(v4(1), *parseDatagram(wrong), 0, &why);
  REQUIRE(again);
  CHECK(again->bad_cookie);
  CHECK(parseDatagram(again->datagram)->header.type == PacketType::hs_cookie);
}

TEST_CASE("new conn ids avoid ids in use") {
  REQUIRE(crypto::initialize());
  const auto host = crypto::generateKeyPair();
  int asked = 0;
  // Claims every id is taken for the first 50 draws: the responder keeps drawing.
  HandshakeResponder responder(host, [&](std::uint32_t) { return ++asked <= 50; }, key(1));
  HandshakeInitiator j(host.public_key, 1);
  auto c = responder.onInit(v4(1), *parseDatagram(j.initDatagram()), 0);
  auto r = responder.onInit(v4(1), *parseDatagram(*j.onCookie(*parseDatagram(c->datagram))), 0);
  REQUIRE(r);
  CHECK(asked == 51);
}

TEST_CASE("the joiner accepts only the first valid response, and a forged one spoils nothing") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 77);
  auto c = f.responder.onInit(v4(1), *parseDatagram(joiner.initDatagram()), 0);
  auto r = f.responder.onInit(v4(1), *parseDatagram(*joiner.onCookie(*parseDatagram(c->datagram))), 0);
  auto good = r->datagram;

  auto forged = good;
  forged.back() ^= std::byte{0x80};
  CHECK_FALSE(joiner.onResponse(*parseDatagram(forged)));
  auto wrong_conn = good;
  wrong_conn[4] = std::byte{78};
  CHECK_FALSE(joiner.onResponse(*parseDatagram(wrong_conn)));
  CHECK_FALSE(joiner.done());

  CHECK(joiner.onResponse(*parseDatagram(good)));
  CHECK(joiner.done());
  CHECK_FALSE(joiner.onResponse(*parseDatagram(good)));
}

TEST_CASE("a joiner that trusts another host key cannot complete the handshake") {
  Fixture f;
  const auto impostor = crypto::generateKeyPair();
  HandshakeInitiator joiner(impostor.public_key, 5);
  auto c = f.responder.onInit(v4(1), *parseDatagram(joiner.initDatagram()), 0);
  CHECK_FALSE(f.responder.onInit(v4(1), *parseDatagram(*joiner.onCookie(*parseDatagram(c->datagram))), 0));
}

TEST_CASE("the secure channel rejects replays, tampering and other connections") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 5);
  auto [j, h] = handshake(f, joiner, v4(1));
  SecureChannel jc(j), hc(h);
  CHECK(jc.nextSendSeq() == 1);
  const auto d1 = jc.seal(payload("one"));
  const auto d2 = jc.seal(payload("two"));
  CHECK(jc.nextSendSeq() == 3);
  std::vector<std::byte> pt;

  auto tampered = d1;
  tampered[wire::kOuterHeaderSize] ^= std::byte{1};
  CHECK(hc.open(*parseDatagram(tampered), pt) == SecureChannel::OpenResult::auth_failed);
  auto header_tampered = d1;
  header_tampered[8] ^= std::byte{1};  // the sequence number: associated data and nonce
  CHECK(hc.open(*parseDatagram(header_tampered), pt) == SecureChannel::OpenResult::auth_failed);
  CHECK(pt.empty());
  // A forged packet did not burn the real sequence number.
  CHECK(hc.open(*parseDatagram(d2), pt) == SecureChannel::OpenResult::ok);
  CHECK(hc.open(*parseDatagram(d1), pt) == SecureChannel::OpenResult::ok);  // late but fresh
  CHECK(hc.open(*parseDatagram(d1), pt) == SecureChannel::OpenResult::replayed);
  CHECK(pt == concat(payload("two"), payload("one")));

  // A packet the host sent is not for the host.
  CHECK(hc.open(*parseDatagram(hc.seal(payload("x"))), pt) == SecureChannel::OpenResult::not_for_us);
  // Too large or too small to seal.
  CHECK(jc.seal(std::vector<std::byte>(wire::kMaxBody + 1)).empty());
  CHECK(jc.seal(std::vector<std::byte>(wire::kDataPrefixSize - 1)).empty());
  const auto max = jc.seal(std::vector<std::byte>(wire::kMaxBody));
  CHECK(max.size() == wire::kMaxDatagram);
  // The last usable sequence number is UINT64_MAX - 1; the reserved nonce is never used (qa A9).
  jc.setNextSendSeqForTest(UINT64_MAX - 1);
  const auto last = jc.seal(payload("last"));
  REQUIRE_FALSE(last.empty());
  CHECK(parseDatagram(last)->header.seq == UINT64_MAX - 1);
  CHECK(hc.open(*parseDatagram(last), pt) == SecureChannel::OpenResult::ok);
  CHECK(jc.seal(payload("none")).empty());
  CHECK(jc.nextSendSeq() == UINT64_MAX);
}

TEST_CASE("the handshake completes over the o2 network profile with resends") {
  Fixture f;
  using namespace mpt::net::sim;
  NetworkSim net(2026);
  net.setDefaultProfile(*profileByName("o2"));
  const EndpointId joiner_ep = net.addEndpoint();
  const EndpointId host_ep = net.addEndpoint();
  const NetAddress joiner_addr = NetAddress::sim(joiner_ep);

  int completed = 0;
  for (std::uint32_t attempt = 1; attempt <= 50; ++attempt) {
    HandshakeInitiator joiner(f.host_keys.public_key, attempt);
    std::vector<std::byte> to_send = joiner.initDatagram();
    std::optional<Established> session;
    for (int tick = 0; tick < 40 && !session; ++tick) {  // resend every 250 ms for up to 10 s
      net.send(joiner_ep, host_ep, to_send);
      for (int ms = 0; ms < 250; ms += 5) {
        net.advanceBy(5 * kMillisecond);
        while (auto d = net.receive(host_ep)) {
          auto p = parseDatagram(d->payload);
          REQUIRE(p);
          if (auto reply = f.responder.onInit(joiner_addr, *p, net.now())) net.send(host_ep, joiner_ep, reply->datagram);
        }
        while (auto d = net.receive(joiner_ep)) {
          auto p = parseDatagram(d->payload);
          REQUIRE(p);
          if (p->header.type == PacketType::hs_cookie) {
            if (auto retry = joiner.onCookie(*p)) to_send = *retry;
          } else if (p->header.type == PacketType::hs_resp && !session) {
            session = joiner.onResponse(*p);
          }
        }
      }
    }
    if (session) completed++;
    f.responder.expire(net.now() + HandshakeResponder::kHalfOpenTimeoutUs);
  }
  CHECK(completed == 50);
}

TEST_CASE("resent and replayed hs_init get the same answer and evict nothing (qa A1)") {
  Fixture f;
  HandshakeInitiator joiner(f.host_keys.public_key, 42);
  auto cookie = f.responder.onInit(v4(1), *parseDatagram(joiner.initDatagram()), 0);
  const auto init = *joiner.onCookie(*parseDatagram(cookie->datagram));
  auto first = f.responder.onInit(v4(1), *parseDatagram(init), 0);
  REQUIRE(first);
  REQUIRE(first->half_open_conn_id);
  const std::uint32_t id = *first->half_open_conn_id;
  // The joiner resends every 250 ms until it hears back; an attacker on the path may replay it.
  for (int i = 1; i <= 5; ++i) {
    auto again = f.responder.onInit(v4(1), *parseDatagram(init), static_cast<std::uint64_t>(i) * 250'000);
    REQUIRE(again);
    CHECK_FALSE(again->half_open_conn_id);
    CHECK(again->datagram == first->datagram);
  }
  CHECK(f.responder.halfOpenCount() == 1);
  REQUIRE(f.responder.halfOpen(id));
  // The joiner accepts the (first or any repeated) answer, and the host still has that session.
  auto joined = joiner.onResponse(*parseDatagram(first->datagram));
  REQUIRE(joined);
  CHECK(joined->remote_conn_id == id);
  CHECK(f.responder.halfOpen(id)->keys.recv == joined->keys.send);

  // The same init from another address is another joiner as far as the cookie goes: it needs
  // its own cookie, and the first session stays.
  auto elsewhere = f.responder.onInit(v4(2), *parseDatagram(init), 0);
  REQUIRE(elsewhere);
  CHECK(parseDatagram(elsewhere->datagram)->header.type == PacketType::hs_cookie);
  CHECK(f.responder.halfOpen(id));
}
