#include "online_game.h"

#include <utility>

namespace mpt::shell {

namespace ls = net::lockstep;

bool OnlineGame::Stepper::step(const InputFrame& inputs) {
  if (session == nullptr) return false;
  Result stepped = session->step(inputs);
  // A peer never writes the session's save media back (phase 2 plan, O4). The host may keep its own
  // writes (ADR 0015 §3.2.6); that comes with P2-38, so for now every write is dropped.
  (void)session->takeSaveMedia();
  // A step that halted or faulted the title still happened (ADR 0011).
  if (session->frame() == inputs.frame + 1) {
    ++steps;
    if (after_step) after_step(*session);
  }
  if (!stepped) error = stepped.error();
  return stepped.ok();
}

std::uint64_t OnlineGame::Stepper::stateHash() { return session ? session->runtime().stateHash() : 0; }

std::optional<SaveState> OnlineGame::Stepper::saveState() {
  return session ? ls::SessionStepper(*session).saveState() : std::nullopt;
}

bool OnlineGame::Stepper::loadState(const SaveState& state) {
  return session && ls::SessionStepper(*session).loadState(state);
}

std::uint64_t OnlineGame::Stepper::partyDigest() {
  return session ? ls::SessionStepper(*session).partyDigest() : 0;
}

std::unique_ptr<OnlineGame> OnlineGame::create(OnlineParts&& parts, Session& session, LocalPads pads,
                                               AfterStep after_step) {
  if (!parts.endpoint) return nullptr;
  if (parts.self != ls::kHostPeer && !parts.peers.contains(ls::kHostPeer)) return nullptr;
  const std::uint8_t mine = ls::seatMaskOf(parts.seats, parts.self);
  unsigned used = 0;
  for (std::size_t seat = 0; seat < parts.local_pads.size(); ++seat) {
    if ((mine >> seat & 1u) == 0) continue;
    const std::uint8_t pad = parts.local_pads[seat];
    if (pad >= kMaxPlayers || (used >> pad & 1u) != 0) return nullptr;
    used |= 1u << pad;
  }
  return std::unique_ptr<OnlineGame>(
      new OnlineGame(std::move(parts), session, std::move(pads), std::move(after_step)));
}

OnlineGame::OnlineGame(OnlineParts&& parts, Session& session, LocalPads pads, AfterStep after_step)
    : parts_(std::move(parts)), pads_(std::move(pads)) {
  stepper_.session = &session;
  stepper_.after_step = std::move(after_step);
  if (const FrameRate rate = session.runtime().frameRate(); rate.numerator != 0) {
    frame_period_us_ = 1'000'000ull * rate.denominator / rate.numerator;
  }
  const ls::PadSource source = [this](std::uint64_t t) { return sample(t); };
  net::Endpoint& endpoint = *parts_.endpoint;
  std::vector<net::EndpointEvent> leftover = std::exchange(parts_.leftover, {});
  if (parts_.self == ls::kHostPeer) {
    host_ = std::make_unique<ls::HostDriver>(endpoint, parts_.seats, parts_.peers, parts_.input_delay, stepper_, source);
    // The gate comes before the leftover events: some may be for connections it owns.
    if (parts_.door) {
      gate_ = std::make_unique<net::lobby::SessionGate>(endpoint, *host_, std::move(parts_.door->config),
                                                       std::move(parts_.door->handoff));
      parts_.door.reset();
    }
    for (const net::EndpointEvent& e : leftover) host_->deliver(e);
  } else {
    peer_ = std::make_unique<ls::PeerDriver>(endpoint, parts_.peers.at(ls::kHostPeer), parts_.seats, parts_.self,
                                             parts_.input_delay, stepper_, source);
    for (const net::EndpointEvent& e : leftover) peer_->deliver(e);
  }
}

void OnlineGame::abandon(OnlineParts& parts, std::uint64_t now_us) {
  if (!parts.endpoint) return;
  for (const auto& [peer, connection] : parts.peers) parts.endpoint->close(connection, net::CloseReason::normal);
  if (parts.door) {
    for (const auto& [connection, since] : parts.door->handoff.awaiting) {
      parts.endpoint->close(connection, net::CloseReason::normal);
    }
    for (const auto& [connection, deadline] : parts.door->handoff.closing) {
      parts.endpoint->close(connection, net::CloseReason::normal);
    }
  }
  (void)parts.endpoint->poll(now_us);  // sends the Closes
}

OnlineGame::~OnlineGame() = default;

// Each seat of this PC plays with the pad the lobby agreed. Which device is which pad is P2-50.
// With a UI screen up, the seats stay connected and at rest.
ls::Pads OnlineGame::sample(std::uint64_t t) const {
  ls::Pads out = ls::idlePads(parts_.seats);
  if (ui_focus_ || !pads_) return out;
  const ls::Pads ports = pads_(t);
  const std::uint8_t mine = ls::seatMaskOf(parts_.seats, parts_.self);
  for (std::size_t seat = 0; seat < out.size(); ++seat) {
    if ((mine >> seat & 1u) == 0) continue;
    // A seat's connected bit never follows the device: unplugging a pad is not a game input here.
    const auto connected = out[seat].connected;
    out[seat] = ports[parts_.local_pads[seat]];
    out[seat].connected = connected;
  }
  return out;
}

std::size_t OnlineGame::tick(std::uint64_t now_us, bool ui_has_focus) {
  now_us_ = now_us;
  ui_focus_ = ui_has_focus;
  stepper_.steps = 0;
  if (host_) {
    host_->tick(now_us);
    if (gate_) {
      gate_->tick(now_us);
    } else {
      // Nobody else can join: do not let a stranger's connection keep a finished game open.
      for (const net::EvConnected& e : host_->takeIncoming()) parts_.endpoint->close(e.id, net::CloseReason::normal);
    }
  } else {
    peer_->tick(now_us);
  }
  if (ended()) {
    if (!ended_at_us_) ended_at_us_ = now_us;
    parts_.endpoint->setAccepting(false);
  }
  return stepper_.steps;
}

void OnlineGame::stop() {
  if (ended()) return;
  if (host_) {
    (void)host_->endSession();
  } else {
    peer_->leave();
  }
}

void OnlineGame::detach() {
  stop();
  stepper_.session = nullptr;
  stepper_.after_step = nullptr;
  pads_ = nullptr;
}

bool OnlineGame::ended() const {
  return (host_ ? host_->state() : peer_->state()) == ls::SessionState::ended;
}

bool OnlineGame::playing() const {
  return (host_ ? host_->state() : peer_->state()) == ls::SessionState::running;
}

void OnlineGame::close_now(std::uint64_t now_us) {
  stop();
  for (const auto& [peer, connection] : parts_.peers) parts_.endpoint->close(connection, net::CloseReason::normal);
  (void)parts_.endpoint->poll(now_us);
}

bool OnlineGame::closed() const {
  if (!ended_at_us_) return false;
  return parts_.endpoint->connectionCount() == 0 || now_us_ - *ended_at_us_ >= kMaxClosingUs;
}

}  // namespace mpt::shell
