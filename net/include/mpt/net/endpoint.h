#pragma once

// One process's netplay endpoint (ADR 0015 §1, §4): the socket loop that runs handshakes,
// hole punching and the encrypted connections over one datagram socket. A host listens with its
// per-room static key and accepts joiners; a joiner connects to a host whose key it got from the
// room service or an invite (§5.3). The caller drives everything with poll(now) from its network
// thread or loop, passing the monotonic time; poll never blocks and never reads a clock.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "mpt/net/address.h"
#include "mpt/net/candidates.h"
#include "mpt/net/handshake.h"
#include "mpt/net/reliable.h"
#include "mpt/net/socket.h"

namespace mpt::net {

using PunchToken = std::array<std::uint8_t, 16>;

// Datagrams dropped without an answer, by reason (ADR 0015 §2.4; qa A3, #153). Kept per endpoint
// and, for the ones that name a connection, per connection.
struct DropCounters {
  std::uint64_t malformed = 0;     // not ours, unparseable, or a handshake message breaking its rules
  std::uint64_t unknown_conn = 0;  // data or hs_resp for no connection, handshake or half-open session
  std::uint64_t auth_failed = 0;   // did not authenticate (data, or Noise message 1)
  std::uint64_t replayed = 0;      // a sequence number seen before or behind the replay window
  std::uint64_t bad_cookie = 0;    // an hs_init whose cookie did not check (answered with a fresh one)
  std::uint64_t rate_limited = 0;  // a valid-cookie hs_init over its source's budget: no Noise work
};

// SecureChannel and ReliableLink together, for one peer.
class Connection {
 public:
  Connection(const Established& session, const NetAddress& remote, std::uint64_t now_us);

  // A parsed datagram addressed to this connection's conn_id.
  SecureChannel::OpenResult onDatagram(const wire::ParsedDatagram& datagram, const NetAddress& from,
                                       std::uint64_t now_us);
  // Sealed datagrams to send now (never an empty one).
  std::vector<std::vector<std::byte>> flush(std::uint64_t now_us);
  // auth_failed and replayed for this connection.
  const DropCounters& drops() const { return drops_; }
  SecureChannel& channel() { return channel_; }

  ReliableLink& link() { return link_; }
  const ReliableLink& link() const { return link_; }
  const NetAddress& remote() const { return remote_; }
  std::uint32_t localConnId() const { return channel_.localConnId(); }

 private:
  SecureChannel channel_;
  ReliableLink link_;
  NetAddress remote_;
  std::uint64_t highest_seq_ = 0;
  std::vector<std::byte> scratch_;
  DropCounters drops_;
};

using ConnectionId = std::uint32_t;  // the connection's local conn_id

enum class ConnectFailure : std::uint8_t {
  timeout,           // no answer within the handshake time
  version_refused,   // the host speaks another wire version
};

struct EvConnected {
  ConnectionId id;
  bool incoming;  // true on the host for a joiner, false on the joiner
  NetAddress remote;
};
struct EvConnectFailed {
  ConnectionId id;  // the id connect() returned
  ConnectFailure reason;
};
struct EvMessage {
  ConnectionId id;
  DeliveredMessage message;
};
struct EvClosed {
  ConnectionId id;
  CloseReason reason;
  bool by_peer;
};
struct EvPunched {
  PunchToken token;
  NetAddress remote;  // the candidate that answered: connect or expect a handshake there
};
struct EvPunchFailed {
  PunchToken token;
};
struct EvStun {
  NetAddress from;
  std::vector<std::byte> datagram;  // for the STUN client (P2-37); shares the socket (§1.1)
};
using EndpointEvent = std::variant<EvConnected, EvConnectFailed, EvMessage, EvClosed, EvPunched, EvPunchFailed, EvStun>;

class Endpoint {
 public:
  static constexpr std::uint64_t kHandshakeResendUs = 250'000;
  static constexpr std::uint64_t kHandshakeTimeoutUs = 10'000'000;
  static constexpr std::uint64_t kPunchIntervalUs = 50'000;   // §4.4
  static constexpr std::uint64_t kPunchTimeoutUs = 10'000'000;
  // Limits on punches running at the same time (#205), so that a broken or hostile room service
  // cannot make this PC send to many addresses at once: a full lobby has at most 7 joiners, each
  // may retry once, and 2 are spare.
  static constexpr std::size_t kMaxPunches = 16;
  static constexpr std::size_t kMaxPunchesPerJoiner = 2;
  static constexpr std::size_t kMaxDatagramsPerPoll = 4096;
  // No per-source failure budget (#159 B1): a source address is not authenticated, so any budget
  // kept by it can be spent by a spoofer in a player's name. What costs work is bounded otherwise:
  // Noise work by HandshakeResponder's per-source limit, spent only after the cookie checks; one
  // AEAD try per data packet for a known conn_id; a map lookup for an unknown one.

