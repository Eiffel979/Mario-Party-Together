#include "mpt/net/lockstep/session.h"

#include <algorithm>
#include <utility>

namespace mpt::net::lockstep {

namespace {

constexpr std::size_t kMaxStepsPerTick = 2;  // R15-14

std::uint16_t type(MsgType t) { return static_cast<std::uint16_t>(t); }

}  // namespace

bool RuntimeStepper::step(const InputFrame& inputs) {
  if (runtime_.status().status != RuntimeStatus::running) return false;
  runtime_.stepFrame(inputs);
  return true;
}

// ---- HostDriver ----

HostDriver::HostDriver(Endpoint& endpoint, const SeatTable& seats, std::map<PeerId, ConnectionId> peers,
                       std::uint8_t input_delay, IStepper& stepper, PadSource local_pads)
    : endpoint_(endpoint),
      seats_(seats),
      peers_(std::move(peers)),
      core_(seats, input_delay),
      stepper_(stepper),
      local_pads_(std::move(local_pads)) {
  for (const auto& [peer, conn] : peers_) senders_.emplace(peer, InputSender(kAllSeats, 0));
}

std::optional<PeerId> HostDriver::peerOf(ConnectionId id) const {
  for (const auto& [peer, conn] : peers_) {
    if (conn == id) return peer;
  }
  return std::nullopt;
}

void HostDriver::end(EndReason reason) {
  if (state_ == SessionState::ended) return;
  state_ = SessionState::ended;
  end_reason_ = reason;
}

void HostDriver::broadcastReliable(MsgType t, const std::vector<std::byte>& body) {
  // qa A5: a reliable message that cannot be queued (the link's queue is full) is never dropped
  // silently: that peer is lost.
  std::vector<PeerId> failed;
  for (const auto& [peer, conn] : peers_) {
    if (!endpoint_.sendReliable(conn, type(t), body, true)) failed.push_back(peer);
  }
  for (PeerId p : failed) losePeer(p, CloseReason::timeout);
}

void HostDriver::loseDesync(const FrameHash& d) {
  // §3.5: the Desync message is itself the move to paused(desync); the host then ends.
  desync_ = d;
  broadcastReliable(MsgType::desync, encodeFrameHash(d));
  state_ = SessionState::paused;
  pause_cause_ = PauseCause::desync;
}

void HostDriver::losePeer(PeerId peer, std::optional<CloseReason> close) {
  const auto it = peers_.find(peer);
  if (it == peers_.end()) return;
  if (close) endpoint_.close(it->second, *close);
  peers_.erase(it);
  senders_.erase(peer);
  const std::uint8_t mask = seatMaskOf(seats_, peer);
  lost_seats_ = static_cast<std::uint8_t>(lost_seats_ | mask);
  // A peer with no seat holds no frame back, so losing it pauses nothing.
  if (state_ == SessionState::ended || mask == 0) return;
  // A desync pause stays a desync pause; the others still learn which seat left.
  if (state_ == SessionState::running) {
    state_ = SessionState::paused;
    pause_cause_ = PauseCause::peer_lost;
  }
  Pause p;
  p.seat_mask = mask;
  p.frame = core_.nextFrame();
  broadcastReliable(MsgType::pause, encodePause(p));
}

void HostDriver::handle(const EndpointEvent& e) {
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    if (const auto peer = peerOf(closed->id)) losePeer(*peer, std::nullopt);
    return;
  }
  const auto* msg = std::get_if<EvMessage>(&e);
  if (!msg) return;
  const auto peer = peerOf(msg->id);
  if (!peer) return;
  // A peer that breaks the protocol is dropped like a lost peer; the session pauses for the rest.
  auto drop = [&](CloseReason reason) { losePeer(*peer, reason); };
  const auto& m = msg->message;
  switch (static_cast<MsgType>(m.type)) {
    case MsgType::inputs: {
      const auto block = decodeBlock(m.body);
      if (!block || core_.onPeerInputs(*peer, *block) != HostCore::InputResult::ok) drop(CloseReason::malformed);
      return;
    }
    case MsgType::checkpoint: {
      const auto c = decodeFrameHash(m.body);
      if (!c) return drop(CloseReason::malformed);
      if (state_ == SessionState::ended || pause_cause_ == PauseCause::desync) return;
      if (auto d = core_.onPeerCheckpoint(*peer, *c)) loseDesync(*d);
      return;
    }
    case MsgType::leave:
      if (!m.body.empty()) return drop(CloseReason::malformed);
      return drop(CloseReason::normal);
    default:
      // Not a message a peer sends to the host in a session; an unknown critical one closes.
      if (m.critical) drop(CloseReason::protocol);
      return;
  }
}

