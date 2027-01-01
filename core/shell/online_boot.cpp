#include "online_boot.h"

#include <exception>
#include <utility>

namespace mpt::shell {

RoomHelper::RoomHelper(Tick tick, Clock now_us, std::chrono::milliseconds period)
    : tick_(std::move(tick)), now_us_(std::move(now_us)), period_(period), thread_([this] { run(); }) {}

void RoomHelper::run() {
  try {
    std::unique_lock lock(mutex_);
    while (!stop_) {
      lock.unlock();
      tick_(now_us_());
      lock.lock();
      wake_.wait_for(lock, period_, [this] { return stop_; });
    }
  } catch (const std::exception& e) {
    error_ = e.what();
    if (error_.empty()) error_ = "unknown error";
  } catch (...) {
    error_ = "unknown error";
  }
}

std::string RoomHelper::stop() {
  if (thread_.joinable()) {
    {
      const std::lock_guard lock(mutex_);
      stop_ = true;
    }
    wake_.notify_one();
    thread_.join();
  }
  return error_;
}

OnlineBootRun run_online_boot(const TitleRegistry& registry, const SessionConfig& config, RoomHelper::Tick tick_room,
                              RoomHelper::Clock now_us, std::chrono::milliseconds period) {
  OnlineBootRun out{Result::failure("the game could not start"), {}};
  try {
    RoomHelper helper(std::move(tick_room), std::move(now_us), period);
    try {
      out.session = Session::start(registry, config);
    } catch (const std::exception& e) {
      out.session = Result::failure(std::string("the game could not start: ") + e.what());
    } catch (...) {  // out.session still says so
    }
    out.room_error = helper.stop();
  } catch (const std::exception& e) {  // no helper: without one the boot would cost the links
    out.session = Result::failure(std::string("no thread for the network: ") + e.what());
  }
  return out;
}

namespace {

void leave_room(net::lobby::HostLobby& lobby) { lobby.close(); }
void leave_room(net::lobby::PeerLobby& lobby) { lobby.leave(); }
// Nobody is removed: all are back in the lobby, and a peer that did this is not ready.
void end_attempt(net::lobby::HostLobby& lobby, net::lobby::StartId) { (void)lobby.cancelStart(); }
void end_attempt(net::lobby::PeerLobby& lobby, net::lobby::StartId id) { (void)lobby.bootFailed(id); }

template <typename Lobby>
BootAnswer answer(Lobby& lobby, const OnlineBootResult& result, std::uint64_t now_us) {
  if (result.quit || !result.room_error.empty()) {
    try {
      leave_room(lobby);
      lobby.tick(now_us);  // the goodbye goes out now: a closing application may not tick again
    } catch (...) {  // it threw on the helper already: then the others notice by the link timeout
    }
    return BootAnswer::left;
  }
  if (lobby.phase() == net::lobby::LobbyPhase::closed) return BootAnswer::room_closed;
  if (lobby.attempt() != result.start_id) return BootAnswer::over;
  if (!result.booted) {
    end_attempt(lobby, result.start_id);
    return result.given_up ? BootAnswer::given_up : BootAnswer::failed;
  }
  return lobby.booted(result.start_id) ? BootAnswer::booted : BootAnswer::over;
}

}  // namespace

BootAnswer answer_boot(net::lobby::HostLobby& lobby, const OnlineBootResult& result, std::uint64_t now_us) {
  return answer(lobby, result, now_us);
}
BootAnswer answer_boot(net::lobby::PeerLobby& lobby, const OnlineBootResult& result, std::uint64_t now_us) {
  return answer(lobby, result, now_us);
}

}  // namespace mpt::shell
