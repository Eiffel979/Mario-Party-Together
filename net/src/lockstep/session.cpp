#include "mpt/net/lockstep/session.h"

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
  for (const auto& [peer, conn] : peers_) endpoint_.sendReliable(conn, type(t), body, true);
}

void HostDriver::handle(const EndpointEvent& e) {
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    if (peerOf(closed->id)) end(EndReason::peer_lost);
    return;
  }
  const auto* msg = std::get_if<EvMessage>(&e);
  if (!msg) return;
  const auto peer = peerOf(msg->id);
  if (!peer) return;
  const auto& m = msg->message;
  switch (static_cast<MsgType>(m.type)) {
    case MsgType::inputs: {
      const auto block = decodeBlock(m.body);
      if (!block || core_.onPeerInputs(*peer, *block) != HostCore::InputResult::ok) {
        endpoint_.close(msg->id, CloseReason::malformed);
        end(EndReason::malformed);
      }
      return;
    }
    case MsgType::checkpoint: {
      const auto c = decodeFrameHash(m.body);
      if (!c) {
        endpoint_.close(msg->id, CloseReason::malformed);
        end(EndReason::malformed);
        return;
      }
      if (auto d = core_.onPeerCheckpoint(*peer, *c)) {
        desync_ = d;
        broadcastReliable(MsgType::desync, encodeFrameHash(*d));
        end(EndReason::desync);
      }
      return;
    }
    default:
      // Not a message a peer sends to the host in a session; an unknown critical one closes.
      if (m.critical) {
        endpoint_.close(msg->id, CloseReason::protocol);
        end(EndReason::malformed);
      }
      return;
  }
}

bool HostDriver::stepOne() {
  const auto in = core_.confirmable();
  if (!in) return false;
  core_.confirm();
  core_.onLocalSample(in->frame, local_pads_(in->frame));
  for (auto& [peer, sender] : senders_) sender.set(in->frame, in->pads);
  if (!stepper_.step(*in)) {
    end(EndReason::halted);
    return false;
  }
  const std::uint64_t hash = stepper_.stateHash();
  trail_.push_back(hash);
  stats_.stepped++;
  if (in->frame % kCheckpointInterval == 0) {
    const FrameHash c{in->frame, hash};
    broadcastReliable(MsgType::host_checkpoint, encodeFrameHash(c));
    if (auto d = core_.onLocalCheckpoint(c)) {
      desync_ = d;
      broadcastReliable(MsgType::desync, encodeFrameHash(*d));
      end(EndReason::desync);
    }
  }
  return true;
}

void HostDriver::tick(std::uint64_t now_us) {
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
  if (state_ != SessionState::running) return;

  for (auto& [peer, conn] : peers_) {
    if (Connection* c = endpoint_.connection(conn)) {
      for (std::uint64_t tag : c->link().takeAckedTags()) senders_.at(peer).onAcked(tag);
    }
  }

  stats_.ticks++;
  std::size_t steps = 0;
  while (state_ == SessionState::running && core_.nextFrame() < stats_.ticks && steps < kMaxStepsPerTick) {
    if (!stepOne()) break;
    ++steps;
  }
  if (steps == 0 && core_.nextFrame() < stats_.ticks) stats_.wait_ticks++;
  if (steps == kMaxStepsPerTick) stats_.catchup_ticks++;

  for (auto& [peer, sender] : senders_) {
    for (auto& b : sender.build(ReliableLink::maxUnreliableBody())) {
      endpoint_.sendUnreliable(peers_.at(peer), type(MsgType::confirmed_inputs), b.body, true, b.tag);
    }
  }
  for (const auto& e : endpoint_.poll(now_us)) handle(e);  // send now, not a tick later
}

bool HostDriver::changeInputDelay(std::uint8_t new_delay) {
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

void PeerDriver::handle(const EndpointEvent& e) {
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    if (closed->id == host_) end(EndReason::host_lost);
    return;
  }
  const auto* msg = std::get_if<EvMessage>(&e);
  if (!msg || msg->id != host_) return;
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
      end(EndReason::desync);
      return;
    }
    case MsgType::set_input_delay: {
      const auto change = decodeSetInputDelay(m.body);
      if (!change) return malformed();
      if (!core_.onSetInputDelay(*change)) {
        // R15-17: a delay outside 2-15 is refused (host_values) and the peer leaves.
        endpoint_.close(host_, CloseReason::normal);
        end(EndReason::host_values);
      }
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
    end(EndReason::halted);
    return false;
  }
  core_.stepped();
  const std::uint64_t hash = stepper_.stateHash();
  trail_.push_back(hash);
  stats_.stepped++;
  if (in->frame % kCheckpointInterval == 0) {
    endpoint_.sendReliable(host_, type(MsgType::checkpoint), encodeFrameHash(FrameHash{in->frame, hash}), true);
  }
  return true;
}

void PeerDriver::tick(std::uint64_t now_us) {
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
  if (state_ != SessionState::running) return;
  if (Connection* c = endpoint_.connection(host_)) {
    for (std::uint64_t tag : c->link().takeAckedTags()) sender_.onAcked(tag);
  }

  if (!started_) started_ = core_.next().has_value();
  if (started_) {
    stats_.ticks++;
    const std::uint64_t target = stats_.ticks > lag_ ? stats_.ticks - lag_ : 0;
    std::size_t steps = 0;
    while (state_ == SessionState::running && core_.nextFrame() < target && steps < kMaxStepsPerTick) {
      if (!stepOne()) break;
      ++steps;
    }
    if (steps == 0 && core_.nextFrame() < target) {
      stats_.wait_ticks++;
      if (lag_ < kMaxPlayoutLag) ++lag_;  // play out one frame later from now on
    }
    if (steps == kMaxStepsPerTick) stats_.catchup_ticks++;
  }

  for (auto& b : sender_.build(ReliableLink::maxUnreliableBody())) {
    endpoint_.sendUnreliable(host_, type(MsgType::inputs), b.body, true, b.tag);
  }
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
}

}  // namespace mpt::net::lockstep