bool HostDriver::stepOne() {
  const auto in = core_.confirmable();
  if (!in) return false;
  core_.confirm();
  core_.onLocalSample(in->frame, local_pads_(in->frame));
  if (!stepper_.step(*in)) {
    // End.frame is the first frame the host did not step: it never goes out, so no peer steps
    // it, and its hash is in no trail (qa B1, A8).
    end(EndReason::halted);
    broadcastReliable(MsgType::end, encodeEnd(End{EndWireReason::halted, in->frame}));
    return false;
  }
  // Only frames the host stepped go out.
  for (auto& [peer, sender] : senders_) sender.set(in->frame, in->pads);
  const std::uint64_t hash = stepper_.stateHash();
  trail_.push_back(hash);
  stats_.stepped++;
  if (in->frame % kCheckpointInterval == 0) {
    const FrameHash c{in->frame, hash};
    broadcastReliable(MsgType::host_checkpoint, encodeFrameHash(c));
    if (auto d = core_.onLocalCheckpoint(c)) loseDesync(*d);
  }
  return true;
}

void HostDriver::tick(std::uint64_t now_us) {
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
  if (state_ == SessionState::ended) {
    // qa B1: after End the host keeps sending the frames it confirmed, so every peer reaches
    // End.frame, until each peer has closed or kEndLingerUs has passed.
    if (!ended_at_us_) ended_at_us_ = now_us;
    if (peers_.empty()) return;
    if (now_us - *ended_at_us_ >= kEndLingerUs) {
      for (const auto& [peer, conn] : peers_) endpoint_.close(conn, CloseReason::normal);
      peers_.clear();
      senders_.clear();
      endpoint_.poll(now_us);
      return;
    }
  }

  for (auto& [peer, conn] : peers_) {
    if (Connection* c = endpoint_.connection(conn)) {
      for (std::uint64_t tag : c->link().takeAckedTags()) senders_.at(peer).onAcked(tag);
    }
  }

  // Paused: nothing is confirmed, but frames already confirmed keep going out (below), so every
  // peer reaches the pause frame.
  if (state_ == SessionState::running) {
    stats_.ticks++;
    std::size_t steps = 0;
    while (state_ == SessionState::running && core_.nextFrame() < stats_.ticks && steps < kMaxStepsPerTick) {
      if (!stepOne()) break;
      ++steps;
    }
    if (steps == 0 && core_.nextFrame() < stats_.ticks) stats_.wait_ticks++;
    if (steps == kMaxStepsPerTick) stats_.catchup_ticks++;
  }

  for (auto& [peer, sender] : senders_) {
    for (auto& b : sender.build(ReliableLink::maxUnreliableBody())) {
      endpoint_.sendUnreliable(peers_.at(peer), type(MsgType::confirmed_inputs), b.body, true, b.tag);
    }
  }
  for (const auto& e : endpoint_.poll(now_us)) handle(e);  // send now, not a tick later
}

bool HostDriver::endSession() {
  if (state_ == SessionState::ended) return false;
  const bool after_desync = pause_cause_ == PauseCause::desync;
  End e;
  e.reason = after_desync ? EndWireReason::desync : EndWireReason::host_ended;
  e.frame = core_.nextFrame();  // every frame before it was confirmed and stepped by the host
  end(after_desync ? EndReason::desync : EndReason::host_ended);
  broadcastReliable(MsgType::end, encodeEnd(e));
  return true;
}

