#include "mpt/net/handshake.h"

#include <algorithm>
#include <cstring>

#include "mpt/net/wire/byte_io.h"

namespace mpt::net {

namespace {

using wire::ByteReader;
using wire::ByteWriter;
using wire::OuterHeader;
using wire::PacketType;

constexpr std::uint8_t kInitFlagCookie = 0x01;

std::span<const std::byte> prologue() { return std::as_bytes(std::span(kHandshakePrologue)); }

std::vector<std::byte> u32Bytes(std::uint32_t v) {
  std::vector<std::byte> out;
  ByteWriter w(out, 4);
  w.u32(v);
  return out;
}

std::optional<std::uint32_t> readU32(std::span<const std::byte> b) {
  if (b.size() != 4) return std::nullopt;
  ByteReader r(b);
  return r.u32();
}

std::vector<std::byte> handshakeDatagram(PacketType type, std::uint32_t conn_id, std::span<const std::byte> body,
                                         std::uint8_t wire_version = wire::kWireVersion) {
  std::vector<std::byte> d;
  OuterHeader h;
  h.wire_version = wire_version;
  h.type = type;
  h.conn_id = conn_id;
  h.seq = 0;
  wire::writeOuterHeader(h, d);
  d.insert(d.end(), body.begin(), body.end());
  return d;
}

template <std::size_t N>
std::span<const std::uint8_t> u8(const std::array<std::uint8_t, N>& a) {
  return {a.data(), a.size()};
}

std::span<const std::uint8_t> u8(std::span<const std::byte> b) {
  return {reinterpret_cast<const std::uint8_t*>(b.data()), b.size()};
}

}  // namespace

// ---- CookieJar ----

CookieJar::CookieJar(std::optional<crypto::Key32> key) {
  crypto::requireInitialized();
  if (key) {
    key_ = *key;
  } else {
    crypto::randomBytes(key_);
  }
}

CookieJar::~CookieJar() { crypto::wipe(key_.data(), key_.size()); }

Cookie CookieJar::forBucket(const NetAddress& from, std::uint64_t bucket) const {
  constexpr std::size_t kAddr = NetAddress::kBytesSize;
  std::array<std::uint8_t, kAddr + 8> msg{};
  const auto addr = from.bytes();
  std::copy(addr.begin(), addr.end(), msg.begin());
  for (std::size_t i = 0; i < 8; ++i) msg[kAddr + i] = static_cast<std::uint8_t>(bucket >> (8 * i));
  return crypto::keyedHash16(key_, msg);
}

Cookie CookieJar::make(const NetAddress& from, std::uint64_t now_us) const {
  return forBucket(from, now_us / kBucketUs);
}

bool CookieJar::check(const NetAddress& from, const Cookie& cookie, std::uint64_t now_us) const {
  const std::uint64_t bucket = now_us / kBucketUs;
  if (crypto::equalConstantTime(u8(forBucket(from, bucket)), u8(cookie))) return true;
  return bucket > 0 && crypto::equalConstantTime(u8(forBucket(from, bucket - 1)), u8(cookie));
}

// ---- HandshakeInitiator ----

HandshakeInitiator::HandshakeInitiator(const crypto::Key32& host_static_public, std::uint32_t local_conn_id)
    : local_conn_id_(local_conn_id),
      noise_((crypto::requireInitialized(), crypto::NoiseNK::initiator(host_static_public, prologue()))) {
  noise_.writeMessage(u32Bytes(local_conn_id), message1_);
}

std::vector<std::byte> HandshakeInitiator::initDatagram() const {
  std::vector<std::byte> body;
  ByteWriter w(body, wire::kHsInitBody);
  w.u8(cookie_ ? kInitFlagCookie : 0);
  if (cookie_) {
    w.bytes(std::as_bytes(std::span(*cookie_)));
  } else {
    w.zeros(16);
  }
  w.bytes(message1_);
  w.zeros(w.room());  // pad to the fixed size: no reply is larger than this request
  return handshakeDatagram(PacketType::hs_init, 0, body);
}

std::optional<std::vector<std::byte>> HandshakeInitiator::onCookie(const wire::ParsedDatagram& p) {
  if (done_ || p.header.type != PacketType::hs_cookie || p.body.size() != wire::kHsCookieBody) return std::nullopt;
  const auto echo = p.body.subspan(16, 32);
  if (!crypto::equalConstantTime(u8(echo), u8(noise_.localEphemeralPublic()))) return std::nullopt;
  Cookie c{};
  std::memcpy(c.data(), p.body.data(), c.size());
  cookie_ = c;
  return initDatagram();
}

std::optional<Established> HandshakeInitiator::onResponse(const wire::ParsedDatagram& p) {
  if (done_ || p.header.type != PacketType::hs_resp || p.header.wire_version != wire::kWireVersion ||
      p.header.conn_id != local_conn_id_ || p.body.size() != wire::kHsRespBody) {
    return std::nullopt;
  }
  crypto::NoiseNK attempt = noise_;  // a forged response must not spoil the real one
  std::vector<std::byte> payload;
  if (!attempt.readMessage(p.body, payload)) return std::nullopt;
  const auto remote = readU32(payload);
  if (!remote || *remote == 0) return std::nullopt;
  done_ = true;
  Established e;
  e.local_conn_id = local_conn_id_;
  e.remote_conn_id = *remote;
  e.keys = attempt.split();
  return e;
}

// ---- HandshakeResponder ----

HandshakeResponder::HandshakeResponder(const crypto::KeyPair& static_keys, std::function<bool(std::uint32_t)> in_use,
                                       std::optional<crypto::Key32> cookie_key)
    : static_keys_(static_keys), in_use_(std::move(in_use)), cookies_(cookie_key) {
  crypto::requireInitialized();
}

std::uint32_t HandshakeResponder::newConnId() const {
  for (;;) {
    std::array<std::uint8_t, 4> r{};
    crypto::randomBytes(r);
    const std::uint32_t id = static_cast<std::uint32_t>(r[0]) | (static_cast<std::uint32_t>(r[1]) << 8) |
                             (static_cast<std::uint32_t>(r[2]) << 16) | (static_cast<std::uint32_t>(r[3]) << 24);
    if (id == 0) continue;
    if (in_use_ && in_use_(id)) continue;
    if (halfOpen(id)) continue;
    return id;
  }
}

void HandshakeResponder::makeRoomFor(const NetAddress& from) {
  // Evict the oldest, SYN-cache style, instead of refusing newcomers (R15-20). An evicted joiner
  // has its hs_resp and never resends, so it fails only when its link times out (10 s) and the
  // app retries: the caps are set so honest joiners never meet them (#159 B2).
  auto count = [&](auto match) {
    return static_cast<std::size_t>(std::count_if(half_open_.begin(), half_open_.end(), match));
  };
  auto evictFirst = [&](auto match) {
    auto oldest = std::find_if(half_open_.begin(), half_open_.end(), match);
    oldest->session.keys.wipeKeys();
    half_open_.erase(oldest);
  };
  auto same_address = [&](const HalfOpen& h) { return h.from == from; };
  if (count(same_address) >= kMaxHalfOpenPerAddress) evictFirst(same_address);
  const NetAddress source = from.source();
  auto same_source = [&](const HalfOpen& h) { return h.from.source() == source; };
  if (count(same_source) >= kMaxHalfOpenPerSource) evictFirst(same_source);
  if (half_open_.size() >= kMaxHalfOpen) evictFirst([](const HalfOpen&) { return true; });
}

std::optional<HandshakeResponder::Reply> HandshakeResponder::onInit(const NetAddress& from,
                                                                     const wire::ParsedDatagram& p,
                                                                     std::uint64_t now_us, Drop* drop) {
  Drop ignored = Drop::none;
  Drop& why = drop ? *drop : ignored;
  why = Drop::none;
  auto dropped = [&](Drop d) -> std::optional<Reply> {
    why = d;
    return std::nullopt;
  };
  if (p.header.type != PacketType::hs_init || p.body.size() != wire::kHsInitBody || p.header.conn_id != 0) {
    return dropped(Drop::malformed);
  }
  ByteReader r(p.body);
  const std::uint8_t flags = r.u8();
  const auto cookie_bytes = r.bytes(16);
  const auto message1 = r.bytes(kHsNoiseMessageSize);
  if (!r.ok() || (flags & ~kInitFlagCookie) != 0) return dropped(Drop::malformed);

  Cookie cookie{};
  std::memcpy(cookie.data(), cookie_bytes.data(), cookie.size());
  if (!(flags & kInitFlagCookie) || !cookies_.check(from, cookie, now_us)) {
    // Stateless: a fresh cookie and an echo of the joiner's ephemeral key so it can match it.
    const Cookie fresh = cookies_.make(from, now_us);
    std::vector<std::byte> body;
    const auto fb = std::as_bytes(std::span(fresh));
    body.insert(body.end(), fb.begin(), fb.end());
    body.insert(body.end(), message1.begin(), message1.begin() + 32);
    return Reply{handshakeDatagram(PacketType::hs_cookie, 0, body), std::nullopt, (flags & kInitFlagCookie) != 0};
  }
  if (p.header.wire_version != wire::kWireVersion) {
    // Only after a valid cookie, and never larger than the request (ADR 0015 §2.1).
    const std::byte version{wire::kWireVersion};
    return Reply{handshakeDatagram(PacketType::version_refused, 0, std::span(&version, 1)), std::nullopt, false};
  }

  expire(now_us);
  crypto::Key32 ephemeral{};
  std::memcpy(ephemeral.data(), message1.data(), ephemeral.size());
  for (const HalfOpen& h : half_open_) {
    if (h.from == from && crypto::equalConstantTime(h.initiator_ephemeral, ephemeral)) {
      return Reply{h.response, std::nullopt, false};  // a resend or a replay: answer the same, keep the session
    }
  }
  // Only new handshakes cost Noise work, so only they spend the source's tokens (qa A2).
  if (!init_limit_.take(from, now_us)) return dropped(Drop::rate_limited);
  crypto::NoiseNK noise = crypto::NoiseNK::responder(static_keys_, prologue());
  std::vector<std::byte> payload;
  if (!noise.readMessage(message1, payload)) return dropped(Drop::auth_failed);
  const auto initiator_id = readU32(payload);
  if (!initiator_id || *initiator_id == 0) return dropped(Drop::auth_failed);

  const std::uint32_t local_id = newConnId();
  std::vector<std::byte> message2;
  if (!noise.writeMessage(u32Bytes(local_id), message2)) return dropped(Drop::auth_failed);

  makeRoomFor(from);
  HalfOpen h;
  h.from = from;
  h.initiator_ephemeral = ephemeral;
  h.created_us = now_us;
  h.session.local_conn_id = local_id;
  h.session.remote_conn_id = *initiator_id;
  h.session.keys = noise.split();
  h.response = handshakeDatagram(PacketType::hs_resp, *initiator_id, message2);
  half_open_.push_back(std::move(h));
  return Reply{half_open_.back().response, local_id, false};
}

HandshakeResponder::~HandshakeResponder() {
  crypto::wipe(static_keys_.private_key.data(), static_keys_.private_key.size());
  for (HalfOpen& h : half_open_) h.session.keys.wipeKeys();
}

const Established* HandshakeResponder::halfOpen(std::uint32_t conn_id) const {
  for (const HalfOpen& h : half_open_) {
    if (h.session.local_conn_id == conn_id) return &h.session;
  }
  return nullptr;
}

std::optional<Established> HandshakeResponder::confirm(std::uint32_t conn_id) {
  auto it = std::find_if(half_open_.begin(), half_open_.end(),
                         [&](const HalfOpen& h) { return h.session.local_conn_id == conn_id; });
  if (it == half_open_.end()) return std::nullopt;
  Established e = it->session;
  it->session.keys.wipeKeys();
  half_open_.erase(it);
  return e;
}

void HandshakeResponder::expire(std::uint64_t now_us) {
  auto stale = [&](const HalfOpen& h) { return now_us >= h.created_us && now_us - h.created_us >= kHalfOpenTimeoutUs; };
  for (HalfOpen& h : half_open_) {
    if (stale(h)) h.session.keys.wipeKeys();
  }
  half_open_.erase(std::remove_if(half_open_.begin(), half_open_.end(), stale), half_open_.end());
}

// ---- SecureChannel ----

SecureChannel::SecureChannel(const Established& session)
    : local_conn_id_(session.local_conn_id), remote_conn_id_(session.remote_conn_id), keys_(session.keys) {}

SecureChannel::~SecureChannel() { keys_.wipeKeys(); }

std::vector<std::byte> SecureChannel::seal(std::span<const std::byte> plaintext) {
  if (plaintext.size() < wire::kDataPrefixSize || plaintext.size() > wire::kMaxBody) return {};
  // The Noise nonce n = 2^64 - 1 is reserved; stop before it (qa A9). A connection reaching this
  // has sent 2^64 - 2 packets, so in practice never.
  if (next_seq_ == UINT64_MAX) return {};
  std::vector<std::byte> d;
  d.reserve(wire::kOuterHeaderSize + plaintext.size() + wire::kTagSize);
  OuterHeader h;
  h.type = PacketType::data;
  h.conn_id = remote_conn_id_;
  h.seq = next_seq_++;
  wire::writeOuterHeader(h, d);
  const std::vector<std::byte> ad(d.begin(), d.end());
  crypto::aeadEncrypt(keys_.send, h.seq, ad, plaintext, d);
  return d;
}

SecureChannel::OpenResult SecureChannel::open(const wire::ParsedDatagram& p, std::vector<std::byte>& plaintext) {
  if (p.header.type != PacketType::data || p.header.wire_version != wire::kWireVersion ||
      p.header.conn_id != local_conn_id_) {
    return OpenResult::not_for_us;
  }
  if (!replay_.fresh(p.header.seq)) return OpenResult::replayed;
  const std::size_t start = plaintext.size();
  if (!crypto::aeadDecrypt(keys_.recv, p.header.seq, p.header_bytes, p.body, plaintext)) {
    plaintext.resize(start);
    return OpenResult::auth_failed;
  }
  replay_.accept(p.header.seq);
  return OpenResult::ok;
}

}  // namespace mpt::net
