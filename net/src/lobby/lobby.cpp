#include "mpt/net/lobby/lobby.h"

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

#include "mpt/core/sha256.h"
#include "mpt/net/crypto/noise.h"
#include "mpt/net/lockstep/session.h"

namespace mpt::net::lobby {

namespace {

std::uint16_t type(MsgType t) { return static_cast<std::uint16_t>(t); }
std::uint16_t type(lockstep::RecoveryMsg t) { return static_cast<std::uint16_t>(t); }

Sha256 hashOf(std::span<const std::byte> bytes) { return mpt::Sha256::of(bytes); }

// Canonical ruleset bytes decoded by core (ADR 0016), never resolved: nullopt unless they decode
// and are for `title`.
std::optional<mpt::TitledRuleset> decodeOffer(std::span<const std::byte> bytes, mpt::TitleId title) {
  const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  auto decoded = mpt::decode_canonical_ruleset(text);
  auto* r = std::get_if<mpt::TitledRuleset>(&decoded);
  if (r == nullptr || r->title != title) return std::nullopt;
  return std::move(*r);
}

std::array<std::uint8_t, kMaxPlayers> localPads(std::span<const SeatEntry> seats) {
  std::array<std::uint8_t, kMaxPlayers> pads{};
  for (std::size_t i = 0; i < pads.size() && i < seats.size(); ++i) pads[i] = seats[i].local_pad;
  return pads;
}

// Takes a STUN datagram out of the events a lobby handles, and keeps it if one of `servers` sent it.
// True if it was one.
bool keepStun(EndpointEvent& e, const std::vector<NetAddress>& servers, std::vector<EvStun>& kept) {
  auto* s = std::get_if<EvStun>(&e);
  if (s == nullptr) return false;
  if (std::find(servers.begin(), servers.end(), s->from) == servers.end()) return true;
  if (kept.size() < kMaxStunEvents) kept.push_back(std::move(*s));
  return true;
}

void wipeString(std::string& s) {
  if (!s.empty()) crypto::wipe(s.data(), s.size());
  s.clear();
}

}  // namespace

std::optional<lockstep::SeatTable> toSeatTable(std::span<const SeatEntry> seats) {
  if (!validSeats(seats)) return std::nullopt;
  lockstep::SeatTable t{};
  for (std::size_t i = 0; i < seats.size(); ++i) {
    switch (seats[i].kind) {
      case SeatWire::empty: t[i] = lockstep::Seat{lockstep::SeatKind::empty, lockstep::kHostPeer}; break;
      case SeatWire::cpu: t[i] = lockstep::Seat{lockstep::SeatKind::cpu, lockstep::kHostPeer}; break;
      case SeatWire::human: t[i] = lockstep::Seat{lockstep::SeatKind::human, seats[i].peer}; break;
    }
  }
  return t;
}

// ---- HostLobby ----

HostLobby::HostLobby(Endpoint& endpoint, Config config) : endpoint_(endpoint), config_(std::move(config)) {
  seats_.resize(kMaxPlayers);
  const std::uint8_t mine = std::clamp<std::uint8_t>(config_.host_seats, 1, kMaxPlayers - 1);
  for (std::uint8_t i = 0; i < mine; ++i) seats_[i] = SeatEntry{SeatWire::human, 0, i};
  if (config_.input_delay < 2 || config_.input_delay > 15) config_.input_delay = 2;
  offer_ = config_.ruleset;
  offer_hash_ = hashOf(offer_);
}

HostLobby::~HostLobby() {
  for (auto& [peer, key] : keys_) crypto::wipe(key.data(), key.size());
}

std::vector<PeerId> HostLobby::peers() const {
  std::vector<PeerId> out;
  for (const auto& [id, m] : members_) out.push_back(id);
  return out;
}

std::vector<PeerId> HostLobby::notLoaded() const {
  std::vector<PeerId> out;
  if (phase_ != LobbyPhase::starting) return out;
  if (!host_booted_) out.push_back(lockstep::kHostPeer);
  for (const auto& [id, m] : members_) {
    if (!m.loaded) out.push_back(id);
  }
  return out;
}

std::vector<PeerId> HostLobby::receivingMedia() const {
  std::vector<PeerId> out;
  if (phase_ != LobbyPhase::starting) return out;
  for (const auto& [id, m] : members_) {
    if (m.media_out && !m.media_out->done()) out.push_back(id);
  }
  return out;
}

std::optional<StartId> HostLobby::attempt() const {
  if (phase_ != LobbyPhase::starting) return std::nullopt;
  return start_->start_id;
}

std::optional<PendingStart> HostLobby::pendingStart() const {
  if (phase_ != LobbyPhase::starting || host_booted_) return std::nullopt;
  return PendingStart{start_->start_id, start_->seed, offer_, media_};
}

bool HostLobby::isReady(PeerId peer) const {
  const auto it = members_.find(peer);
  return it != members_.end() && it->second.ready;
}

std::uint8_t HostLobby::blockedStarts(PeerId peer) const {
  const auto m = members_.find(peer);
  if (m == members_.end()) return 0;
  const auto tag = tags_.find(m->second.conn);
  if (tag == tags_.end()) return 0;
  const auto n = blocked_.find(tag->second);
  return n == blocked_.end() ? std::uint8_t{0} : n->second;
}

void HostLobby::noteBlocked(PeerId peer) {
  const auto m = members_.find(peer);
  if (m == members_.end()) return;
  if (const auto tag = tags_.find(m->second.conn); tag != tags_.end()) {
    std::uint8_t& n = blocked_[tag->second];
    if (n < 0xFF) ++n;
  }
}

std::vector<std::vector<std::uint64_t>> HostLobby::rttSamples() const {
  std::vector<std::vector<std::uint64_t>> out;
  for (const auto& [id, m] : members_) {
    const Connection* c = endpoint_.connection(m.conn);
    if (c == nullptr) continue;
    const auto& s = c->link().rttSamples();
    out.emplace_back(s.begin(), s.end());
  }
  return out;
}

bool HostLobby::send(ConnectionId conn, MsgType t, const std::vector<std::byte>& body) {
  if (endpoint_.sendReliable(conn, type(t), body, true)) return true;
  endpoint_.close(conn, CloseReason::timeout);  // qa A5: never dropped silently
  return false;
}

std::uint8_t HostLobby::seatCount(PeerId peer) const {
  return static_cast<std::uint8_t>(std::count_if(seats_.begin(), seats_.end(), [&](const SeatEntry& s) {
    return s.kind == SeatWire::human && s.peer == peer;
  }));
}

bool HostLobby::hasEmptySeat() const {
  return std::any_of(seats_.begin(), seats_.end(), [](const SeatEntry& s) { return s.kind == SeatWire::empty; });
}

bool HostLobby::banned(const PeerTag& tag, const NetAddress& from) const {
  const NetAddress source = from.source();  // a ban covers the address (an IPv6 /64), any port
  return std::any_of(bans_.begin(), bans_.end(), [&](const Ban& b) { return b.tag == tag || b.source.bytes() == source.bytes(); });
}

Sha256 HostLobby::mediaHash() const { return media_ ? hashOf(*media_) : Sha256{}; }

void HostLobby::sendOffer(ConnectionId conn) { (void)send(conn, MsgType::ruleset_offer, offer_); }

// Every change only marks the state (and a new offer) as due; flushLobby() sends each member at
// most one of each per tick, so no caller, member or host, can queue them faster (item 18).
void HostLobby::broadcastState() {
  for (auto& [id, m] : members_) m.state_due = true;
}

std::vector<std::byte> HostLobby::stateBody() {
  LobbyState s;
  s.offer_hash = offer_hash_;
  s.save_media_mode = static_cast<std::uint8_t>(media_ ? SaveMediaMode::host_image : SaveMediaMode::blank);
  s.input_delay = config_.input_delay;
  s.seats = seats_;
  for (const auto& [id, m] : members_) {
    LobbyPeer p;
    p.peer = id;
    p.ready = m.ready;
    p.ping_ms = 0xFFFF;
    if (Connection* c = endpoint_.connection(m.conn)) {
      if (const auto rtt = c->link().smoothedRttUs()) p.ping_ms = static_cast<std::uint16_t>(std::min<std::uint64_t>(*rtt / 1000, 0xFFFE));
    }
    s.peers.push_back(p);
  }
  return encodeLobbyState(s);
}

void HostLobby::flushLobby() {
  if (phase_ != LobbyPhase::lobby) return;
  std::optional<std::vector<std::byte>> state;
  for (auto& [id, m] : members_) {
    if (m.offer_due) {
      // The latest offer, once the link has room; the state that names its hash waits behind it.
      Connection* c = endpoint_.connection(m.conn);
      if (c != nullptr && c->link().queuedBytes() + offer_.size() > kOfferQueueBudget) continue;
      m.offer_due = false;
      sendOffer(m.conn);
    }
    if (m.state_due) {
      m.state_due = false;
      if (!state) state = stateBody();
      (void)send(m.conn, MsgType::lobby_state, *state);
      last_refresh_us_ = now_us_;
    }
  }
}

void HostLobby::clearReady(const std::set<PeerId>& peers) {
  for (PeerId p : peers) {
    if (auto it = members_.find(p); it != members_.end()) it->second.ready = false;
  }
}

void HostLobby::clearAllReady() {
  for (auto& [id, m] : members_) m.ready = false;
}

void HostLobby::refuseAndClose(ConnectionId conn, Refuse r) {
  refusals_.push(r);
  if (endpoint_.sendReliable(conn, type(MsgType::refuse), encodeRefuse(r), true)) {
    closeAfterSend(conn);
  } else {
    endpoint_.close(conn, CloseReason::normal);
  }
}

void HostLobby::closeAfterSend(ConnectionId conn) {
  // From here the connection is no one's: its messages are ignored until it closes.
  std::erase_if(awaiting_, [&](const Awaiting& a) { return a.conn == conn; });
  if (closing_.size() >= kMaxClosing) {
    // Full: the one closest to its deadline closes now, unacknowledged.
    const auto oldest = std::min_element(closing_.begin(), closing_.end(),
                                         [](const auto& a, const auto& b) { return a.second < b.second; });
    endpoint_.close(oldest->first, CloseReason::normal);
    closing_.erase(oldest);
  }
  closing_.emplace(conn, now_us_ + kCloseLingerUs);
}

void HostLobby::finishClosing(std::uint64_t now_us) {
  for (auto it = closing_.begin(); it != closing_.end();) {
    Connection* c = endpoint_.connection(it->first);
    if (!c || c->link().closed()) {
      it = closing_.erase(it);
    } else if (c->link().reliableInFlight() == 0 || now_us >= it->second) {
      endpoint_.close(it->first, CloseReason::normal);
      it = closing_.erase(it);
    } else {
      ++it;
    }
  }
}

void HostLobby::fault(ConnectionId conn, CloseReason why) {
  endpoint_.close(conn, why);
  if (const auto it = by_conn_.find(conn); it != by_conn_.end()) dropMember(it->second);
  std::erase_if(awaiting_, [&](const Awaiting& a) { return a.conn == conn; });
}

void HostLobby::dropMember(PeerId peer) {
  const auto it = members_.find(peer);
  if (it == members_.end()) return;
  if (phase_ == LobbyPhase::starting) noteBlocked(peer);  // kick() has ended the start before this
  by_conn_.erase(it->second.conn);
  tags_.erase(it->second.conn);
  members_.erase(it);
  for (SeatEntry& s : seats_) {
    if (s.kind == SeatWire::human && s.peer == peer) s = SeatEntry{};
  }
  if (phase_ == LobbyPhase::starting) abortStart();
  if (phase_ == LobbyPhase::lobby && !members_.empty()) broadcastState();
}

void HostLobby::abortStart() {
  // Back to the lobby, and everyone readies again. StartCancelled names the attempt, so nothing
  // sent for it (a Ready, a Go) can count for a later one.
  const StartId id = start_->start_id;
  phase_ = LobbyPhase::lobby;
  start_.reset();
  host_booted_ = false;
  std::vector<ConnectionId> conns;
  for (auto& [peer, m] : members_) {
    m.loaded.reset();
    m.ready = false;
    conns.push_back(m.conn);
  }
  // The media transfer for that attempt stops with it: no chunk follows the StartCancelled.
  for (auto& [peer, m] : members_) m.media_out.reset();
  const auto body = encodeStartCancelled(id);
  for (ConnectionId c : conns) (void)send(c, MsgType::start_cancelled, body);
}

void HostLobby::pumpMedia() {
  if (phase_ != LobbyPhase::starting) return;
  std::vector<ConnectionId> failed;
  for (auto& [peer, m] : members_) {
    if (!m.media_out || m.media_out->done()) continue;
    lockstep::OutgoingTransfer& t = *m.media_out;
    Connection* c = endpoint_.connection(m.conn);
    if (c == nullptr) {
      failed.push_back(m.conn);
      continue;
    }
    if (!t.header_sent) {
      if (!endpoint_.sendReliable(m.conn, type(lockstep::RecoveryMsg::transfer_begin), lockstep::encodeTransferBegin(t.header),
                                  true)) {
        failed.push_back(m.conn);
        continue;
      }
      t.header_sent = true;
    }
    // Paced like a recovery transfer, so the reliable queue never fills (P2-35 item 10).
    while (t.sent < t.data->size() && c->link().queuedBytes() + lockstep::kChunkSize <= lockstep::HostDriver::kBulkQueueBudget) {
      const std::size_t n = std::min(lockstep::kChunkSize, t.data->size() - t.sent);
      const auto body = lockstep::encodeTransferChunk(t.header.transfer_id, t.sent, std::span(*t.data).subspan(t.sent, n));
      if (!endpoint_.sendReliable(m.conn, type(lockstep::RecoveryMsg::transfer_chunk), body, true)) {
        failed.push_back(m.conn);
        break;
      }
      t.sent += n;
    }
    if (t.done()) m.boot_since_us = now_us_;  // it can boot once this has arrived
  }
  for (ConnectionId c : failed) fault(c, CloseReason::timeout);
}

bool HostLobby::cancelStart() {
  if (phase_ != LobbyPhase::starting) return false;
  for (const auto& [peer, m] : members_) {
    if (heldUpBy(m)) noteBlocked(peer);
  }
  return endAttempt();
}

bool HostLobby::endAttempt() {
  if (phase_ != LobbyPhase::starting) return false;
  abortStart();
  if (!members_.empty()) broadcastState();
  return true;
}

bool HostLobby::booted(StartId id) {
  if (phase_ != LobbyPhase::starting || start_->start_id != id || host_booted_) return false;
  host_booted_ = true;
  tryGo();
  return true;
}

// A PC over the limit cancels the attempt; nobody is removed (amendment for #183, item 5).
void HostLobby::checkBootLimit() {
  if (phase_ != LobbyPhase::starting) return;
  StartProblem slow{start_->start_id, StartProblem::Kind::too_slow, {}};
  if (!host_booted_ && now_us_ - host_boot_since_us_ >= kBootLimitUs) slow.peers.push_back(lockstep::kHostPeer);
  for (const auto& [peer, m] : members_) {
    if (m.loaded || (m.media_out && !m.media_out->done())) continue;
    if (now_us_ - m.boot_since_us >= kBootLimitUs) slow.peers.push_back(peer);
  }
  if (slow.peers.empty()) return;
  for (PeerId p : slow.peers) noteBlocked(p);  // not the host, which is no member
  start_problem_ = std::move(slow);
  (void)endAttempt();
}

void HostLobby::tick(std::uint64_t now_us) {
  now_us_ = now_us;
  pump(now_us);
  if (phase_ != LobbyPhase::lobby && phase_ != LobbyPhase::starting) {
    finishClosing(now_us);
    return;
  }
  // §3.1 (amendment): 5 s to send a valid Hello.
  while (!awaiting_.empty() && now_us - awaiting_.front().since_us >= kHelloTimeoutUs) {
    const ConnectionId c = awaiting_.front().conn;
    awaiting_.pop_front();
    endpoint_.close(c, CloseReason::timeout);
  }
  if (phase_ == LobbyPhase::lobby && !members_.empty() && now_us - last_refresh_us_ >= kLobbyRefreshUs) {
    broadcastState();
  }
  checkBootLimit();
  flushLobby();
  pumpMedia();
  finishClosing(now_us);
  pump(now_us);  // send now, not a tick later
}

void HostLobby::pump(std::uint64_t now_us) {
  for (auto& e : endpoint_.poll(now_us)) {
    if (keepStun(e, stun_servers_, stun_)) continue;
    if (phase_ == LobbyPhase::started) {
      if (leftover_.size() < kMaxLeftover) leftover_.push_back(std::move(e));
    } else if (phase_ != LobbyPhase::closed) {
      handle(e, now_us);
    }
  }
}

void HostLobby::handle(const EndpointEvent& e, std::uint64_t now_us) {
  if (const auto* c = std::get_if<EvConnected>(&e)) {
    if (!c->incoming) return;
    if (phase_ != LobbyPhase::lobby) {
      refuseAndClose(c->id, Refuse{RefuseReason::in_session, {}});
      return;
    }
    if (awaiting_.size() >= kMaxAwaitingHello) {  // the oldest waiting connection goes
      endpoint_.close(awaiting_.front().conn, CloseReason::timeout);
      awaiting_.pop_front();
    }
    awaiting_.push_back(Awaiting{c->id, now_us});
    return;
  }
  if (const auto* m = std::get_if<EvMessage>(&e)) {
    onMessage(m->id, m->message);
    return;
  }
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    std::erase_if(awaiting_, [&](const Awaiting& a) { return a.conn == closed->id; });
    if (const auto it = by_conn_.find(closed->id); it != by_conn_.end()) dropMember(it->second);
  }
}