bool HostDriver::changeInputDelay(std::uint8_t new_delay) {
  if (state_ != SessionState::running) return false;
  const auto m = core_.changeDelay(new_delay);
  if (!m) return false;
  broadcastReliable(MsgType::set_input_delay, encodeSetInputDelay(*m));
  return true;
}

// ---- PeerDriver ----

PeerDriver::PeerDriver(Endpoint& endpoint, ConnectionId host, const SeatTable& seats, PeerId self,
                       std::uint8_t input_delay, IStepper& stepper, PadSource local_pads)
    : endpoint_(endpoint),
      host_(host),
      core_(seats, self, input_delay),
      stepper_(stepper),
      local_pads_(std::move(local_pads)),
      sender_(core_.seatMask(), input_delay) {}

void PeerDriver::end(EndReason reason) {
  if (state_ == SessionState::ended) return;
  state_ = SessionState::ended;
  end_reason_ = reason;
}

void PeerDriver::endAndLeave(EndReason reason) {
  if (state_ == SessionState::ended) return;
  if (endpoint_.sendReliable(host_, type(MsgType::leave), {}, true)) {
    leaving_ = true;
  } else {
    endpoint_.close(host_, CloseReason::normal);  // qa A5: Leave cannot be queued; close at once
  }
  end(reason);
}

void PeerDriver::leave() { endAndLeave(EndReason::left); }

std::uint64_t PeerDriver::maxEndFrame() const {
  return core_.nextFrame() + core_.schedule().current() + kInputWindowExtra + kCheckpointHoldFrames;
}

void PeerDriver::finishEndIfReached() {
  if (!end_frame_ || state_ == SessionState::ended || core_.nextFrame() < *end_frame_) return;
  endpoint_.close(host_, CloseReason::normal);
  end(pending_end_);
}

void PeerDriver::pauseAt(PauseCause cause, std::uint64_t frame) {
  if (state_ == SessionState::paused) {
    pause_frame_ = std::min(pause_frame_, frame);
    if (cause == PauseCause::desync) pause_cause_ = cause;
    return;
  }
  state_ = SessionState::paused;
  pause_cause_ = cause;
  pause_frame_ = frame;
}

void PeerDriver::handle(const EndpointEvent& e) {
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    if (closed->id == host_ && closed->by_peer) host_close_ = closed->reason;
    // After End the host closes once every peer had the time to reach End.frame.
    if (closed->id == host_) end(end_frame_ ? pending_end_ : EndReason::host_lost);
    return;
  }
  const auto* msg = std::get_if<EvMessage>(&e);
  if (!msg || msg->id != host_ || state_ == SessionState::ended) return;
  const auto& m = msg->message;
  auto malformed = [&] {
    endpoint_.close(host_, CloseReason::malformed);
    end(EndReason::malformed);
  };
  switch (static_cast<MsgType>(m.type)) {
    case MsgType::confirmed_inputs: {
      const auto block = decodeBlock(m.body);
      if (!block) return malformed();
      core_.onConfirmed(*block);
      return;
    }
    case MsgType::host_checkpoint: {
      const auto c = decodeFrameHash(m.body);
      if (!c) return malformed();
      host_checkpoints_[c->frame] = c->hash;
      return;
    }
    case MsgType::desync: {
      const auto d = decodeFrameHash(m.body);
      if (!d) return malformed();
      desync_ = d;
      pauseAt(PauseCause::desync, core_.nextFrame());  // §3.5: paused(desync) until the host ends
      return;
    }
    case MsgType::pause: {
      const auto p = decodePause(m.body);
      // The host stops confirming at `frame`, so this peer cannot have stepped past it.
      if (!p || p->frame < core_.nextFrame()) return malformed();
      lost_seats_ = static_cast<std::uint8_t>(lost_seats_ | p->seat_mask);
      pauseAt(PauseCause::peer_lost, p->frame);
      return;
    }
    case MsgType::end: {
      const auto x = decodeEnd(m.body);
      // The host stepped every frame before End.frame, so this peer cannot be past it; nor can the
      // host be further ahead than this peer's inputs let it confirm, plus the checkpoint hold.
      // A larger End.frame would keep this peer "ending" for ever.
      if (!x || x->frame < core_.nextFrame() || x->frame > maxEndFrame()) return malformed();
      // qa B1: step up to End.frame, then end and close (tick).
      end_frame_ = x->frame;
      pending_end_ = x->reason == EndWireReason::desync   ? EndReason::desync
                     : x->reason == EndWireReason::halted ? EndReason::halted
                                                          : EndReason::host_ended;
      finishEndIfReached();
      return;
    }
    case MsgType::set_input_delay: {
      const auto change = decodeSetInputDelay(m.body);
      if (!change) return malformed();
      // R15-17: a delay outside 2-15 is refused (host_values) and the peer leaves.
      if (!core_.onSetInputDelay(*change)) endAndLeave(EndReason::host_values);
      return;
    }
    default:
      if (m.critical) {
        endpoint_.close(host_, CloseReason::protocol);
        end(EndReason::malformed);
      }
      return;
  }
}

