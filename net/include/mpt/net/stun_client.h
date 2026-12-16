#pragma once

// STUN client and NAT-type check (ADR 0015 §4.1-4.3, P2-37). Runs on the game socket, which it
// shares with the session (§1.1): the caller passes Endpoint::sendRaw as the sender and hands it
// every EvStun the endpoint reports.
//
// A response counts only if its transaction ID is one of ours and it comes from the address the
// request went to (qa A9: EvStun passes on any STUN-shaped datagram). Transaction IDs are 96
// random bits from libsodium, so an off-path sender cannot guess one. Anything else is ignored
// and the query keeps waiting.
//
// Retransmission (RFC 8489 §6.2.1) is shortened for a lobby screen: sends at 0, RTO, 3 RTO and
// 7 RTO (RTO 500 ms by default), and the query fails 5 s after it started, instead of RFC 8489's
// default of 7 sends over 39.5 s. Both are configurable.
//
// Times are the network layer's monotonic clock (§3.8); nothing here reaches Session.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "mpt/net/address.h"
#include "mpt/net/wire/stun.h"

namespace mpt::net {

struct StunConfig {
  std::uint64_t initial_rto_us = 500'000;
  unsigned max_sends = 4;
  std::uint64_t timeout_us = 5'000'000;  // from the first send
};

class StunClient {
 public:
  using Config = StunConfig;
  static constexpr std::size_t kMaxQueries = 8;  // at once

  using Send = std::function<bool(const NetAddress& to, std::span<const std::byte> datagram)>;
  using QueryId = std::uint32_t;

  enum class Failure : std::uint8_t {
    none,
    timeout,         // no matching answer in time
    error_response,  // the server answered with an error (see error_code)
    no_address,      // a success without a usable mapped address
  };
  struct Result {
    QueryId id = 0;
    NetAddress server;
    std::optional<NetAddress> mapped;  // the server-reflexive address, on success
    Failure failure = Failure::none;
    std::uint16_t error_code = 0;
    std::uint64_t rtt_us = 0;  // from the last send to the answer
  };

  explicit StunClient(Send send, Config config = {});

  // Sends a Binding request to `server` at once. nullopt if kMaxQueries are already waiting.
  std::optional<QueryId> query(const NetAddress& server, std::uint64_t now_us);
  // Offers a datagram from EvStun. True if it answered one of our queries.
  bool onDatagram(const NetAddress& from, std::span<const std::byte> datagram, std::uint64_t now_us);
  // Retransmits and times out.
  void poll(std::uint64_t now_us);

  std::vector<Result> takeResults();
  std::size_t waiting() const { return queries_.size(); }
  // Requests put on the socket so far, retransmissions included.
  std::uint64_t sent() const { return sent_; }

 private:
  struct Query {
    QueryId id = 0;
    NetAddress server;
    std::vector<std::byte> request;
    std::uint64_t started_us = 0;
    std::uint64_t last_send_us = 0;
    std::uint64_t next_send_us = 0;
    std::uint64_t rto_us = 0;
    unsigned sends = 0;
  };
  void transmit(Query& q, std::uint64_t now_us);

  Send send_;
  Config config_;
  std::map<wire::stun::TransactionId, Query> queries_;
  std::vector<Result> results_;
  QueryId next_id_ = 1;
  std::uint64_t sent_ = 0;
};

// RFC 4787 mapping behaviour as far as two STUN servers can tell (§4.3).
enum class NatMapping : std::uint8_t {
  unknown,               // fewer than two servers answered
  endpoint_independent,  // the same mapped address from two servers with different IPs
  endpoint_dependent,    // different mapped addresses: "symmetric", punching may fail
};

struct NatReport {
  std::optional<NetAddress> reflexive;  // the first mapped address: our server-reflexive candidate
  NatMapping mapping = NatMapping::unknown;
  std::size_t answered = 0;
};

// Asks every listed server (up to StunClient::kMaxQueries, all of one address family; others and
// duplicates are skipped) from the same socket, and finishes as soon as two servers with
// different IPs have answered, or when every query has ended.
class NatProbe {
 public:
  NatProbe(StunClient::Send send, std::span<const NetAddress> servers, std::uint64_t now_us,
           StunConfig config = {});

  bool onDatagram(const NetAddress& from, std::span<const std::byte> datagram, std::uint64_t now_us);
  void poll(std::uint64_t now_us);

  bool done() const { return done_; }
  // The report so far; final once done().
  const NatReport& report() const { return report_; }
  const StunClient& client() const { return client_; }

 private:
  void collect();

  StunClient client_;
  std::vector<std::pair<NetAddress, NetAddress>> answers_;  // server, mapped
  NatReport report_;
  bool done_ = false;
};

// One side of a join, for the check before punching (§4.3, D-3: no TURN).
struct NatSide {
  NatMapping mapping = NatMapping::unknown;
  bool upnp = false;         // a UPnP-IGD mapping is open
  bool manual_port = false;  // the user forwarded a port or gave a public address
};

// False only if both sides are endpoint-dependent and neither has UPnP or a manual port: the
// join is then refused before punching with kBothSymmetricMessage. Unknown is tried.
bool directPathPossible(const NatSide& a, const NatSide& b);

inline constexpr std::string_view kBothSymmetricMessage =
    "Both networks block direct connections; forward a port on one side";

}  // namespace mpt::net