void HostLobby::onMessage(ConnectionId conn, const DeliveredMessage& m) {
  if (phase_ == LobbyPhase::closed) return;
  const bool waiting = std::any_of(awaiting_.begin(), awaiting_.end(), [&](const Awaiting& a) { return a.conn == conn; });
  if (waiting) {
    // Only Hello may come first; anything else is that connection's protocol fault.
    if (m.type != type(MsgType::hello)) return fault(conn, CloseReason::malformed);
    std::erase_if(awaiting_, [&](const Awaiting& a) { return a.conn == conn; });
    return onHello(conn, m.body);
  }
  const auto it = by_conn_.find(conn);
  if (it == by_conn_.end()) return;  // after Go, lockstep owns the connection
  onMemberMessage(it->second, m);
}

void HostLobby::onHello(ConnectionId conn, std::span<const std::byte> body) {
  auto hello = decodeHello(body);
  if (!hello) return refuseAndClose(conn, Refuse{RefuseReason::malformed, {}});
  // A Hello that was waiting when the start began: joining now would hold a seat that never
  // receives StartSession, and Go would wait on it for ever.
  if (phase_ != LobbyPhase::lobby) return refuseAndClose(conn, Refuse{RefuseReason::in_session, {}});
  Connection* c = endpoint_.connection(conn);
  if (!c) return;
  RoomRules rules;
  rules.password = config_.password;
  rules.banned = banned(hello->peer_tag, c->remote());
  rules.full = !hasEmptySeat() || next_peer_id_ > 0xFFFF;
  auto refusal = checkHello(*hello, config_.identity, rules);
  if (hello->room_password) wipeString(*hello->room_password);  // never kept or logged
  if (hello->rejoin) crypto::wipe(hello->rejoin->key.data(), hello->rejoin->key.size());  // before Go: ignored
  if (refusal) return refuseAndClose(conn, *refusal);

  const auto id = static_cast<PeerId>(next_peer_id_++);
  members_[id].conn = conn;
  by_conn_[conn] = id;
  tags_[conn] = hello->peer_tag;
  // Welcome gives one empty seat at once, so no lobby peer is seatless (amendment item 5).
  for (SeatEntry& s : seats_) {
    if (s.kind == SeatWire::empty) {
      s = SeatEntry{SeatWire::human, id, 0};
      break;
    }
  }
  if (!send(conn, MsgType::welcome, encodeWelcome(id))) return;
  sendOffer(conn);
  broadcastState();
}

