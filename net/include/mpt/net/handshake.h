#pragma once

// The handshake on the wire and the encrypted data channel (ADR 0015 §1.2, §2.1).
//
//   joiner                                   host
//   hs_init  (Noise message 1, no cookie) ─▶
//            ◀─ hs_cookie (cookie, echo of the joiner's ephemeral key)   stateless
//   hs_init  (same message 1 + cookie)     ─▶
//            ◀─ hs_resp  (Noise message 2)   session kept half-open until its first data packet
//   data ⇄ data
//
// The host allocates nothing before a valid cookie, and no reply is larger than the hs_init it
// answers. Half-open sessions are capped per source and per host; a full cap evicts the oldest
// (R15-13, R15-20). Valid-cookie hs_init that need Noise work are rate-limited per source (qa A2,
// #153). A source is NetAddress::source(): the IPv4 address or the IPv6 /64. Nothing here reads
// a clock: callers pass the time.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "mpt/net/address.h"
#include "mpt/net/crypto/noise.h"
#include "mpt/net/rate_limit.h"
#include "mpt/net/wire/messages.h"
#include "mpt/net/wire/packet.h"

namespace mpt::net {

// Bound into every handshake hash: a peer on another wire version cannot complete one.
inline constexpr std::string_view kHandshakePrologue = "MPT netplay wire 1";

using Cookie = std::array<std::uint8_t, 16>;

// hs_init body layout (wire::kHsInitBody bytes): flags u8 (bit 0: cookie present), cookie 16,
// Noise message 1 (52), zero padding. The Noise payloads are each side's conn_id (u32, not 0).
inline constexpr std::size_t kHsInitNoiseOffset = 17;
inline constexpr std::size_t kHsNoiseMessageSize = crypto::NoiseNK::messageSize(4);
static_assert(kHsInitNoiseOffset + kHsNoiseMessageSize <= wire::kHsInitBody);
static_assert(kHsNoiseMessageSize == wire::kHsRespBody);

// Stateless cookies: a keyed MAC of the address and a 2-minute time bucket. The current and the
// previous bucket are accepted (R15-13).
class CookieJar {
 public:
  static constexpr std::uint64_t kBucketUs = 120'000'000;
  // A random key, or the given one (tests).
  explicit CookieJar(std::optional<crypto::Key32> key = std::nullopt);
  ~CookieJar();
  CookieJar(const CookieJar&) = delete;
  CookieJar& operator=(const CookieJar&) = delete;

  Cookie make(const NetAddress& from, std::uint64_t now_us) const;
  bool check(const NetAddress& from, const Cookie& cookie, std::uint64_t now_us) const;

 private:
  Cookie forBucket(const NetAddress& from, std::uint64_t bucket) const;
  crypto::Key32 key_{};
};

struct Established {
  std::uint32_t local_conn_id = 0;   // the id the other side puts in packets to us
  std::uint32_t remote_conn_id = 0;  // the id we put in packets to them
  crypto::TransportKeys keys;
};

// The joiner's side. One instance per connection attempt.
class HandshakeInitiator {
 public:
  HandshakeInitiator(const crypto::Key32& host_static_public, std::uint32_t local_conn_id);

  // The hs_init to send now (and to resend on a timer): with the cookie once one was received.
  std::vector<std::byte> initDatagram() const;
  // A hs_cookie for this attempt: stores the cookie and returns the hs_init to send. nullopt if
  // the cookie is not for this attempt.
  std::optional<std::vector<std::byte>> onCookie(const wire::ParsedDatagram& cookie);
  // A hs_resp: the session, or nullopt if it is not a valid answer to this attempt. Only the
  // first valid answer completes the handshake.
  std::optional<Established> onResponse(const wire::ParsedDatagram& response);

  std::uint32_t localConnId() const { return local_conn_id_; }
  bool done() const { return done_; }

 private:
  std::uint32_t local_conn_id_;
  crypto::NoiseNK noise_;  // after message 1
  std::vector<std::byte> message1_;
  std::optional<Cookie> cookie_;
  bool done_ = false;
};

// The host's side. One instance per room.
class HandshakeResponder {
 public:
  // Half-open sessions (§1.2): 2 per address and port, as §1.2 has it, 8 per source (an IPv4
  // address or IPv6 /64, so one router's joiners cannot fill the table), 16 in all (#159 B2).
  static constexpr std::size_t kMaxHalfOpenPerAddress = 2;
  static constexpr std::size_t kMaxHalfOpenPerSource = 8;
  static constexpr std::size_t kMaxHalfOpen = 16;
  static constexpr std::uint64_t kHalfOpenTimeoutUs = 5'000'000;
  // New Noise handshakes (3 X25519 and HKDF each) per source: 8 at once, then one per 250 ms.
  // Resends of an answered hs_init cost nothing and are not counted.
  static constexpr std::uint32_t kInitBurst = 8;
  static constexpr std::uint64_t kInitIntervalUs = 250'000;