  explicit Endpoint(IDatagramSocket& socket);
  ~Endpoint();
  Endpoint(const Endpoint&) = delete;
  Endpoint& operator=(const Endpoint&) = delete;

  // Host side: accept joiners that know this static key. Call once.
  void listen(const crypto::KeyPair& host_static_keys);
  // Host side: whether to keep accepting new joiners (a full or closing room stops).
  void setAccepting(bool accepting) { accepting_ = accepting; }

  // Joiner side: starts a handshake. Ends in EvConnected or EvConnectFailed with this id.
  ConnectionId connect(const NetAddress& host, const crypto::Key32& host_static_public, std::uint64_t now_us);

  // Hole punching (§4.4): sends `punch` with the token to every candidate every 50 ms for up to
  // 10 s, answers punches carrying it, and reports the first candidate heard from. Only the first
  // kMaxCandidates are used. A token that is being punched already starts over.
  // False if a limit above is reached: nothing starts, no event follows, and what runs goes on. A
  // slot is free again after EvPunched, EvPunchFailed or stopPunch().
  //
  // Two punches are the same joiner's if they share a candidate, address and port. The token and
  // the join id cannot tell: the service makes new ones for every join, so a retry looks like
  // somebody else. The address alone would take players behind one router for one player; their
  // ports differ, while a retry comes from the same socket. A player who makes up a new port each
  // time gets past this one, and is held back by the service's limit on joins per address.
  // Nothing tells joiners without any candidate apart, so together they count as one: the service
  // allows an empty list, and such joins must not fill the slots of players who can be reached.
  [[nodiscard]] bool startPunch(const PunchToken& token, std::span<const NetAddress> candidates, std::uint64_t now_us);
  void stopPunch(const PunchToken& token);

  // Receives, runs timers and sends. Returns what happened since the last call.
  std::vector<EndpointEvent> poll(std::uint64_t now_us);

  // Sending on a connection; false if it does not exist or the link refuses.
  bool sendReliable(ConnectionId id, std::uint16_t type, std::span<const std::byte> body, bool critical = false,
                    std::optional<std::uint64_t> tag = std::nullopt);
  bool sendUnreliable(ConnectionId id, std::uint16_t type, std::span<const std::byte> body, bool critical = false,
                      std::optional<std::uint64_t> tag = std::nullopt);
  // Closes a connection; its Close goes out with the next poll, then it is removed.
  void close(ConnectionId id, CloseReason reason);

  Connection* connection(ConnectionId id);
  std::size_t connectionCount() const { return connections_.size(); }
  // Every drop on this endpoint, including those of connections since removed.
  const DropCounters& drops() const { return drops_; }
  // Raw send on the shared socket, for the STUN client.
  bool sendRaw(const NetAddress& to, std::span<const std::byte> datagram) { return socket_.send(to, datagram); }

 private:
  struct Pending {
    NetAddress host;
    std::unique_ptr<HandshakeInitiator> initiator;
    std::vector<std::byte> to_send;
    std::uint64_t started_us = 0;
    std::uint64_t last_send_us = 0;
  };
  struct Punch {
    PunchToken token{};
    std::vector<NetAddress> candidates;
    std::uint64_t started_us = 0;
    std::uint64_t last_send_us = 0;
    bool sent_any = false;
  };

  void onDatagram(const ReceivedDatagram& d, std::uint64_t now_us);
  void onPunch(const wire::ParsedDatagram& p, const NetAddress& from);
  ConnectionId freshConnId() const;
  bool idInUse(std::uint32_t id) const;
  void addConnection(const Established& e, const NetAddress& remote, bool incoming, std::uint64_t now_us);
  std::vector<std::byte> punchDatagram(const PunchToken& token) const;

  IDatagramSocket& socket_;
  std::unique_ptr<HandshakeResponder> responder_;
  bool accepting_ = true;
  std::map<ConnectionId, std::unique_ptr<Connection>> connections_;
  std::map<ConnectionId, Pending> pending_;
  std::vector<Punch> punches_;
  std::vector<EndpointEvent> events_;
  DropCounters drops_;
};

}  // namespace mpt::net