void HostLobby::onMemberMessage(PeerId peer, const DeliveredMessage& m) {
  const ConnectionId conn = members_.at(peer).conn;
  auto protocolFault = [&] { fault(conn, CloseReason::malformed); };
  switch (static_cast<MsgType>(m.type)) {
    case MsgType::set_ready: {
      const auto r = decodeSetReady(m.body);
      if (!r) return protocolFault();
      if (phase_ != LobbyPhase::lobby) return;  // crossed StartSession: an honest race, ignored
      if (r->ruleset_hash != offer_hash_) return;  // for an older offer: does not count
      if (members_.at(peer).ready == r->ready) return;  // nothing changes, nothing is sent
      members_.at(peer).ready = r->ready;
      return broadcastState();
    }
    case MsgType::claim_seats: {
      const auto n = decodeClaimSeats(m.body);
      if (!n) return protocolFault();
      if (phase_ != LobbyPhase::lobby) return;  // the same race
      return onClaimSeats(peer, *n);
    }
    case MsgType::ready: {
      const auto r = decodeReady(m.body);
      if (!r || r->start_id > last_start_id_) return protocolFault();  // an id never issued
      members_.at(peer).answered = std::max(members_.at(peer).answered, r->start_id);
      // For an earlier attempt (it crossed a cancel): ignored.
      if (phase_ != LobbyPhase::starting || r->start_id != start_->start_id) return;
      if (members_.at(peer).loaded) return protocolFault();  // a second Ready for this attempt
      // Ready before the last chunk of its media went out cannot hold that media.
      if (const auto& out = members_.at(peer).media_out; out && !out->done()) return protocolFault();
      return onReady(peer, *r);
    }
    case MsgType::start_failed: {
      const auto f = decodeStartFailed(m.body);
      if (!f || f->start_id > last_start_id_) return protocolFault();  // an id never issued
      // One answer an attempt: a second StartFailed, or one after its Ready, is a fault.
      if (f->start_id <= members_.at(peer).answered) return protocolFault();
      members_.at(peer).answered = f->start_id;
      if (phase_ != LobbyPhase::starting || f->start_id != start_->start_id) return;  // it crossed a cancel
      // Also while its image is still on the way: no further chunk is queued (item 4, P2-60).
      noteBlocked(peer);
      start_problem_ = StartProblem{f->start_id, StartProblem::Kind::boot_failed, {peer}};
      (void)endAttempt();
      return;
    }
    case MsgType::host_refused: {
      const auto r = decodeHostRefused(m.body);
      if (!r) return protocolFault();
      peer_refusals_.push(r->field);
      endpoint_.close(conn, CloseReason::normal);
      return dropMember(peer);
    }
    default:
      // A second Hello, a host message, or anything else: that peer's protocol fault (P2-33
      // amendment item 4). Unknown messages without the critical flag are skipped.
      if (m.type == type(MsgType::hello) || m.critical) protocolFault();
      return;
  }
}

