#include "mpt/net/lobby/session_gate.h"

#include <algorithm>
#include <variant>

#include "mpt/net/crypto/noise.h"

namespace mpt::net::lobby {

namespace {

std::uint16_t type(MsgType t) { return static_cast<std::uint16_t>(t); }

void wipe(std::string& s) {
  volatile char* p = s.data();
  for (std::size_t i = 0; i < s.size(); ++i) p[i] = 0;
  s.clear();
}

}  // namespace

SessionGate::SessionGate(Endpoint& endpoint, lockstep::HostDriver& driver, Config config, HostLobby::Handoff handoff)
    : endpoint_(endpoint),
      driver_(driver),
      config_(std::move(config)),
      keys_(std::move(handoff.keys)),
      bans_(std::move(handoff.bans)),
      closing_(std::move(handoff.closing)) {
  for (const auto& [conn, since] : handoff.awaiting) awaiting_.push_back(Awaiting{conn, since});
  driver_.setUnclaimedSink([this](const EndpointEvent& e) {
    if (queued_.size() < kMaxQueued) queued_.push_back(e);
  });
}

SessionGate::~SessionGate() {
  driver_.setUnclaimedSink({});
  for (auto& [peer, key] : keys_) crypto::wipe(key.data(), key.size());
}

bool SessionGate::keyMatches(const HelloRejoin& claim) const {
  const auto it = keys_.find(claim.peer);
  if (it == keys_.end()) return false;
  return crypto::equalConstantTime(it->second, claim.key);
}

bool SessionGate::banned(const PeerTag& tag, const NetAddress& from) const {
  const NetAddress source = from.source();  // as the lobby: the address (an IPv6 /64), any port
  return std::any_of(bans_.begin(), bans_.end(),
                     [&](const auto& b) { return b.first == tag || b.second.bytes() == source.bytes(); });
}

void SessionGate::tick(std::uint64_t now_us) {
  now_us_ = now_us;
  // The driver queued these during its tick; rejoin() is safe to call only now.
  for (const auto& e : std::exchange(queued_, {})) handle(e);
  while (!awaiting_.empty() && now_us - awaiting_.front().since_us >= kHelloTimeoutUs) {
    const ConnectionId c = awaiting_.front().conn;
    awaiting_.pop_front();
    endpoint_.close(c, CloseReason::timeout);
  }
  finishClosing();
}

void SessionGate::handle(const EndpointEvent& e) {
  if (const auto* c = std::get_if<EvConnected>(&e)) {
    if (!c->incoming) return;
    if (awaiting_.size() >= kMaxAwaitingHello) {  // the oldest waiting connection goes
      endpoint_.close(awaiting_.front().conn, CloseReason::timeout);
      awaiting_.pop_front();
    }
    awaiting_.push_back(Awaiting{c->id, now_us_});
    return;
  }
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    std::erase_if(awaiting_, [&](const Awaiting& a) { return a.conn == closed->id; });
    closing_.erase(closed->id);
    return;
  }
  const auto* m = std::get_if<EvMessage>(&e);
  if (m == nullptr) return;
  const auto waiting = std::find_if(awaiting_.begin(), awaiting_.end(), [&](const Awaiting& a) { return a.conn == m->id; });
  if (waiting == awaiting_.end()) return;  // closing, or a connection the driver gave up: ignored
  awaiting_.erase(waiting);
  // Only Hello may come first; anything else is that connection's protocol fault.
  if (m->message.type != type(MsgType::hello)) return endpoint_.close(m->id, CloseReason::malformed);
  onHello(m->id, m->message.body);
}

void SessionGate::onHello(ConnectionId conn, std::span<const std::byte> body) {
  auto hello = decodeHello(body);
  if (!hello) return refuseAndClose(conn, Refuse{RefuseReason::malformed, {}});
  Connection* c = endpoint_.connection(conn);
  if (c == nullptr) return;
  RoomRules rules;
  rules.password = config_.password;
  rules.banned = banned(hello->peer_tag, c->remote());
  auto refusal = checkHello(*hello, config_.identity, rules);
  if (hello->room_password) wipe(*hello->room_password);  // never kept or logged
  const bool proven = !refusal && hello->rejoin && keyMatches(*hello->rejoin);
  if (hello->rejoin) crypto::wipe(hello->rejoin->key.data(), hello->rejoin->key.size());
  if (refusal) return refuseAndClose(conn, *refusal);
  // Only the player that held the seat has its key (item 17); the driver checks the seat is lost.
  if (proven && driver_.rejoin(hello->rejoin->peer, conn, config_.rejoin_kind)) {
    rejoined_.push_back(hello->rejoin->peer);  // the driver's connection from here
    return;
  }
  refuseAndClose(conn, Refuse{RefuseReason::in_session, {}});
}

void SessionGate::refuseAndClose(ConnectionId conn, Refuse r) {
  refusals_.push_back(r);
  if (!endpoint_.sendReliable(conn, type(MsgType::refuse), encodeRefuse(r), true)) {
    return endpoint_.close(conn, CloseReason::normal);
  }
  // Acknowledged before it closes, for at most kCloseLingerUs; a full set closes the one closest
  // to its deadline at once, unacknowledged.
  if (closing_.size() >= kMaxClosing) {
    const auto oldest =
        std::min_element(closing_.begin(), closing_.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
    endpoint_.close(oldest->first, CloseReason::normal);
    closing_.erase(oldest);
  }
  closing_.emplace(conn, now_us_ + kCloseLingerUs);
}

void SessionGate::finishClosing() {
  for (auto it = closing_.begin(); it != closing_.end();) {
    Connection* c = endpoint_.connection(it->first);
    if (c == nullptr || c->link().closed()) {
      it = closing_.erase(it);
    } else if (c->link().reliableInFlight() == 0 || now_us_ >= it->second) {
      endpoint_.close(it->first, CloseReason::normal);
      it = closing_.erase(it);
    } else {
      ++it;
    }
  }
}

}  // namespace mpt::net::lobby
