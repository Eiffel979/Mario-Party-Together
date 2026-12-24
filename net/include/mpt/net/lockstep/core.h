#pragma once

// Lockstep rules without networking (ADR 0015 §3.3-3.5). The host core collects each human seat's
// pads, confirms complete frames in order and checks checkpoints. The peer core holds the host's
// confirmed frames until they are stepped. Both use the same input-delay schedule. Nothing here
// reads a clock or touches a socket; the drivers in session.h do that.

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/net/lockstep/messages.h"

namespace mpt::net::lockstep {

inline constexpr std::uint8_t kMinInputDelay = 2;   // R15-17: 2-15 everywhere
inline constexpr std::uint8_t kMaxInputDelay = 15;
inline constexpr std::uint64_t kCheckpointInterval = 60;
inline constexpr std::uint64_t kCheckpointHoldFrames = 2 * kCheckpointInterval;  // R15-14
inline constexpr std::uint64_t kInputWindowExtra = 64;  // a peer sends at most D + 64 ahead
inline constexpr std::uint64_t kDelayChangeLead = 30;   // effective_frame >= confirmed + D_old + 30

using PeerId = std::uint32_t;  // 0 is the host
inline constexpr PeerId kHostPeer = 0;

enum class SeatKind : std::uint8_t { empty = 0, cpu = 1, human = 2 };

struct Seat {
  SeatKind kind = SeatKind::empty;
  PeerId peer = kHostPeer;  // human seats: the peer that plays it
};
using SeatTable = std::array<Seat, kMaxPlayers>;

// The seats a peer plays, as a mask.
std::uint8_t seatMaskOf(const SeatTable& seats, PeerId peer);
// The pads of a frame before any input exists for it.
Pads idlePads(const SeatTable& seats);
bool validInputDelay(std::uint64_t d);

// Which input sample each frame takes (§3.4): frame f takes the sample from local frame
// f - D(f), where D(f) is the delay of the last change whose effective_frame is at or before f.
// Changes are kept in order until they are in force for every frame still to come, so a peer
// running behind the host can hold the next change before the previous one took effect (qa A1).
class DelaySchedule {
 public:
  explicit DelaySchedule(std::uint8_t delay) : base_(delay) {}
  // Adds a change (delay already checked to be 2-15). False if its effective_frame is not after
  // the last pending change's (out of order).
  bool change(std::uint8_t new_delay, std::uint64_t effective_frame);
  std::uint8_t delayFor(std::uint64_t frame) const;
  // The frames that take the sample from local frame t: none, one, or two (§3.4).
  std::vector<std::uint64_t> targetsOf(std::uint64_t t) const;
  // The delay of the last change, pending or not.
  std::uint8_t current() const { return changes_.empty() ? base_ : changes_.back().second; }
  // Folds changes in force from `next` on (every frame still to come) into the base delay.
  void retire(std::uint64_t next);
  // A change whose effective_frame is after `next` is still to come.
  bool pending() const { return !changes_.empty(); }
  // The changes still to come (effective_frame, new delay), ascending.
  const std::vector<std::pair<std::uint64_t, std::uint8_t>>& changes() const { return changes_; }

 private:
  std::uint8_t base_;
  std::vector<std::pair<std::uint64_t, std::uint8_t>> changes_;  // effective_frame, new delay; ascending
};

class HostCore {
 public:
  enum class InputResult { ok, malformed };

  HostCore(const SeatTable& seats, std::uint8_t input_delay);

  // A peer's Inputs. Pads for frames outside [next, next + D + 64] and repeats of a frame already
  // held are dropped; a block for seats the peer does not play is malformed.
  InputResult onPeerInputs(PeerId peer, const InputBlock& block);
  // The host's own seats' pads sampled at local frame t (when the host steps t).
  void onLocalSample(std::uint64_t t, const Pads& pads);

  // The next frame if every human seat's pads are here and the checkpoint hold allows it.
  // Confirming it is the caller's decision (confirm()).
  std::optional<InputFrame> confirmable() const;
  void confirm();
  std::uint64_t nextFrame() const { return next_; }
  const std::vector<InputFrame>& confirmed() const { return confirmed_; }