void HostLobby::onClaimSeats(PeerId peer, std::uint8_t count) {
  if (changeSeats(peer, count)) clearReady({peer});
  broadcastState();
}

bool HostLobby::changeSeats(PeerId holder, std::uint8_t count) {
  const std::uint8_t have = seatCount(holder);
  if (count == have) return false;
  if (count > have) {
    const auto empty = static_cast<std::size_t>(
        std::count_if(seats_.begin(), seats_.end(), [](const SeatEntry& s) { return s.kind == SeatWire::empty; }));
    if (empty < static_cast<std::size_t>(count - have)) return false;  // not in full: nothing changes
    std::uint8_t pad = have;
    for (SeatEntry& s : seats_) {
      if (pad == count) break;
      if (s.kind == SeatWire::empty) s = SeatEntry{SeatWire::human, holder, pad++};
    }
  } else {
    for (SeatEntry& s : seats_) {
      if (s.kind == SeatWire::human && s.peer == holder && s.local_pad >= count) s = SeatEntry{};
    }
  }
  return true;
}

bool HostLobby::setHostSeats(std::uint8_t count) {
  if (phase_ != LobbyPhase::lobby || count < 1) return false;
  const std::uint8_t have = seatCount(lockstep::kHostPeer);
  if (count == have) return true;
  // One seat stays for somebody else: open, or a peer's already.
  const auto others = std::count_if(seats_.begin(), seats_.end(), [](const SeatEntry& s) {
    return s.kind == SeatWire::empty || (s.kind == SeatWire::human && s.peer != lockstep::kHostPeer);
  });
  if (count > have && others - (count - have) < 1) return false;
  if (!changeSeats(lockstep::kHostPeer, count)) return false;
  broadcastState();
  return true;
}

