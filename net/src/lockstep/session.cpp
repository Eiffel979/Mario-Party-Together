#include "mpt/net/lockstep/session.h"

#include <algorithm>
#include <utility>

#include "mpt/core/replay.h"

namespace mpt::net::lockstep {

namespace {

constexpr std::size_t kMaxStepsPerTick = 2;  // R15-14

std::uint16_t type(MsgType t) { return static_cast<std::uint16_t>(t); }
std::uint16_t type(RecoveryMsg t) { return static_cast<std::uint16_t>(t); }

}  // namespace

std::uint64_t SessionStepper::partyDigest() { return party_events_digest(session_.director().events()); }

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
  broadcastReliable(type(t), body);
}

void HostDriver::broadcastReliable(std::uint16_t t, const std::vector<std::byte>& body) {
  // qa A5: a reliable message that cannot be queued (the link's queue is full) is never dropped
  // silently: that peer is lost.
  std::vector<PeerId> failed;
  for (const auto& [peer, conn] : peers_) {
    if (!endpoint_.sendReliable(conn, t, body, true)) failed.push_back(peer);
  }
  for (PeerId p : failed) losePeer(p, CloseReason::timeout);
}

void HostDriver::loseDesync(const FrameHash& d) {
  // §3.5: the Desync message is itself the move to paused(desync); the host then ends.
  desync_ = d;
  broadcastReliable(MsgType::desync, encodeFrameHash(d));
  state_ = SessionState::paused;
  pause_cause_ = PauseCause::desync;
  if (!recovery_) return;  // the caller ends the session
  if (canRecover()) {
    startRecovery();
  } else {
    endSession();  // rule 8: a public peer, or the third desync
  }
}

void HostDriver::enableRecovery(const HostRecovery& recovery) { recovery_ = recovery; }

std::uint64_t HostDriver::maxTransferFrame() const {
  return recovery_ ? std::min(recovery_->max_transfer_frame, kMaxTransferFrame) : kMaxTransferFrame;
}

bool HostDriver::canRecover() const {
  if (!recovery_ || recovery_->compressor == nullptr || recoveries_ >= kMaxRecoveries) return false;
  if (core_.nextFrame() > maxTransferFrame()) return false;  // no peer would take the state: rule 8 ends
  for (const auto& [peer, conn] : peers_) {
    const auto it = recovery_->join_kinds.find(peer);
    if (it == recovery_->join_kinds.end() || it->second != JoinKind::private_room) return false;
  }
  return true;
}

void HostDriver::beginSync() {
  if (sync_frame_) return;
  sync_frame_ = core_.nextFrame();  // rule 7: the pause frame; the host has stepped every frame before it
  sync_hash_ = stepper_.stateHash();
  synced_.clear();
}

void HostDriver::sendTransfer(PeerId peer, OutgoingTransfer t) { syncing_[peer].out.push_back(std::move(t)); }

void HostDriver::startRecovery() {
  const auto state = stepper_.saveState();
  if (!state || state->data.empty()) {  // an empty one means no state was saved (#212)
    endSession();
    return;
  }
  ++recoveries_;
  beginSync();
  // Compressed once for every peer (a 149 MB state takes about 0.5 s and 23 MB).
  std::optional<OutgoingTransfer> object;
  for (const auto& [peer, conn] : peers_) {
    // A peer rejoining in this pause is already getting, or holds, the host's state at the sync
    // frame: the host has not stepped since. A second state would be refused (it is not paused
    // for a desync), so it gets nothing more and resumes with the others.
    if (syncing_.count(peer) != 0 || synced_.count(peer) != 0) continue;
    if (!object) {
      object = makeTransfer(0, TransferKind::state, TransferPurpose::recovery, state->frame, recovery_->identity,
                            state->data, *recovery_->compressor, static_cast<std::uint8_t>(state->title),
                            state->format_version);
    }
    sendTransfer(peer, withId(*object, next_transfer_id_++));
  }
}

