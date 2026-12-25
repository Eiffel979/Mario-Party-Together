#pragma once

// Lockstep drivers (ADR 0015 §3.3-3.6): one per process, ticked by the caller's pacer once per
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
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "mpt/core/input.h"
#include "mpt/core/session.h"
#include "mpt/core/title_runtime.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/lockstep/core.h"
#include "mpt/net/lockstep/input_sender.h"
#include "mpt/net/lockstep/transfer.h"

namespace mpt::net::lockstep {

class IStepper {
 public:
  virtual ~IStepper() = default;
  // Steps one frame; false if the title halted or faulted (the session then ends).
  virtual bool step(const InputFrame& inputs) = 0;
  virtual std::uint64_t stateHash() = 0;
  // ADR 0014 rules 7-9: the state at the current frame, and loading one. A stepper that cannot
  // (the defaults) takes part in no recovery or private rejoin.
  virtual std::optional<SaveState> saveState() { return std::nullopt; }
  virtual bool loadState(const SaveState&) { return false; }
  // The Party Director's digest (ADR 0006 point 5), read at checkpoint frames for the trail a
  // re-simulating peer checks. 0 without a Director.
  virtual std::uint64_t partyDigest() { return 0; }
};

class RuntimeStepper final : public IStepper {
 public:
  explicit RuntimeStepper(ITitleRuntime& runtime) : runtime_(runtime) {}
  bool step(const InputFrame& inputs) override;
  std::uint64_t stateHash() override { return runtime_.stateHash(); }
  std::optional<SaveState> saveState() override { return runtime_.saveState(); }
  bool loadState(const SaveState& s) override { return runtime_.loadState(s).ok(); }

 private:
  ITitleRuntime& runtime_;
};

class SessionStepper final : public IStepper {
 public:
  explicit SessionStepper(Session& session) : session_(session) {}
  bool step(const InputFrame& inputs) override { return session_.step(inputs).ok(); }
  std::uint64_t stateHash() override { return session_.runtime().stateHash(); }
  std::optional<SaveState> saveState() override { return session_.runtime().saveState(); }
  // Session::loadState resyncs the Director to the state's frame (ADR 0005 rule 5).
  bool loadState(const SaveState& s) override { return session_.loadState(s).ok(); }
  std::uint64_t partyDigest() override;

 private:
  Session& session_;
};

// The local pads sampled when this process steps local frame t (only its own seats are used).
using PadSource = std::function<Pads(std::uint64_t t)>;

// §3.6: running ⇄ paused(reason) ─▶ ended(reason). A pause resumes after a desync recovery or
// once every lost peer has rejoined (ADR 0014, enableRecovery); otherwise it ends with End.
enum class SessionState : std::uint8_t { running, paused, ended };
enum class PauseCause : std::uint8_t {
  none,
  peer_lost,  // a peer sent Leave, timed out (10 s) or broke the protocol
  desync,     // §3.5: a checkpoint mismatch
};
enum class EndReason : std::uint8_t {
  none,
  host_ended,   // the host ended the session (End)
  desync,       // the host ended it after a desync (§3.5, until ADR 0014)
  host_lost,    // peer: nothing from the host for 10 s, or the host closed
  host_values,  // peer: it refused a host value (R15-9, R15-17) and left
  malformed,    // peer: the host broke the protocol
  halted,       // the title halted or faulted (the host's, when a peer gets End{halted})
  left,         // peer: it left with Leave
  resim_failed,  // peer: re-simulation missed one of the host's checkpoints (ADR 0014 rule 9)
  refused,       // rejoiner: the host's door refused its Hello (PeerDriver::refusal() says why)
};

// ADR 0014 on the host: how each peer joined (rule 6; a peer not listed is public), what a state
// must match (rule 10), and the compressor. Not owned: they outlive the driver.
struct HostRecovery {
  StateIdentity identity;
  ICompressor* compressor = nullptr;
  std::map<PeerId, JoinKind> join_kinds;
  // The latest frame the host offers a transfer for; the smaller of this and kMaxTransferFrame
  // applies. Past it a rejoin is refused and a desync ends the session (rule 8).
  std::uint64_t max_transfer_frame = kMaxTransferFrame;
};

// ADR 0014 on a peer: how it joined this time, and whether it is a returning peer that waits for
// the host's state (private) or input log and trail (public).
// How the host's door refuses a returning player's Hello (lobby::rejoinRefusal() gives the lobby's
// Refuse): the message type, and a decoder that returns the reason byte, or nullopt if the body
// is not a valid refusal.
struct RejoinRefusal {
  std::uint16_t type = 0;
  std::function<std::optional<std::uint8_t>(std::span<const std::byte>)> decode;
};

struct PeerRecovery {
  StateIdentity identity;
  ICompressor* compressor = nullptr;
  JoinKind self = JoinKind::public_room;
  bool rejoining = false;
  std::size_t resim_frames_per_tick = 600;  // rule 9: unpaced, but a tick still ends
  // A rejoiner that gets this refusal before RejoinAccepted ends as `refused`, so the app can tell
  // "try again" (in_session) from a fault. Without it a refusal is malformed, as any message out
  // of place.
  RejoinRefusal refusal;
};

struct DriverStats {
  std::uint64_t ticks = 0;          // pacer ticks since the start
  std::uint64_t wait_ticks = 0;     // ticks that stepped nothing because the next frame was missing
  std::uint64_t catchup_ticks = 0;  // ticks that stepped two frames
  std::uint64_t stepped = 0;
  std::uint64_t stalled_peers = 0;  // host: peers dropped for withholding acks (#156 A3)
  double waitShare() const { return ticks == 0 ? 0.0 : static_cast<double>(wait_ticks) / static_cast<double>(ticks); }
};

class HostDriver {
 public:
  HostDriver(Endpoint& endpoint, const SeatTable& seats, std::map<PeerId, ConnectionId> peers, std::uint8_t input_delay,
             IStepper& stepper, PadSource local_pads);

