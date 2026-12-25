#include "mpt/net/endpoint.h"

#include <algorithm>
#include <utility>
#include <cstring>

namespace mpt::net {

// ---- Connection ----

Connection::Connection(const Established& session, const NetAddress& remote, std::uint64_t now_us)
    : channel_(session), link_(now_us), remote_(remote) {}

SecureChannel::OpenResult Connection::onDatagram(const wire::ParsedDatagram& datagram, const NetAddress& from,
                                                 std::uint64_t now_us) {
  scratch_.clear();
  const auto result = channel_.open(datagram, scratch_);
  if (result == SecureChannel::OpenResult::auth_failed) ++drops_.auth_failed;
  if (result == SecureChannel::OpenResult::replayed) ++drops_.replayed;
  if (result != SecureChannel::OpenResult::ok) return result;
  // Follow the peer to a new address (a NAT rebinding), but only on a packet newer than any
  // before it, so a delayed or duplicated one cannot pull the connection back.
  if (datagram.header.seq > highest_seq_) {
    highest_seq_ = datagram.header.seq;
    remote_ = from;
  }
  link_.onPacket(datagram.header.seq, scratch_, now_us);
  return result;
}

std::vector<std::vector<std::byte>> Connection::flush(std::uint64_t now_us) {
  std::vector<std::vector<std::byte>> out;
  for (auto& payload : link_.flush(now_us, channel_.nextSendSeq())) {
    auto sealed = channel_.seal(payload);
    if (sealed.empty()) break;  // sequence numbers used up: send nothing rather than an empty datagram (qa A9)
    out.push_back(std::move(sealed));
  }
  return out;
}

// ---- Endpoint ----

Endpoint::Endpoint(IDatagramSocket& socket) : socket_(socket) {}

Endpoint::~Endpoint() = default;

void Endpoint::listen(const crypto::KeyPair& host_static_keys) {
  crypto::requireInitialized();
  responder_ = std::make_unique<HandshakeResponder>(host_static_keys,
                                                    [this](std::uint32_t id) { return idInUse(id); });
}

bool Endpoint::idInUse(std::uint32_t id) const {
  return id == 0 || connections_.count(id) != 0 || pending_.count(id) != 0 ||
         (responder_ && responder_->halfOpen(id) != nullptr);
}

ConnectionId Endpoint::freshConnId() const {
  for (;;) {
    std::array<std::uint8_t, 4> r{};
    crypto::randomBytes(r);
    std::uint32_t id = 0;
    for (std::size_t i = 0; i < 4; ++i) id |= static_cast<std::uint32_t>(r[i]) << (8 * i);
    if (!idInUse(id)) return id;
  }
}

ConnectionId Endpoint::connect(const NetAddress& host, const crypto::Key32& host_static_public, std::uint64_t now_us) {
  crypto::requireInitialized();
  const ConnectionId id = freshConnId();
  Pending p;
  p.host = host;
  p.initiator = std::make_unique<HandshakeInitiator>(host_static_public, id);
  p.to_send = p.initiator->initDatagram();
  p.started_us = now_us;
  socket_.send(host, p.to_send);
  p.last_send_us = now_us;
  pending_.emplace(id, std::move(p));
  return id;
}

std::vector<std::byte> Endpoint::punchDatagram(const PunchToken& token) const {
  std::vector<std::byte> d;
  wire::OuterHeader h;
  h.type = wire::PacketType::punch;
  wire::writeOuterHeader(h, d);
  const auto t = std::as_bytes(std::span(token));
  d.insert(d.end(), t.begin(), t.end());
  return d;
}

bool Endpoint::startPunch(const PunchToken& token, std::span<const NetAddress> candidates, std::uint64_t now_us) {
  candidates = candidates.first(std::min(candidates.size(), kMaxCandidates));
  std::size_t running = 0, same_joiner = 0;
  for (const Punch& p : punches_) {
    if (p.token == token) continue;  // replaced below
    ++running;
    same_joiner += (p.candidates.empty() && candidates.empty()) ||
                   std::find_first_of(p.candidates.begin(), p.candidates.end(), candidates.begin(), candidates.end()) !=
                   p.candidates.end();
  }
  if (running >= kMaxPunches || same_joiner >= kMaxPunchesPerJoiner) return false;
  stopPunch(token);
  Punch p;
  p.token = token;
  p.candidates.assign(candidates.begin(), candidates.end());
  p.started_us = now_us;
  punches_.push_back(std::move(p));
  return true;
}

void Endpoint::stopPunch(const PunchToken& token) {
  std::erase_if(punches_, [&](const Punch& p) { return p.token == token; });
}

void Endpoint::onPunch(const wire::ParsedDatagram& p, const NetAddress& from) {
  if (p.header.wire_version != wire::kWireVersion || p.header.conn_id != 0 || p.header.seq != 0) return;
  const std::span<const std::uint8_t> got(reinterpret_cast<const std::uint8_t*>(p.body.data()), p.body.size());
  for (auto it = punches_.begin(); it != punches_.end(); ++it) {
    if (!crypto::equalConstantTime(got, it->token)) continue;
    // Answer once so the other side hears us even if our own punches were dropped by its NAT
    // before it opened; the answer is the same size as the punch.
    socket_.send(from, punchDatagram(it->token));
    events_.push_back(EvPunched{it->token, from});
    punches_.erase(it);
    return;
  }
  // No punch in progress for this token: ignored (§4.4).
}

void Endpoint::addConnection(const Established& e, const NetAddress& remote, bool incoming, std::uint64_t now_us) {
  connections_[e.local_conn_id] = std::make_unique<Connection>(e, remote, now_us);
  events_.push_back(EvConnected{e.local_conn_id, incoming, remote});
}

namespace {

// A reply from the host we are handshaking with. A joiner that named a link-local host without
// a scope (0) takes the reply from whichever interface it came in on (qa A4).
bool fromHost(const NetAddress& host, const NetAddress& from) {
  if (host == from) return true;
  if (host.scope_id != 0 || host.family != NetAddress::Family::ipv6) return false;
  NetAddress any = from;
  any.scope_id = 0;
  return host == any;
}

}  // namespace

void Endpoint::onDatagram(const ReceivedDatagram& d, std::uint64_t now_us) {
  switch (wire::classifyDatagram(d.payload)) {
    case wire::DatagramKind::junk:
      ++drops_.malformed;  // costs nothing to tell apart, so it does not count as a failure
      return;
    case wire::DatagramKind::stun:
      events_.push_back(EvStun{d.from, d.payload});
      return;
    case wire::DatagramKind::ours:
      break;
  }
  const auto p = wire::parseDatagram(d.payload);
  if (!p) {
    ++drops_.malformed;
    return;
  }

  switch (p->header.type) {
    case wire::PacketType::hs_init: {
      if (!responder_ || !accepting_) return;
      // #159 B1: never limited here. Without a valid cookie the answer is one keyed hash and
      // smaller than the request; with one, the responder's per-source limit bounds Noise work.
      HandshakeResponder::Drop why = HandshakeResponder::Drop::none;
      auto reply = responder_->onInit(d.from, *p, now_us, &why);
      switch (why) {
        case HandshakeResponder::Drop::none: break;
        case HandshakeResponder::Drop::malformed: ++drops_.malformed; break;
        case HandshakeResponder::Drop::auth_failed: ++drops_.auth_failed; break;
        case HandshakeResponder::Drop::rate_limited: ++drops_.rate_limited; break;
      }
      if (!reply) return;
      if (reply->bad_cookie) ++drops_.bad_cookie;
      socket_.send(d.from, reply->datagram);
      return;
    }
    case wire::PacketType::hs_cookie: {
      for (auto& [id, pending] : pending_) {
        if (!fromHost(pending.host, d.from)) continue;
        if (auto retry = pending.initiator->onCookie(*p)) {
          pending.to_send = *retry;
          socket_.send(pending.host, pending.to_send);
          pending.last_send_us = now_us;
          return;
        }
      }
      ++drops_.unknown_conn;  // no handshake of ours is waiting for this cookie
      return;
    }
    case wire::PacketType::hs_resp: {
      auto it = pending_.find(p->header.conn_id);
      if (it == pending_.end()) {
        ++drops_.unknown_conn;
        return;
      }
      auto session = it->second.initiator->onResponse(*p);
      if (!session) return;
      // The host waits for an authenticated data packet before it keeps the session: send one
      // at once (an empty payload carrying acks) rather than at the next poll.
      // Talk to where the answer came from: the same address, or the scope it filled in (A4).
      const NetAddress host = fromHost(it->second.host, d.from) ? d.from : it->second.host;
      pending_.erase(it);
      addConnection(*session, host, false, now_us);
      for (auto& out : connections_[session->local_conn_id]->flush(now_us)) socket_.send(host, out);
      return;
    }
    case wire::PacketType::data: {
      const std::uint32_t id = p->header.conn_id;
      if (auto it = connections_.find(id); it != connections_.end()) {
        // A known conn_id is always read, from any address: a NAT rebinding must reach it, and
        // a spoofer only costs one AEAD try per packet (#159 B1).
        const auto result = it->second->onDatagram(*p, d.from, now_us);
        if (result == SecureChannel::OpenResult::auth_failed) {
          ++drops_.auth_failed;
        } else if (result == SecureChannel::OpenResult::replayed) {
          ++drops_.replayed;  // duplicates happen on any network: not a failure
        }
        return;
      }
      // The first data packet of a half-open session confirms it (R15-20).
      const Established* half = responder_ ? responder_->halfOpen(id) : nullptr;
      if (!half) {
        ++drops_.unknown_conn;  // a lookup, nothing more
        return;
      }
      auto candidate = std::make_unique<Connection>(*half, d.from, now_us);
      const auto result = candidate->onDatagram(*p, d.from, now_us);
      if (result != SecureChannel::OpenResult::ok) {
        ++(result == SecureChannel::OpenResult::replayed ? drops_.replayed : drops_.auth_failed);
        return;
      }
      responder_->confirm(id);
      connections_[id] = std::move(candidate);
      events_.push_back(EvConnected{id, true, d.from});
      return;
    }
    case wire::PacketType::punch:
      onPunch(*p, d.from);
      return;
    case wire::PacketType::version_refused: {
      // Unauthenticated: only believed from the address we are handshaking with.
      for (auto it = pending_.begin(); it != pending_.end(); ++it) {
        if (fromHost(it->second.host, d.from)) {
          events_.push_back(EvConnectFailed{it->first, ConnectFailure::version_refused});
          pending_.erase(it);
          return;
        }
      }
      return;
    }
  }
}

std::vector<EndpointEvent> Endpoint::poll(std::uint64_t now_us) {
  for (std::size_t i = 0; i < kMaxDatagramsPerPoll; ++i) {
    auto d = socket_.receive();
    if (!d) break;
    onDatagram(*d, now_us);
  }

  // Handshakes: resend until answered or timed out.
  for (auto it = pending_.begin(); it != pending_.end();) {
    Pending& p = it->second;
    if (now_us - p.started_us >= kHandshakeTimeoutUs) {
      events_.push_back(EvConnectFailed{it->first, ConnectFailure::timeout});
      it = pending_.erase(it);
      continue;
    }
    if (now_us - p.last_send_us >= kHandshakeResendUs) {
      socket_.send(p.host, p.to_send);
      p.last_send_us = now_us;
    }
    ++it;
  }
  if (responder_) responder_->expire(now_us);

  // Punching.
  for (auto it = punches_.begin(); it != punches_.end();) {
    if (now_us - it->started_us >= kPunchTimeoutUs) {
      events_.push_back(EvPunchFailed{it->token});
      it = punches_.erase(it);
      continue;
    }
    if (!it->sent_any || now_us - it->last_send_us >= kPunchIntervalUs) {
      const auto d = punchDatagram(it->token);
      for (const NetAddress& c : it->candidates) socket_.send(c, d);
      it->last_send_us = now_us;
      it->sent_any = true;
    }
    ++it;
  }

  // Connections: deliver, run timers, send, and remove the closed ones.
  for (auto it = connections_.begin(); it != connections_.end();) {
    Connection& c = *it->second;
    for (auto& m : c.link().takeDelivered()) events_.push_back(EvMessage{it->first, std::move(m)});
    c.link().update(now_us);
    for (auto& out : c.flush(now_us)) socket_.send(c.remote(), out);
    if (c.link().closed()) {
      events_.push_back(EvClosed{it->first, *c.link().closeReason(), c.link().closedByPeer()});
      it = connections_.erase(it);
      continue;
    }
    ++it;
  }
  return std::exchange(events_, {});
}

Connection* Endpoint::connection(ConnectionId id) {
  auto it = connections_.find(id);
  return it == connections_.end() ? nullptr : it->second.get();
}

bool Endpoint::sendReliable(ConnectionId id, std::uint16_t type, std::span<const std::byte> body, bool critical,
                            std::optional<std::uint64_t> tag) {
  Connection* c = connection(id);
  return c && c->link().sendReliable(type, body, critical, tag);
}

bool Endpoint::sendUnreliable(ConnectionId id, std::uint16_t type, std::span<const std::byte> body, bool critical,
                              std::optional<std::uint64_t> tag) {
  Connection* c = connection(id);
  return c && c->link().sendUnreliable(type, body, critical, tag);
}

void Endpoint::close(ConnectionId id, CloseReason reason) {
  if (Connection* c = connection(id)) c->link().close(reason);
}

}  // namespace mpt::net
