#pragma once

// What the shell hands ui/ when it creates the launcher (ADR 0010 §2.2, Review 1, P1-23).
// Shell-internal, like overlay.h: not a core contract, changed with architect review.
//
// ui/ gets read-only status, the IShellCommands requests, the seating bookkeeping and
// what asset-import needs to identify and build a dump. It never gets a runtime or
// adapter factory, a Session or the seed.

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <SDL3/SDL_video.h>

#include "mpt/asset_import/build.h"
#include "mpt/core/party.h"
#include "mpt/core/title_id.h"
#include "mpt/input/ports.h"
#include "overlay.h"

namespace mpt::shell {

class OnlineGame;    // online_game.h
struct OnlineParts;  // online_game.h
struct OnlineBoot;   // online_boot.h

// An online start before its game runs (ADR 0015, amendment for #183).
enum class OnlineBootState : std::uint8_t {
  none,
  booting,  // asked for: this PC boots at the top of the next loop iteration, which blocks it
  waiting,  // booted: waits for the other PCs, until start_online or drop_online_boot
};

// The session as the UI may see it. Read once per update, on the main thread.
struct SessionStatus {
  bool running = false;          // a session exists (live or replay)
  bool paused = false;           // the shell's pause flag
  OnlineBootState online_boot = OnlineBootState::none;  // `running` is false until the game starts
  std::uint64_t start_failures = 0;  // counts requestStart, boot_online and start_online calls that failed
  std::string last_error;        // why the last start failed, for the user

  // M4-06 (ADR 0006 amendment for M4-06). The Director's party during a session, and as
  // it ended once the session has stopped (running == false). none, 0 and 0 before the
  // first session and while a new one starts.
  PartyPhase phase = PartyPhase::none;
  std::int32_t turn = 0;       // 1-based current turn, 0 before the party starts
  std::int32_t max_turns = 0;  // 0 if the title does not report it
  // A live session's replay: where it is being recorded while running, and where it was
  // written once stopped. Empty for playback sessions, before any session, and when
  // writing the replay or its summary failed. The .summary.txt sits next to it.
  std::filesystem::path replay_path;
};

struct UiHost {
  IShellCommands* commands = nullptr;
  SDL_Window* window = nullptr;          // for the native file dialog and pixel density only
  input::PortAssigner* ports = nullptr;  // local seating; main thread only
  std::vector<TitleId> titles;           // titles this build can run
  // The local build recipe for a title, or null when this build cannot make one. Called
  // on the UI's import worker thread, so it must be thread-safe (the generated
  // registrations are plain factories).
  std::function<std::unique_ptr<asset_import::BuildRecipe>(TitleId)> recipe;
  std::filesystem::path user_dir;     // <user data>: the UI keeps its library list here
  std::filesystem::path cache_dir;    // BuildCache root
  std::filesystem::path known_dumps;  // known_dumps.json next to the executable
  std::function<SessionStatus()> status;
  // Boots the game for a start attempt of the lobby, before Go, while a helper thread ticks the room
  // (online_boot.h). Queued like IShellCommands::requestStart; a running session ends first. One frame
  // is presented before the boot blocks, with SessionStatus::online_boot == booting. Until then only
  // drop_online_boot() takes it back: requestStop() ends what runs, and then the boot goes on.
  //
  // Afterwards the booted Session waits for the others (`waiting`). requestStop(), requestStart() and
  // drop_online_boot() drop it, and the shell knows no room to tell. So the room's owner has a duty:
  // when online_boot turns to `none` without its own start_online(), and the lobby is still in that
  // attempt, it must end the attempt at once. Otherwise the others get their Go and the game breaks off.
  //   - A host calls HostLobby::cancelStart(). Everyone stays in the room.
  //   - A peer has sent its Ready and can only leave the room (PeerLobby::leave()): an attempt takes one
  //     answer, and a StartFailed after the Ready would be a protocol fault. It can join again.
  // While the boot itself blocks there is no such duty: OnlineBootResult::given_up says it.
  std::function<void(std::unique_ptr<OnlineBoot>)> boot_online;
  // The booted Session's attempt is over, or the queued boot is not wanted any more. At once.
  std::function<void()> drop_online_boot;
  // Starts the online game after the lobby's Go, on the Session booted for `start_id`. Without that
  // Session it fails and changes nothing else: it never boots, and what runs or waits here
  // goes on. The lobby must have used SDL_GetTicksNS() / 1000 as its time (online_game.h, OnlineParts)
  // and is not ticked again. Queued like IShellCommands::requestStart, and a failure is reported the
  // same way (SessionStatus::start_failures, last_error).
  std::function<void(std::uint16_t start_id, std::unique_ptr<OnlineParts>)> start_online;
  // The online game of the current session, or null. Valid until the next shell loop iteration.
  // It is null once the session has stopped, although the shell still ticks the game until its
  // connections are closed.
  std::function<OnlineGame*()> online_game;
};

// Creates the launcher. The shell calls it once, after the window exists, and only for
// a windowed live run: never for --headless, --replay or --verify-replay (ADR 0010 §3.5).
using OverlayFactory = std::function<std::unique_ptr<IOverlay>(const UiHost&)>;

}  // namespace mpt::shell