  void tick(std::uint64_t now_us);
  // An event the lobby polled after Go, before this driver existed (lobby::HostLobby::takeLeftover).
  void deliver(const EndpointEvent& e) { handle(e); }
  // §3.4: announce a new delay. False if it is outside 2-15 or the session is not running.
  bool changeInputDelay(std::uint8_t new_delay);
  // §3.5/§3.6: end the session for everyone (End{frame = nextFrame()}). ended(desync) after a
  // desync, else ended(host_ended). The driver keeps sending the frames it confirmed so every peer
  // steps up to End.frame and then closes (kEndLingerUs at most). False if already ended.
  bool endSession();
  // After End, how long the host keeps sending confirmed frames for peers to reach End.frame.
  static constexpr std::uint64_t kEndLingerUs = 5'000'000;

  // ADR 0014 rule 8: at most two recoveries; the third desync ends the session.
  static constexpr std::uint32_t kMaxRecoveries = 2;
  // Bulk chunks go out while the link holds less than this (rule 10's chunked channel).
  static constexpr std::size_t kBulkQueueBudget = 256 * 1024;
  // Turns on desync recovery and rejoin. Without it a desync or a lost peer waits for End.
  void enableRecovery(const HostRecovery& recovery);
  // Rule 9: a lost peer is back on a new connection, as `kind`. The host sends it the state at its
  // pause frame (private) or the input log and trail (public). False unless the session is paused,
  // recovery is on, `peer` holds seats and is not connected, `connection` is open, and the pause
  // frame is within the transfer frame cap.
  //
  // It trusts its caller: nothing here checks that the connection belongs to the player who held
  // `peer`'s seats (lobby::SessionGate does, with the RejoinKey: ADR 0015 P2-34 item 17).
  // On true it has sent RejoinAccepted on `connection`, ahead of every transfer: the delay in
  // force at the pause frame and any change still pending. On false it sent nothing.
  bool rejoin(PeerId peer, ConnectionId connection, JoinKind kind);
  std::uint32_t recoveries() const { return recoveries_; }
  // The frame of the last Resume.
  std::optional<std::uint64_t> lastResume() const { return last_resume_; }
  // Peers still loading or re-simulating.
  std::size_t syncing() const { return syncing_.size(); }
  // Connections that arrived since the last call (a returning peer's, for rejoin()). The driver
  // polls the endpoint, so it hands these on instead of dropping them. At most kMaxIncoming wait:
  // past that the oldest is closed, so an app that never calls this cannot grow the list.
  static constexpr std::size_t kMaxIncoming = 8;
  std::vector<EvConnected> takeIncoming() { return std::exchange(incoming_, {}); }
  std::size_t incomingCount() const { return incoming_.size(); }
  // Every event for a connection that is not a session peer's (new connections, their messages
  // and closes) goes to `sink` instead, as it arrives; takeIncoming() then stays empty. The sink
  // must not call into this driver: it runs inside tick() (lobby::SessionGate queues them).
  using UnclaimedSink = std::function<void(const EndpointEvent&)>;
  void setUnclaimedSink(UnclaimedSink sink) { unclaimed_ = std::move(sink); }

