#pragma once

// One online game as the shell runs it (#183, ADR 0015 §3.3-3.6): it owns what the lobby handed
// over (socket, endpoint, seats, connections) and the lockstep driver, and ticks them.
//
// Unlike FrameLoop, an online game never stops ticking while it exists:
//   - a UI screen has focus  -> it ticks on, with this PC's pads at rest: one player's open menu
//                               must not stall the others;
//   - the Session has stopped -> it ticks on until its connections are closed, so the others get
//                               the real reason and not a lost connection seconds later.
//
// Main thread only. No SDL. The caller gives the network layer's monotonic time; nothing here
// reaches game logic but the InputFrames that lockstep confirmed.

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "mpt/core/session.h"
#include "mpt/net/endpoint.h"
#include "mpt/net/lobby/session_gate.h"
#include "mpt/net/lockstep/session.h"

namespace mpt::shell {

// What the lobby agreed and hands over after Go (net::lobby::StartedSession and its lobby).
//
// Clock: the shell ticks the endpoint with SDL_GetTicksNS() / 1000. Whoever ran the lobby must have
// polled it with that same clock: with another epoch, every connection times out at once.
struct OnlineParts {
  // Whatever `endpoint` needs to stay alive, such as its socket. Destroyed last.
  std::shared_ptr<void> resources{};
  std::unique_ptr<net::Endpoint> endpoint{};
  net::lockstep::SeatTable seats{};
  // For each seat of this PC, the local pad it plays with: SeatEntry::local_pad of the lobby's table
  // (ADR 0015, P2-34 amendment, item 1), which need not follow the seat order. Other seats: unused.
  std::array<std::uint8_t, kMaxPlayers> local_pads{};
  std::map<net::lockstep::PeerId, net::ConnectionId> peers{};  // a peer has one entry: the host
  net::lockstep::PeerId self = net::lockstep::kHostPeer;       // kHostPeer: this PC is the host
  std::uint8_t input_delay = 2;
  std::vector<net::EndpointEvent> leftover{};  // HostLobby or PeerLobby::takeLeftover()

  // Host only: the door for connections that are not in the game (session_gate.h).
  struct Door {
    net::lobby::SessionGate::Config config;
    net::lobby::HostLobby::Handoff handoff;
  };
  std::optional<Door> door{};
};

// What the shell needs to start one. `config` is complete: the dump, and the host's seed, ruleset
// and save media.
struct OnlineStart {
  SessionConfig config{};
  OnlineParts parts{};
};

class OnlineGame {
 public:
  // This PC's devices by port, for the pads that local frame `t` samples.
  using LocalPads = std::function<net::lockstep::Pads(std::uint64_t t)>;
  // After every stepped frame: audio, the input profile. A tick can step two frames.
  using AfterStep = std::function<void(Session&)>;

  // A closing game that has not closed its connections by then is given up: past the host's
  // linger (HostDriver::kEndLingerUs) and the link timeout (10 s).
  static constexpr std::uint64_t kMaxClosingUs = 12'000'000;

  // Null if `parts` cannot be a game: no endpoint, a peer without the host's connection, or a seat of
  // this PC with no such pad or with another seat's. `parts` is then as it was, for abandon().
  static std::unique_ptr<OnlineGame> create(OnlineParts&& parts, Session& session, LocalPads pads, AfterStep after_step);
  // For a start that failed or is not wanted any more: tells every connected PC at once instead of
  // leaving it to time out.
  static void abandon(OnlineParts& parts, std::uint64_t now_us);
  ~OnlineGame();
  OnlineGame(const OnlineGame&) = delete;
  OnlineGame& operator=(const OnlineGame&) = delete;

  // Once per frame period. Returns the frames stepped.
  std::size_t tick(std::uint64_t now_us, bool ui_has_focus);

  // The player's way out: a peer leaves, the host ends the game for everyone. No effect once ended.
  void stop();
  // Before the Session is destroyed: stops the game if it still runs, and lets go of the Session.
  void detach();

  bool ended() const;
  // Nothing is left to send: safe to destroy without cutting anyone off. Read after tick().
  bool closed() const;
  // Frames are due: running, neither paused nor ended.
  bool playing() const;
  // Closes what is still open, now: the application ends and cannot tick on.
  void close_now(std::uint64_t now_us);

  // Why a step failed (the title halted or faulted), empty otherwise.
  const std::string& step_error() const { return stepper_.error; }

  // For read_status() (mpt/ui/model/net_status.h). Exactly one of host() and peer() is set.
  const net::lockstep::HostDriver* host() const { return host_.get(); }
  const net::lockstep::PeerDriver* peer() const { return peer_.get(); }
  net::Endpoint& endpoint() const { return *parts_.endpoint; }
  const net::lockstep::SeatTable& seats() const { return parts_.seats; }
  const std::map<net::lockstep::PeerId, net::ConnectionId>& peers() const { return parts_.peers; }
  std::uint64_t now_us() const { return now_us_; }  // of the last tick
  std::uint64_t frame_period_us() const { return frame_period_us_; }

 private:
  // The drivers keep a reference to their stepper for life; this one can lose its Session.
  struct Stepper final : net::lockstep::IStepper {
    bool step(const InputFrame& inputs) override;
    std::uint64_t stateHash() override;
    std::optional<SaveState> saveState() override;
    bool loadState(const SaveState& state) override;
    std::uint64_t partyDigest() override;

    Session* session = nullptr;
    AfterStep after_step{};
    std::size_t steps = 0;
    std::string error{};
  };

  OnlineGame(OnlineParts&& parts, Session& session, LocalPads pads, AfterStep after_step);
  net::lockstep::Pads sample(std::uint64_t t) const;

  // Destroyed in reverse order: the gate, the drivers, the stepper, the endpoint, its socket.
  OnlineParts parts_;
  LocalPads pads_;
  Stepper stepper_;
  std::unique_ptr<net::lockstep::HostDriver> host_;
  std::unique_ptr<net::lockstep::PeerDriver> peer_;
  std::unique_ptr<net::lobby::SessionGate> gate_;
  bool ui_focus_ = false;
  std::uint64_t now_us_ = 0;
  std::uint64_t frame_period_us_ = 16'667;
  std::optional<std::uint64_t> ended_at_us_;
};

}  // namespace mpt::shell