bool HostDriver::rejoin(PeerId peer, ConnectionId connection, JoinKind kind) {
  if (!recovery_ || recovery_->compressor == nullptr || state_ != SessionState::paused) return false;
  if (peer == kHostPeer || seatMaskOf(seats_, peer) == 0 || peers_.count(peer) != 0) return false;
  if (core_.nextFrame() > maxTransferFrame()) return false;  // no peer would take any of its objects
  // A connection that already closed would never sync, and the session would stay paused.
  if (endpoint_.connection(connection) == nullptr) return false;
  beginSync();
  const std::uint64_t frame = *sync_frame_;
  std::vector<OutgoingTransfer> objects;
  if (kind == JoinKind::private_room) {
    const auto state = stepper_.saveState();
    if (!state || state->data.empty()) return false;  // an empty one means no state was saved (#212)
    objects.push_back(makeTransfer(next_transfer_id_++, TransferKind::state, TransferPurpose::rejoin, state->frame,
                                   recovery_->identity, state->data, *recovery_->compressor,
                                   static_cast<std::uint8_t>(state->title), state->format_version));
  } else {
    // Rule 9: re-simulation from frame 0 with the confirmed inputs and the checkpoint trail.
    const auto& log = core_.confirmed();
    const auto log_raw = encodeInputLog(std::span(log).first(static_cast<std::size_t>(frame)));
    if (log_raw.size() > kInputLogRawCap) return false;
    objects.push_back(makeTransfer(next_transfer_id_++, TransferKind::input_log, TransferPurpose::rejoin, frame,
                                   recovery_->identity, log_raw, *recovery_->compressor));
    objects.push_back(makeTransfer(next_transfer_id_++, TransferKind::trail, TransferPurpose::rejoin, frame,
                                   recovery_->identity, encodeTrail(trail_, party_digests_, frame), *recovery_->compressor));
  }
  // Item 17: the schedule from the pause frame on, ahead of the transfers (pumpTransfers sends
  // them later, on the same reliable stream). The host holds one pending change at most (qa A1).
  const DelaySchedule& schedule = core_.schedule();
  RejoinAccepted accepted;
  accepted.input_delay = schedule.delayFor(frame);
  for (const auto& [effective, delay] : schedule.changes()) {
    if (effective > frame) {
      accepted.new_delay = delay;
      accepted.effective_frame = effective;
      break;
    }
  }
  if (!endpoint_.sendReliable(connection, type(RecoveryMsg::rejoin_accepted), encodeRejoinAccepted(accepted), true)) {
    return false;
  }
  for (OutgoingTransfer& t : objects) sendTransfer(peer, std::move(t));
  recovery_->join_kinds[peer] = kind;
  peers_[peer] = connection;
  pause_undelivered_.erase(peer);  // a new connection: no Pause went out on it
  senders_.erase(peer);
  senders_.emplace(peer, InputSender(kAllSeats, frame));
  return true;
}

void HostDriver::pumpTransfers() {
  std::vector<PeerId> failed;
  for (auto& [peer, sync] : syncing_) {
    const auto conn = peers_.find(peer);
    Connection* c = conn == peers_.end() ? nullptr : endpoint_.connection(conn->second);
    if (c == nullptr) {
      // Syncing without a connection never ends: lose it, so the pause can end.
      failed.push_back(peer);
      continue;
    }
    for (OutgoingTransfer& t : sync.out) {
      if (!t.header_sent) {
        if (!endpoint_.sendReliable(conn->second, type(RecoveryMsg::transfer_begin), encodeTransferBegin(t.header), true)) {
          failed.push_back(peer);
          break;
        }
        t.header_sent = true;
      }
      while (t.sent < t.data->size() && c->link().queuedBytes() + kChunkSize <= kBulkQueueBudget) {
        const std::size_t n = std::min(kChunkSize, t.data->size() - t.sent);
        const auto body = encodeTransferChunk(t.header.transfer_id, t.sent, std::span(*t.data).subspan(t.sent, n));
        if (!endpoint_.sendReliable(conn->second, type(RecoveryMsg::transfer_chunk), body, true)) {
          failed.push_back(peer);
          break;
        }
        t.sent += n;
      }
      if (!t.done()) break;  // the next object waits for this one
    }
  }
  for (PeerId p : failed) losePeer(p, CloseReason::timeout);  // qa A5
}