void HostLobby::onReady(PeerId peer, const Ready& r) {
  Member& m = members_.at(peer);
  if (r.ruleset_hash != offer_hash_) {
    refuseAndClose(m.conn, Refuse{RefuseReason::ruleset_hash, toHex(offer_hash_)});
    return dropMember(peer);
  }
  if (r.save_media_hash != mediaHash()) {
    refuseAndClose(m.conn, Refuse{RefuseReason::save_media_hash, toHex(mediaHash())});
    return dropMember(peer);
  }
  m.loaded = r;
  tryGo();
}

void HostLobby::tryGo() {
  if (!host_booted_) return;  // Go finds everyone booted, the host too
  if (!std::all_of(members_.begin(), members_.end(), [](const auto& kv) { return kv.second.loaded.has_value(); })) {
    return;
  }
  // Every PC is booted and agrees: Go (§3.2.7).
  StartedSession s;
  s.seats = *toSeatTable(start_->seats);
  s.local_pads = localPads(start_->seats);
  for (const auto& [id, member] : members_) s.peers[id] = member.conn;
  s.seed = start_->seed;
  s.input_delay = start_->input_delay;
  s.ruleset = offer_;
  s.save_media = media_;
  // Each peer's RejoinKey, then Go on the same reliable stream, so a peer has its key at Go.
  const auto go = encodeGo(Go{start_->start_id, 0});
  for (const auto& [id, member] : s.peers) {
    RejoinKey& key = keys_[id];
    crypto::randomBytes(key);
    auto body = encodeRejoinKey(key);
    (void)send(member, MsgType::rejoin_key, body);
    crypto::wipe(body.data(), body.size());
    (void)send(member, MsgType::go, go);
  }
  started_ = std::move(s);
  by_conn_.clear();  // lockstep owns the connections from here
  phase_ = LobbyPhase::started;
}

bool HostLobby::setRuleset(std::span<const std::byte> canonical) {
  if (phase_ != LobbyPhase::lobby || canonical.empty() || canonical.size() > kMaxCanonicalRulesetBytes) return false;
  if (!decodeOffer(canonical, config_.identity.title)) return false;  // no peer would take it
  offer_.assign(canonical.begin(), canonical.end());
  offer_hash_ = hashOf(offer_);
  clearAllReady();
  for (auto& [id, m] : members_) m.offer_due = true;  // at the next flush, then the state naming it
  broadcastState();
  return true;
}

bool HostLobby::setSaveMedia(std::optional<std::vector<std::byte>> image) {
  if (phase_ != LobbyPhase::lobby) return false;
  if (image && (config_.ever_listed || config_.compressor == nullptr || image->empty() ||
                image->size() > kMaxSaveMediaBytes)) {
    return false;
  }
  media_ = std::move(image);
  clearAllReady();
  broadcastState();
  return true;
}

bool HostLobby::setSeat(std::size_t index, SeatWire kind) {
  if (phase_ != LobbyPhase::lobby || index >= seats_.size() || kind == SeatWire::human) return false;
  if (seats_[index].kind == SeatWire::human) return false;  // a held seat is the holder's to give up
  seats_[index] = SeatEntry{kind, 0, 0};
  broadcastState();
  return true;
}

bool HostLobby::setInputDelay(std::uint8_t delay) {
  if (phase_ != LobbyPhase::lobby || delay < 2 || delay > 15) return false;
  config_.input_delay = delay;
  broadcastState();
  return true;
}

bool HostLobby::kick(PeerId peer, bool ban) {
  const auto it = members_.find(peer);
  if (it == members_.end() || phase_ == LobbyPhase::started) return false;
  const ConnectionId conn = it->second.conn;
  if (phase_ == LobbyPhase::starting) {
    if (heldUpBy(it->second)) noteBlocked(peer);
    abortStart();  // here, so that dropMember does not count it as leaving the start
  }
  if (ban) {
    // An address ban also keeps out everyone else behind that address (amendment item 7).
    Ban b;
    if (const auto t = tags_.find(conn); t != tags_.end()) b.tag = t->second;
    if (Connection* c = endpoint_.connection(conn)) b.source = c->remote().source();
    if (bans_.size() >= kMaxBans) bans_.erase(bans_.begin());
    bans_.push_back(b);
  }
  dropMember(peer);
  if (endpoint_.sendReliable(conn, type(MsgType::kicked), encodeKicked(ban ? KickReason::banned : KickReason::kicked),
                             true)) {
    closeAfterSend(conn);
  } else {
    endpoint_.close(conn, CloseReason::normal);
  }
  return true;
}

