#pragma once

// The host's door while a session runs (ADR 0015's P2-34 amendment, item 15): after Go it owns
// every connection nobody else does. That covers new ones, ones the lobby left waiting for
// Hello, and ones still closing after a refusal. It keeps the lobby's limits: 5 s for a valid
// Hello, 8 waiting, and 16 closing.
//
// A Hello is checked as the lobby checks it (bans, password, build, then the rest). A joiner that
// passes is refused with in_session, unless its Hello's rejoin field names a peer of this session
// and carries that peer's RejoinKey (item 17; compared in constant time). Then the gate offers it
// to HostDriver::rejoin(), which applies ADR 0014's rules (paused, recovery on, the seat lost, the
// transfer frame cap). A missing or wrong key, or a refusal by the driver, gets in_session.
//
// Use: build the HostDriver from HostLobby::started(), then this gate from HostLobby::handOff(),
// then hand the lobby's leftover events to HostDriver::deliver. Tick the gate after the driver
// each frame.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mpt/net/endpoint.h"
#include "mpt/net/lobby/lobby.h"
#include "mpt/net/lobby/messages.h"
#include "mpt/net/lockstep/session.h"

namespace mpt::net::lobby {

// For a returning player's PeerRecovery: the gate's Refuse, decoded and checked as the lobby does
// (PeerDriver then ends as `refused`, with the RefuseReason as its byte).
lockstep::RejoinRefusal rejoinRefusal();

class SessionGate {
 public:
  static constexpr std::uint64_t kHelloTimeoutUs = HostLobby::kHelloTimeoutUs;
  static constexpr std::size_t kMaxAwaitingHello = HostLobby::kMaxAwaitingHello;
  static constexpr std::size_t kMaxClosing = HostLobby::kMaxClosing;
  static constexpr std::uint64_t kCloseLingerUs = HostLobby::kCloseLingerUs;
  // Events queued between ticks; past this they are dropped (a Hello then times out).
  static constexpr std::size_t kMaxQueued = 4096;

  struct Config {
    HostIdentity identity;
    std::optional<std::string> password;  // the room's, as the lobby had it
    // How a returning player joins this time (ADR 0014 rule 6): private unless the room was ever
    // listed publicly.
    lockstep::JoinKind rejoin_kind = lockstep::JoinKind::public_room;
  };
  // Sets itself as the driver's unclaimed sink; both must outlive this gate.
  SessionGate(Endpoint& endpoint, lockstep::HostDriver& driver, Config config, HostLobby::Handoff handoff);
  ~SessionGate();
  SessionGate(const SessionGate&) = delete;
  SessionGate& operator=(const SessionGate&) = delete;

  void tick(std::uint64_t now_us);

  std::size_t awaitingHello() const { return awaiting_.size(); }
  std::size_t closingCount() const { return closing_.size(); }
  // The newest refusals and rejoins (item 11: bounded; total() counts them all).
  static constexpr std::size_t kMaxRecords = HostLobby::kMaxRefusalRecords;
  const RecentLog<Refuse, kMaxRecords>& refusals() const { return refusals_; }
  // Peers passed to HostDriver::rejoin() that it took.
  const RecentLog<lockstep::PeerId, kMaxRecords>& rejoined() const { return rejoined_; }

 private:
  struct Awaiting {
    ConnectionId conn = 0;
    std::uint64_t since_us = 0;
  };
  void handle(const EndpointEvent& e);
  void onHello(ConnectionId conn, std::span<const std::byte> body);
  void refuseAndClose(ConnectionId conn, Refuse r);
  void finishClosing();
  bool tagBanned(const PeerTag& tag) const;
  bool addressBanned(const NetAddress& from) const;
  bool keyMatches(const HelloRejoin& claim) const;

  Endpoint& endpoint_;
  lockstep::HostDriver& driver_;
  Config config_;
  std::map<lockstep::PeerId, RejoinKey> keys_;  // wiped by the destructor
  std::vector<std::pair<PeerTag, NetAddress>> bans_;
  std::deque<Awaiting> awaiting_;
  std::map<ConnectionId, std::uint64_t> closing_;  // connection -> close deadline
  std::vector<EndpointEvent> queued_;
  RecentLog<Refuse, kMaxRecords> refusals_;
  RecentLog<lockstep::PeerId, kMaxRecords> rejoined_;
  std::uint64_t now_us_ = 0;
};

}  // namespace mpt::net::lobby
