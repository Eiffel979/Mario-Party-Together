// Fuzz target for the netplay wire parser (ADR 0015 §2, P2-31): datagram classification and
// parsing, the message stream inside a data packet, fragment reassembly, the replay window, the
// reliable layer that consumes decrypted payloads (with fuzzed sequence numbers too), the
// handshake decoders on both sides, and Endpoint::onDatagram over a stub socket, punches
// included (qa A6, #153).
// Everything here runs on bytes from the network before or right after decryption, so it must
// never crash, read out of bounds or grow without bound, whatever the input.
//
// Built two ways (see net/CMakeLists.txt): with -fsanitize=fuzzer as a libFuzzer target
// (MPT_NET_LIBFUZZER=ON, clang), and always as mpt_net_fuzz_replay, which runs the same entry
// point over a seeded set of mutated inputs and any corpus files given on the command line.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <optional>
#include <utility>
#include <string>
#include <string_view>
#include <variant>
#include <source_location>
#include <span>
#include <vector>

#include "mpt/core/ruleset.h"
#include "mpt/net/candidates.h"
#include "mpt/net/direct_invite.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/handshake.h"
#include "mpt/net/lobby/lobby.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/messages.h"
#include "mpt/net/lockstep/transfer.h"
#include "mpt/net/lockstep/zstd_compressor.h"
#include "mpt/net/reliable.h"
#include "mpt/net/wire/messages.h"
#include "mpt/net/wire/packet.h"
#include "mpt/net/wire/stun.h"

// Set by mpt_net_fuzz_replay to the index of the mutation being run (UINT64_MAX for seeds and
// corpus files), so a failed check names the case that broke it.
std::uint64_t g_mpt_fuzz_case = UINT64_MAX;