  SessionState state() const { return state_; }
  PauseCause pauseCause() const { return pause_cause_; }
  EndReason endReason() const { return end_reason_; }
  std::optional<FrameHash> desync() const { return desync_; }
  // Seats of the peers lost so far, as a mask.
  std::uint8_t lostSeats() const { return lost_seats_; }
  const DriverStats& stats() const { return stats_; }
  // stateHash() after every stepped frame, from frame 0.
  const std::vector<std::uint64_t>& trail() const { return trail_; }
  const HostCore& core() const { return core_; }

 private:
  void handle(const EndpointEvent& e);
  bool stepOne();
  void broadcastReliable(MsgType type, const std::vector<std::byte>& body);
  void broadcastReliable(std::uint16_t type, const std::vector<std::byte>& body);
  void loseDesync(const FrameHash& d);
  // Rule 8: every connected peer private and fewer than kMaxRecoveries so far.
  bool canRecover() const;
  void startRecovery();
  // The frame everyone syncs to (the pause frame) and the host's hash there.
  void beginSync();
  void sendTransfer(PeerId peer, OutgoingTransfer t);
  void pumpTransfers();
  void onSynced(PeerId peer, const FrameHash& s);
  // Resume once nobody is syncing and every seat's peer is connected.
  void tryResume();
  std::uint64_t maxTransferFrame() const;
  // Drops a peer (Leave, timeout or a protocol break) and pauses everyone (§3.6).
  void losePeer(PeerId peer, std::optional<CloseReason> close);
  void dropStalledPeers();
  void end(EndReason reason);
  std::optional<PeerId> peerOf(ConnectionId id) const;

  Endpoint& endpoint_;
  SeatTable seats_;
  std::map<PeerId, ConnectionId> peers_;
  HostCore core_;
  std::uint64_t due_ = 0;  // the target: step the frames before it (see PeerDriver on pacing)
  IStepper& stepper_;
  PadSource local_pads_;
  std::map<PeerId, InputSender> senders_;
  SessionState state_ = SessionState::running;
  PauseCause pause_cause_ = PauseCause::none;
  EndReason end_reason_ = EndReason::none;
  std::optional<FrameHash> desync_;
  std::uint8_t lost_seats_ = 0;
  std::optional<std::uint64_t> ended_at_us_;
  DriverStats stats_;
  std::map<std::uint64_t, std::uint64_t> party_digests_;  // at checkpoint frames
  std::uint64_t delay_change_tag_ = 0;  // the delivery tag of the last SetInputDelay
  // Pause tags have the top bit set, so they never meet a SetInputDelay tag.
  static constexpr std::uint64_t kPauseTagBit = std::uint64_t{1} << 63;
  std::uint64_t pause_tag_ = kPauseTagBit;
  // A peer's last Pause until it holds it (and so every Pause before it): resuming earlier would
  // let confirmed inputs carry it past a pause frame it has not heard of yet.
  std::map<PeerId, std::uint64_t> pause_undelivered_;
  std::vector<std::uint64_t> trail_;
  std::optional<HostRecovery> recovery_;
  std::uint32_t recoveries_ = 0;
  std::uint32_t next_transfer_id_ = 1;
  std::optional<std::uint64_t> sync_frame_;  // set from the first transfer of a pause to Resume
  std::uint64_t sync_hash_ = 0;
  struct Sync {
    std::vector<OutgoingTransfer> out;  // in order
  };
  std::map<PeerId, Sync> syncing_;  // peers that have not sent Synced yet
  std::set<PeerId> synced_;          // peers that loaded or re-simulated during this pause
  std::vector<EvConnected> incoming_;
  UnclaimedSink unclaimed_;
  std::optional<std::uint64_t> last_resume_;
};

// Pacing, on both drivers (#195, ADR 0015): a side owes one frame per tick, except for ticks on
// which the next frame was missing. Such a wait moves its target back for good, so after a stall, a
// late start or clock drift, whoever waited plays that much later instead of chasing the frames it
// could not have had. Chasing them would step every frame the moment it arrives, with no jitter
// buffer, for the rest of the session. The later side never has to give way: it holds nobody back
// once the others have moved.
//
// A peer also moves forward again (#156 A7): after kHeadroomTicks running ticks in a row that each
// ended with the next frame already confirmed, it plays out one frame earlier (two frames in one
// tick). So a buffer the link no longer needs shrinks, which leaves the host more time for this
// peer's inputs. Pacing changes when frames are stepped, never their inputs.
class PeerDriver {
 public:
  static constexpr std::uint64_t kHeadroomTicks = 600;  // 10 s at 60 ticks per second

  PeerDriver(Endpoint& endpoint, ConnectionId host, const SeatTable& seats, PeerId self, std::uint8_t input_delay,
             IStepper& stepper, PadSource local_pads);