  // `in_use` tells whether a conn_id is taken by an established connection, so new ids never
  // collide with one. `cookie_key` is for tests; normally a random key is made.
  explicit HandshakeResponder(const crypto::KeyPair& static_keys,
                              std::function<bool(std::uint32_t)> in_use = {},
                              std::optional<crypto::Key32> cookie_key = std::nullopt);
  ~HandshakeResponder();
  HandshakeResponder(const HandshakeResponder&) = delete;
  HandshakeResponder& operator=(const HandshakeResponder&) = delete;

  struct Reply {
    std::vector<std::byte> datagram;
    std::optional<std::uint32_t> half_open_conn_id;  // set when a session became half-open
    bool bad_cookie = false;  // the hs_init carried a cookie that did not check (a fresh one goes back)
  };
  // Why onInit dropped an hs_init.
  enum class Drop : std::uint8_t {
    none,
    malformed,     // wrong size, flags or conn_id
    rate_limited,  // over kInitBurst for this source
    auth_failed,   // Noise message 1 did not decrypt, or its payload is not a conn_id
  };
  // Answers an hs_init from `from`. nullopt means drop it silently, and `drop` (if given) says
  // why. A repeat of an hs_init this table already answered (the same address and initiator
  // ephemeral key: a resend, or a replay) gets the same hs_resp again and changes nothing, so
  // resends never evict the session the joiner accepted (qa A1).
  std::optional<Reply> onInit(const NetAddress& from, const wire::ParsedDatagram& init, std::uint64_t now_us,
                              Drop* drop = nullptr);

  // A half-open session's keys, for trying its first data packet.
  const Established* halfOpen(std::uint32_t conn_id) const;
  // Takes the session out of the half-open table once its first data packet authenticated.
  std::optional<Established> confirm(std::uint32_t conn_id);
  // Drops half-open sessions older than kHalfOpenTimeoutUs.
  void expire(std::uint64_t now_us);
  std::size_t halfOpenCount() const { return half_open_.size(); }

 private:
  struct HalfOpen {
    NetAddress from;
    crypto::Key32 initiator_ephemeral{};
    std::uint64_t created_us = 0;
    Established session;
    std::vector<std::byte> response;  // the hs_resp datagram, resent for repeats
  };
  std::uint32_t newConnId() const;
  void makeRoomFor(const NetAddress& from);

  crypto::KeyPair static_keys_;
  std::function<bool(std::uint32_t)> in_use_;
  CookieJar cookies_;
  RateLimiter init_limit_{kInitBurst, kInitIntervalUs};
  std::vector<HalfOpen> half_open_;  // in creation order: the front is the oldest
};

// Encrypts and authenticates data packets for one established connection.
class SecureChannel {
 public:
  explicit SecureChannel(const Established& session);
  ~SecureChannel();
  SecureChannel(const SecureChannel&) = delete;
  SecureChannel& operator=(const SecureChannel&) = delete;

  // A complete data datagram for this plaintext (built with wire::MessageStreamWriter). Empty
  // if the plaintext is shorter than the ack prefix or longer than wire::kMaxBody, or if the
  // sequence numbers are used up (the next would be UINT64_MAX, qa A9): never send an empty one.
  std::vector<std::byte> seal(std::span<const std::byte> plaintext);

  enum class OpenResult { ok, not_for_us, replayed, auth_failed };
  // Checks a parsed data datagram and decrypts it into plaintext. The sequence number is only
  // recorded once the packet authenticated.
  OpenResult open(const wire::ParsedDatagram& datagram, std::vector<std::byte>& plaintext);

  std::uint32_t localConnId() const { return local_conn_id_; }
  std::uint64_t nextSendSeq() const { return next_seq_; }
  // Tests only: jump the send sequence ahead (the UINT64_MAX guard).
  void setNextSendSeqForTest(std::uint64_t seq) { next_seq_ = seq; }

 private:
  std::uint32_t local_conn_id_;
  std::uint32_t remote_conn_id_;
  crypto::TransportKeys keys_;
  std::uint64_t next_seq_ = 1;
  wire::ReplayWindow replay_;
};

}  // namespace mpt::net
