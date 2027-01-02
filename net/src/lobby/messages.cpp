#include "mpt/net/lobby/messages.h"

#include <algorithm>
#include <map>

#include "mpt/core/title_runtime.h"
#include "mpt/net/crypto/noise.h"
#include "mpt/net/wire/byte_io.h"

namespace mpt::net::lobby {

namespace {

using wire::ByteReader;
using wire::ByteWriter;

bool appVersionChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '+' ||
         c == '_' || c == '-';
}
bool platformChar(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '_' || c == '-'; }
bool printable(char c) { return c >= 0x20 && c <= 0x7E; }

template <typename Pred>
bool allOf(std::string_view s, Pred p) {
  return std::all_of(s.begin(), s.end(), p);
}

// Well-formed UTF-8: no overlong forms, no surrogates, nothing past U+10FFFF.
bool validUtf8(std::string_view s) {
  std::size_t i = 0;
  while (i < s.size()) {
    const auto c = static_cast<unsigned char>(s[i]);
    std::size_t n = 0;
    std::uint32_t cp = 0;
    if (c < 0x80) {
      ++i;
      continue;
    } else if ((c & 0xE0) == 0xC0) {
      n = 1;
      cp = c & 0x1Fu;
    } else if ((c & 0xF0) == 0xE0) {
      n = 2;
      cp = c & 0x0Fu;
    } else if ((c & 0xF8) == 0xF0) {
      n = 3;
      cp = c & 0x07u;
    } else {
      return false;
    }
    if (i + n >= s.size()) return false;  // the sequence runs past the end
    for (std::size_t k = 1; k <= n; ++k) {
      const auto d = static_cast<unsigned char>(s[i + k]);
      if ((d & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (d & 0x3Fu);
    }
    if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000)) return false;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    i += n + 1;
  }
  return true;
}

void writeStr8(ByteWriter& w, std::string_view s) {
  if (s.size() > 0xFF) {
    (void)w.fits(w.room() + 1);  // too long for a str8: fail the whole message
    return;
  }
  w.u8(static_cast<std::uint8_t>(s.size()));
  w.bytes(std::as_bytes(std::span(s.data(), s.size())));
}

std::optional<std::string> readStr8(ByteReader& r, std::size_t max_len) {
  const std::size_t n = r.u8();
  const auto b = r.bytes(n);
  if (!r.ok() || n > max_len) return std::nullopt;
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

template <std::size_t N>
void writeArray(ByteWriter& w, const std::array<std::uint8_t, N>& a) {
  w.bytes(std::as_bytes(std::span(a)));
}
template <std::size_t N>
std::array<std::uint8_t, N> readArray(ByteReader& r) {
  std::array<std::uint8_t, N> a{};
  const auto b = r.bytes(N);
  if (b.size() == N) {
    for (std::size_t i = 0; i < N; ++i) a[i] = std::to_integer<std::uint8_t>(b[i]);
  }
  return a;
}

// Decodes with `f`, then requires the whole body was read and that it re-encodes to the same bytes.
template <typename T, typename Decode, typename Encode>
std::optional<T> canonical(std::span<const std::byte> body, Decode decode, Encode encode) {
  if (body.size() > kMaxLobbyMessage) return std::nullopt;
  ByteReader r(body);
  auto v = decode(r);
  if (!v || !r.atEnd()) return std::nullopt;
  auto again = encode(*v);
  const bool same = again.size() == body.size() && std::equal(again.begin(), again.end(), body.begin());
  crypto::wipe(again.data(), again.size());  // a Hello's copy holds its password and RejoinKey
  if (!same) return std::nullopt;
  return v;
}

void writeSeats(ByteWriter& w, std::span<const SeatEntry> seats) {
  w.u8(static_cast<std::uint8_t>(seats.size()));
  for (const SeatEntry& s : seats) {
    w.u8(static_cast<std::uint8_t>(s.kind));
    w.u16(s.peer);
    w.u8(s.local_pad);
  }
}

std::optional<std::vector<SeatEntry>> readSeats(ByteReader& r) {
  const std::size_t n = r.u8();
  if (n > kMaxSeatsOnWire) return std::nullopt;
  std::vector<SeatEntry> seats(n);
  for (SeatEntry& s : seats) {
    const std::uint8_t kind = r.u8();
    s.peer = r.u16();
    s.local_pad = r.u8();
    if (kind > static_cast<std::uint8_t>(SeatWire::cpu)) return std::nullopt;
    s.kind = static_cast<SeatWire>(kind);
    // Only a human seat names a peer and a pad.
    if (s.kind != SeatWire::human && (s.peer != 0 || s.local_pad != 0)) return std::nullopt;
  }
  if (!r.ok()) return std::nullopt;
  return seats;
}

std::vector<std::byte> finished(std::vector<std::byte> out, const ByteWriter& w) {
  return w.ok() ? out : std::vector<std::byte>{};
}

bool allZero(const Sha256& h) {
  return std::all_of(h.begin(), h.end(), [](std::uint8_t b) { return b == 0; });
}

}  // namespace

// ---- Hello ----

namespace {
constexpr std::uint8_t kHelloFlagUnpinned = 1;
constexpr std::uint8_t kHelloFlagPassword = 2;
constexpr std::uint8_t kHelloFlagRejoin = 4;
}  // namespace

std::vector<std::byte> encodeHello(const Hello& h) {
  std::vector<std::byte> out;
  ByteWriter w(out, kMaxLobbyMessage);
  w.u16(h.protocol_major);
  w.u16(h.protocol_minor);
  writeStr8(w, h.app_version);
  w.u32(h.core_contract_version);
  writeStr8(w, h.platform);
  w.u8(static_cast<std::uint8_t>(h.title));
  writeArray(w, h.dump_sha256);
  writeArray(w, h.build_id);
  writeArray(w, h.module_sha256);
  w.u8(static_cast<std::uint8_t>((h.unpinned ? kHelloFlagUnpinned : 0) | (h.room_password ? kHelloFlagPassword : 0) |
                                  (h.rejoin ? kHelloFlagRejoin : 0)));
  w.u8(static_cast<std::uint8_t>(h.role));
  writeArray(w, h.peer_tag);
  if (h.room_password) writeStr8(w, *h.room_password);
  if (h.rejoin) {
    w.u16(h.rejoin->peer);
    writeArray(w, h.rejoin->key);
  }
  return finished(std::move(out), w);
}

std::optional<Hello> decodeHello(std::span<const std::byte> body) {
  return canonical<Hello>(
      body,
      [](ByteReader& r) -> std::optional<Hello> {
        Hello h;
        h.protocol_major = r.u16();
        h.protocol_minor = r.u16();
        auto app = readStr8(r, kMaxAppVersion);
        h.core_contract_version = r.u32();
        auto platform = readStr8(r, kMaxPlatform);
        const std::uint8_t title = r.u8();
        h.dump_sha256 = readArray<32>(r);
        h.build_id = readArray<32>(r);
        h.module_sha256 = readArray<32>(r);
        const std::uint8_t flags = r.u8();
        const std::uint8_t role = r.u8();
        h.peer_tag = readArray<16>(r);
        if (!r.ok() || !app || !platform) return std::nullopt;
        if (allZero(h.module_sha256)) return std::nullopt;  // no module was hashed (#189)
        // A version or platform outside its alphabet is malformed: it is never compared, so it
        // can never be echoed back into a UI.
        if (app->empty() || !allOf(*app, appVersionChar)) return std::nullopt;
        if (platform->empty() || !allOf(*platform, platformChar)) return std::nullopt;
        if (title > static_cast<std::uint8_t>(TitleId::mp10)) return std::nullopt;
        if ((flags & ~(kHelloFlagUnpinned | kHelloFlagPassword | kHelloFlagRejoin)) != 0) return std::nullopt;
        if (role > static_cast<std::uint8_t>(Role::spectator)) return std::nullopt;
        h.app_version = std::move(*app);
        h.platform = std::move(*platform);
        h.title = static_cast<TitleId>(title);
        h.unpinned = (flags & kHelloFlagUnpinned) != 0;
        h.role = static_cast<Role>(role);
        if (flags & kHelloFlagPassword) {
          auto pw = readStr8(r, kMaxPassword);
          if (!pw || pw->empty() || !validUtf8(*pw)) return std::nullopt;
          h.room_password = std::move(*pw);
        }
        if (flags & kHelloFlagRejoin) {
          HelloRejoin j;
          j.peer = r.u16();
          j.key = readArray<32>(r);
          if (!r.ok() || j.peer == 0) return std::nullopt;  // 0 is the host
          h.rejoin = j;
        }
        return h;
      },
      encodeHello);
}

// ---- Refuse, Welcome ----

bool refuseCarriesValue(RefuseReason r) {
  switch (r) {
    case RefuseReason::protocol:
    case RefuseReason::app_version:
    case RefuseReason::core_contract:
    case RefuseReason::platform:
    case RefuseReason::title:
    case RefuseReason::dump:
    case RefuseReason::build_id:
    case RefuseReason::module:
    case RefuseReason::unpinned:
    case RefuseReason::ruleset_hash:
    case RefuseReason::save_media_hash:
      return true;
    default:
      return false;
  }
}

std::vector<std::byte> encodeRefuse(const Refuse& r) {
  std::vector<std::byte> out;
  ByteWriter w(out, kMaxLobbyMessage);
  w.u8(static_cast<std::uint8_t>(r.reason));
  writeStr8(w, r.host_value);
  return finished(std::move(out), w);
}

std::optional<Refuse> decodeRefuse(std::span<const std::byte> body) {
  return canonical<Refuse>(
      body,
      [](ByteReader& r) -> std::optional<Refuse> {
        Refuse f;
        const std::uint8_t reason = r.u8();
        auto value = readStr8(r, kMaxRefuseValue);
        if (!r.ok() || !value || reason == 0 || reason > kMaxRefuseReason) return std::nullopt;
        f.reason = static_cast<RefuseReason>(reason);
        if (!allOf(*value, printable)) return std::nullopt;
        if (!refuseCarriesValue(f.reason) && !value->empty()) return std::nullopt;
        f.host_value = std::move(*value);
        return f;
      },
      encodeRefuse);
}

std::vector<std::byte> encodeRejoinKey(const RejoinKey& key) {
  std::vector<std::byte> out;
  ByteWriter w(out, key.size());
  writeArray(w, key);
  return out;
}

std::optional<RejoinKey> decodeRejoinKey(std::span<const std::byte> body) {
  if (body.size() != 32) return std::nullopt;
  ByteReader r(body);
  return readArray<32>(r);
}

std::vector<std::byte> encodeWelcome(PeerId peer_id) {
  std::vector<std::byte> out;
  ByteWriter w(out, 2);
  w.u16(peer_id);
  return out;
}

std::optional<PeerId> decodeWelcome(std::span<const std::byte> body) {
  if (body.size() != 2) return std::nullopt;
  ByteReader r(body);
  const PeerId id = r.u16();
  if (id == 0) return std::nullopt;
  return id;
}

// ---- lobby ----

std::vector<std::byte> encodeLobbyState(const LobbyState& s) {
  std::vector<std::byte> out;
  ByteWriter w(out, kMaxLobbyMessage);
  writeArray(w, s.offer_hash);
  w.u8(s.save_media_mode);
  w.u8(s.input_delay);
  if (s.seats.size() > kMaxSeatsOnWire || s.peers.size() > kMaxSeatsOnWire) return {};
  writeSeats(w, s.seats);
  w.u8(static_cast<std::uint8_t>(s.peers.size()));
  for (const LobbyPeer& p : s.peers) {
    w.u16(p.peer);
    w.u8(p.ready ? 1 : 0);
    w.u16(p.ping_ms);
  }
  return finished(std::move(out), w);
}

std::optional<LobbyState> decodeLobbyState(std::span<const std::byte> body) {
  return canonical<LobbyState>(
      body,
      [](ByteReader& r) -> std::optional<LobbyState> {
        LobbyState s;
        s.offer_hash = readArray<32>(r);
        s.save_media_mode = r.u8();
        s.input_delay = r.u8();
        auto seats = readSeats(r);
        if (!seats) return std::nullopt;
        s.seats = std::move(*seats);
        const std::size_t n = r.u8();
        if (n > kMaxSeatsOnWire) return std::nullopt;
        s.peers.resize(n);
        for (LobbyPeer& p : s.peers) {
          p.peer = r.u16();
          const std::uint8_t ready = r.u8();
          p.ping_ms = r.u16();
          if (ready > 1) return std::nullopt;
          p.ready = ready == 1;
        }
        if (!r.ok()) return std::nullopt;
        if (s.save_media_mode > static_cast<std::uint8_t>(SaveMediaMode::host_image)) return std::nullopt;
        for (std::size_t i = 1; i < s.peers.size(); ++i) {
          if (s.peers[i].peer <= s.peers[i - 1].peer) return std::nullopt;  // ascending, unique
        }
        return s;
      },
      encodeLobbyState);
}

std::optional<std::span<const std::byte>> decodeRulesetOffer(std::span<const std::byte> body) {
  if (body.empty() || body.size() > kMaxCanonicalRulesetBytes) return std::nullopt;
  return body;
}

std::vector<std::byte> encodeSetReady(const SetReady& r) {
  std::vector<std::byte> out;
  ByteWriter w(out, 33);
  w.u8(r.ready ? 1 : 0);
  writeArray(w, r.ruleset_hash);
  return out;
}

std::optional<SetReady> decodeSetReady(std::span<const std::byte> body) {
  if (body.size() != 33) return std::nullopt;
  ByteReader r(body);
  SetReady s;
  const std::uint8_t ready = r.u8();
  if (ready > 1) return std::nullopt;
  s.ready = ready == 1;
  s.ruleset_hash = readArray<32>(r);
  return s;
}

std::vector<std::byte> encodeClaimSeats(std::uint8_t count) { return {std::byte{count}}; }

std::optional<std::uint8_t> decodeClaimSeats(std::span<const std::byte> body) {
  if (body.size() != 1) return std::nullopt;
  const auto n = std::to_integer<std::uint8_t>(body[0]);
  if (n < 1 || n > kMaxPlayers) return std::nullopt;
  return n;
}

std::vector<std::byte> encodeKicked(KickReason r) { return {static_cast<std::byte>(r)}; }

std::optional<KickReason> decodeKicked(std::span<const std::byte> body) {
  if (body.size() != 1) return std::nullopt;
  const auto v = std::to_integer<std::uint8_t>(body[0]);
  if (v != 1 && v != 2) return std::nullopt;
  return static_cast<KickReason>(v);
}

// ---- start ----

std::vector<std::byte> encodeStartSession(const StartSession& s) {
  std::vector<std::byte> out;
  ByteWriter w(out, kMaxLobbyMessage);
  if (s.seats.size() > kMaxSeatsOnWire) return {};
  w.u16(s.start_id);
  w.u8(s.session_mode);
  writeArray(w, s.ruleset_hash);
  w.u64(s.seed);
  writeSeats(w, s.seats);
  w.u8(s.input_delay);
  w.u8(s.checkpoint_interval);
  w.u8(s.save_media_mode);
  w.u64(s.save_media_size);
  writeArray(w, s.save_media_sha256);
  return finished(std::move(out), w);
}

std::optional<StartSession> decodeStartSession(std::span<const std::byte> body) {
  return canonical<StartSession>(
      body,
      [](ByteReader& r) -> std::optional<StartSession> {
        StartSession s;
        s.start_id = r.u16();
        s.session_mode = r.u8();
        s.ruleset_hash = readArray<32>(r);
        s.seed = r.u64();
        auto seats = readSeats(r);
        if (!seats) return std::nullopt;
        s.seats = std::move(*seats);
        s.input_delay = r.u8();
        s.checkpoint_interval = r.u8();
        s.save_media_mode = r.u8();
        s.save_media_size = r.u64();
        s.save_media_sha256 = readArray<32>(r);
        if (!r.ok() || s.start_id == 0) return std::nullopt;
        // Blank media has no size or digest; any value there is malformed, not a host value.
        if (s.save_media_mode == static_cast<std::uint8_t>(SaveMediaMode::blank) &&
            (s.save_media_size != 0 || !allZero(s.save_media_sha256))) {
          return std::nullopt;
        }
        return s;
      },
      encodeStartSession);
}

bool validSeats(std::span<const SeatEntry> seats) {
  if (seats.size() > kMaxPlayers) return false;
  std::map<PeerId, std::vector<std::uint8_t>> pads;
  for (const SeatEntry& s : seats) {
    if (s.kind == SeatWire::human) pads[s.peer].push_back(s.local_pad);
  }
  for (auto& [peer, list] : pads) {
    std::sort(list.begin(), list.end());
    for (std::size_t i = 0; i < list.size(); ++i) {
      if (list[i] != i) return false;  // exactly 0..n-1, each once
    }
  }
  return true;
}

std::optional<StartField> checkStartSession(const StartSession& s, const PeerLimits& limits,
                                            const std::optional<Sha256>& offer_hash, PeerId self) {
  if (s.session_mode != static_cast<std::uint8_t>(SessionMode::lockstep)) return StartField::session_mode;
  if (!offer_hash || s.ruleset_hash != *offer_hash) return StartField::ruleset;
  const bool mine = std::any_of(s.seats.begin(), s.seats.end(),
                                [&](const SeatEntry& e) { return e.kind == SeatWire::human && e.peer == self; });
  if (!validSeats(s.seats) || !mine) return StartField::seats;
  if (s.input_delay < 2 || s.input_delay > 15) return StartField::input_delay;  // R15-17
  if (s.checkpoint_interval != kCheckpointInterval) return StartField::checkpoint_interval;
  if (s.save_media_mode > static_cast<std::uint8_t>(SaveMediaMode::host_image)) return StartField::save_media_mode;
  if (s.save_media_mode == static_cast<std::uint8_t>(SaveMediaMode::host_image)) {
    if (limits.joined != JoinKind::private_room) return StartField::save_media_mode;  // R15-21
    if (s.save_media_size == 0 || s.save_media_size > std::min(limits.save_media_cap, kMaxSaveMediaBytes)) {
      return StartField::save_media_size;
    }
  }
  return std::nullopt;
}

std::vector<std::byte> encodeHostRefused(const HostRefused& r) {
  return {static_cast<std::byte>(r.reason), static_cast<std::byte>(r.field)};
}

std::optional<HostRefused> decodeHostRefused(std::span<const std::byte> body) {
  if (body.size() != 2) return std::nullopt;
  const auto reason = std::to_integer<std::uint8_t>(body[0]);
  const auto field = std::to_integer<std::uint8_t>(body[1]);
  if (reason != static_cast<std::uint8_t>(RefuseReason::host_values) || field == 0 || field > kMaxStartField) {
    return std::nullopt;
  }
  return HostRefused{RefuseReason::host_values, static_cast<StartField>(field)};
}

std::vector<std::byte> encodeReady(const Ready& r) {
  std::vector<std::byte> out;
  ByteWriter w(out, 66);
  w.u16(r.start_id);
  writeArray(w, r.ruleset_hash);
  writeArray(w, r.save_media_hash);
  return out;
}

std::optional<Ready> decodeReady(std::span<const std::byte> body) {
  if (body.size() != 66) return std::nullopt;
  ByteReader r(body);
  Ready v;
  v.start_id = r.u16();
  v.ruleset_hash = readArray<32>(r);
  v.save_media_hash = readArray<32>(r);
  if (v.start_id == 0) return std::nullopt;
  return v;
}

std::vector<std::byte> encodeGo(const Go& g) {
  std::vector<std::byte> out;
  ByteWriter w(out, 10);
  w.u16(g.start_id);
  w.u64(g.start_frame);
  return out;
}

std::optional<Go> decodeGo(std::span<const std::byte> body) {
  if (body.size() != 10) return std::nullopt;
  ByteReader r(body);
  Go g;
  g.start_id = r.u16();
  g.start_frame = r.u64();
  if (g.start_id == 0 || g.start_frame != 0) return std::nullopt;
  return g;
}

std::vector<std::byte> encodeStartCancelled(StartId id) {
  std::vector<std::byte> out;
  ByteWriter w(out, 2);
  w.u16(id);
  return out;
}

std::optional<StartId> decodeStartCancelled(std::span<const std::byte> body) {
  if (body.size() != 2) return std::nullopt;
  ByteReader r(body);
  const StartId id = r.u16();
  if (id == 0) return std::nullopt;
  return id;
}

std::vector<std::byte> encodeStartFailed(const StartFailed& f) {
  std::vector<std::byte> out;
  ByteWriter w(out, 3);
  w.u16(f.start_id);
  w.u8(static_cast<std::uint8_t>(f.reason));
  return out;
}

std::optional<StartFailed> decodeStartFailed(std::span<const std::byte> body) {
  if (body.size() != 3) return std::nullopt;
  ByteReader r(body);
  const StartId id = r.u16();
  const std::uint8_t reason = r.u8();
  if (id == 0 || reason != static_cast<std::uint8_t>(StartFailReason::boot_failed)) return std::nullopt;
  return StartFailed{id, StartFailReason::boot_failed};
}

// ---- the host's checks ----

std::string toHex(std::span<const std::uint8_t> bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (std::uint8_t b : bytes) {
    out.push_back(kDigits[b >> 4]);
    out.push_back(kDigits[b & 0xF]);
  }
  return out;
}

namespace {

// Pads both to kMaxPassword + 1 bytes (a length byte, then the bytes, then zeros) and compares the
// whole buffer in constant time, so neither the bytes nor the length show in the timing. The
// buffers are wiped afterwards.
bool passwordMatches(const std::optional<std::string>& given, const std::string& expected) {
  std::array<std::uint8_t, kMaxPassword + 1> a{};
  std::array<std::uint8_t, kMaxPassword + 1> b{};
  auto fill = [](std::array<std::uint8_t, kMaxPassword + 1>& buf, std::string_view s) {
    const std::size_t n = std::min(s.size(), kMaxPassword);
    buf[0] = static_cast<std::uint8_t>(s.size() > kMaxPassword ? 0xFF : n);
    for (std::size_t i = 0; i < n; ++i) buf[1 + i] = static_cast<std::uint8_t>(s[i]);
  };
  fill(a, given ? std::string_view(*given) : std::string_view());
  fill(b, expected);
  const bool same = given.has_value() && crypto::equalConstantTime(a, b);
  crypto::wipe(a.data(), a.size());
  crypto::wipe(b.data(), b.size());
  return same;
}

Refuse refuse(RefuseReason reason, std::string host_value = {}) {
  Refuse r;
  r.reason = reason;
  r.host_value = std::move(host_value);
  if (r.host_value.size() > kMaxRefuseValue) r.host_value.resize(kMaxRefuseValue);
  return r;
}

const char* titleName(TitleId t) {
  static constexpr const char* kNames[] = {"mp1", "mp2", "mp3", "mp4", "mp5", "mp6", "mp7", "mp8", "mp9", "mp10"};
  const auto i = static_cast<std::size_t>(t);
  return i < std::size(kNames) ? kNames[i] : "?";
}

}  // namespace

std::optional<Refuse> checkHello(const Hello& hello, const HostIdentity& host, const RoomRules& room) {
  if (hello.protocol_major != kProtocolMajor) {
    return refuse(RefuseReason::protocol, std::to_string(kProtocolMajor) + "." + std::to_string(kProtocolMinor));
  }
  if (room.banned) return refuse(RefuseReason::banned);
  if (room.password && !passwordMatches(hello.room_password, *room.password)) return refuse(RefuseReason::password);
  if (hello.role != Role::player) return refuse(RefuseReason::role);
  if (hello.app_version != host.app_version) return refuse(RefuseReason::app_version, host.app_version);
  if (hello.core_contract_version != host.core_contract_version) {
    return refuse(RefuseReason::core_contract, std::to_string(host.core_contract_version));
  }
  if (!kCrossPlatformNetplay && hello.platform != host.platform) return refuse(RefuseReason::platform, host.platform);
  if (hello.title != host.title) return refuse(RefuseReason::title, titleName(host.title));
  if (hello.dump_sha256 != host.dump_sha256) return refuse(RefuseReason::dump, toHex(host.dump_sha256));
  if (hello.build_id != host.build_id) return refuse(RefuseReason::build_id, toHex(host.build_id));
  // After build_id, so a different build is still reported as that (#189).
  if (hello.module_sha256 != host.module_sha256) return refuse(RefuseReason::module, toHex(host.module_sha256));
  if (hello.unpinned) return refuse(RefuseReason::unpinned, "pinned");
  if (room.full) return refuse(RefuseReason::room_full);
  return std::nullopt;
}

}  // namespace mpt::net::lobby
