#include "mpt/net/lockstep/core.h"

#include <algorithm>

namespace mpt::net::lockstep {

std::uint8_t seatMaskOf(const SeatTable& seats, PeerId peer) {
  std::uint8_t mask = 0;
  for (std::size_t s = 0; s < kMaxPlayers; ++s) {
    if (seats[s].kind == SeatKind::human && seats[s].peer == peer) mask = static_cast<std::uint8_t>(mask | (1u << s));
  }
  return mask;
}

Pads idlePads(const SeatTable& seats) {
  Pads pads{};
  for (std::size_t s = 0; s < kMaxPlayers; ++s) {
    if (seats[s].kind == SeatKind::human) pads[s] = humanIdlePad();
  }
  return pads;
}

bool validInputDelay(std::uint64_t d) { return d >= kMinInputDelay && d <= kMaxInputDelay; }

// ---- DelaySchedule ----

bool DelaySchedule::change(std::uint8_t new_delay, std::uint64_t effective_frame) {
  if (!changes_.empty() && effective_frame <= changes_.back().first) return false;
  changes_.emplace_back(effective_frame, new_delay);
  return true;
}

std::uint8_t DelaySchedule::delayFor(std::uint64_t frame) const {
  std::uint8_t d = base_;
  for (const auto& [effective, delay] : changes_) {
    if (frame < effective) break;
    d = delay;
  }
  return d;
}

std::vector<std::uint64_t> DelaySchedule::targetsOf(std::uint64_t t) const {
  // f takes sample f - D(f), and D is 2-15, so only f in [t + 2, t + 15] can take sample t.
  std::vector<std::uint64_t> out;
  for (std::uint64_t f = t + kMinInputDelay; f <= t + kMaxInputDelay; ++f) {
    if (f - delayFor(f) == t) out.push_back(f);
  }
  return out;
}

void DelaySchedule::retire(std::uint64_t next) {
  while (!changes_.empty() && changes_.front().first <= next) {
    base_ = changes_.front().second;
    changes_.erase(changes_.begin());
  }
}

// ---- HostCore ----

HostCore::HostCore(const SeatTable& seats, std::uint8_t input_delay) : seats_(seats), schedule_(input_delay) {
  for (const Seat& s : seats_) {
    if (s.kind == SeatKind::human && s.peer != kHostPeer) peers_.insert(s.peer);
  }
}

void HostCore::store(std::size_t seat, std::uint64_t frame, const PadState& pad) {
  if (frame < next_ || frame > next_ + schedule_.current() + kInputWindowExtra) return;  // outside the window
  pending_[seat].emplace(frame, pad);  // the first pad for a frame stays
}

HostCore::InputResult HostCore::onPeerInputs(PeerId peer, const InputBlock& block) {
  const std::uint8_t mine = seatMaskOf(seats_, peer);
  if (peer == kHostPeer || mine == 0 || (block.seat_mask & ~mine) != 0) return InputResult::malformed;
  for (std::size_t f = 0; f < block.frames.size(); ++f) {
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      if ((block.seat_mask >> s) & 1u) store(s, block.first_frame + f, block.frames[f][s]);
    }
  }
  return InputResult::ok;
}

void HostCore::onLocalSample(std::uint64_t t, const Pads& pads) {
  const std::uint8_t mine = seatMaskOf(seats_, kHostPeer);
  for (std::uint64_t target : schedule_.targetsOf(t)) {
    for (std::size_t s = 0; s < kMaxPlayers; ++s) {
      if ((mine >> s) & 1u) store(s, target, pads[s]);
    }
  }
}

bool HostCore::complete(const Checkpoint& c) const {
  if (!c.host_hash) return false;
  for (PeerId p : peers_) {
    if (c.peer_hashes.count(p) == 0) return false;
  }
  return true;
}

void HostCore::advanceCheckpoints() {
  for (;;) {
    auto it = checkpoints_.find(first_open_);
    if (it == checkpoints_.end() || !complete(it->second)) return;
    checkpoints_.erase(it);
    first_open_ += kCheckpointInterval;
  }
}

std::optional<std::uint64_t> HostCore::oldestIncompleteCheckpoint() const {
  if (first_open_ >= next_) return std::nullopt;  // that checkpoint frame is not confirmed yet
  return first_open_;
}

std::optional<InputFrame> HostCore::confirmable() const {
  // R15-14: never more than 120 frames past a checkpoint some hash is missing for. A checkpoint
  // frame the host has confirmed but nobody has reported yet counts as missing too.
  if (next_ > first_open_ + kCheckpointHoldFrames) return std::nullopt;
  if (delay_gate_ && next_ >= *delay_gate_) return std::nullopt;  // #156 A2
  InputFrame in;
  in.frame = next_;
  const Pads idle = idlePads(seats_);
  for (std::size_t s = 0; s < kMaxPlayers; ++s) {
    in.pads[s] = idle[s];
    if (seats_[s].kind != SeatKind::human) continue;
    if (next_ < schedule_.delayFor(next_)) continue;  // no sample can exist yet: the idle pad
    auto it = pending_[s].find(next_);
    if (it == pending_[s].end()) return std::nullopt;
    in.pads[s] = it->second;
  }
  return in;
}

void HostCore::confirm() {
  auto in = confirmable();
  if (!in) return;
  confirmed_.push_back(*in);
  for (auto& p : pending_) p.erase(next_);
  ++next_;
  schedule_.retire(next_);
}