void HostDriver::onSynced(PeerId peer, const FrameHash& s) {
  const auto it = syncing_.find(peer);
  if (it == syncing_.end() || !sync_frame_ || s.frame != *sync_frame_) return losePeer(peer, CloseReason::malformed);
  for (const OutgoingTransfer& t : it->second.out) {
    if (!t.done()) return losePeer(peer, CloseReason::malformed);  // Synced before the last chunk went out
  }
  syncing_.erase(it);
  if (s.hash != sync_hash_) {
    // Rule 8: still different after the load (or the re-simulation): drop it, keep its trail.
    return losePeer(peer, CloseReason::normal);
  }
  synced_.insert(peer);
  core_.addPeer(peer);
  tryResume();
}

void HostDriver::tryResume() {
  if (state_ != SessionState::paused || !sync_frame_ || !syncing_.empty()) return;
  for (const Seat& s : seats_) {
    if (s.kind == SeatKind::human && s.peer != kHostPeer && peers_.count(s.peer) == 0) return;  // a seat is away
  }
  // Every connected peer that did not sync in this pause must hold every Pause sent to it first
  // (delivery tags, so other reliable traffic does not hold the resume back). A dead link ends the
  // wait through its timeout. A peer that keeps its link alive but never acknowledges the Pause is
  // not lost: it holds the pause until the host ends the session or the app closes its connection
  // (#171). A limit on that wait comes with #168.
  for (const auto& [peer, conn] : peers_) {
    if (synced_.count(peer) == 0 && pause_undelivered_.count(peer) != 0) return;
  }
  const std::uint64_t frame = *sync_frame_;
  core_.resumeAtNext();
  // Peers that loaded or re-simulated start at the sync frame; the others still get every frame
  // before it until they acknowledge them.
  for (PeerId p : synced_) {
    if (auto it = senders_.find(p); it != senders_.end()) it->second.restartAt(frame);
  }
  state_ = SessionState::running;
  pause_cause_ = PauseCause::none;
  desync_.reset();
  sync_frame_.reset();
  for (PeerId p : synced_) pause_undelivered_.erase(p);  // they loaded past every Pause
  synced_.clear();
  last_resume_ = frame;
  broadcastReliable(static_cast<std::uint16_t>(RecoveryMsg::resume), encodeResume(frame));
}

void HostDriver::losePeer(PeerId peer, std::optional<CloseReason> close) {
  const auto it = peers_.find(peer);
  if (it == peers_.end()) return;
  if (close) endpoint_.close(it->second, *close);
  peers_.erase(it);
  senders_.erase(peer);
  syncing_.erase(peer);
  synced_.erase(peer);
  pause_undelivered_.erase(peer);
  core_.removePeer(peer);  // #156 A6: no checkpoint waits on a peer that is gone
  const std::uint8_t mask = seatMaskOf(seats_, peer);
  lost_seats_ = static_cast<std::uint8_t>(lost_seats_ | mask);
  if (state_ == SessionState::ended) return;
  if (mask == 0) {
    // A peer with no seat holds no frame back, so losing it pauses nothing. But it may have been
    // the last one syncing: then the pause can end now, as nothing else would call tryResume.
    // (tryResume returns at once unless paused with nothing syncing, and it changes state before
    // it broadcasts, so a peer lost inside it does not resume twice.)
    tryResume();
    return;
  }
  // A desync pause stays a desync pause; the others still learn which seat left.
  if (state_ == SessionState::running) {
    state_ = SessionState::paused;
    pause_cause_ = PauseCause::peer_lost;
  }
  Pause p;
  p.seat_mask = mask;
  p.frame = core_.nextFrame();
  // Tagged, so tryResume knows when each peer holds it.
  const std::uint64_t tag = ++pause_tag_;
  const auto body = encodePause(p);
  std::vector<PeerId> failed;
  for (const auto& [other, conn] : peers_) {
    if (endpoint_.sendReliable(conn, type(MsgType::pause), body, true, tag)) {
      pause_undelivered_[other] = tag;
    } else {
      failed.push_back(other);
    }
  }
  for (PeerId f : failed) losePeer(f, CloseReason::timeout);  // qa A5
}

