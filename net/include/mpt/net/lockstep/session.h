#pragma once

// Lockstep drivers (ADR 0015 §3.3-3.5): one per process, ticked by the caller's pacer once per
// frame period with the network layer's monotonic time. Each tick receives, steps confirmed frames
// (up to 2 when behind, R15-14), samples the local pads for the frames they apply to (§3.4), and
// sends with redundancy. Stepping goes through IStepper, so the same driver runs a Session in the
// shell and a bare runtime in tests (several runtimes can share a test process; Sessions of one
// title cannot, ADR 0002 rule 10).

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/core/session.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/input_sender.h"

namespace mpt::net::lockstep {

class IStepper {
 public:
  virtual ~IStepper() = default;
  // Steps one frame; false if the title halted or faulted (the session then ends).
  virtual bool step(const InputFrame& inputs) = 0;
  virtual std::uint64_t stateHash() = 0;
};

class RuntimeStepper final : public IStepper {
 public:
  explicit RuntimeStepper(ITitleRuntime& runtime) : runtime_(runtime) {}
  bool step(const InputFrame& inputs) override;
  std::uint64_t stateHash() override { return runtime_.stateHash(); }

 private:
  ITitleRuntime& runtime_;
};

class SessionStepper final : public IStepper {
 public:
  explicit SessionStepper(Session& session) : session_(session) {}
  bool step(const InputFrame& inputs) override { return session_.step(inputs).ok(); }
  std::uint64_t stateHash() override { return session_.runtime().stateHash(); }

 private:
  Session& session_;
};

// The local pads sampled when this process steps local frame t (only its own seats are used).
using PadSource = std::function<Pads(std::uint64_t t)>;

enum class SessionState : std::uint8_t { running, ended };
enum class EndReason : std::uint8_t {
  none,
  desync,      // §3.5: until ADR 0014, a desync ends the session
  peer_lost,   // §3.6 (pause and rejoin come with ADR 0014 / P2-35)
  host_lost,
  host_values, // a peer refused a host value (R15-9, R15-17)
  malformed,   // the other side broke the protocol
  halted,      // the title halted or faulted
};

struct DriverStats {
  std::uint64_t ticks = 0;          // pacer ticks since the start
  std::uint64_t wait_ticks = 0;     // ticks that stepped nothing because the next frame was missing
  std::uint64_t catchup_ticks = 0;  // ticks that stepped two frames
  std::uint64_t stepped = 0;
  double waitShare() const { return ticks == 0 ? 0.0 : static_cast<double>(wait_ticks) / static_cast<double>(ticks); }
};

class HostDriver {
 public:
  HostDriver(Endpoint& endpoint, const SeatTable& seats, std::map<PeerId, ConnectionId> peers, std::uint8_t input_delay,
             IStepper& stepper, PadSource local_pads);

  void tick(std::uint64_t now_us);
  // §3.4: announce a new delay. False if it is outside 2-15.
  bool changeInputDelay(std::uint8_t new_delay);

  SessionState state() const { return state_; }
  EndReason endReason() const { return end_reason_; }
  std::optional<FrameHash> desync() const { return desync_; }
  const DriverStats& stats() const { return stats_; }
  // stateHash() after every stepped frame, from frame 0.
  const std::vector<std::uint64_t>& trail() const { return trail_; }
  const HostCore& core() const { return core_; }

 private:
  void handle(const EndpointEvent& e);
  bool stepOne();
  void broadcastReliable(MsgType type, const std::vector<std::byte>& body);
  void end(EndReason reason);
  std::optional<PeerId> peerOf(ConnectionId id) const;

  Endpoint& endpoint_;
  SeatTable seats_;
  std::map<PeerId, ConnectionId> peers_;
  HostCore core_;
  IStepper& stepper_;
  PadSource local_pads_;
  std::map<PeerId, InputSender> senders_;
  SessionState state_ = SessionState::running;
  EndReason end_reason_ = EndReason::none;
  std::optional<FrameHash> desync_;
  DriverStats stats_;
  std::vector<std::uint64_t> trail_;
};

// A peer paces itself behind the host's stream (R15-14 catch-up, O9 waits). Its target is one
// frame per tick since frame 0 arrived, minus a playout lag. A tick that waits for a missing frame
// moves the target back one frame (up to kMaxPlayoutLag), so a peer whose start happened to land
// at the leading edge of arrivals builds a small jitter buffer instead of waiting again and again.
// Catch-up (2 frames per tick) only makes up for ticks the peer itself fell behind, as after a
// stall. Pacing changes when frames are stepped, never their inputs.
class PeerDriver {
 public:
  static constexpr std::uint64_t kMaxPlayoutLag = 8;

  PeerDriver(Endpoint& endpoint, ConnectionId host, const SeatTable& seats, PeerId self, std::uint8_t input_delay,
             IStepper& stepper, PadSource local_pads);

  void tick(std::uint64_t now_us);

  SessionState state() const { return state_; }
  EndReason endReason() const { return end_reason_; }
  std::optional<FrameHash> desync() const { return desync_; }
  const DriverStats& stats() const { return stats_; }
  const std::vector<std::uint64_t>& trail() const { return trail_; }
  // The host's checkpoint hashes received so far, by frame.
  const std::map<std::uint64_t, std::uint64_t>& hostCheckpoints() const { return host_checkpoints_; }
  const PeerCore& core() const { return core_; }
  std::uint64_t playoutLag() const { return lag_; }

 private:
  void handle(const EndpointEvent& e);
  bool stepOne();
  void end(EndReason reason);

  Endpoint& endpoint_;
  ConnectionId host_;
  std::uint64_t lag_ = 0;
  PeerCore core_;
  IStepper& stepper_;
  PadSource local_pads_;
  InputSender sender_;
  bool started_ = false;  // ticks count from the arrival of frame 0, as from Go (§3.2)
  SessionState state_ = SessionState::running;
  EndReason end_reason_ = EndReason::none;
  std::optional<FrameHash> desync_;
  DriverStats stats_;
  std::vector<std::uint64_t> trail_;
  std::map<std::uint64_t, std::uint64_t> host_checkpoints_;
};

}  // namespace mpt::net::lockstep