void HostCore::awaitDelayAcks(const SetInputDelay& change, std::set<PeerId> peers) {
  delay_unacked_ = std::move(peers);
  delay_unacked_.erase(kHostPeer);
  // From local frame E - max(D_old, D_new) on, samples go to other frames than before the change
  // (a growing delay re-targets them from E - D_new, a shrinking one from E - D_old), so nothing
  // from there is confirmed until every peer holds the change (#167 B2). D_old is the delay in
  // force just before E under the schedule, a change still pending included.
  const std::uint8_t old_delay = schedule_.delayFor(change.effective_frame - 1);
  delay_gate_ = change.effective_frame - std::max(old_delay, change.new_delay);
  if (delay_unacked_.empty()) delay_gate_.reset();
}

void HostCore::onDelayAck(PeerId peer) {
  delay_unacked_.erase(peer);
  if (delay_unacked_.empty()) delay_gate_.reset();
}

void HostCore::removePeer(PeerId peer) {
  onDelayAck(peer);  // a lost peer holds nothing back
  peers_.erase(peer);
  for (auto& [frame, c] : checkpoints_) c.peer_hashes.erase(peer);
  advanceCheckpoints();
}

void HostCore::addPeer(PeerId peer) {
  if (peer != kHostPeer && seatMaskOf(seats_, peer) != 0) peers_.insert(peer);
}

void HostCore::resumeAtNext() {
  checkpoints_.clear();
  first_open_ = (next_ + kCheckpointInterval - 1) / kCheckpointInterval * kCheckpointInterval;
}

std::optional<FrameHash> HostCore::compare(std::uint64_t frame, Checkpoint& c) {
  if (c.reported || !c.host_hash) return std::nullopt;
  for (const auto& [peer, hash] : c.peer_hashes) {
    if (hash != *c.host_hash) {
      c.reported = true;
      return FrameHash{frame, *c.host_hash};
    }
  }
  return std::nullopt;
}

std::optional<FrameHash> HostCore::onLocalCheckpoint(const FrameHash& v) {
  if (v.frame % kCheckpointInterval != 0) return std::nullopt;
  if (v.frame < first_open_) return std::nullopt;
  Checkpoint& c = checkpoints_[v.frame];
  c.host_hash = v.hash;
  auto result = compare(v.frame, c);
  advanceCheckpoints();
  return result;
}

std::optional<FrameHash> HostCore::onPeerCheckpoint(PeerId peer, const FrameHash& v) {
  if (peers_.count(peer) == 0 || v.frame % kCheckpointInterval != 0 || v.frame >= next_ || v.frame < first_open_) {
    return std::nullopt;
  }
  Checkpoint& c = checkpoints_[v.frame];
  c.peer_hashes.emplace(peer, v.hash);
  auto result = compare(v.frame, c);
  advanceCheckpoints();
  return result;
}

std::optional<SetInputDelay> HostCore::changeDelay(std::uint8_t new_delay) {
  // qa A1: one change at a time on the host; the next waits until this one is in force.
  if (!validInputDelay(new_delay) || schedule_.pending()) return std::nullopt;
  SetInputDelay m;
  m.new_delay = new_delay;
  m.effective_frame = next_ + schedule_.current() + kDelayChangeLead;
  schedule_.change(new_delay, m.effective_frame);
  return m;
}

// ---- PeerCore ----

PeerCore::PeerCore(const SeatTable& seats, PeerId self, std::uint8_t input_delay)
    : seats_(seats), mask_(seatMaskOf(seats, self)), schedule_(input_delay) {}

bool PeerCore::adoptSchedule(std::uint8_t delay, std::optional<SetInputDelay> pending) {
  if (!validInputDelay(delay)) return false;
  DelaySchedule s(delay);
  if (pending && (!validInputDelay(pending->new_delay) || !s.change(pending->new_delay, pending->effective_frame))) {
    return false;
  }
  schedule_ = s;
  return true;
}

void PeerCore::jumpTo(std::uint64_t frame) {
  if (frame < next_) return;
  next_ = frame;
  held_.erase(held_.begin(), held_.lower_bound(frame));
  schedule_.retire(next_);
}

void PeerCore::onConfirmed(const InputBlock& block) {
  if (block.seat_mask != kAllSeats) return;  // the host always sends every seat
  for (std::size_t f = 0; f < block.frames.size(); ++f) {
    const std::uint64_t frame = block.first_frame + f;
    if (frame < next_ || frame > next_ + schedule_.current() + kInputWindowExtra + kCheckpointHoldFrames) continue;
    held_.emplace(frame, block.frames[f]);
  }
}

std::optional<InputFrame> PeerCore::next() const {
  auto it = held_.find(next_);
  if (it == held_.end()) return std::nullopt;
  InputFrame in;
  in.frame = next_;
  in.pads = it->second;
  return in;
}

void PeerCore::stepped() {
  held_.erase(next_);
  ++next_;
  schedule_.retire(next_);
}

bool PeerCore::onSetInputDelay(const SetInputDelay& change) {
  if (!validInputDelay(change.new_delay)) return false;
  // qa A2: too early. Samples up to next + D have gone out, and a growing delay needs its new D
  // frames of samples too: from D=2 at next=40, {15, 45} would leave frames 45-54 without this
  // peer's sample. An honest host passes: its lead is D_old + 30, and a delay grows by 13 at most.
  if (change.effective_frame < next_ + std::max(schedule_.current(), change.new_delay)) return false;
  return schedule_.change(change.new_delay, change.effective_frame);  // false if out of order
}

}  // namespace mpt::net::lockstep