  void tick(std::uint64_t now_us);
  // An event the lobby polled after Go, before this driver existed (lobby::PeerLobby::takeLeftover).
  void deliver(const EndpointEvent& e) { handle(e); }
  // §3.6: leave cleanly. Sends Leave and goes to ended(left); later ticks close the connection
  // once Leave is acknowledged (or the host closes it first).
  void leave();
  // ADR 0014. With `rejoining`, the driver starts paused and waits for RejoinAccepted, then the
  // host's transfers. RejoinAccepted's schedule replaces the input delay the driver was built
  // with, so a rejoiner may be built with any valid delay (the session's first, say).
  void enableRecovery(const PeerRecovery& recovery);
  // The frame this peer loaded or re-simulated to and now waits to resume from.
  std::optional<std::uint64_t> awaitingResume() const { return awaiting_resume_; }
  // A rejoiner: the host's RejoinAccepted arrived (the claim was taken).
  bool rejoinAccepted() const { return rejoin_accepted_; }
  // Ended as `refused`: the reason byte the host's door gave.
  std::optional<std::uint8_t> refusal() const { return refusal_; }

  SessionState state() const { return state_; }
  PauseCause pauseCause() const { return pause_cause_; }
  // Seats named by every Pause{peer_lost} so far, as a mask, for "Player n left" (seat labels
  // only, R15-14).
  std::uint8_t lostSeats() const { return lost_seats_; }
  EndReason endReason() const { return end_reason_; }
  std::optional<FrameHash> desync() const { return desync_; }
  // Why the host closed this peer's connection, if it did.
  std::optional<CloseReason> hostClose() const { return host_close_; }
  const DriverStats& stats() const { return stats_; }
  const std::vector<std::uint64_t>& trail() const { return trail_; }
  // The host's checkpoint hashes, by frame, from 120 frames before this peer's next frame to
  // D + 64 + 120 after it (#156 A4).
  const std::map<std::uint64_t, std::uint64_t>& hostCheckpoints() const { return host_checkpoints_; }
  const PeerCore& core() const { return core_; }

 private:
  void handle(const EndpointEvent& e);
  bool stepOne();
  void end(EndReason reason);
  void pauseAt(PauseCause cause, std::uint64_t frame);
  // Ends with Leave, so the host drops this peer at once instead of after 10 s.
  void endAndLeave(EndReason reason);
  // After End: ends and closes once every frame before End.frame is stepped.
  void finishEndIfReached();
  // The largest End.frame this peer accepts: next + D + 64 + 120.
  std::uint64_t maxEndFrame() const;
  void onTransferBegin(const TransferBegin& h);
  void onObject(const TransferBegin& h, std::vector<std::byte> raw);
  // Re-simulation (rule 9): up to resim_frames_per_tick frames of the host's log.
  void resimulate();
  // After loading or re-simulating to `frame`: send pads for frames from `frame` on that the
  // skipped local frames would have sampled, report the hash, and wait for Resume.
  void synced(std::uint64_t old_next, std::uint64_t frame);
  void onResume(std::uint64_t frame);

  Endpoint& endpoint_;
  ConnectionId host_;
  std::uint64_t due_ = 0;  // the playout target: step the frames before it
  std::uint64_t headroom_ticks_ = 0;  // running ticks in a row with the next frame already here
  PeerCore core_;
  IStepper& stepper_;
  PadSource local_pads_;
  InputSender sender_;
  bool started_ = false;  // ticks count from the arrival of frame 0, as from Go (§3.2)
  SessionState state_ = SessionState::running;
  PauseCause pause_cause_ = PauseCause::none;
  std::uint64_t pause_frame_ = 0;  // while paused: the first frame not to step
  std::uint8_t lost_seats_ = 0;
  bool leaving_ = false;  // Leave sent; close once it is acknowledged
  std::optional<std::uint64_t> end_frame_;  // End arrived: step to here, then end
  EndReason pending_end_ = EndReason::none;
  std::optional<CloseReason> host_close_;
  EndReason end_reason_ = EndReason::none;
  std::optional<FrameHash> desync_;
  DriverStats stats_;
  std::vector<std::uint64_t> trail_;
  std::map<std::uint64_t, std::uint64_t> host_checkpoints_;
  std::optional<PeerRecovery> recovery_;
  std::optional<IncomingTransfer> incoming_;
  std::optional<std::vector<InputFrame>> resim_log_;
  std::optional<std::map<std::uint64_t, TrailEntry>> resim_trail_;
  std::uint64_t resim_frame_ = 0;  // the frame both objects are for
  std::optional<std::uint64_t> awaiting_resume_;
  bool rejoin_accepted_ = false;
  std::optional<std::uint8_t> refusal_;
};

}  // namespace mpt::net::lockstep
