#pragma once

// The room-listing service's logic (ADR 0015 §5): room store, checks, limits and expiry. It does
// no I/O: the caller passes the time and the random source, so tests and the fuzz target drive it
// directly. server/worker/src/service.ts is the same service for the Cloudflare Worker that
// players use; the conformance and differential suites in server/tests hold the two together, so
// change both. Not thread-safe: HttpFront serializes the calls.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "mpt/net/address.h"
#include "mpt/net/candidates.h"
#include "mpt/server/rate_limiter.h"

namespace mpt::server {

inline constexpr int kApiVersion = 1;
inline constexpr std::size_t kMaxBody = 4096;    // requests, and every response but the public list
inline constexpr std::size_t kMaxTarget = 1024;  // path and query
inline constexpr std::int64_t kTtlMs = 45'000;   // no events request started for this long: expired (R15-15)
inline constexpr std::int64_t kHeartbeatS = 25;  // how long an events request is held
inline constexpr std::int64_t kLookEveryMs = 5'000;  // looks of a waiting events request, lobby (R15-23)
inline constexpr std::int64_t kEventTtlMs = 60'000;
inline constexpr std::int64_t kAttestTtlMs = 60'000;
inline constexpr std::size_t kMaxRooms = 1000;
inline constexpr std::size_t kMaxRoomsPerSource = 3;
inline constexpr std::size_t kMaxPendingEvents = 16;   // per room; the oldest goes first
inline constexpr std::size_t kEventsPerResponse = 8;   // keeps the response under 4 KiB
inline constexpr std::size_t kMaxAttestations = 4096;
inline constexpr std::size_t kReportsToHide = 3;
inline constexpr std::size_t kMaxListed = 50;
inline constexpr std::size_t kMaxListBytes = 65'536;

struct ApiRequest {
  std::string_view method;
  std::string_view path;
  std::string_view query;  // without "?", still percent-encoded
  std::string_view content_type;
  std::string_view authorization;
  std::string_view body;
  net::NetAddress source;  // ipv4 or ipv6; port and scope ignored
  std::int64_t poll = 0;   // a later look of the long poll with this number: does not refresh the room
};

struct ApiResponse {
  // An empty events answer only: whether the long poll looks again while it waits (R15-23).
  enum class Wait : std::uint8_t { none, lobby, running };
  int status = 0;
  std::string body;              // JSON, or empty for 204
  std::int64_t retry_after_s = 0;  // with 429
  Wait wait = Wait::none;
  std::int64_t poll = 0;         // an events answer: the long poll's number. A new poll of the room ends the older one.
};

ApiResponse errorResponse(int status, std::string_view code, std::string_view field = {});

// Checks that need no state, in the order handle() makes them: length, path, method, body size.
std::optional<ApiResponse> precheck(std::string_view method, std::string_view path, std::string_view query,
                                    std::size_t body_size);

// The code as Crockford's decoding rules read it (case, hyphens, O, I and L), or nothing.
std::optional<std::string> normalizeCode(std::string_view typed);

class RoomService {
 public:
  // Fills the span with random bytes.
  using Random = std::function<void(std::span<std::uint8_t>)>;

  explicit RoomService(Random random);

  ApiResponse handle(const ApiRequest& request, std::int64_t now_ms);
  // Drops everything whose time has passed. handle() does it too; an idle server calls it by timer.
  void expire(std::int64_t now_ms);

  std::size_t roomCount() const { return rooms_.size(); }
  std::size_t attestationCount() const { return attestations_.size(); }
  std::size_t counterCount() const { return limiter_.size(); }

 private:
  using Json = nlohmann::json;
  struct Seats {
    std::int64_t total = 0, humans = 0, cpus = 0, free = 0;
  };
  struct JoinEvent {
    std::int64_t seq = 0;
    std::string join_id;
    std::vector<net::Candidate> candidates;
    std::string punch_token;
    std::int64_t at = 0;
  };
  struct Password {
    std::string salt, verifier;
  };
  struct Room {
    std::string id, code, token;
    std::int64_t created = 0, last_seen = 0;
    std::string name, title, preset;
    std::vector<std::string> options;
    bool is_public = false, running = false, hidden = false;
    Seats seats;
    std::string app_version, protocol_version, platform, dump_sha256, build_id, module_sha256, region, nat, host_key;
    std::optional<Password> password;
    std::vector<net::Candidate> candidates;
    std::vector<net::NetAddress> seen;  // the host's public addresses: its request's and attested ones
    net::NetAddress publisher;          // source of the publish request: counts for the open rooms whatever a PATCH says
    std::set<std::string> reporters;    // keyed hashes
    std::vector<JoinEvent> events;
    std::int64_t next_seq = 1;
    std::int64_t poll = 0;  // the number of the newest long poll
  };
  struct Attestation {
    std::string token;
    net::NetAddress ip;
    std::int64_t at = 0;
  };
  struct Fields;  // the field checks (room_service.cpp)

  ApiResponse publish(const Json& b, const ApiRequest& r, std::int64_t now_ms);
  ApiResponse list(const ApiRequest& r, std::int64_t now_ms);
  ApiResponse invite(std::string_view typed, std::int64_t now_ms);
  ApiResponse attest(const ApiRequest& r, std::int64_t now_ms);
  ApiResponse join(const Json& b, const ApiRequest& r, std::int64_t now_ms);
  ApiResponse events(Room& room, const ApiRequest& r, std::int64_t now_ms);
  ApiResponse patch(Room& room, const Json& b, const ApiRequest& r);
  ApiResponse report(Room& room, const Json& b, const ApiRequest& r);
  Json entry(const Room& room, std::int64_t now_ms) const;
  void drop(const std::string& id);
  std::string randomHex(std::size_t bytes);
  std::string freshCode();
  // The addresses a request may speak for: its own, and those its attest tokens prove (R15-22).
  std::vector<net::NetAddress> vouched(const ApiRequest& r, const std::vector<std::string>& tokens) const;

  Random random_;
  RateLimiter limiter_;
  std::map<std::string, Room, std::less<>> rooms_;               // by id
  std::map<std::string, std::string, std::less<>> codes_;        // invite code -> id
  std::list<Attestation> attestations_;                          // oldest first
  std::unordered_map<std::string, std::list<Attestation>::iterator> attest_by_token_;
};

}  // namespace mpt::server
