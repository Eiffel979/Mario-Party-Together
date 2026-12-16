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
// f - D(f), with D(f) = D_old before effective_frame and D_new from it on.
class DelaySchedule {
 public:
  explicit DelaySchedule(std::uint8_t delay) : delay_(delay) {}
  // Valid once the change has been checked (delay 2-15).
  void change(std::uint8_t new_delay, std::uint64_t effective_frame);
  std::uint8_t delayFor(std::uint64_t frame) const;
  // The frames that take the sample from local frame t: none, one, or two (§3.4).
  std::vector<std::uint64_t> targetsOf(std::uint64_t t) const;
  std::uint8_t current() const { return change_ ? change_->second : delay_; }

 private:
  std::uint8_t delay_;
  std::optional<std::pair<std::uint64_t, std::uint8_t>> change_;  // effective_frame, new delay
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
  // message to broadcast, or nullopt if new_delay is outside 2-15.
  std::optional<SetInputDelay> changeDelay(std::uint8_t new_delay);
  const DelaySchedule& schedule() const { return schedule_; }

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

  // §3.4, checked against R15-17: false if the new delay is outside 2-15 (host_values).
  bool onSetInputDelay(const SetInputDelay& change);
  const DelaySchedule& schedule() const { return schedule_; }
  std::uint8_t seatMask() const { return mask_; }

 private:
  SeatTable seats_;
  std::uint8_t mask_;
  DelaySchedule schedule_;
  std::uint64_t next_ = 0;
  std::map<std::uint64_t, Pads> held_;
};

}  // namespace mpt::net::lockstep