void HostDriver::handle(const EndpointEvent& e) {
  if (const auto* connected = std::get_if<EvConnected>(&e)) {
    if (!connected->incoming) return;
    if (unclaimed_) return unclaimed_(e);
    if (incoming_.size() >= kMaxIncoming) {
      endpoint_.close(incoming_.front().id, CloseReason::normal);
      incoming_.erase(incoming_.begin());
    }
    incoming_.push_back(*connected);
    return;
  }
  if (const auto* closed = std::get_if<EvClosed>(&e)) {
    // A waiting connection that closed is no longer anyone's to take.
    std::erase_if(incoming_, [&](const EvConnected& c) { return c.id == closed->id; });
    if (const auto peer = peerOf(closed->id)) return losePeer(*peer, std::nullopt);
    if (unclaimed_) unclaimed_(e);
    return;
  }
  const auto* msg = std::get_if<EvMessage>(&e);
  if (!msg) return;
  const auto peer = peerOf(msg->id);
  if (!peer) {
    if (unclaimed_) unclaimed_(e);
    return;
  }
  // A peer that breaks the protocol is dropped like a lost peer; the session pauses for the rest.
  auto drop = [&](CloseReason reason) { losePeer(*peer, reason); };
  const auto& m = msg->message;
  if (m.type == type(RecoveryMsg::synced)) {
    const auto s = decodeFrameHash(m.body);
    if (!s) return drop(CloseReason::malformed);
    return onSynced(*peer, *s);
  }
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
    party_digests_[in->frame] = stepper_.partyDigest();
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
      for (std::uint64_t tag : c->link().takeDeliveredTags()) {
        if (tag == delay_change_tag_) core_.onDelayAck(peer);
        if (const auto it = pause_undelivered_.find(peer); it != pause_undelivered_.end() && it->second == tag) {
          pause_undelivered_.erase(it);
        }
      }
    }
  }
  dropStalledPeers();

  // Paused: nothing is confirmed, but frames already confirmed keep going out (below), so every
  // peer reaches the pause frame.
  if (state_ == SessionState::running) {
    stats_.ticks++;
    ++due_;
    std::size_t steps = 0;
    while (state_ == SessionState::running && core_.nextFrame() < due_ && steps < kMaxStepsPerTick) {
      if (!stepOne()) break;
      ++steps;
    }
    if (steps == 0 && core_.nextFrame() < due_) {
      stats_.wait_ticks++;
      due_ = core_.nextFrame();  // the time spent waiting is not owed (#195)
    }
    if (steps == kMaxStepsPerTick) stats_.catchup_ticks++;
  }

  if (state_ == SessionState::paused) {
    pumpTransfers();
    tryResume();  // a Pause may have been delivered since the last sync
  }

  for (auto& [peer, sender] : senders_) {
    for (auto& b : sender.build(ReliableLink::maxUnreliableBody())) {
      endpoint_.sendUnreliable(peers_.at(peer), type(MsgType::confirmed_inputs), b.body, true, b.tag);
    }
  }
  for (const auto& e : endpoint_.poll(now_us)) handle(e);  // send now, not a tick later
}