bool PeerDriver::stepOne() {
  const auto in = core_.next();
  if (!in) return false;
  // Sample before stepping: the pads apply to the frames the schedule maps this local frame to.
  const Pads pads = local_pads_(in->frame);
  for (std::uint64_t target : core_.schedule().targetsOf(in->frame)) sender_.set(target, pads);
  if (!stepper_.step(*in)) {
    endAndLeave(EndReason::halted);
    return false;
  }
  core_.stepped();
  const std::uint64_t hash = stepper_.stateHash();
  trail_.push_back(hash);
  stats_.stepped++;
  if (in->frame % kCheckpointInterval == 0) {
    if (!endpoint_.sendReliable(host_, type(MsgType::checkpoint), encodeFrameHash(FrameHash{in->frame, hash}), true)) {
      // qa A5: a checkpoint that cannot be queued is never dropped silently.
      endpoint_.close(host_, CloseReason::timeout);
      end(EndReason::host_lost);
      return false;
    }
  }
  return true;
}

void PeerDriver::tick(std::uint64_t now_us) {
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
  if (state_ == SessionState::ended) {
    if (leaving_) {
      Connection* c = endpoint_.connection(host_);
      if (c == nullptr) {
        leaving_ = false;  // the host closed first
      } else if (c->link().reliableInFlight() == 0) {
        endpoint_.close(host_, CloseReason::normal);
        leaving_ = false;
      }
    }
    return;
  }
  if (Connection* c = endpoint_.connection(host_)) {
    for (std::uint64_t tag : c->link().takeAckedTags()) sender_.onAcked(tag);
  }

  if (!started_) started_ = core_.next().has_value();
  if (started_) {
    stats_.ticks++;
    std::uint64_t target = stats_.ticks > lag_ ? stats_.ticks - lag_ : 0;
    // Paused: step the confirmed frames before the pause frame, none after. Being held by a
    // pause is not a wait for input, so it neither counts as one nor grows the playout lag.
    // Ending: step to End.frame (2 per tick at most), whatever paused before.
    const bool paused = state_ == SessionState::paused || end_frame_.has_value();
    if (end_frame_) {
      target = *end_frame_;
    } else if (paused) {
      target = std::min(target, pause_frame_);
    }
    std::size_t steps = 0;
    while (state_ != SessionState::ended && core_.nextFrame() < target && steps < kMaxStepsPerTick) {
      if (!stepOne()) break;
      ++steps;
    }
    if (!paused && steps == 0 && core_.nextFrame() < target) {
      stats_.wait_ticks++;
      if (lag_ < kMaxPlayoutLag) ++lag_;  // play out one frame later from now on
    }
    if (steps == kMaxStepsPerTick) stats_.catchup_ticks++;
  }
  finishEndIfReached();
  if (state_ == SessionState::ended) {
    endpoint_.poll(now_us);
    return;
  }

  for (auto& b : sender_.build(ReliableLink::maxUnreliableBody())) {
    endpoint_.sendUnreliable(host_, type(MsgType::inputs), b.body, true, b.tag);
  }
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
}

}  // namespace mpt::net::lockstep