bool HostLobby::start() {
  if (phase_ != LobbyPhase::lobby || members_.empty()) return false;
  // Not while a member still waits for the offer StartSession would name.
  if (std::any_of(members_.begin(), members_.end(), [](const auto& kv) { return kv.second.offer_due; })) return false;
  if (!std::all_of(members_.begin(), members_.end(), [](const auto& kv) { return kv.second.ready; })) return false;
  if (!validSeats(seats_) || last_start_id_ == 0xFFFF) return false;
  StartSession s;
  s.start_id = static_cast<StartId>(++last_start_id_);
  s.session_mode = static_cast<std::uint8_t>(SessionMode::lockstep);
  s.ruleset_hash = offer_hash_;
  s.seed = config_.seed;
  s.seats = seats_;
  s.input_delay = config_.input_delay;
  s.checkpoint_interval = kCheckpointInterval;
  if (media_) {
    s.save_media_mode = static_cast<std::uint8_t>(SaveMediaMode::host_image);
    s.save_media_size = media_->size();
    s.save_media_sha256 = mediaHash();
  }
  // The image, compressed once for every peer (item 7).
  std::optional<lockstep::OutgoingTransfer> media;
  if (media_) {
    lockstep::StateIdentity none;  // no build, module or platform: Hello checked those
    media = lockstep::makeTransfer(1, lockstep::TransferKind::save_media, lockstep::TransferPurpose::lobby_start, 0, none,
                                   *media_, *config_.compressor);
    if (media->data->size() > kSaveMediaCompressedCap) return false;  // never for zstd's bound
  }
  flushLobby();  // the state that is due goes out before StartSession
  const auto body = encodeStartSession(s);
  start_ = s;
  phase_ = LobbyPhase::starting;
  host_booted_ = false;
  host_boot_since_us_ = now_us_;
  start_problem_.reset();
  std::vector<ConnectionId> conns;
  for (auto& [id, m] : members_) {
    conns.push_back(m.conn);
    m.boot_since_us = now_us_;
    if (media) {
      m.media_out = lockstep::withId(*media, next_transfer_id_++);
      if (next_transfer_id_ == 0) next_transfer_id_ = 1;  // 0 is not a transfer id
    }
  }
  // Every member is sent StartSession before any is dropped: a peer whose StartSession cannot be
  // queued is dropped after the loop, which cancels this attempt (A7), and the StartCancelled then
  // goes only to members that hold that StartSession (B3, item 14).
  std::vector<ConnectionId> failed;
  for (ConnectionId c : conns) {
    if (!endpoint_.sendReliable(c, type(MsgType::start_session), body, true)) failed.push_back(c);
  }
  for (ConnectionId c : failed) fault(c, CloseReason::timeout);
  if (phase_ == LobbyPhase::starting) pumpMedia();  // after StartSession on each link
  return phase_ == LobbyPhase::starting && start_ && start_->start_id == s.start_id;
}

void HostLobby::markListed() {
  if (config_.ever_listed) return;
  config_.ever_listed = true;  // for good (R15-21)
  if (!media_) return;
  if (phase_ == LobbyPhase::starting) abortStart();
  if (phase_ != LobbyPhase::lobby) return;
  media_.reset();
  clearAllReady();
  broadcastState();
}

HostLobby::Handoff HostLobby::handOff() {
  Handoff h;
  for (const Awaiting& a : awaiting_) h.awaiting.emplace_back(a.conn, a.since_us);
  h.closing = closing_;
  for (const Ban& b : bans_) h.bans.emplace_back(b.tag, b.source);
  h.keys = std::exchange(keys_, {});
  awaiting_.clear();
  closing_.clear();
  return h;
}

void HostLobby::close() {
  for (const auto& [id, m] : members_) endpoint_.close(m.conn, CloseReason::normal);
  for (const Awaiting& a : awaiting_) endpoint_.close(a.conn, CloseReason::normal);
  members_.clear();
  by_conn_.clear();
  awaiting_.clear();
  phase_ = LobbyPhase::closed;
}

// ---- PeerLobby ----

PeerLobby::PeerLobby(Endpoint& endpoint, ConnectionId host, Hello hello, PeerLimits limits,
                     lockstep::ICompressor* compressor)
    : endpoint_(endpoint),
      host_(host),
      hello_(std::move(hello)),
      limits_(limits),
      compressor_(compressor) {}

namespace {
void wipeKey(std::optional<RejoinKey>& key) {
  if (key) crypto::wipe(key->data(), key->size());
  key.reset();
}
}  // namespace

PeerLobby::~PeerLobby() {
  wipeKey(rejoin_key_);
  if (hello_.rejoin) crypto::wipe(hello_.rejoin->key.data(), hello_.rejoin->key.size());
  if (started_) wipeKey(started_->rejoin_key);
}

bool PeerLobby::send(MsgType t, const std::vector<std::byte>& body) {
  if (endpoint_.sendReliable(host_, type(t), body, true)) return true;
  endpoint_.close(host_, CloseReason::timeout);
  phase_ = LobbyPhase::closed;
  close_reason_ = CloseReason::timeout;
  return false;
}

void PeerLobby::tick(std::uint64_t now_us) {
  now_us_ = now_us;
  if (close_at_) {
    Connection* c = endpoint_.connection(host_);
    if (!c || c->link().closed() || c->link().reliableInFlight() == 0 || now_us >= *close_at_) {
      endpoint_.close(host_, CloseReason::normal);
      close_at_.reset();
    }
    for (auto& e : endpoint_.poll(now_us)) (void)keepStun(e, stun_servers_, stun_);
    return;
  }
  pump(now_us);
  if (!hello_sent_ && phase_ == LobbyPhase::joining && endpoint_.connection(host_) != nullptr) {
    hello_sent_ = true;
    auto body = encodeHello(hello_);
    if (hello_.room_password) wipeString(*hello_.room_password);
    if (hello_.rejoin) crypto::wipe(hello_.rejoin->key.data(), hello_.rejoin->key.size());
    (void)send(MsgType::hello, body);
    crypto::wipe(body.data(), body.size());
    pump(now_us);
  }
}