  // Checkpoints (§3.5). Each returns the desync's frame and the host hash if this one
  // completes a comparison that fails.
  std::optional<FrameHash> onLocalCheckpoint(const FrameHash& c);
  std::optional<FrameHash> onPeerCheckpoint(PeerId peer, const FrameHash& c);
  // Frames the hold is waiting on (oldest first), for the overlay and tests.
  std::optional<std::uint64_t> oldestIncompleteCheckpoint() const;

  // §3.4: a delay change at least D_old + 30 frames after the last confirmed frame. Returns the
  // message to broadcast, or nullopt if new_delay is outside 2-15 or a change is still pending
  // (qa A1: one at a time; the next waits until this one is in force).
  std::optional<SetInputDelay> changeDelay(std::uint8_t new_delay);
  const DelaySchedule& schedule() const { return schedule_; }
  // #156 A2, host side: after a change, frame effective_frame - new_delay (the first local frame
  // whose sample the new delay moves) is not confirmed until every peer in `peers` holds the
  // change. Without that, a peer that learns of a growing delay late leaves a gap the host
  // would wait on forever.
  void awaitDelayAcks(const SetInputDelay& change, std::set<PeerId> peers);
  void onDelayAck(PeerId peer);
  std::optional<std::uint64_t> delayGate() const { return delay_gate_; }

  // ADR 0014 (P2-35). A lost peer leaves the checkpoint set at once, so no comparison waits on
  // it (#156 A6); a rejoined one comes back. Its seats keep holding frames back until it is back.
  void removePeer(PeerId peer);
  void addPeer(PeerId peer);
  bool hasPeer(PeerId peer) const { return peers_.count(peer) != 0; }
  // After a recovery or rejoin every side is at nextFrame(): checkpoints before it are settled and
  // forgotten, and comparisons start again at the next checkpoint frame.
  void resumeAtNext();

 private:
  struct Checkpoint {
    std::optional<std::uint64_t> host_hash;
    std::map<PeerId, std::uint64_t> peer_hashes;
    bool reported = false;
  };
  std::optional<FrameHash> compare(std::uint64_t frame, Checkpoint& c);
  bool complete(const Checkpoint& c) const;
  void advanceCheckpoints();
  void store(std::size_t seat, std::uint64_t frame, const PadState& pad);

  SeatTable seats_;
  std::set<PeerId> peers_;  // remote peers with human seats
  DelaySchedule schedule_;
  std::uint64_t next_ = 0;
  std::array<std::map<std::uint64_t, PadState>, kMaxPlayers> pending_;
  std::vector<InputFrame> confirmed_;
  std::map<std::uint64_t, Checkpoint> checkpoints_;  // from first_open_ on
  std::uint64_t first_open_ = 0;  // the oldest checkpoint frame without every hash
  std::optional<std::uint64_t> delay_gate_;  // the first frame held back for delay acks
  std::set<PeerId> delay_unacked_;
};

class PeerCore {
 public:
  PeerCore(const SeatTable& seats, PeerId self, std::uint8_t input_delay);

  // The host's ConfirmedInputs. Frames already stepped or too far ahead are dropped.
  void onConfirmed(const InputBlock& block);
  // The confirmed frame to step next, if it has arrived.
  std::optional<InputFrame> next() const;
  void stepped();
  std::uint64_t nextFrame() const { return next_; }
  std::size_t heldFrames() const { return held_.size(); }

  // After loading a state or re-simulating to `frame` (ADR 0014): the next frame to step is
  // `frame`, and frames held before it are dropped.
  void jumpTo(std::uint64_t frame);

  // §3.4, checked against R15-17 and qa A2: false (host_values) if the new delay is outside 2-15,
  // if effective_frame is before nextFrame() + max(current delay, new delay) (too early), or if
  // it is not after a change still pending (out of order).
  bool onSetInputDelay(const SetInputDelay& change);
  const DelaySchedule& schedule() const { return schedule_; }
  // A rejoining peer, before it has stepped anything: the host's schedule replaces the one this
  // core was built with (RejoinAccepted). False if `pending` is out of order.
  bool adoptSchedule(std::uint8_t delay, std::optional<SetInputDelay> pending);
  std::uint8_t seatMask() const { return mask_; }

 private:
  SeatTable seats_;
  std::uint8_t mask_;
  DelaySchedule schedule_;
  std::uint64_t next_ = 0;
  std::map<std::uint64_t, Pads> held_;
};

}  // namespace mpt::net::lockstep