namespace {

using namespace mpt::net::wire;
namespace stun = mpt::net::wire::stun;

std::span<const std::uint8_t> g_input;  // the input being run, printed when a check fails

[[noreturn]] void violated(const std::source_location& where) {
  std::fprintf(stderr, "fuzz check failed: %s:%u in %s\n", where.file_name(), static_cast<unsigned>(where.line()),
               where.function_name());
  if (g_mpt_fuzz_case != UINT64_MAX) {
    std::fprintf(stderr, "mutation index: %llu\n", static_cast<unsigned long long>(g_mpt_fuzz_case));
  }
  std::fprintf(stderr, "input (%zu bytes):", g_input.size());
  for (std::size_t i = 0; i < g_input.size(); ++i) std::fprintf(stderr, "%s%02x", i % 32 == 0 ? "\n  " : " ", g_input[i]);
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
  std::abort();
}
void require(bool ok, const std::source_location where = std::source_location::current()) {
  if (!ok) violated(where);
}

void fuzzDatagram(std::span<const std::byte> in) {
  const DatagramKind kind = classifyDatagram(in);
  const auto parsed = parseDatagram(in);
  if (!parsed) return;
  require(kind == DatagramKind::ours);
  require(in.size() <= kMaxDatagram);
  require(parsed->header_bytes.size() == kOuterHeaderSize);
  require(parsed->header_bytes.size() + parsed->body.size() == in.size());
  // The header writes back to the same bytes.
  std::vector<std::byte> again;
  writeOuterHeader(parsed->header, again);
  require(again.size() == kOuterHeaderSize);
  for (std::size_t i = 0; i < kOuterHeaderSize; ++i) require(again[i] == in[i]);
}

void fuzzStream(std::span<const std::byte> in, std::uint64_t now_us) {
  MessageStreamReader reader(in);
  Reassembler reassembler;
  std::size_t messages = 0;
  MessageView m;
  for (;;) {
    const auto next = reader.next(m);
    if (next != MessageStreamReader::Next::message) break;
    require(reader.prefix().has_value());
    require(m.body.size() <= in.size());
    // Every message the reader accepts re-encodes to a stream the reader accepts again.
    MessageStreamWriter writer(*reader.prefix());
    if (writer.add(m)) {
      MessageStreamReader again(writer.payload());
      MessageView m2;
      require(again.next(m2) == MessageStreamReader::Next::message);
      require(m2.type == m.type && m2.flags == m.flags && m2.body.size() == m.body.size());
    }
    if (m.fragment()) {
      Reassembler::Complete done;
      const auto r = reassembler.add(m, now_us, done);
      require(reassembler.inProgress() <= Reassembler::kMaxConcurrent);
      if (r == Reassembler::Result::complete) require(done.body.size() <= Reassembler::kMaxMessage);
      if (r == Reassembler::Result::malformed) break;
    }
    now_us += 1000;
    require(++messages <= in.size());  // each message consumes at least one byte
  }
  reassembler.timedOut(now_us + Reassembler::kTimeoutUs);
  require(reassembler.inProgress() == 0);
}

void fuzzReplay(std::span<const std::byte> in) {
  ReplayWindow window;
  for (std::size_t i = 0; i + 8 <= in.size(); i += 8) {
    std::uint64_t seq = 0;
    for (std::size_t b = 0; b < 8; ++b) seq |= std::to_integer<std::uint64_t>(in[i + b]) << (8 * b);
    seq >>= std::to_integer<unsigned>(in[i]) & 0x3Fu;  // mostly small, nearby numbers
    if (window.fresh(seq)) {
      window.accept(seq);
      require(!window.fresh(seq));
    }
  }
}

// The input as decrypted payloads from a peer: whole, then its second half, then its first.
void fuzzReliable(std::span<const std::byte> in) {
  mpt::net::ReliableLink link(0);
  // Let the link send a few packets first so acks for seqs 1..3 are legal.
  const std::byte app[4] = {};
  link.sendReliable(0x0201, app);
  (void)link.flush(0, 1);
  (void)link.flush(300'000, 2);
  (void)link.flush(600'000, 3);
  const std::span<const std::byte> parts[3] = {in, in.subspan(in.size() / 2), in.first(in.size() / 2)};
  std::uint64_t now = 1'000'000;
  for (std::uint64_t i = 0; i < 3; ++i) {
    link.onPacket(i + 1, parts[i], now);
    now += 20'000;
    (void)link.flush(now, 4 + i);
    for (const auto& d : link.takeDelivered()) require(d.body.size() <= mpt::net::ReliableLink::kMaxMessage);
  }
  link.update(now + 11'000'000);
  require(link.closed());  // silent for over 10 s
  require(link.queuedBytes() == 0);
}

// The input as a lockstep message body: an InputBlock re-encodes to the same bytes, and the host
// core takes it without growing past its window.
void fuzzLockstep(std::span<const std::byte> in) {
  namespace ls = mpt::net::lockstep;
  if (const auto block = ls::decodeBlock(in)) {
    std::vector<std::byte> again;
    ls::encodeBlock(block->first_frame, block->seat_mask, block->frames, again);
    require(again.size() == in.size());
    for (std::size_t i = 0; i < in.size(); ++i) require(again[i] == in[i]);
    ls::SeatTable seats;
    for (std::size_t s = 0; s < mpt::kMaxPlayers; ++s) seats[s] = ls::Seat{ls::SeatKind::human, static_cast<ls::PeerId>(s)};
    ls::HostCore host(seats, 2);
    for (ls::PeerId p = 0; p < mpt::kMaxPlayers; ++p) (void)host.onPeerInputs(p, *block);
    (void)host.confirmable();
    ls::PeerCore peer(seats, 1, 2);
    peer.onConfirmed(*block);
    require(peer.heldFrames() <= ls::kMaxBlockFrames);
  }
  (void)ls::decodeFrameHash(in);
  (void)ls::decodeSetInputDelay(in);
  if (const auto p = ls::decodePause(in)) {
    const auto again = ls::encodePause(*p);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
  if (const auto e = ls::decodeEnd(in)) {
    const auto again = ls::encodeEnd(*e);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
}

// The same bytes as packets a peer sends, with sequence numbers taken from the input: jumps
// forward, back (duplicates and reordering) and far ahead, each carrying a slice as payload.
void fuzzReliableSeq(std::span<const std::byte> in) {
  // More than 32 packets out (a message and keep-alives), so acks reach past the ack bits. Set up
  // once and copied: the setup costs more than most inputs.
  struct Start {
    mpt::net::ReliableLink link{0};
    std::uint64_t own_seq = 1;
    Start() {
      const std::byte app[16] = {};
      link.sendReliable(0x0201, app);
      for (std::uint64_t i = 0; i < 40; ++i) own_seq += link.flush(i * 300'000, own_seq).size();
    }
  };
  static const Start kStart;
  mpt::net::ReliableLink link = kStart.link;
  std::uint64_t own_seq = kStart.own_seq;
  std::uint64_t seq = 1;
  std::uint64_t now = 2'000'000;
  std::size_t pos = 0;
  while (pos + 2 <= in.size()) {
    const auto b0 = std::to_integer<std::uint8_t>(in[pos]);
    const auto b1 = std::to_integer<std::uint8_t>(in[pos + 1]);
    pos += 2;
    if (b0 == 0xFF) {
      seq += std::uint64_t{1} << 40;
    } else if (b0 & 0x80) {
      seq += b0 & 0x3Fu;
    } else {
      seq -= std::min<std::uint64_t>(seq - 1, b0 & 0x3Fu);
    }
    const std::size_t len = std::min<std::size_t>(b1, in.size() - pos);
    link.onPacket(seq, in.subspan(pos, len), now);
    pos += len;
    now += 5'000;
    own_seq += link.flush(now, own_seq).size();
    for (const auto& d : link.takeDelivered()) require(d.body.size() <= mpt::net::ReliableLink::kMaxMessage);
    require(link.queuedBytes() <= mpt::net::ReliableLink::kMaxQueuedBytes);
    if (link.closed()) break;
  }
}

std::vector<std::byte> withHeader(PacketType type, std::uint32_t conn_id, std::uint64_t seq,
                                  std::span<const std::byte> body) {
  std::vector<std::byte> d;
  OuterHeader h;
  h.type = type;
  h.conn_id = conn_id;
  h.seq = seq;
  writeOuterHeader(h, d);
  d.insert(d.end(), body.begin(), body.end());
  return d;
}

// The input cut or padded with zeros to n bytes.
std::vector<std::byte> sized(std::span<const std::byte> in, std::size_t n) {
  std::vector<std::byte> out(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(std::min(n, in.size())));
  out.resize(n);
  return out;
}

std::uint64_t u64At(std::span<const std::byte> in, std::size_t at) {
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < 8 && at + i < in.size(); ++i) v |= std::to_integer<std::uint64_t>(in[at + i]) << (8 * i);
  return v;
}

const mpt::net::crypto::KeyPair& hostKeys() {
  static const mpt::net::crypto::KeyPair keys = [] {
    mpt::net::crypto::requireInitialized();
    mpt::net::crypto::Key32 k{};
    for (std::size_t i = 0; i < k.size(); ++i) k[i] = static_cast<std::uint8_t>(0x40 + i);
    return mpt::net::crypto::keyPairFromPrivate(k);
  }();
  return keys;
}

constexpr mpt::net::crypto::Key32 kCookieKey = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
                                                17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};

// The handshake decoders: the host's onInit (with a valid cookie when the input asks, so Noise
// message 1 is read), and the joiner's onCookie and onResponse (with the right echo when asked).
void fuzzHandshake(std::span<const std::byte> in) {
  using namespace mpt::net;
  const std::uint8_t mode = in.empty() ? 0 : std::to_integer<std::uint8_t>(in[0]);
  const NetAddress from = NetAddress::sim(7);
  const std::uint64_t now = 1'000'000;

  HandshakeResponder responder(hostKeys(), {}, kCookieKey);
  if (const auto raw = parseDatagram(in)) {
    HandshakeResponder::Drop why = HandshakeResponder::Drop::none;
    if (const auto r = responder.onInit(from, *raw, now, &why)) require(r->datagram.size() <= in.size());
  }
  auto body = sized(in, kHsInitBody);
  if (mode & 0x02) {
    body[0] = std::byte{1};
    const Cookie cookie = CookieJar(kCookieKey).make(from, now);
    for (std::size_t i = 0; i < cookie.size(); ++i) body[1 + i] = std::byte{cookie[i]};
  }
  const auto init = withHeader(PacketType::hs_init, 0, 0, body);
  HandshakeResponder::Drop why = HandshakeResponder::Drop::none;
  const auto r = responder.onInit(from, *parseDatagram(init), now, &why);
  if (r) {
    require(why == HandshakeResponder::Drop::none);
    require(r->datagram.size() <= init.size());  // no reply outgrows its request
    if (r->half_open_conn_id) {
      const auto again = responder.onInit(from, *parseDatagram(init), now, &why);
      require(again && again->datagram == r->datagram && !again->half_open_conn_id);
      require(responder.halfOpenCount() == 1);
    }
  } else {
    require(why != HandshakeResponder::Drop::none);
  }

  // One initiator made once and copied: making one costs two X25519 operations.
  static const HandshakeInitiator kJoiner(hostKeys().public_key, 0x01020304);
  HandshakeInitiator joiner = kJoiner;
  const auto first = joiner.initDatagram();
  if (const auto raw = parseDatagram(in)) {
    (void)joiner.onCookie(*raw);
    (void)joiner.onResponse(*raw);
  }
  auto cookie_body = sized(in, kHsCookieBody);
  if (mode & 0x04) {  // the right echo of the joiner's ephemeral key
    const std::size_t e = kOuterHeaderSize + kHsInitNoiseOffset;
    std::copy(first.begin() + static_cast<std::ptrdiff_t>(e), first.begin() + static_cast<std::ptrdiff_t>(e + 32),
              cookie_body.begin() + 16);
  }
  if (const auto retry = joiner.onCookie(*parseDatagram(withHeader(PacketType::hs_cookie, 0, 0, cookie_body)))) {
    require(retry->size() == first.size());
  }
  const auto resp = withHeader(PacketType::hs_resp, 0x01020304, 0, sized(in.size() > 1 ? in.subspan(1) : in, kHsRespBody));
  require(!joiner.onResponse(*parseDatagram(resp)));  // random bytes never complete Noise
}

// A socket that hands out queued datagrams and records what is sent.
class StubSocket final : public mpt::net::IDatagramSocket {
 public:
  bool send(const mpt::net::NetAddress&, std::span<const std::byte> payload) override {
    sent_bytes += payload.size();
    largest_sent = std::max(largest_sent, payload.size());
    return true;
  }
  std::optional<mpt::net::ReceivedDatagram> receive() override {
    if (inbox.empty()) return std::nullopt;
    auto d = std::move(inbox.front());
    inbox.pop_front();
    return d;
  }
  std::deque<mpt::net::ReceivedDatagram> inbox;
  std::size_t sent_bytes = 0;
  std::size_t largest_sent = 0;
};

// The input as every packet type, plus as it is.
std::vector<std::vector<std::byte>> datagramsFrom(std::span<const std::byte> in, std::uint32_t conn_id) {
  std::vector<std::vector<std::byte>> out;
  out.emplace_back(in.begin(), in.end());
  const std::uint64_t seq = u64At(in, 0);
  out.push_back(withHeader(PacketType::hs_init, 0, 0, sized(in, kHsInitBody)));
  out.push_back(withHeader(PacketType::hs_cookie, 0, 0, sized(in, kHsCookieBody)));
  out.push_back(withHeader(PacketType::hs_resp, conn_id, 0, sized(in, kHsRespBody)));
  out.push_back(withHeader(PacketType::data, conn_id, seq,
                           sized(in, std::clamp(in.size(), kMinDataBody, kMaxSealedBody))));
  out.push_back(withHeader(PacketType::punch, 0, 0, sized(in, kPunchBody)));
  out.push_back(withHeader(PacketType::version_refused, 0, 0, sized(in, kVersionRefusedBody)));
  return out;
}

// Endpoint::onDatagram on both sides. The host never sends more bytes than it received, nor a
// datagram larger than the largest it received (anti-amplification, ADR 0015 §1.2).
void fuzzEndpoint(std::span<const std::byte> in) {
  using namespace mpt::net;
  const NetAddress peer = NetAddress::sim(9);
  {
    StubSocket socket;
    Endpoint host(socket);
    host.listen(hostKeys());
    PunchToken token{};
    for (std::size_t i = 0; i < token.size() && i < in.size(); ++i) token[i] = std::to_integer<std::uint8_t>(in[i]);
    (void)host.startPunch(token, {}, 0);  // no candidates: only answers go out
    std::size_t received = 0;
    std::size_t largest = 0;
    for (auto& d : datagramsFrom(in, static_cast<std::uint32_t>(u64At(in, 8)))) {
      received += d.size();
      largest = std::max(largest, d.size());
      socket.inbox.push_back(ReceivedDatagram{peer, std::move(d)});
    }
    (void)host.poll(1'000'000);
    require(socket.sent_bytes <= received);
    require(socket.largest_sent <= largest);
    require(host.connectionCount() == 0);  // nothing authenticates
    const auto& drops = host.drops();
    require(drops.malformed + drops.unknown_conn + drops.auth_failed + drops.replayed + drops.rate_limited <= 7);
  }
  // The joiner's side costs a fresh handshake (two X25519) per run: a quarter of the inputs.
  if ((u64At(in, 0) & 0x30) == 0x30) {
    StubSocket socket;
    Endpoint joiner(socket);
    const ConnectionId id = joiner.connect(peer, hostKeys().public_key, 0);
    for (auto& d : datagramsFrom(in, id)) socket.inbox.push_back(ReceivedDatagram{peer, std::move(d)});
    (void)joiner.poll(1'000);
    require(joiner.connectionCount() == 0);
  }
}

// A socket for a small world of endpoints: it records what is sent, by destination, and checks
// anti-amplification per datagram: whatever the host sends while it reads one datagram (before
// its connections flush) is no larger than that datagram (ADR 0015 §1.2, qa A5 on #159).
class WorldSocket final : public mpt::net::IDatagramSocket {
 public:
  explicit WorldSocket(mpt::net::NetAddress self) : self_(self) {}
  bool send(const mpt::net::NetAddress& to, std::span<const std::byte> payload) override {
    if (reading_) {
      replied_ += payload.size();
      require(replied_ <= reading_size_);
    }
    out.push_back({to, {payload.begin(), payload.end()}});
    return true;
  }
  std::optional<mpt::net::ReceivedDatagram> receive() override {
    if (inbox.empty()) {
      reading_ = false;
      return std::nullopt;
    }
    auto d = std::move(inbox.front());
    inbox.pop_front();
    reading_ = check_;
    reading_size_ = d.payload.size();
    replied_ = 0;
    return d;
  }
  void checkAmplification(bool on) { check_ = on; }
  const mpt::net::NetAddress& self() const { return self_; }
  std::deque<mpt::net::ReceivedDatagram> inbox;
  std::vector<std::pair<mpt::net::NetAddress, std::vector<std::byte>>> out;

 private:
  mpt::net::NetAddress self_;
  bool check_ = false;
  bool reading_ = false;
  std::size_t reading_size_ = 0;
  std::size_t replied_ = 0;
};

// Moves everything `from` sent to `to` (and to no one else) into `to`'s inbox. `keep` sees each
// datagram first; returning false holds it back instead.
void deliver(WorldSocket& from, WorldSocket& to,
             const std::function<bool(const std::vector<std::byte>&)>& keep = {}) {
  std::vector<std::pair<mpt::net::NetAddress, std::vector<std::byte>>> rest;
  for (auto& [dest, bytes] : from.out) {
    if (!(dest == to.self())) {
      rest.push_back({dest, std::move(bytes)});
      continue;
    }
    if (keep && !keep(bytes)) continue;
    to.inbox.push_back(mpt::net::ReceivedDatagram{from.self(), std::move(bytes)});
  }
  from.out = std::move(rest);
}

std::optional<PacketType> typeOf(const std::vector<std::byte>& d) {
  const auto p = parseDatagram(d);
  return p ? std::optional<PacketType>(p->header.type) : std::nullopt;
}

// The host with one established connection and one half-open session, then the input as traffic
// on them: data for both conn_ids, a joiner's real data packet and the half-open one's first
// packet with input bytes folded in, the half-open joiner's accepted cookie resent (the resend
// check) and with the input as its Noise message (an accepted cookie that fails Noise).
void fuzzEstablished(std::span<const std::byte> in) {
  using namespace mpt::net;
  WorldSocket hs(NetAddress::sim(1)), js(NetAddress::sim(2)), ks(NetAddress::sim(3));
  Endpoint host(hs), joiner(js), half(ks);
  host.listen(hostKeys());
  const std::uint64_t now = 1'000'000;
  const ConnectionId jid = joiner.connect(hs.self(), hostKeys().public_key, now);
  (void)half.connect(hs.self(), hostKeys().public_key, now);
  std::vector<std::byte> half_init;   // the half-open joiner's hs_init with its cookie
  std::vector<std::byte> half_first;  // its first data packet, held back from the host
  std::vector<std::byte> joiner_data;
  for (int round = 0; round < 6; ++round) {
    (void)joiner.poll(now);
    (void)half.poll(now);
    deliver(js, hs);
    deliver(ks, hs, [&](const std::vector<std::byte>& d) {
      const auto t = typeOf(d);
      if (t == PacketType::hs_init) half_init = d;
      if (t == PacketType::data) {
        half_first = d;
        return false;
      }
      return true;
    });
    (void)host.poll(now);
    deliver(hs, js);
    deliver(hs, ks);
  }
  require(host.connectionCount() == 1 && joiner.connectionCount() == 1 && half.connectionCount() == 1);
  require(!half_first.empty() && !half_init.empty());
  // A real data packet from the joiner, sealed but not yet delivered.
  require(joiner.sendReliable(jid, 0x0101, in.first(std::min<std::size_t>(in.size(), 64))));
  (void)joiner.poll(now);
  for (auto& [dest, bytes] : js.out) {
    if (typeOf(bytes) == PacketType::data) joiner_data = bytes;
  }
  js.out.clear();
  require(!joiner_data.empty());

  const auto est_id = static_cast<std::uint32_t>(parseDatagram(joiner_data)->header.conn_id);
  const auto half_id = static_cast<std::uint32_t>(parseDatagram(half_first)->header.conn_id);
  auto fold = [&](std::vector<std::byte> d, std::size_t from) {
    for (std::size_t i = 0; i < in.size() && from + i < d.size(); ++i) d[from + i] ^= in[i];
    return d;
  };
  std::vector<std::pair<NetAddress, std::vector<std::byte>>> traffic;
  for (auto& d : datagramsFrom(in, est_id)) traffic.push_back({js.self(), std::move(d)});
  for (auto& d : datagramsFrom(in, half_id)) traffic.push_back({ks.self(), std::move(d)});
  traffic.push_back({ks.self(), half_init});  // a resend: answered the same, nothing new
  traffic.push_back({ks.self(), fold(half_init, kOuterHeaderSize + kHsInitNoiseOffset)});
  traffic.push_back({js.self(), fold(joiner_data, kOuterHeaderSize)});
  traffic.push_back({ks.self(), fold(half_first, kOuterHeaderSize)});
  traffic.push_back({NetAddress::sim(4), joiner_data});  // the real packet from a new address
  hs.checkAmplification(true);
  for (auto& [from, d] : traffic) hs.inbox.push_back(ReceivedDatagram{from, std::move(d)});
  for (const auto& e : host.poll(now)) {
    if (const auto* c = std::get_if<EvConnected>(&e)) require(c->id == half_id);  // only that one can confirm
  }
  require(host.connectionCount() == 1 || host.connectionCount() == 2);
}

template <typename T, typename Decode, typename Encode>
std::optional<T> roundTrip(std::span<const std::byte> in, Decode decode, Encode encode) {
  auto v = decode(in);
  if (v) {
    const auto again = encode(*v);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
  return v;
}

// The lobby messages (P2-34): each decoder takes only what its encoder writes, and the checks run
// on whatever it takes, with bounded work.
void fuzzLobby(std::span<const std::byte> in) {
  namespace lb = mpt::net::lobby;
  if (const auto h = roundTrip<lb::Hello>(in, lb::decodeHello, lb::encodeHello)) {
    require(h->app_version.size() <= lb::kMaxAppVersion && h->platform.size() <= lb::kMaxPlatform);
    require(h->module_sha256 != lb::Sha256{});  // #189
    lb::HostIdentity host;
    host.app_version = "1.0.0";
    host.platform = "windows-x64";
    host.core_contract_version = 1;
    lb::RoomRules room;
    room.password = std::string("secret");
    if (const auto r = lb::checkHello(*h, host, room)) {
      const auto body = lb::encodeRefuse(*r);
      require(!body.empty() && lb::decodeRefuse(body).has_value());
      if (r->reason == lb::RefuseReason::password) require(r->host_value.empty());  // never echoed
    }
  }
  (void)roundTrip<lb::Refuse>(in, lb::decodeRefuse, lb::encodeRefuse);
  (void)roundTrip<lb::PeerId>(in, lb::decodeWelcome, lb::encodeWelcome);
  if (const auto s = roundTrip<lb::LobbyState>(in, lb::decodeLobbyState, lb::encodeLobbyState)) {
    require(s->seats.size() <= lb::kMaxSeatsOnWire && s->peers.size() <= lb::kMaxSeatsOnWire);
  }
  if (const auto s = roundTrip<lb::StartSession>(in, lb::decodeStartSession, lb::encodeStartSession)) {
    require(s->seats.size() <= lb::kMaxSeatsOnWire);
    for (const auto joined : {lb::JoinKind::public_room, lb::JoinKind::private_room}) {
      lb::PeerLimits limits;
      limits.joined = joined;
      const auto bad = lb::checkStartSession(*s, limits, s->ruleset_hash, 1);
      if (!bad) {
        require(lb::validSeats(s->seats) && s->seats.size() <= mpt::kMaxPlayers);
        require(s->input_delay >= 2 && s->input_delay <= 15);
        require(s->save_media_size <= lb::kMaxSaveMediaBytes);
        if (joined == lb::JoinKind::public_room) require(s->save_media_mode == 0);
      }
    }
  }
  if (const auto r = lb::decodeRulesetOffer(in)) require(r->size() <= mpt::kMaxCanonicalRulesetBytes);
  (void)roundTrip<lb::SetReady>(in, lb::decodeSetReady, lb::encodeSetReady);
  (void)roundTrip<std::uint8_t>(in, lb::decodeClaimSeats, lb::encodeClaimSeats);
  (void)roundTrip<lb::KickReason>(in, lb::decodeKicked, lb::encodeKicked);
  (void)roundTrip<lb::HostRefused>(in, lb::decodeHostRefused, lb::encodeHostRefused);
  (void)roundTrip<lb::Ready>(in, lb::decodeReady, lb::encodeReady);
  if (const auto g = roundTrip<lb::Go>(in, lb::decodeGo, lb::encodeGo)) require(g->start_frame == 0 && g->start_id != 0);
  (void)roundTrip<lb::StartId>(in, lb::decodeStartCancelled, lb::encodeStartCancelled);
  (void)roundTrip<lb::StartFailed>(in, lb::decodeStartFailed, lb::encodeStartFailed);
  (void)roundTrip<lb::RejoinKey>(in, lb::decodeRejoinKey, lb::encodeRejoinKey);
  // A save-media header (item 7), checked against the StartSession that would announce it.
  if (const auto h = mpt::net::lockstep::decodeTransferBegin(in)) {
    lb::StartSession s;
    s.save_media_mode = static_cast<std::uint8_t>(lb::SaveMediaMode::host_image);
    s.save_media_size = h->raw_size;
    s.save_media_sha256 = h->sha256;
    lb::PeerLimits limits;
    limits.joined = lb::JoinKind::private_room;
    if (lb::saveMediaHeaderOk(*h, s, limits)) {
      require(h->kind == mpt::net::lockstep::TransferKind::save_media && h->frame == 0);
      require(h->raw_size >= 1 && h->raw_size <= lb::kMaxSaveMediaBytes);
      require(h->compressed_size >= 1 && h->compressed_size <= lb::kSaveMediaCompressedCap);
    }
  }
}

// Recovery transfers (ADR 0014 rule 10): the bulk-transfer decoders, and zstd decompression of
// whatever arrives. Output is only ever the declared size, and memory stays bounded by it.
void fuzzTransfer(std::span<const std::byte> in) {
  namespace ls = mpt::net::lockstep;
  if (const auto h = ls::decodeTransferBegin(in)) {
    require((h->kind == ls::TransferKind::state) == (h->module_sha256 != ls::Sha256{}));  // #189
    const auto again = ls::encodeTransferBegin(*h);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
  if (const auto c = ls::decodeTransferChunk(in)) {
    const auto again = ls::encodeTransferChunk(c->transfer_id, c->offset, c->bytes);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }
  (void)ls::decodeResume(in);
  if (const auto a = ls::decodeRejoinAccepted(in)) {
    require(ls::validInputDelay(a->input_delay) && (a->new_delay == 0) == (a->effective_frame == 0));
    const auto again = ls::encodeRejoinAccepted(*a);
    require(again.size() == in.size() && std::equal(again.begin(), again.end(), in.begin()));
  }

  static ls::ZstdCompressor zstd;
  // The declared sizes a receiver might hold: none, the input's own, a small and a 1 MiB buffer.
  constexpr std::size_t kRawCap = 1 << 20;
  for (const std::size_t raw : {std::size_t{0}, std::min(in.size(), kRawCap), std::size_t{4096}, kRawCap}) {
    if (const auto out = zstd.decompress(in, raw)) require(out->size() == raw);
  }
  // Compression round-trips whatever it is given.
  if (in.size() <= kRawCap) {
    const auto c = zstd.compress(in);
    const auto back = zstd.decompress(c, in.size());
    require(back.has_value() && back->size() == in.size() && std::equal(back->begin(), back->end(), in.begin()));
  }
}

}  // namespace

// The peer's ruleset decoder (core's decode_canonical_ruleset; a peer decodes the host's bytes and
// never resolves them, ADR 0015 §3.2 step 5) on untrusted bytes: whatever it accepts is within the
// cap and re-encodes to exactly the same bytes, so one ruleset has one accepted encoding and one
// hash (ADR 0016 ruling D-1).
void fuzzRuleset(std::span<const std::byte> in) {
  const std::string_view text(reinterpret_cast<const char*>(in.data()), in.size());
  const auto decoded = mpt::decode_canonical_ruleset(text);
  const auto* r = std::get_if<mpt::TitledRuleset>(&decoded);
  if (r == nullptr) return;
  require(in.size() <= mpt::kMaxCanonicalRulesetBytes);
  const auto again = mpt::encode_canonical_ruleset(*r);
  const auto* bytes = std::get_if<std::string>(&again);
  require(bytes != nullptr && *bytes == text);
  // And it decodes the same way again.
  const auto twice = mpt::decode_canonical_ruleset(*bytes);
  const auto* r2 = std::get_if<mpt::TitledRuleset>(&twice);
  require(r2 != nullptr && *r2 == *r);
}

// A pasted direct invite (amendment for P2-60, item 2): the input as the text, and as the bytes behind
// a text whose checksum fits. What is accepted has one or two addresses that a PC can have, and
// is the only text for them.
void fuzzInvite(std::span<const std::byte> in) {
  auto check = [](std::string_view text, bool as_written) {
    const auto got = mpt::net::decodeDirectInvite(text);
    if (!got) return;
    require(got->addresses.size() == 1 || got->addresses.size() == 2);
    for (const auto& a : got->addresses) {
      require(mpt::net::isHostAddress(a) && a.port != 0 && a.scope_id == 0);
    }
    const std::string again = mpt::net::encodeDirectInvite(*got);
    require(!again.empty() && again.size() <= mpt::net::kMaxDirectInviteText);
    require(!as_written || again == text);
    require(mpt::net::decodeDirectInvite(again) == got);
  };
  check(std::string_view(reinterpret_cast<const char*>(in.data()), in.size()), false);

  std::vector<std::byte> bytes(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(in.size(), 128)));
  const auto sum = mpt::net::crypto::sha256(bytes);
  for (std::size_t i = 0; i < 4; ++i) bytes.push_back(std::byte{sum[i]});
  constexpr std::string_view kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
  std::string text = "MPT";
  for (std::size_t bit = 0; bit < bytes.size() * 8; bit += 5) {
    unsigned v = 0;
    for (std::size_t k = bit; k < bit + 5; ++k) {
      const unsigned b = k / 8 < bytes.size() ? std::to_integer<unsigned>(bytes[k / 8]) >> (7 - k % 8) & 1u : 0u;
      v = v << 1 | b;
    }
    text += kAlphabet[v];
  }
  check(text, true);
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  g_input = std::span(data, size);
  const std::span<const std::byte> in(reinterpret_cast<const std::byte*>(data), size);
  fuzzDatagram(in);
  fuzzStream(in, size);
  // The same bytes as the inside of a data packet behind an outer header.
  if (size > kOuterHeaderSize) fuzzStream(in.subspan(kOuterHeaderSize), 0);
  fuzzReplay(in);
  fuzzReliable(in);
  fuzzLockstep(in);
  fuzzReliableSeq(in);
  fuzzHandshake(in);
  fuzzEndpoint(in);
  // A world with a completed handshake costs about eight X25519: a quarter of the inputs.
  if ((u64At(in, 0) & 0xC0) == 0xC0) fuzzEstablished(in);
  fuzzLobby(in);
  fuzzRuleset(in);
  fuzzTransfer(in);
  fuzzInvite(in);
  // A STUN Binding response (P2-37): a mapped address is IPv4 or IPv6, an error code 300-699.
  if (const auto r = stun::parseBindingResponse(in)) {
    if (r->mapped) {
      require(r->mapped->family == mpt::net::NetAddress::Family::ipv4 ||
              r->mapped->family == mpt::net::NetAddress::Family::ipv6);
    }
    require(r->error_code == 0 || (r->error_code >= 300 && r->error_code <= 699));
  }
  return 0;
}