void PeerLobby::pump(std::uint64_t now_us) {
  for (auto& e : endpoint_.poll(now_us)) {
    if (keepStun(e, stun_servers_, stun_)) continue;
    if (phase_ == LobbyPhase::started) {
      if (leftover_.size() < HostLobby::kMaxLeftover) leftover_.push_back(std::move(e));
    } else if (phase_ != LobbyPhase::closed) {
      handle(e);
    }
  }
}

void PeerLobby::handle(const EndpointEvent& e) {
  if (const auto* f = std::get_if<EvConnectFailed>(&e)) {
    if (f->id == host_) {
      phase_ = LobbyPhase::closed;
      connect_failed_ = f->reason;
    }
    return;
  }
  if (const auto* m = std::get_if<EvMessage>(&e)) {
    if (m->id != host_) return;
    // B1: once every peer is Ready the host's driver runs, and its unreliable ConfirmedInputs can
    // overtake a Go that was lost and is being resent. Kept for the driver, in order; a host that
    // sends more than the bound before Go is broken (item 13).
    if (phase_ == LobbyPhase::starting && ready_sent_ && !m->message.reliable &&
        m->message.type == static_cast<std::uint16_t>(lockstep::MsgType::confirmed_inputs)) {
      if (leftover_.size() >= HostLobby::kMaxLeftover) return malformed();
      leftover_.push_back(e);
      return;
    }
    onMessage(m->message);
    return;
  }
  if (const auto* c = std::get_if<EvClosed>(&e)) {
    if (c->id != host_ || phase_ == LobbyPhase::started) return;
    if (phase_ != LobbyPhase::closed) close_reason_ = c->reason;
    phase_ = LobbyPhase::closed;
  }
}

void PeerLobby::malformed() {
  endpoint_.close(host_, CloseReason::malformed);
  close_reason_ = CloseReason::malformed;
  phase_ = LobbyPhase::closed;
}

void PeerLobby::refuseHost(StartField field) {
  refused_host_ = field;
  close_reason_ = CloseReason::normal;
  phase_ = LobbyPhase::closed;
  // And leave (§3.2.4), once the host has it.
  if (endpoint_.sendReliable(host_, type(MsgType::host_refused),
                             encodeHostRefused(HostRefused{RefuseReason::host_values, field}), true)) {
    close_at_ = now_us_ + HostLobby::kCloseLingerUs;
  } else {
    endpoint_.close(host_, CloseReason::normal);
  }
}

void PeerLobby::onMessage(const DeliveredMessage& m) {
  if (phase_ == LobbyPhase::closed || phase_ == LobbyPhase::started) return;
  if (m.type == type(lockstep::RecoveryMsg::transfer_begin) || m.type == type(lockstep::RecoveryMsg::transfer_chunk)) {
    return onTransfer(m);
  }
  const auto t = static_cast<MsgType>(m.type);
  if (t == MsgType::refuse) {
    auto r = decodeRefuse(m.body);
    if (!r) return malformed();
    refused_ = std::move(*r);
    phase_ = LobbyPhase::closed;
    return;
  }
  if (t == MsgType::kicked) {
    const auto k = decodeKicked(m.body);
    if (!k || phase_ == LobbyPhase::joining) return malformed();
    kicked_ = *k;
    phase_ = LobbyPhase::closed;
    return;
  }
  if (phase_ == LobbyPhase::joining) {
    // Welcome comes first.
    const auto id = t == MsgType::welcome ? decodeWelcome(m.body) : std::nullopt;
    if (!id) return malformed();
    self_ = *id;
    phase_ = LobbyPhase::lobby;
    return;
  }
  switch (t) {
    case MsgType::ruleset_offer: {
      const auto bytes = decodeRulesetOffer(m.body);
      if (!bytes || phase_ != LobbyPhase::lobby) return malformed();
      // A ruleset this peer cannot decode is a host value it will not take (§3.2.4). Decoded,
      // never resolved (§3.2 step 5).
      auto decoded = decodeOffer(*bytes, hello_.title);
      if (!decoded) return refuseHost(StartField::ruleset);
      offer_ruleset_ = std::move(decoded);
      offer_.assign(bytes->begin(), bytes->end());
      offer_hash_ = hashOf(offer_);
      return;
    }
    case MsgType::lobby_state: {
      auto s = decodeLobbyState(m.body);
      if (!s) return malformed();
      state_ = std::move(*s);
      return;
    }
    case MsgType::start_session: {
      auto s = decodeStartSession(m.body);
      // Each attempt has a new, higher id, and comes after the previous one's StartCancelled.
      if (!s || phase_ != LobbyPhase::lobby || s->start_id <= last_start_id_) return malformed();
      last_start_id_ = s->start_id;
      if (const auto bad = checkStartSession(*s, limits_, offer_hash_, *self_)) return refuseHost(*bad);
      start_ = std::move(*s);
      phase_ = LobbyPhase::starting;
      media_wanted_ = start_->save_media_mode == static_cast<std::uint8_t>(SaveMediaMode::host_image);
      if (media_wanted_ && compressor_ == nullptr) return refuseHost(StartField::save_media_mode);  // cannot take it
      return;
    }
    case MsgType::start_cancelled: {
      const auto id = decodeStartCancelled(m.body);
      if (!id || *id > last_start_id_) return malformed();  // an id never issued
      if (phase_ != LobbyPhase::starting || *id != start_->start_id) return;  // an earlier attempt
      // Back to the lobby: the start, its media (and any transfer of it) are dropped.
      start_.reset();
      media_.reset();
      media_in_.reset();
      wipeKey(rejoin_key_);
      media_wanted_ = false;
      ready_sent_ = false;
      boot_failed_ = false;
      leftover_.clear();  // early lockstep messages of the cancelled attempt
      phase_ = LobbyPhase::lobby;
      return;
    }
    case MsgType::rejoin_key: {
      // Once per start, between StartSession and Go (amendment item 17).
      const auto key = decodeRejoinKey(m.body);
      if (!key || phase_ != LobbyPhase::starting || rejoin_key_) return malformed();
      rejoin_key_ = *key;
      return;
    }
    case MsgType::go: {
      const auto g = decodeGo(m.body);
      if (!g || g->start_id > last_start_id_) return malformed();
      if (phase_ != LobbyPhase::starting || g->start_id != start_->start_id) return;  // an earlier attempt
      // Go only after this peer sent Ready, which needs its media, and after its RejoinKey.
      if (!ready_sent_ || !rejoin_key_) return malformed();
      StartedSession s;
      s.seats = *toSeatTable(start_->seats);
      s.local_pads = localPads(start_->seats);
      s.peers[lockstep::kHostPeer] = host_;
      s.seed = start_->seed;
      s.input_delay = start_->input_delay;
      s.ruleset = offer_;
      s.save_media = media_;
      s.rejoin_key = rejoin_key_;
      wipeKey(rejoin_key_);
      started_ = std::move(s);
      phase_ = LobbyPhase::started;
      return;
    }
    default:
      if (m.critical) return malformed();  // a second Welcome, or anything else out of place
      return;
  }
}

