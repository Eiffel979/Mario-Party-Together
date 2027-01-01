#pragma once

// Booting the game while its room stays connected (ADR 0015, amendment for #183).
//
// A boot blocks the main thread, for longer than a link survives in silence. So a helper thread
// ticks the room (lobby, endpoint and socket; a host's room listing and STUN keepalive too) until
// the boot returns. Nothing is locked: the main thread touches none of that between starting the
// helper and joining it, and starting and joining order all memory between the two.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

#include "mpt/core/result.h"
#include "mpt/core/session.h"
#include "mpt/core/title_registry.h"
#include "mpt/net/lobby/lobby.h"

namespace mpt::shell {

struct OnlineBootResult {
  net::lobby::StartId start_id = 0;
  // The Session waits in the shell, until UiHost::start_online or drop_online_boot.
  bool booted = false;
  // It booted, but the player gave the start up while the boot blocked: an event that waited for it
  // called drop_online_boot(), requestStop() or requestStart(), or asked for another boot. The Session
  // is gone, `booted` is false, and nothing counts as a failed start.
  bool given_up = false;
  std::string error;       // why not, for this player only: it can hold a path
  bool quit = false;       // the player closed the application meanwhile
  std::string room_error;  // tick_room threw, and the room was not ticked from then on
};

// What the shell needs to boot for one start attempt (HostLobby / PeerLobby::pendingStart()).
struct OnlineBoot {
  // Complete: the dump, and the host's seed, ruleset and save media. It must share nothing with
  // what tick_room uses.
  SessionConfig config{};
  net::lobby::StartId start_id = 0;
  // Ticks everything that uses the endpoint, with SDL_GetTicksNS() / 1000. Called on the helper
  // thread only, so: no UI, no game code, no SDL. That includes the save-media compressor, which
  // nothing in `config` may refer to.
  std::function<void(std::uint64_t now_us)> tick_room{};
  // Gets the result on the main thread, once the helper is gone and the events that waited for the
  // boot are handled. It usually calls answer_boot(). Not called if the boot never begins: the
  // application ends, drop_online_boot() is called, or a second boot_online() replaces this one first.
  std::function<void(const OnlineBootResult&)> done{};
};

// Calls `tick` with `now_us()` on its own thread, at once and then every `period`, until stop().
class RoomHelper {
 public:
  using Tick = std::function<void(std::uint64_t now_us)>;
  using Clock = std::function<std::uint64_t()>;
  static constexpr std::chrono::milliseconds kPeriod{16};

  // Throws std::system_error if no thread can be started.
  RoomHelper(Tick tick, Clock now_us, std::chrono::milliseconds period = kPeriod);
  ~RoomHelper() { (void)stop(); }
  RoomHelper(const RoomHelper&) = delete;
  RoomHelper& operator=(const RoomHelper&) = delete;

  // Joins the thread: when this returns, `tick` is not running and never runs again. Returns what
  // `tick` threw, empty if nothing; it was not called again after that.
  std::string stop();

 private:
  void run();

  Tick tick_;
  Clock now_us_;
  std::chrono::milliseconds period_;
  std::mutex mutex_;  // guards stop_ only
  std::condition_variable wake_;
  bool stop_ = false;
  std::string error_;  // the helper's until it is joined
  std::thread thread_;
};

struct OnlineBootRun {
  std::variant<std::unique_ptr<Session>, Result> session;
  std::string room_error;  // as OnlineBootResult's
};
// Session::start on this thread while a RoomHelper ticks the room. An exception from either side
// ends up in the result, and the helper is gone in every case.
OnlineBootRun run_online_boot(const TitleRegistry& registry, const SessionConfig& config, RoomHelper::Tick tick_room,
                              RoomHelper::Clock now_us, std::chrono::milliseconds period = RoomHelper::kPeriod);

// What a room's owner does with a boot's result (item 3 of the amendment, in its order).
enum class BootAnswer : std::uint8_t {
  left,         // the application is closing or the room broke: left (a host closed it)
  room_closed,  // the room had ended during the boot
  over,         // that attempt is over; if the lobby has a pendingStart(), boot again for it. But if the
                // result says given_up, the player wants no game: end that newer attempt instead
  given_up,     // the player gave this start up: the attempt is cancelled, everyone stays in the room
  failed,       // the boot failed: the attempt is cancelled, this PC stays in the room
  booted,       // the others know. A host can have sent Go: look at started() now
};
// Unless it is `booted`, the caller drops the Session: UiHost::drop_online_boot().
BootAnswer answer_boot(net::lobby::HostLobby& lobby, const OnlineBootResult& result, std::uint64_t now_us);
BootAnswer answer_boot(net::lobby::PeerLobby& lobby, const OnlineBootResult& result, std::uint64_t now_us);

}  // namespace mpt::shell
