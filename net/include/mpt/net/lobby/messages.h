#pragma once

// Handshake and lobby messages (ADR 0015 §3.1-3.2 and its P2-34 amendment), range 0x0100-0x01FF,
// and Kicked from the moderation range (§6). All are reliable and critical. Every decoder reads a
// bounded span and refuses anything its encoder would not write, so an accepted body re-encodes to
// the same bytes (fuzzed, §2.4). No allocation is sized by a peer's value beyond the caps below.
//
//   0x0101 Hello         joiner -> host  who the joiner is (§3.1), with its module's SHA-256 (#189)
//   0x0102 Welcome       host -> joiner  {peer_id u16}: 1-65535, never reused in a room
//   0x0103 Refuse        host -> joiner  {reason u8, host_value str8}, then close
//   0x0104 LobbyState    host -> peer    seats, readiness, pings, the offer's hash and save mode
//   0x0105 StartSession  host -> peer    {start_id u16, ...}: the session's values (§3.2.3, amended)
//   0x0106 Ready         peer -> host    {start_id u16, ruleset_hash [32], save_media_hash [32]}
//   0x0107 Go            host -> peer    {start_id u16, start_frame u64}; start_frame is always 0
//   0x0108 HostRefused   peer -> host    {reason u8, field u8}: a host value it will not take
//   0x0109 RulesetOffer  host -> peer    the canonical ruleset bytes (ADR 0016), nothing else
//   0x010A SetReady      peer -> host    {ready u8, ruleset_hash [32]}: lobby readiness for an offer
//   0x010B ClaimSeats    peer -> host    {count u8}: 1-4 seats wanted in all
//   0x010C StartCancelled host -> peer   {start_id u16}: that start is off, back to the lobby
//   0x010E StartFailed   peer -> host    {start_id u16, reason u8}: its game did not boot (#183)
//
// Every start attempt has a start_id, 1 upwards in a room and never reused, so a Ready, Go or
// StartCancelled from an earlier attempt can never count for a later one.
//   0x0501 Kicked        host -> peer    {reason u8}: kicked = 1, banned = 2; then close
//
// A str8 is a u8 length then that many bytes of printable ASCII (0x20-0x7E).

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/core/ruleset.h"
#include "mpt/core/title_id.h"

