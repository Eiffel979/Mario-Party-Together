#pragma once

// The app's side of the room-listing API v1 (ADR 0015 §5.2 and its P2-36 amendment). RoomHost keeps
// one room published; RoomBrowser lists rooms, looks codes up, joins and reports. Both are driven by
// poll(now) with the caller's monotonic time, never block, and take their HTTP client and host
// lookup from outside, so tests can fake them. The service is not trusted: every answer is range-checked,
// and one that breaks the format is an error, not data.

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "mpt/net/candidates.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/resolver.h"
#include "mpt/net/rooms/http_client.h"
#include "mpt/net/stun_client.h"

namespace mpt::net::rooms {

inline constexpr std::size_t kMaxListedRooms = 50;
inline constexpr std::size_t kMaxListBytes = 65'536;
inline constexpr std::size_t kMaxAnswerBytes = 4'096;

// What must be equal before a join (§3.1). Hashes are lowercase hex.
struct RoomIdentity {
  std::string title;             // "mp4"
  std::string app_version;
  std::string protocol_version;  // "1.0"
  std::string platform;
  std::string dump_sha256;
  std::string build_id;          // the printed id, "mp4-0123456789abcdef"
  std::string module_sha256;     // of the module file this process loaded (#189)
  friend bool operator==(const RoomIdentity&, const RoomIdentity&) = default;
};
enum class IdentityField : std::uint8_t { protocol_version, app_version, platform, title, dump, build_id, module };
// The first field that keeps `mine` out of a room, in the order the host checks them. nullopt: joinable.
std::optional<IdentityField> firstDifference(const RoomIdentity& mine, const RoomIdentity& room);

struct RoomSeats {
  int total = 0, humans = 0, cpus = 0, free = 0;
  friend bool operator==(const RoomSeats&, const RoomSeats&) = default;
};

using PasswordSalt = std::array<std::uint8_t, 16>;
using PasswordVerifier = std::array<std::uint8_t, 32>;
// BLAKE2b-256(salt || password), the password as UTF-8 (§5.2).
PasswordVerifier passwordVerifier(const PasswordSalt& salt, std::string_view password);

struct RoomInfo {
  std::string room_id;
  std::string name;
  std::string preset;
  std::vector<std::string> options;
  RoomIdentity identity;
  RoomSeats seats;
  bool running = false;
  std::string region;
  std::optional<PasswordSalt> password_salt;  // set: the room has a password
  std::uint32_t age_s = 0;
};

struct RoomError {
  enum class Kind : std::uint8_t {
    unreachable,  // no answer: no network, no service, or it took too long
    bad_answer,   // an answer that is not the API's
    refused,      // `code` says why (P2-36 amendment, item 3)
    // A manual candidate is not an address the service saw this player at, for IPv6 not even in the
    // same /64 (item 5): a typing error, or another connection than the one in use, for example
    // behind a VPN. Nothing was published, changed or joined.
    address_not_yours,
  };
  Kind kind = Kind::unreachable;
  std::string code;                 // refused only, e.g. "name_rejected"
  std::string field;                // refused only, may be empty
  std::uint32_t retry_after_s = 0;  // refused with rate_limited
};

// What the caller's NAT and candidates are now. All but LAN candidates must be on the player's own
// public addresses; those of both families are attested automatically (R15-22).
struct Reachability {
  NatMapping nat = NatMapping::unknown;
  std::vector<Candidate> candidates;
};

struct RoomService {
  IHttpClient* http = nullptr;  // must outlive the objects below; they can share it
  ServiceAddress address;       // the one `http` was made for
  // Finds the service's addresses, to pick the family of a request. Runs on a worker thread.
  // Empty: the system picks every time, and nothing is attested.
  Resolver::Lookup lookup = Resolver::systemLookup;
  // TESTS ONLY, with a server on this machine: accepts private and loopback addresses as candidates of
  // every kind, and public ones as `lan`. Never set it in the app: the service could then aim this
  // player's punches at the local network.
  bool allow_local_addresses = false;
};

struct RoomDescription {
  std::string name;
  bool listed = false;  // public; otherwise found by its code only
  std::string preset;
  std::vector<std::string> options;
  RoomIdentity identity;
  std::string region;  // eu, na, sa, asia, oce, af
  crypto::Key32 host_key{};
  std::string password;  // empty: none
};

// Published, or published again under a new code after the service lost the room.
struct EvPublished {
  std::string room_id;
  std::string invite_code;
};
// Someone is joining: punch towards these candidates with this token.
struct EvJoiner {
  std::string join_id;
  std::vector<Candidate> candidates;
  PunchToken punch_token{};
};
// The service refused the room. RoomHost has stopped; open() starts again.
struct EvPublishFailed {
  RoomError error;
};
// setReachability() named a manual candidate that is not this player's address (address_not_yours).
// The room stays open with the candidates it had; other changes made at the same time are sent.
struct EvAddressRefused {};
// The service has not been reachable, or is again. RoomHost keeps trying by itself.
struct EvServiceReachable {
  bool reachable = false;
};
using RoomHostEvent = std::variant<EvPublished, EvJoiner, EvPublishFailed, EvAddressRefused, EvServiceReachable>;

class RoomHost {
 public:
  explicit RoomHost(RoomService service);
  ~RoomHost();  // does not close the room: it expires after 45 s. Use close().
  RoomHost(const RoomHost&) = delete;
  RoomHost& operator=(const RoomHost&) = delete;

  // Replaces the room that is open, if any: the old one is removed from the service first, which can
  // take as long as close().
  void open(RoomDescription room, RoomSeats seats, Reachability reachability);
  // Sent to the service with the next poll(), several changes in one request.
  void setSeats(const RoomSeats& seats);
  void setRunning(bool running);
  void setReachability(Reachability reachability);
  // Removes the room from the service, best effort. Keep polling until closed(): at most 3 s for the
  // answer to a publish request that is on its way, and 3 s for the removal.
  void close();
  bool closed() const;

  std::vector<RoomHostEvent> poll(std::uint64_t now_us);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct RoomFilter {
  std::string title, region, app_version;  // empty: any
};
struct RoomList {
  std::vector<RoomInfo> rooms;
  bool truncated = false;  // more rooms match than were sent
};
struct JoinGrant {
  std::string join_id;
  crypto::Key32 host_key{};
  std::vector<Candidate> candidates;
  PunchToken punch_token{};
};
struct ReportSent {};

class RoomBrowser {
 public:
  using RequestId = std::uint32_t;
  enum class ReportReason : std::uint8_t { name, cheating, other };
  struct Result {
    RequestId id = 0;
    std::variant<RoomError, RoomList, RoomInfo, JoinGrant, ReportSent> value;
  };

  explicit RoomBrowser(RoomService service);
  ~RoomBrowser();
  RoomBrowser(const RoomBrowser&) = delete;
  RoomBrowser& operator=(const RoomBrowser&) = delete;

  RequestId list(const RoomFilter& filter);
  RequestId lookUp(std::string_view invite_code);  // as typed
  // `verifier` for a room with a password (passwordVerifier with the listed salt).
  RequestId join(const std::string& room_id, Reachability mine, std::optional<PasswordVerifier> verifier = {});
  RequestId report(const std::string& room_id, ReportReason reason);
  void cancel(RequestId id);

  std::vector<Result> poll(std::uint64_t now_us);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mpt::net::rooms