bool saveMediaHeaderOk(const lockstep::TransferBegin& h, const StartSession& s, const PeerLimits& limits) {
  if (h.kind != lockstep::TransferKind::save_media || h.purpose != lockstep::TransferPurpose::lobby_start) return false;
  if (h.frame != 0 || h.title != 0 || h.format_version != 0 || h.build_id != lockstep::BuildId{} ||
      h.module_sha256 != lockstep::Sha256{} || h.platform != 0) {
    return false;
  }
  if (s.save_media_mode != static_cast<std::uint8_t>(SaveMediaMode::host_image)) return false;
  if (h.raw_size != s.save_media_size || h.sha256 != s.save_media_sha256) return false;
  if (h.raw_size == 0 || h.raw_size > std::min(limits.save_media_cap, kMaxSaveMediaBytes)) return false;
  return h.compressed_size != 0 && h.compressed_size <= kSaveMediaCompressedCap;
}

std::optional<StartId> PeerLobby::attempt() const {
  if (phase_ != LobbyPhase::starting) return std::nullopt;
  return start_->start_id;
}

std::optional<PendingStart> PeerLobby::pendingStart() const {
  const auto id = attempt();
  if (!id || !canAnswer(*id)) return std::nullopt;
  return PendingStart{*id, start_->seed, offer_, media_};
}

bool PeerLobby::canAnswer(StartId id) const {
  return attempt() == id && !waitingForMedia() && !ready_sent_ && !boot_failed_;
}

bool PeerLobby::booted(StartId id) {
  if (!canAnswer(id)) return false;
  Ready r;
  r.start_id = start_->start_id;
  r.ruleset_hash = offer_hash_.value_or(Sha256{});
  r.save_media_hash = media_ ? hashOf(*media_) : Sha256{};
  ready_sent_ = send(MsgType::ready, encodeReady(r));
  return ready_sent_;
}

bool PeerLobby::bootFailed(StartId id) {
  if (attempt() != id || ready_sent_ || boot_failed_) return false;
  boot_failed_ = send(MsgType::start_failed, encodeStartFailed(StartFailed{id, StartFailReason::boot_failed}));
  if (boot_failed_) media_in_.reset();
  return boot_failed_;
}

void PeerLobby::onTransfer(const DeliveredMessage& m) {
  if (phase_ == LobbyPhase::starting && media_wanted_ && !media_ && boot_failed_) {
    // Given up while the image was on its way. What the host had queued still arrives, in order and
    // ahead of its StartCancelled: read past it.
    const bool begin = m.type == type(lockstep::RecoveryMsg::transfer_begin);
    if (begin ? !lockstep::decodeTransferBegin(m.body) : !lockstep::decodeTransferChunk(m.body)) return malformed();
    return;
  }
  if (m.type == type(lockstep::RecoveryMsg::transfer_begin)) {
    const auto h = lockstep::decodeTransferBegin(m.body);
    // One image, only while this attempt waits for it, and only the one StartSession announced.
    if (!h || !waitingForMedia() || media_in_ || !saveMediaHeaderOk(*h, *start_, limits_)) return malformed();
    media_in_.emplace(*h);
    return;
  }
  const auto c = lockstep::decodeTransferChunk(m.body);
  if (!c || !media_in_ || !media_in_->add(*c)) return malformed();
  if (!media_in_->complete()) return;
  // Exactly raw_size bytes with the announced SHA-256, or nothing (rule 10).
  auto raw = media_in_->finish(*compressor_);
  media_in_.reset();
  if (!raw) return malformed();
  media_ = std::move(*raw);  // the app can boot now: pendingStart()
}

bool PeerLobby::setReady(bool ready) {
  if (phase_ != LobbyPhase::lobby || !offer_hash_) return false;
  return send(MsgType::set_ready, encodeSetReady(SetReady{ready, *offer_hash_}));
}

bool PeerLobby::claimSeats(std::uint8_t count) {
  if (phase_ != LobbyPhase::lobby || count < 1 || count > kMaxPlayers) return false;
  return send(MsgType::claim_seats, encodeClaimSeats(count));
}

void PeerLobby::leave() {
  if (phase_ == LobbyPhase::closed) return;
  endpoint_.close(host_, CloseReason::normal);
  close_reason_ = CloseReason::normal;
  phase_ = LobbyPhase::closed;
}

}  // namespace mpt::net::lobby