namespace mpt::net::lobby {

enum class MsgType : std::uint16_t {
  hello = 0x0101,
  welcome = 0x0102,
  refuse = 0x0103,
  lobby_state = 0x0104,
  start_session = 0x0105,
  ready = 0x0106,
  go = 0x0107,
  host_refused = 0x0108,
  ruleset_offer = 0x0109,
  set_ready = 0x010A,
  claim_seats = 0x010B,
  start_cancelled = 0x010C,
  rejoin_key = 0x010D,  // host -> peer, just before Go: the key that proves a returning player (#168)
  start_failed = 0x010E,
  kicked = 0x0501,
};

// ADR 0015 §2.3. Nothing has shipped, so this is 1.0.
inline constexpr std::uint16_t kProtocolMajor = 1;
inline constexpr std::uint16_t kProtocolMinor = 0;

// Caps (§2.4: lobby messages 4 KiB, save media 16 MiB). Canonical rulesets use core's
// mpt::kMaxCanonicalRulesetBytes (64 KiB, ADR 0016).
inline constexpr std::size_t kMaxLobbyMessage = 4 * 1024;
inline constexpr std::size_t kMaxAppVersion = 96;
inline constexpr std::size_t kMaxPlatform = 32;
inline constexpr std::size_t kMaxPassword = 64;
inline constexpr std::size_t kMaxRefuseValue = 128;
inline constexpr std::uint64_t kMaxSaveMediaBytes = 16ull << 20;
inline constexpr std::uint8_t kCheckpointInterval = 60;
inline constexpr std::size_t kMaxLobbyPeers = kMaxPlayers;  // every lobby peer holds a seat

using PeerId = std::uint16_t;  // 0 is the host
using Sha256 = std::array<std::uint8_t, 32>;
using PeerTag = std::array<std::uint8_t, 16>;  // BLAKE2b-128(local_secret, host static key), R15-12
// 32 random bytes the host gives each peer for one session (P2-34 amendment item 17).
using RejoinKey = std::array<std::uint8_t, 32>;

// A returning player's claim in its Hello: the peer it was, and that peer's RejoinKey.
struct HelloRejoin {
  PeerId peer = 0;  // 1-65535
  RejoinKey key{};
  friend bool operator==(const HelloRejoin&, const HelloRejoin&) = default;
};

enum class Role : std::uint8_t { player = 0, spectator = 1 };

struct Hello {
  std::uint16_t protocol_major = kProtocolMajor;
  std::uint16_t protocol_minor = kProtocolMinor;
  std::string app_version;  // 1-96 of [0-9A-Za-z.+_-]
  std::uint32_t core_contract_version = 0;
  std::string platform;  // 1-32 of [a-z0-9_-], e.g. "windows-x64"
  TitleId title = TitleId::mp4;
  Sha256 dump_sha256{};
  Sha256 build_id{};       // SHA-256 of the printed build ID's ASCII bytes (#189 item 5), never shown as the ID
  Sha256 module_sha256{};  // the game module file this process loaded (#189); all zero is malformed
  bool unpinned = false;
  Role role = Role::player;
  PeerTag peer_tag{};
  // 1-64 bytes of UTF-8, which the app normalises to NFC before it gets here. Sent only inside the
  // encrypted channel; never logged or echoed.
  std::optional<std::string> room_password;
  // Flag rejoin = 4: written after the password. Only the session gate reads it (item 17).
  std::optional<HelloRejoin> rejoin;
};
std::vector<std::byte> encodeHello(const Hello& h);
std::optional<Hello> decodeHello(std::span<const std::byte> body);

// Refusal reasons (§3.1). Each names one thing, so frontend-ui can show a plain message for it.
enum class RefuseReason : std::uint8_t {
  protocol = 1,
  app_version = 2,
  core_contract = 3,
  platform = 4,
  title = 5,
  dump = 6,
  build_id = 7,
  unpinned = 8,
  ruleset_hash = 9,
  save_media_hash = 10,
  password = 11,
  room_full = 12,
  banned = 13,
  kicked = 14,
  host_ending = 15,
  malformed = 16,
  timeout = 17,
  host_values = 18,  // the peer's side: it refused one of the host's values (§3.2.4)
  role = 19,         // a spectator: reserved, refused in Phase 2 (R-4)
  in_session = 20,   // the room has started (or is starting) its session: no joins until it ends
  module = 21,       // equal build IDs, but other module bytes (#189)
};
inline constexpr std::uint8_t kMaxRefuseReason = 21;
// Whether a reason compares a value (so Refuse carries the host's), or compares nothing.
bool refuseCarriesValue(RefuseReason r);

struct Refuse {
  RefuseReason reason = RefuseReason::malformed;
  std::string host_value;  // 0-128 printable ASCII; empty unless refuseCarriesValue; hashes in hex
};
std::vector<std::byte> encodeRefuse(const Refuse& r);
std::optional<Refuse> decodeRefuse(std::span<const std::byte> body);

std::vector<std::byte> encodeRejoinKey(const RejoinKey& key);
std::optional<RejoinKey> decodeRejoinKey(std::span<const std::byte> body);  // exactly 32 bytes

std::vector<std::byte> encodeWelcome(PeerId peer_id);
std::optional<PeerId> decodeWelcome(std::span<const std::byte> body);  // 1-65535

// ---- lobby ----

enum class SessionMode : std::uint8_t { lockstep = 0, stream = 1 };  // stream reserved (§3.9)
enum class SaveMediaMode : std::uint8_t { blank = 0, host_image = 1 };
enum class SeatWire : std::uint8_t { empty = 0, human = 1, cpu = 2 };

struct SeatEntry {
  SeatWire kind = SeatWire::empty;
  PeerId peer = 0;             // human: 0 is the host, else a Welcome id; otherwise 0
  std::uint8_t local_pad = 0;  // human: that peer's pad index, 0 to its seat count - 1; otherwise 0
  friend bool operator==(const SeatEntry&, const SeatEntry&) = default;
};
// The seat table carries its own count (§3.9). Decoders read at most this many entries; checks
// refuse more than kMaxPlayers.
inline constexpr std::size_t kMaxSeatsOnWire = 16;

struct LobbyPeer {
  PeerId peer = 0;
  bool ready = false;
  std::uint16_t ping_ms = 0;  // the host's smoothed RTT to that peer in ms, 0xFFFF if unknown
  friend bool operator==(const LobbyPeer&, const LobbyPeer&) = default;
};

struct LobbyState {
  Sha256 offer_hash{};  // SHA-256 of the latest RulesetOffer; all zero before the first
  std::uint8_t save_media_mode = 0;
  std::uint8_t input_delay = 0;  // the host's current pick (§3.4), shown before the start (O6)
  std::vector<SeatEntry> seats;  // at most kMaxSeatsOnWire
  std::vector<LobbyPeer> peers;  // at most kMaxSeatsOnWire, ascending peer ids
};
std::vector<std::byte> encodeLobbyState(const LobbyState& s);
std::optional<LobbyState> decodeLobbyState(std::span<const std::byte> body);

// RulesetOffer's body is the canonical bytes alone (1 to kMaxCanonicalRulesetBytes).
std::optional<std::span<const std::byte>> decodeRulesetOffer(std::span<const std::byte> body);

struct SetReady {
  bool ready = false;
  Sha256 ruleset_hash{};  // the offer this readiness is for
};
std::vector<std::byte> encodeSetReady(const SetReady& r);
std::optional<SetReady> decodeSetReady(std::span<const std::byte> body);

std::vector<std::byte> encodeClaimSeats(std::uint8_t count);
std::optional<std::uint8_t> decodeClaimSeats(std::span<const std::byte> body);  // 1-4

enum class KickReason : std::uint8_t { kicked = 1, banned = 2 };
std::vector<std::byte> encodeKicked(KickReason r);
std::optional<KickReason> decodeKicked(std::span<const std::byte> body);

// ---- start ----

// The host's values (§3.2.3, as amended). The decoder checks structure only (sizes, the encoder's
// form); checkStartSession then checks each value against what this peer accepts, so a refusal can
// name the field.
using StartId = std::uint16_t;  // 1 upwards per room; 0 is never sent

struct StartSession {
  StartId start_id = 0;
  std::uint8_t session_mode = 0;
  Sha256 ruleset_hash{};  // must name the latest RulesetOffer
  std::uint64_t seed = 0;
  std::vector<SeatEntry> seats;  // at most kMaxSeatsOnWire on the wire
  std::uint8_t input_delay = 0;
  std::uint8_t checkpoint_interval = 0;
  std::uint8_t save_media_mode = 0;
  std::uint64_t save_media_size = 0;  // host_image only; 0 for blank
  Sha256 save_media_sha256{};         // host_image only; zero for blank
};
std::vector<std::byte> encodeStartSession(const StartSession& s);
std::optional<StartSession> decodeStartSession(std::span<const std::byte> body);

// The StartSession field a peer refuses (HostRefused.field).
enum class StartField : std::uint8_t {
  session_mode = 1,
  ruleset = 2,  // not the latest offer this peer holds
  seats = 3,
  input_delay = 4,
  checkpoint_interval = 5,
  save_media_mode = 6,  // host_image offered to a peer that joined publicly (R15-21)
  save_media_size = 7,
};
inline constexpr std::uint8_t kMaxStartField = 7;

enum class JoinKind : std::uint8_t { public_room = 0, private_room = 1 };

struct PeerLimits {
  JoinKind joined = JoinKind::public_room;
  std::uint64_t save_media_cap = kMaxSaveMediaBytes;
};
// What a peer accepts (§3.2.4): the first field it refuses, or nullopt. `offer_hash` is the hash
// of the latest RulesetOffer this peer holds, if any. `self` is this peer's id: the seats must be
// a valid table (at most kMaxPlayers, human seats' pads 0..n-1 per peer) in which it holds a seat.
std::optional<StartField> checkStartSession(const StartSession& s, const PeerLimits& limits,
                                            const std::optional<Sha256>& offer_hash, PeerId self);

struct HostRefused {
  RefuseReason reason = RefuseReason::host_values;
  StartField field = StartField::session_mode;
};
std::vector<std::byte> encodeHostRefused(const HostRefused& r);
std::optional<HostRefused> decodeHostRefused(std::span<const std::byte> body);

struct Ready {
  StartId start_id = 0;
  Sha256 ruleset_hash{};
  Sha256 save_media_hash{};  // SHA-256 of the image; all zero for blank media
};
std::vector<std::byte> encodeReady(const Ready& r);
std::optional<Ready> decodeReady(std::span<const std::byte> body);

struct Go {
  StartId start_id = 0;
  std::uint64_t start_frame = 0;  // only 0 is accepted
};
std::vector<std::byte> encodeGo(const Go& g);
std::optional<Go> decodeGo(std::span<const std::byte> body);

std::vector<std::byte> encodeStartCancelled(StartId id);
std::optional<StartId> decodeStartCancelled(std::span<const std::byte> body);  // 1-65535

// Why a peer cannot start (amendment for #183, item 5). A code only: an error text can hold a path
// with the player's user name.
enum class StartFailReason : std::uint8_t { boot_failed = 1 };
struct StartFailed {
  StartId start_id = 0;
  StartFailReason reason = StartFailReason::boot_failed;
};
std::vector<std::byte> encodeStartFailed(const StartFailed& f);
std::optional<StartFailed> decodeStartFailed(std::span<const std::byte> body);

// A seat table is valid when it has at most kMaxPlayers seats and each human peer's pads are
// exactly 0 to (its seat count - 1).
bool validSeats(std::span<const SeatEntry> seats);

// ---- the host's checks (§3.1) ----

struct HostIdentity {
  std::string app_version;
  std::uint32_t core_contract_version = 0;
  std::string platform;
  TitleId title = TitleId::mp4;
  Sha256 dump_sha256{};
  Sha256 build_id{};       // as in Hello
  Sha256 module_sha256{};  // the host's own module; left all zero, it refuses every joiner
};

// Whether peers on another OS or CPU may join. False until E3c is met; turning it on is an
// amendment to ADR 0015 (D-2).
inline constexpr bool kCrossPlatformNetplay = false;

struct RoomRules {
  std::optional<std::string> password;  // 1-64 bytes, NFC
  bool full = false;    // no empty seat, or no peer id left
  bool banned = false;  // the joiner's peer_tag or source is in the ban set (the caller checks)
};

// The refusal for this Hello, or nullopt to welcome it. The order is the amendment's: protocol,
// banned, password, role, the compared fields in §3.1's order, then room_full. The password is
// compared in constant time over a fixed length, so neither its bytes nor its length leak.
std::optional<Refuse> checkHello(const Hello& hello, const HostIdentity& host, const RoomRules& room);

// Lowercase hex of bytes, for Refuse values.
std::string toHex(std::span<const std::uint8_t> bytes);

}  // namespace mpt::net::lobby