void HostDriver::dropStalledPeers() {
  // #156 A3: a sender holds every frame since the oldest one its peer has not acknowledged. A
  // peer that keeps acknowledging (any honest one, however slow its game) stays within
  // D + 64 + 120 of the host; one that withholds acks would grow the host's memory without limit.
  const std::uint64_t next = core_.nextFrame();
  const std::uint64_t allowance = std::uint64_t{core_.schedule().current()} + kInputWindowExtra + kCheckpointHoldFrames;
  std::vector<PeerId> stalled;
  for (const auto& [peer, sender] : senders_) {
    if (sender.oldestUnacked() + allowance < next) stalled.push_back(peer);
  }
  for (PeerId p : stalled) {
    stats_.stalled_peers++;
    losePeer(p, CloseReason::timeout);
  }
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
  // #156 A2: each peer's copy carries a delivery tag; the host confirms past the gate only once
  // every peer holds the change.
  const std::uint64_t tag = ++delay_change_tag_;
  std::set<PeerId> recipients;
  std::vector<PeerId> failed;
  const auto body = encodeSetInputDelay(*m);
  for (const auto& [peer, conn] : peers_) {
    if (endpoint_.sendReliable(conn, type(MsgType::set_input_delay), body, true, tag)) {
      recipients.insert(peer);
    } else {
      failed.push_back(peer);
    }
  }
  core_.awaitDelayAcks(*m, std::move(recipients));
  for (PeerId p : failed) losePeer(p, CloseReason::timeout);  // qa A5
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

void PeerDriver::enableRecovery(const PeerRecovery& recovery) {
  recovery_ = recovery;
  if (recovery.rejoining) {
    // A returning peer steps nothing until the host's objects and Resume arrive.
    state_ = SessionState::paused;
    pause_cause_ = PauseCause::peer_lost;
    pause_frame_ = 0;
  }
}

void PeerDriver::onTransferBegin(const TransferBegin& h) {
  if (!recovery_ || recovery_->compressor == nullptr) return endAndLeave(EndReason::host_values);
  std::uint64_t min_frame = 0;
  std::uint64_t max_frame = 0;
  if (h.purpose == TransferPurpose::recovery) {
    // Only after a Desync, at or ahead of this peer and no further than the host can be.
    if (state_ != SessionState::paused || pause_cause_ != PauseCause::desync || awaiting_resume_) {
      return endAndLeave(EndReason::host_values);
    }
    min_frame = core_.nextFrame();
    max_frame = maxEndFrame();
  } else {
    if (!recovery_->rejoining || awaiting_resume_) return endAndLeave(EndReason::host_values);
    // One input log and one trail, both for one frame.
    if ((h.kind == TransferKind::input_log && resim_log_) || (h.kind == TransferKind::trail && resim_trail_)) {
      return endAndLeave(EndReason::host_values);
    }
    if ((resim_log_ || resim_trail_) && h.frame != resim_frame_) return endAndLeave(EndReason::host_values);
    min_frame = 0;
    max_frame = kMaxTransferFrame;  // checkTransfer holds every transfer to it too
  }
  if (checkTransfer(h, recovery_->identity, recovery_->self, min_frame, max_frame) != TransferCheck::ok) {
    return endAndLeave(EndReason::host_values);  // rule 10: refused before any of the body
  }
  incoming_.emplace(h);
  if (h.compressed_size == 0) {
    auto raw = incoming_->finish(*recovery_->compressor);
    incoming_.reset();
    if (!raw) return endAndLeave(EndReason::malformed);
    onObject(h, std::move(*raw));
  }
}

void PeerDriver::onObject(const TransferBegin& h, std::vector<std::byte> raw) {
  switch (h.kind) {
    case TransferKind::state: {
      SaveState s;
      s.title = static_cast<TitleId>(h.title);
      s.format_version = h.format_version;
      s.frame = h.frame;
      s.data = std::move(raw);
      const std::uint64_t old_next = core_.nextFrame();
      if (!stepper_.loadState(s)) return endAndLeave(EndReason::host_values);
      return synced(old_next, h.frame);
    }
    case TransferKind::input_log: {
      auto log = decodeInputLog(raw, h.frame);
      if (!log) return endAndLeave(EndReason::malformed);
      resim_log_ = std::move(*log);
      break;
    }
    case TransferKind::trail: {
      auto t = decodeTrail(raw, h.frame);
      if (!t) return endAndLeave(EndReason::malformed);
      resim_trail_ = std::move(*t);
      break;
    }
    case TransferKind::save_media:
      return endAndLeave(EndReason::host_values);  // checkTransfer refuses it first
  }
  resim_frame_ = h.frame;
}

void PeerDriver::resimulate() {
  if (!resim_log_ || !resim_trail_ || awaiting_resume_) return;
  for (std::size_t n = 0; n < recovery_->resim_frames_per_tick; ++n) {
    const std::uint64_t f = core_.nextFrame();
    if (f == resim_frame_) {
      resim_log_.reset();
      resim_trail_.reset();
      return synced(0, f);  // no local frame was sampled live, so the pads before f are owed too
    }
    const InputFrame& in = (*resim_log_)[static_cast<std::size_t>(f)];
    if (!stepper_.step(in)) return endAndLeave(EndReason::halted);
    core_.jumpTo(f + 1);
    const std::uint64_t hash = stepper_.stateHash();
    trail_.push_back(hash);
    stats_.stepped++;
    if (const auto it = resim_trail_->find(f);
        it != resim_trail_->end() && it->second != TrailEntry{hash, stepper_.partyDigest()}) {
      return endAndLeave(EndReason::resim_failed);  // rule 9: dropped, its trail kept
    }
  }
}

void PeerDriver::synced(std::uint64_t old_next, std::uint64_t frame) {
  core_.jumpTo(frame);
  if (trail_.size() < frame) trail_.resize(static_cast<std::size_t>(frame), 0);  // 0: loaded, not stepped
  // Local frames this peer skipped would have sampled pads for frames from `frame` on.
  sender_.restartAt(frame);
  const std::uint64_t from = std::max(old_next, frame > kMaxInputDelay ? frame - kMaxInputDelay : 0);
  for (std::uint64_t t = from; t < frame; ++t) {
    const Pads pads = local_pads_(t);
    for (std::uint64_t target : core_.schedule().targetsOf(t)) {
      if (target >= frame) sender_.set(target, pads);
    }
  }
  state_ = SessionState::paused;
  pause_frame_ = frame;
  awaiting_resume_ = frame;
  const FrameHash s{frame, stepper_.stateHash()};
  if (!endpoint_.sendReliable(host_, type(RecoveryMsg::synced), encodeFrameHash(s), true)) {
    endpoint_.close(host_, CloseReason::timeout);  // qa A5
    end(EndReason::host_lost);
  }
}

void PeerDriver::onResume(std::uint64_t frame) {
  // After a load or re-simulation the frame is ours; otherwise it is the pause frame we step to.
  const bool ok = state_ == SessionState::paused && !end_frame_ &&
                  (awaiting_resume_ ? frame == *awaiting_resume_
                                    : pause_cause_ == PauseCause::peer_lost && frame == pause_frame_);
  if (!ok || incoming_ || resim_log_ || resim_trail_) {
    endpoint_.close(host_, CloseReason::malformed);
    return end(EndReason::malformed);
  }
  state_ = SessionState::running;
  pause_cause_ = PauseCause::none;
  desync_.reset();
  awaiting_resume_.reset();
  if (recovery_) recovery_->rejoining = false;
  started_ = true;
  due_ = core_.nextFrame();  // pace on from here, not from the ticks spent paused
}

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
  // A2: the door's refusal, only while the claim is not yet accepted, and only a valid one.
  if (recovery_ && recovery_->rejoining && !rejoin_accepted_ && recovery_->refusal.decode &&
      m.type == recovery_->refusal.type) {
    const auto reason = recovery_->refusal.decode(m.body);
    if (!reason) return malformed();
    refusal_ = *reason;
    endpoint_.close(host_, CloseReason::normal);
    return end(EndReason::refused);
  }
  switch (static_cast<RecoveryMsg>(m.type)) {
    case RecoveryMsg::rejoin_accepted: {
      // Once, to a rejoiner, before any of its transfers (item 17).
      const auto a = decodeRejoinAccepted(m.body);
      if (!a || !recovery_ || !recovery_->rejoining || rejoin_accepted_ || incoming_ || resim_log_ || resim_trail_ ||
          awaiting_resume_) {
        return malformed();
      }
      std::optional<SetInputDelay> pending;
      if (a->new_delay != 0) pending = SetInputDelay{a->new_delay, a->effective_frame};
      if (!core_.adoptSchedule(a->input_delay, pending)) return malformed();
      rejoin_accepted_ = true;
      return;
    }
    case RecoveryMsg::transfer_begin: {
      const auto h = decodeTransferBegin(m.body);
      if (!h || incoming_) return malformed();  // one object at a time
      // A rejoiner takes its objects only after RejoinAccepted (item 17).
      if (recovery_ && recovery_->rejoining && !rejoin_accepted_) {
        return malformed();
      }
      return onTransferBegin(*h);
    }
    case RecoveryMsg::transfer_chunk: {
      const auto c = decodeTransferChunk(m.body);
      if (!c || !incoming_ || !incoming_->add(*c)) return malformed();
      if (!incoming_->complete()) return;
      auto raw = incoming_->finish(*recovery_->compressor);
      const TransferBegin h = incoming_->header();
      incoming_.reset();
      if (!raw) return malformed();  // rule 10: a size mismatch, an overflow or a wrong SHA-256
      return onObject(h, std::move(*raw));
    }
    case RecoveryMsg::resume: {
      const auto f = decodeResume(m.body);
      if (!f) return malformed();
      return onResume(*f);
    }
    case RecoveryMsg::synced:
      break;  // peer -> host only: the default below closes on it
  }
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
      // #156 A4: keep only a window around this peer's next frame. A frame past it is not
      // malformed (the host runs ahead of a spectator, which sends no inputs), just not kept.
      const std::uint64_t next = core_.nextFrame();
      const std::uint64_t oldest = next > kCheckpointHoldFrames ? next - kCheckpointHoldFrames : 0;
      if (c->frame > maxEndFrame()) return;
      host_checkpoints_.erase(host_checkpoints_.begin(), host_checkpoints_.lower_bound(oldest));
      if (c->frame >= oldest) host_checkpoints_[c->frame] = c->hash;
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
      if (!x) return malformed();
      if (recovery_ && recovery_->rejoining && !awaiting_resume_) {
        // A rejoiner that has not synced holds no frame of this session to step to End.frame, so
        // it cannot check it: it ends at once (the host ended the session it was coming back to).
        endpoint_.close(host_, CloseReason::normal);
        return end(EndReason::host_ended);
      }
      // The host stepped every frame before End.frame, so this peer cannot be past it; nor can the
      // host be further ahead than this peer's inputs let it confirm, plus the checkpoint hold.
      // A larger End.frame would keep this peer "ending" for ever.
      if (x->frame < core_.nextFrame() || x->frame > maxEndFrame()) return malformed();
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

  if (recovery_ && recovery_->rejoining) resimulate();
  if (!started_ && !awaiting_resume_ && !(recovery_ && recovery_->rejoining)) started_ = core_.next().has_value();
  if (started_) {
    stats_.ticks++;
    ++due_;
    // Paused: step the confirmed frames before the pause frame, none after. Being held by a
    // pause is not a wait for input, so it neither counts as one nor moves the playout.
    // Ending: step to End.frame (2 per tick at most), whatever paused before.
    const bool paused = state_ == SessionState::paused || end_frame_.has_value();
    if (end_frame_) {
      due_ = *end_frame_;
    } else if (paused) {
      due_ = std::min(due_, pause_frame_);
    }
    std::size_t steps = 0;
    while (state_ != SessionState::ended && core_.nextFrame() < due_ && steps < kMaxStepsPerTick) {
      if (!stepOne()) break;
      ++steps;
    }
    if (!paused && steps == 0 && core_.nextFrame() < due_) {
      stats_.wait_ticks++;
      due_ = core_.nextFrame();  // the time spent waiting is not owed (#195)
      headroom_ticks_ = 0;
    } else if (!paused && core_.nextFrame() >= due_ && core_.next()) {
      // On time with a frame to spare: the jitter buffer is bigger than this link needs.
      if (++headroom_ticks_ >= kHeadroomTicks) {
        ++due_;  // the next tick steps one extra frame (catch-up allows 2)
        headroom_ticks_ = 0;
      }
    } else {
      headroom_ticks_ = 0;  // paused, or behind its own target
    }
    if (steps == kMaxStepsPerTick) stats_.catchup_ticks++;
  }
  finishEndIfReached();
  if (state_ == SessionState::ended) {
    endpoint_.poll(now_us);
    return;
  }

  // A spectator holds no seat and sends no inputs: the host refuses a block for no seats.
  if (core_.seatMask() != 0) {
    for (auto& b : sender_.build(ReliableLink::maxUnreliableBody())) {
      endpoint_.sendUnreliable(host_, type(MsgType::inputs), b.body, true, b.tag);
    }
  }
  for (const auto& e : endpoint_.poll(now_us)) handle(e);
}

}  // namespace mpt::net::lockstep
